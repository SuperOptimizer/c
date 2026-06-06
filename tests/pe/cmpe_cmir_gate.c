/* cmpe_cmir_gate.c — Path C correctness gate: residual -> CMIR -> REAL backend.
 *
 * THE STRONGEST GATE in the PE campaign so far: it does not merely decode/print
 * a residual, it lowers the residual into cm's own SSA IR, runs it through cm's
 * REAL backend at -O0 AND at -Omax (-O3 + all sound assumptions), emits a native
 * x86_64-linux ELF, RUNS it in the cm VM, and compares the program's stdout
 * transcript byte-for-byte against interp_program() — the ORACLE.
 *
 * For each subject we:
 *   1. specialize it with the host mix() -> a real residual Program.
 *   2. ORACLE: for each dynamic-arg vector, interp_program(residual, args) gives
 *      (trace, ret). Encode it as a transcript: "P<v>\n" per print (in order)
 *      then "R<ret>\n".  (mix is correctness-checked elsewhere; here interp on
 *      the RESIDUAL is the reference the native code must match.)
 *   3. lower residual -> cm_module with a baked driver over ALL vectors.
 *   4. verify + optimize (-O0, then -Omax) + emit ELF object.
 *   5. cmld-link with cmlibc -> static ELF; run in the VM; capture stdout.
 *   6. assert native stdout == concatenated oracle transcript, at BOTH levels.
 *
 * If -Omax stdout != -O0 stdout, that is a MISCOMPILE — reported loudly.
 *
 * Running native code needs the cm VM (run-elf.sh). If it is unreachable the
 * gate still LOWERS + VERIFIES + emits the object (proving the IR path) and
 * reports the run as SKIPPED — never a false PASS.
 *
 * ADDITIVE: only tests/pe/. Links the cm IR/codegen objects from the out dir.
 */
#include "cmpe.h"
#include "cmpe_cmir.h"

#include "cm_ir.h"
#include "cm_irverify.h"
#include "cm_pipeline.h"
#include "cm_pass.h"
#include "cm_objemit.h"
#include "cm_target.h"
#include "cm_arena.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

/* ---------- config (paths to the shared cm toolchain + VM) --------------- */
#define CM_ROOT  "/Users/forrest/c"
#define VM_ROOT  "/Users/forrest/cm-vm"

/* ---------- subjects: specialized via mix() into residuals --------------- */
typedef struct { const char *name; const char *src; const char *stat;
                 int64_t sval; int ndyn; } Subject;

static const Subject subjects[] = {
  /* pure scalar fold */
  { "poly",      "(def main (x k) (+ (* k k) x))", "k", 3, 1 },
  /* CALL + multi-function residual (variant) */
  { "call",      "(def add (a b) (+ a b)) (def main (x k) (call add x k))", "k", 5, 1 },
  /* IF on a dynamic condition */
  { "ifdyn",     "(def main (x k) (if (< x k) (* x 2) (+ x 100)))", "k", 7, 1 },
  /* DIV/MOD totality (x/0, x%0, and ordinary) — dynamic divisor through x */
  { "divmod",    "(def main (x k) (+ (/ k x) (% k x)))", "k", 100, 1 },
  /* WHILE accumulation (residual loop) */
  { "whilesum",  "(def main (n acc) (do (while (< acc n) (set acc (+ acc 1))) acc))",
                 "dummy", 0, 2 },
  /* PRINT trace */
  { "printtr",   "(def main (x k) (do (print (* k x)) (print (+ x 1)) x))", "k", 4, 1 },
  /* arrays: static contents, DYNAMIC index -> residual array + (aref a x) */
  { "arr_dynidx","(def main (x k) (do (anew a 4 0) (aset a 0 k) (aset a 1 (+ k 1)) "
                 "(aset a 2 (+ k 2)) (aset a 3 (+ k 3)) (aref a x)))", "k", 10, 1 },
  /* arrays: store/load + sum over a residual WHILE reading a[i] */
  { "arr_loop",  "(def main (i s k) (do (anew a 5 0) (aset a 0 k) (aset a 1 (+ k 1)) "
                 "(aset a 2 (+ k 2)) (aset a 3 (+ k 3)) (aset a 4 (+ k 4)) "
                 "(do (while (< i 5) (do (set s (+ s (aref a i))) (set i (+ i 1)))) s)))",
                 "k", 2, 2 },
  /* dynamic-index WRITE then read */
  { "arr_dynwr", "(def main (x k) (do (anew a 4 9) (aset a x (+ k 1)) "
                 "(+ (aref a 0) (aref a x))))", "k", 3, 1 },
  /* nested let + recursion-free arithmetic with comparison widening */
  { "letcmp",    "(def main (x k) (let (t (+ x k)) (+ (* t t) (> t 10))))", "k", 6, 1 },
};
#define NSUBJ ((int)(sizeof subjects/sizeof subjects[0]))

/* dynamic-arg samples per position; we build ndyn-wide vectors from these. */
static const int64_t samp[] = { 0, 1, 2, 3, 4, 5, 6, 9, 13, -2, -7, 100, -100 };
#define NSAMP ((int)(sizeof samp/sizeof samp[0]))
#define NVEC  9   /* vectors per subject */

/* ---------- oracle transcript -------------------------------------------- */
typedef struct { char *b; size_t n, cap; } SB;
static void sbc(SB *s, char c){ if(s->n+2>s->cap){ s->cap=s->cap?s->cap*2:256; s->b=realloc(s->b,s->cap);} s->b[s->n++]=c; s->b[s->n]='\0'; }
static void sbs(SB *s, const char *t){ for(;*t;t++) sbc(s,*t); }
static void sbi(SB *s, int64_t v){ char t[32]; snprintf(t,sizeof t,"%lld",(long long)v); sbs(s,t); }

/* one vector's transcript: "P<v>\n" per print, then "R<ret>\n". */
static void oracle_vec(SB *s, Program *res, const int64_t *args, int ndyn){
    RunResult r = interp_program(res, args, ndyn, 50000000L);
    for (int i=0;i<r.trace.n;i++){ sbc(s,'P'); sbi(s,r.trace.vals[i]); sbc(s,'\n'); }
    sbc(s,'R'); sbi(s, r.ret); sbc(s,'\n');
    free(r.trace.vals);
}

/* ---------- shell out (capture stdout) ----------------------------------- */
/* run argv, capture stdout into a malloc'd NUL-terminated buffer; returns the
 * child exit status (or -1). *out set to captured bytes (caller frees). */
static int run_capture(char *const argv[], char **out){
    int pipefd[2];
    if (pipe(pipefd)!=0){ *out=NULL; return -1; }
    pid_t pid=fork();
    if (pid<0){ *out=NULL; return -1; }
    if (pid==0){
        dup2(pipefd[1],1); close(pipefd[0]); close(pipefd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    SB s={0};
    char buf[4096]; ssize_t n;
    while ((n=read(pipefd[0],buf,sizeof buf))>0)
        for (ssize_t i=0;i<n;i++) sbc(&s,buf[i]);
    close(pipefd[0]);
    int st=0; waitpid(pid,&st,0);
    *out = s.b ? s.b : calloc(1,1);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---------- emit a cm_module to an ELF object ---------------------------- */
static bool emit_object(cm_module *m, cm_arena *arena, cm_opt_level lvl,
                        const char *opath, const char **err){
    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, NULL);
    if (!vr.ok){ *err="verify failed"; return false; }
    cm_ub_set ub = cm_opt_default_assumptions(lvl);
    cm_status os = cm_opt_run(m, lvl, ub, NULL, CM_VERIFY_BOUNDARY, false);
    if (os != CM_OK){ *err="opt failed"; return false; }
    const cm_target_desc *td = cm_target_x86_64_linux();
    cm_emit_unit unit; memset(&unit,0,sizeof unit);
    cm_debug_opts dbg; memset(&dbg,0,sizeof dbg);
    if (cm_emit_lower_module(arena, td, m, &unit, NULL, &dbg) != CM_OK){
        *err="emit_lower failed"; return false; }
    const uint8_t *data=NULL; size_t len=0;
    if (cm_emit_write_object(arena,&unit,CM_EMIT_FMT_ELF,&data,&len)!=CM_OK){
        *err="write_object failed"; return false; }
    FILE *fp=fopen(opath,"wb"); if(!fp){ *err="open obj"; return false; }
    fwrite(data,1,len,fp); fclose(fp);
    return true;
}

/* count .text instructions roughly: we report cm pe-side IR insts (pre-opt) and
 * object size as proxies; exact MIR count is internal. */

/* ---------- link with cmld + cmlibc -------------------------------------- */
static bool link_exe(const char *obj, const char *exe){
    char *const argv[] = {
        (char*)CM_ROOT"/out/cmld",
        (char*)CM_ROOT"/tests/bench/work/libc/_cmcrt.o",
        (char*)obj,
        (char*)CM_ROOT"/tests/bench/work/libc/libcmlibc.a",
        (char*)"-o", (char*)exe, NULL };
    char *o=NULL; int rc=run_capture(argv,&o); free(o);
    return rc==0;
}

/* ---------- VM availability + run ---------------------------------------- */
static int g_vm_state = -1;   /* -1 unknown, 0 down, 1 up */
static bool vm_run(const char *exe, char **out){
    char *const argv[] = { (char*)VM_ROOT"/run-elf.sh", (char*)"x86_64",
                           (char*)exe, NULL };
    int rc=run_capture(argv,out);
    /* run-elf returns 125 if VM unreachable, 124 on timeout. */
    if (rc==125){ g_vm_state=0; return false; }
    g_vm_state=1;
    return rc==0;
}

/* ---------- the gate ----------------------------------------------------- */
int main(void){
    printf("GATE PATH-C — residual -> CMIR -> cm REAL backend -> native ELF -> run\n");
    printf("  oracle = interp_program(residual); native = run(cmld(cm -Olvl emit))\n");
    printf("  subjects specialized via host mix(); transcript = P<v>.. then R<ret>.\n");
    printf("--------------------------------------------------------------------------\n");
    printf("  %-11s %-5s nodes pe-ir  o0sz  omaxsz  o0  omax  match  note\n","subject","ndyn");

    int lowered=0, ran_o0=0, ran_omax=0, correct_o0=0, correct_omax=0;
    int miscompiles=0;
    bool vm_ever=false;

    for (int si=0; si<NSUBJ; si++){
        const Subject *sj=&subjects[si];
        Program *S=parse_program(sj->src);
        Binding bnd={sj->stat, sj->sval};
        /* whilesum has no static param; mix with an unused binding is a no-op. */
        Program *res = mix(S,&bnd,1,16);
        long nodes = program_node_count(res);

        /* build the driver vectors */
        int ndyn=sj->ndyn;
        int64_t *vecs=malloc(sizeof(int64_t)*(size_t)NVEC*(size_t)ndyn);
        for (int v=0; v<NVEC; v++)
            for (int k=0;k<ndyn;k++)
                vecs[(size_t)v*(size_t)ndyn + (size_t)k] = samp[(v*3+k*5+1)%NSAMP];
        PeDriverVecs dv = { vecs, NVEC, ndyn };

        /* ORACLE transcript over all vectors (concatenated) */
        SB oracle={0};
        for (int v=0; v<NVEC; v++)
            oracle_vec(&oracle, res, &vecs[(size_t)v*(size_t)ndyn], ndyn);

        /* lower twice (fresh module/arena each level: opt mutates in place) */
        const char *note="";
        long pe_ir=0;
        long o0sz=-1, omaxsz=-1;
        int do0=0, domax=0, c0=0, cmax=0;
        char *out_o0=NULL, *out_omax=NULL;

        for (int pass=0; pass<2; pass++){
            cm_opt_level lvl = pass==0 ? CM_OPT_O0 : CM_OPT_O3;
            cm_arena *ar = cm_arena_create(0);
            long ic=0;
            cm_module *m = lower_residual_to_cmir(res, ar, &dv, &ic);
            if (!m){ note="LOWER-FAIL"; cm_arena_destroy(ar); break; }
            if (pass==0){ pe_ir=ic; lowered++; }
            char obj[256], exe[256];
            snprintf(obj,sizeof obj,"/tmp/pec_%s_%d.o", sj->name, pass);
            snprintf(exe,sizeof exe,"/tmp/pec_%s_%d.elf", sj->name, pass);
            const char *err=NULL;
            if (!emit_object(m, ar, lvl, obj, &err)){ note=err; cm_arena_destroy(ar); break; }
            /* object size proxy */
            FILE *of=fopen(obj,"rb"); if(of){ fseek(of,0,SEEK_END); long z=ftell(of); fclose(of);
                if (pass==0) o0sz=z; else omaxsz=z; }
            if (!link_exe(obj, exe)){ note="LINK-FAIL"; cm_arena_destroy(ar); break; }
            /* run in VM (only if not already known-down) */
            if (g_vm_state!=0){
                char *out=NULL;
                bool ok=vm_run(exe,&out);
                if (g_vm_state==1){
                    vm_ever=true;
                    if (pass==0){ do0=1; out_o0=out; ran_o0++;
                        c0 = (out && strcmp(out, oracle.b?oracle.b:"")==0); if(c0) correct_o0++; }
                    else        { domax=1; out_omax=out; ran_omax++;
                        cmax = (out && strcmp(out, oracle.b?oracle.b:"")==0); if(cmax) correct_omax++; }
                    (void)ok;
                } else { free(out); note="VM-DOWN"; }
            } else note="VM-DOWN";
            cm_arena_destroy(ar);
        }

        bool match = (do0 && domax && out_o0 && out_omax &&
                      strcmp(out_o0,out_omax)==0);
        if (do0 && domax && !match){
            miscompiles++;
            printf("  *** MISCOMPILE: %s -O0 vs -Omax stdout DIFFER ***\n", sj->name);
        }

        printf("  %-11s %-5d %5ld %5ld %6ld %7ld   %s    %s    %s   %s\n",
               sj->name, ndyn, nodes, pe_ir, o0sz, omaxsz,
               do0?(c0?"OK":"XX"):"--", domax?(cmax?"OK":"XX"):"--",
               (do0&&domax)?(match?"y":"N"):"-", note);

        /* on a correctness failure, dump a small diff for forensics */
        if (do0 && !c0 && out_o0){
            printf("    [o0 mismatch] oracle=<%.80s> native=<%.80s>\n",
                   oracle.b?oracle.b:"", out_o0);
        }
        if (domax && !cmax && out_omax){
            printf("    [omax mismatch] oracle=<%.80s> native=<%.80s>\n",
                   oracle.b?oracle.b:"", out_omax);
        }

        free(out_o0); free(out_omax); free(oracle.b); free(vecs);
        free_program(res); free_program(S);
    }

    printf("--------------------------------------------------------------------------\n");
    printf("PATH-C RESULT:\n");
    printf("  lowered+verified+emitted : %d/%d subjects (CMIR built, object emitted)\n",
           lowered, NSUBJ);
    if (vm_ever){
        printf("  native RAN (VM up)       : O0 %d, Omax %d\n", ran_o0, ran_omax);
        printf("  native == oracle         : O0 %d/%d, Omax %d/%d\n",
               correct_o0, ran_o0, correct_omax, ran_omax);
        printf("  -O0 vs -Omax miscompiles : %d\n", miscompiles);
    } else {
        printf("  native run               : SKIPPED — cm VM unreachable (run-elf 125)\n");
        printf("    (lowering + verify + object emission still proven above)\n");
    }
    printf("--------------------------------------------------------------------------\n");

    bool ok_emit = (lowered==NSUBJ);
    bool ok_run  = !vm_ever || (correct_o0==ran_o0 && correct_omax==ran_omax
                                && ran_o0==NSUBJ && ran_omax==NSUBJ && miscompiles==0);
    if (!vm_ever)
        printf("VERDICT: LOWERING+EMIT %s ; native run NOT done (VM down) — NOT full Path C.\n",
               ok_emit?"PASS":"FAIL");
    else
        printf("VERDICT: %s\n", (ok_emit&&ok_run)?"PASS (full Path C: native==oracle at O0 and Omax)":"FAIL");
    return (ok_emit && ok_run) ? 0 : 1;
}
