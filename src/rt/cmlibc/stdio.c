// stdio.c — buffered FILE layer over fds + printf/snprintf family.
// Phase 1 keeps the working subset the toolchain uses, restructured here, plus
// flush-all-at-exit registration. Full scanf/fread refinements are layered on.
#include "cm_internal.h"

typedef struct cm_FILE {
    int fd;
    int err;
    int eof;
    int writing;
    int ungot;        // -1 when none, else the pushed-back byte
    size_t_ buflen;
    char buf[4096];
    struct cm_FILE *chain;  // open-stream chain for flush-all
} FILE;

static FILE cm_stdin_  = { 0, 0, 0, 0, -1, 0, {0}, 0 };
static FILE cm_stdout_ = { 1, 0, 0, 1, -1, 0, {0}, 0 };
static FILE cm_stderr_ = { 2, 0, 0, 1, -1, 0, {0}, 0 };
FILE *stdin  = &cm_stdin_;
FILE *stdout = &cm_stdout_;
FILE *stderr = &cm_stderr_;

static FILE *open_chain;  // dynamically-opened streams

static void file_flush(FILE *f){
    size_t_ off=0;
    while(off<f->buflen){
        ssize_t_ w=write(f->fd,f->buf+off,f->buflen-off);
        if(w<=0){ f->err=1; break; }
        off+=(size_t_)w;
    }
    f->buflen=0;
}
int fflush(FILE *f){
    if(f){ file_flush(f); return 0; }
    // fflush(NULL): flush all
    file_flush(&cm_stdout_); file_flush(&cm_stderr_);
    for(FILE *c=open_chain;c;c=c->chain) if(c->writing) file_flush(c);
    return 0;
}
void __cm_stdio_flush_all(void){ fflush(0); }

static void file_putc(FILE *f, char c){
    if(f->buflen==sizeof f->buf) file_flush(f);
    f->buf[f->buflen++]=c;
    if(c=='\n' && f->fd==2) file_flush(f);  // line-buffer stderr
}

FILE *fopen(const char *path, const char *mode){
    int flags=0, m=0644;
    if(mode[0]=='r'){ flags = (mode[1]=='+')?2:0; }
    else if(mode[0]=='w'){ flags = (mode[1]=='+'?0x42:0x01)|0x40|0x200; /*O_TRUNC|O_CREAT|...*/ }
    else if(mode[0]=='a'){ flags = (mode[1]=='+'?0x42:0x01)|0x40|0x400; }
    int fd = open(path, flags, m);
    if(fd<0) return 0;
    FILE *f = malloc(sizeof(FILE));
    if(!f){ close(fd); return 0; }
    f->fd=fd; f->err=0; f->eof=0; f->writing=(mode[0]!='r'); f->ungot=-1; f->buflen=0;
    f->chain=open_chain; open_chain=f;
    return f;
}
FILE *fdopen(int fd, const char *mode){
    FILE *f = malloc(sizeof(FILE));
    if(!f) return 0;
    f->fd=fd; f->err=0; f->eof=0; f->writing=(mode[0]!='r'); f->ungot=-1; f->buflen=0;
    f->chain=open_chain; open_chain=f;
    return f;
}
FILE *freopen(const char *path, const char *mode, FILE *f){
    if(!f) return 0;
    file_flush(f);
    if(f->fd>2) close(f->fd);
    int flags=0, m=0644;
    if(mode[0]=='r'){ flags=(mode[1]=='+')?2:0; }
    else if(mode[0]=='w'){ flags=(mode[1]=='+'?0x42:0x01)|0x40|0x200; }
    else if(mode[0]=='a'){ flags=(mode[1]=='+'?0x42:0x01)|0x40|0x400; }
    int fd=open(path,flags,m);
    if(fd<0) return 0;
    f->fd=fd; f->err=0; f->eof=0; f->writing=(mode[0]!='r'); f->ungot=-1; f->buflen=0;
    return f;
}
int fclose(FILE *f){
    if(!f) return -1;
    file_flush(f);
    int fd=f->fd;
    // unlink from chain
    if(open_chain==f) open_chain=f->chain;
    else for(FILE *c=open_chain;c;c=c->chain) if(c->chain==f){ c->chain=f->chain; break; }
    if(fd>2){ close(fd); free(f); }
    return 0;
}

static int file_getc(FILE *f){
    if(f->ungot>=0){ int c=f->ungot; f->ungot=-1; return c; }
    unsigned char c;
    ssize_t_ r=read(f->fd,&c,1);
    if(r<=0){ f->eof=1; return -1; }
    return c;
}

size_t_ fwrite(const void *ptr, size_t_ sz, size_t_ nm, FILE *f){
    size_t_ total=sz*nm; const char *p=ptr;
    if(sz==0||nm==0) return 0;
    for(size_t_ i=0;i<total;i++) file_putc(f,p[i]);
    return nm;
}
size_t_ fread(void *ptr, size_t_ sz, size_t_ nm, FILE *f){
    size_t_ total=sz*nm; char *p=ptr; size_t_ got=0;
    if(sz==0||nm==0) return 0;
    for(; got<total; got++){
        int c=file_getc(f);
        if(c<0) break;
        p[got]=(char)c;
    }
    return got/sz;
}
int fgetc(FILE *f){ return file_getc(f); }
int getc(FILE *f){ return file_getc(f); }
int getchar(void){ return file_getc(stdin); }
int ungetc(int c, FILE *f){ if(c<0) return -1; f->ungot=(unsigned char)c; f->eof=0; return c; }

int fputc(int c, FILE *f){ file_putc(f,(char)c); return (unsigned char)c; }
int putc(int c, FILE *f){ file_putc(f,(char)c); return (unsigned char)c; }
int putchar(int c){ file_putc(stdout,(char)c); return (unsigned char)c; }
int fputs(const char *s, FILE *f){ while(*s) file_putc(f,*s++); return 0; }
int puts(const char *s){ while(*s) file_putc(stdout,*s++); file_putc(stdout,'\n'); return 0; }

char *fgets(char *buf, int n, FILE *f){
    if(n<=0) return 0;
    int i=0;
    while(i<n-1){
        int c=file_getc(f);
        if(c<0){ if(i==0) return 0; break; }
        buf[i++]=(char)c;
        if(c=='\n') break;
    }
    buf[i]=0;
    return buf;
}

int feof(FILE *f){ return f->eof; }
int ferror(FILE *f){ return f->err; }
void clearerr(FILE *f){ f->err=0; f->eof=0; }
int fileno(FILE *f){ return f->fd; }

long ftell(FILE *f){ if(f->writing) file_flush(f); return __cm_lseek(f->fd,0,1/*SEEK_CUR*/); }
int fseek(FILE *f, long off, int whence){
    if(f->writing) file_flush(f);
    f->ungot=-1; f->eof=0;
    long r=__cm_lseek(f->fd,off,whence);
    return r<0 ? -1 : 0;
}
void rewind(FILE *f){ fseek(f,0,0); f->err=0; }
int setvbuf(FILE *f, char *buf, int mode, size_t_ size){
    (void)f;(void)buf;(void)mode;(void)size; return 0;  // buffering policy fixed
}

void perror(const char *s){
    extern char *strerror(int);
    if(s && *s){ fputs(s,stderr); fputs(": ",stderr); }
    fputs(strerror(cm_errno), stderr);
    file_putc(stderr,'\n');
    file_flush(stderr);
}

// ---------------------------------------------------------------------------
// printf core
//
// The formatter writes through an `out_ctx` sink so the same code serves both
// stream printf (writes through the FILE's buffer) and snprintf (writes into a
// caller buffer of fixed capacity while still counting every byte, so the
// return value is the full would-be length even past the cap — C semantics).
// ---------------------------------------------------------------------------
typedef struct {
    FILE *f;          // non-NULL: stream sink (buffered via file_putc)
    char *buf;        // non-NULL: memory sink (snprintf)
    size_t_ cap;      // memory sink: usable bytes excluding the NUL terminator
    size_t_ len;      // bytes emitted so far (full count, may exceed cap)
} out_ctx;

static void oc_putc(out_ctx *o, char c){
    if(o->f) file_putc(o->f, c);
    else if(o->len < o->cap) o->buf[o->len] = c;
    o->len++;
}
static void out_str(out_ctx *o, const char *s, size_t_ n){
    for(size_t_ i=0;i<n;i++) oc_putc(o, s[i]);
}

static int fmt_uint(char *out, unsigned long long v, int base, int upper){
    char tmp[32]; int i=0;
    const char *dig = upper? "0123456789ABCDEF" : "0123456789abcdef";
    if(v==0) tmp[i++]='0';
    while(v){ tmp[i++]=dig[v%(unsigned)base]; v/=(unsigned)base; }
    int n=i; for(int j=0;j<i;j++) out[j]=tmp[i-1-j];
    return n;
}

// Decimal-digit generation for a finite, nonnegative double, using long double
// (80-bit, 64-bit mantissa on x86_64) as the working precision so that up to 17
// significant decimal digits of a double can be produced and correctly rounded.
//
// Produces, into digs[], the significant decimal digits (no leading zeros) of v
// rounded to `sig` significant figures (round-half-to-even), and sets *decexp
// to the power-of-ten of the first digit (i.e. v ~= 0.d0d1... * 10^(decexp+1),
// with d0 at index 0 having place value 10^decexp). Returns the digit count.
static int gen_digits(double v, int sig, char *digs, int *decexp){
    if(sig<1) sig=1;
    if(sig>18) sig=18;
    if(v==0.0){ for(int i=0;i<sig;i++) digs[i]='0'; *decexp=0; return sig; }
    long double x=(long double)v;
    int e10=0;
    // normalize into [1,10)
    while(x>=10.0L){ x/=10.0L; e10++; }
    while(x<1.0L){ x*=10.0L; e10--; }
    // extract sig+1 digits (the extra one drives rounding)
    char tmp[24];
    int N=sig+1;
    for(int i=0;i<N;i++){
        int d=(int)x;
        if(d>9) d=9; if(d<0) d=0;
        tmp[i]=(char)('0'+d);
        x=(x-(long double)d)*10.0L;
    }
    // round-half-to-even on the guard digit (tmp[sig]); consider remainder x>0
    int round_up=0;
    char g=tmp[sig];
    if(g>'5') round_up=1;
    else if(g<'5') round_up=0;
    else { // exactly 5 in the guard slot
        if(x>0.0L) round_up=1;                  // there's more beyond -> >half
        else round_up = ((tmp[sig-1]-'0')&1);    // half -> to even
    }
    if(round_up){
        int i=sig-1;
        for(; i>=0; i--){ if(tmp[i]=='9') tmp[i]='0'; else { tmp[i]++; break; } }
        if(i<0){ // carried out: 999..9 -> 1000..0
            for(int k=sig-1;k>0;k--) tmp[k]=tmp[k-1];
            tmp[0]='1'; e10++;
        }
    }
    for(int i=0;i<sig;i++) digs[i]=tmp[i];
    *decexp=e10;
    return sig;
}

// ---------------------------------------------------------------------------
// EXACT bignum %f. A finite double is mant * 2^bexp with a 53-bit integer mant.
// To print %f exactly (no precision loss for huge magnitudes — the M9a gap) we
// compute the value in arbitrary precision: a base-1e9 big integer for the
// integer part (mant << bexp) and a base-1e9 big fraction (mant >> -bexp), then
// emit decimal digits and round-half-to-even at the requested precision.
//
// big[] holds base-1e9 limbs, little-endian (big[0] = least significant). The
// integer part of any double needs <= ~309 decimal digits => <= 35 limbs; the
// fraction needs <= ~1074 decimal digits => <= 120 limbs. We size generously.
#define BIG_LIMBS 160
#define BIG_BASE  1000000000u
typedef struct { unsigned v[BIG_LIMBS]; int n; } big_t;   // n = used limbs

static void big_set_u64(big_t *b, unsigned long long x){
    b->n=0;
    while(x){ b->v[b->n++] = (unsigned)(x % BIG_BASE); x/=BIG_BASE; }
    if(b->n==0){ b->v[0]=0; b->n=1; }
}
static void big_mul2(big_t *b){           // b *= 2
    unsigned long long carry=0;
    for(int i=0;i<b->n;i++){ unsigned long long t=(unsigned long long)b->v[i]*2+carry; b->v[i]=(unsigned)(t%BIG_BASE); carry=t/BIG_BASE; }
    while(carry){ b->v[b->n++]=(unsigned)(carry%BIG_BASE); carry/=BIG_BASE; }
}
static void big_div2(big_t *b){           // b /= 2 (floor). Used for fraction scaling.
    unsigned rem=0;
    for(int i=b->n-1;i>=0;i--){ unsigned long long t=(unsigned long long)rem*BIG_BASE + b->v[i]; b->v[i]=(unsigned)(t/2); rem=(unsigned)(t%2); }
    while(b->n>1 && b->v[b->n-1]==0) b->n--;
}
static void big_mul10(big_t *b){          // b *= 10
    unsigned long long carry=0;
    for(int i=0;i<b->n;i++){ unsigned long long t=(unsigned long long)b->v[i]*10+carry; b->v[i]=(unsigned)(t%BIG_BASE); carry=t/BIG_BASE; }
    while(carry){ b->v[b->n++]=(unsigned)(carry%BIG_BASE); carry/=BIG_BASE; }
}
static int big_is_zero(const big_t *b){ for(int i=0;i<b->n;i++) if(b->v[i]) return 0; return 1; }

// Emit the decimal digits of integer big b into buf (most-significant first),
// returns digit count. Destroys b.
static int big_to_decimal(big_t *b, char *buf){
    // print each limb; the top limb has no leading zeros, lower limbs are 9-wide.
    char tmp[BIG_LIMBS*9]; int n=0;
    // most significant limb
    int top=b->n-1;
    unsigned hv=b->v[top];
    char hb[10]; int hn=0;
    if(hv==0){ hb[hn++]='0'; } else { while(hv){ hb[hn++]=(char)('0'+hv%10); hv/=10; } }
    for(int i=hn-1;i>=0;i--) tmp[n++]=hb[i];
    for(int li=top-1;li>=0;li--){
        unsigned v=b->v[li];
        char d[9];
        for(int k=8;k>=0;k--){ d[k]=(char)('0'+v%10); v/=10; }
        for(int k=0;k<9;k++) tmp[n++]=d[k];
    }
    for(int i=0;i<n;i++) buf[i]=tmp[i];
    return n;
}

// Divide fraction-numerator bignum `fr` by 2^shift, returning the quotient
// digit (guaranteed 0..9 because the caller keeps fr < 10*2^shift) and leaving
// the remainder (fr mod 2^shift) in fr. Implemented as `shift` halvings that
// accumulate the quotient and rebuild the remainder.
static int cm_big_divpow2(big_t *fr, int shift){
    // quotient = floor(fr / 2^shift). Do it by extracting `shift` low bits:
    // remainder = fr & (2^shift-1); quotient = fr >> shift. Since quotient<10,
    // we compute via: copy fr, shift right by `shift` (shift div2s) -> quotient;
    // remainder = fr - quotient*2^shift (rebuild by shifting quotient left).
    big_t q = *fr;
    for(int i=0;i<shift;i++) big_div2(&q);     // q = fr >> shift  (0..9)
    int qd = (q.n==1)? (int)q.v[0] : 0;        // quotient digit
    // remainder = fr - qd*2^shift. Build qd*2^shift:
    big_t sub; big_set_u64(&sub, (unsigned long long)qd);
    for(int i=0;i<shift;i++) big_mul2(&sub);
    // fr -= sub   (fr >= sub guaranteed)
    long long borrow=0;
    int m = fr->n;
    for(int i=0;i<m;i++){
        long long t=(long long)fr->v[i] - (i<sub.n? (long long)sub.v[i]:0) - borrow;
        if(t<0){ t += BIG_BASE; borrow=1; } else borrow=0;
        fr->v[i]=(unsigned)t;
    }
    while(fr->n>1 && fr->v[fr->n-1]==0) fr->n--;
    return qd;
}

// Exact %f of a finite, already-sign-stripped magnitude `v` (v>=0). Writes the
// integer digits, '.', and `prec` fraction digits (round-half-to-even) into out.
// Returns the number of chars written. `alt` forces a trailing '.' at prec==0.
static int fmt_f_exact(char *out, double v, int prec, int alt){
    int n=0;
    union { double d; unsigned long long u; } pun; pun.d=v;
    unsigned long long bits=pun.u;
    int e2=(int)((bits>>52)&0x7ff);
    unsigned long long mant=bits & 0xfffffffffffffULL;
    int bexp;
    if(e2==0){ bexp=-1074; }                 // subnormal
    else { mant |= 0x10000000000000ULL; bexp=e2-1075; }   // normal: implicit 1

    // Build integer part = floor(v) and fractional remainder.
    big_t ip;                                 // integer part (base 1e9)
    char frac_dig[1100]; int frac_ndig=0;     // exact fraction decimal digits
    if(bexp >= 0){
        big_set_u64(&ip, mant);
        for(int i=0;i<bexp;i++) big_mul2(&ip);
        frac_ndig=0;                          // integer-valued: no fraction
    } else {
        int shift = -bexp;                    // mant * 2^-shift
        // integer part = mant >> shift ; fraction numerator = (mant & mask)
        unsigned long long ipart = (shift<64)? (mant >> shift) : 0ULL;
        big_set_u64(&ip, ipart);
        // fraction = (mant mod 2^shift) / 2^shift. Represent fraction numerator
        // as a bignum, then produce decimal digits by repeated *10 / 2^shift.
        unsigned long long fnum = (shift<64)? (mant & ((1ULL<<shift)-1)) : mant;
        if(fnum){
            // We need fnum * 10^k / 2^shift digit by digit. Keep a bignum that is
            // the running fraction numerator scaled; denominator stays 2^shift.
            // Simpler exact method: fraction value = fnum / 2^shift. Multiply by
            // 10 repeatedly: digit = floor(fnum*10 / 2^shift); fnum = (fnum*10) mod 2^shift.
            // fnum*10 can exceed 64 bits, so carry fnum as a bignum.
            big_t fr; big_set_u64(&fr, fnum);   // numerator
            // Generate digits until the exact fraction terminates (it has at
            // most `shift` <= 1074 digits) or we hit a hard cap. Generating ALL
            // exact digits past `prec` is required so the round-to-even tie
            // detection (rest-nonzero) is correct, not just one guard digit.
            int want = prec + 64; if(want > 1090) want = 1090;
            for(int k=0; k<want; k++){
                big_mul10(&fr);
                // divide fr by 2^shift -> quotient digit (0..9), remainder back in fr
                // do shift halvings, accumulating the quotient.
                // quotient = fr >> shift, remainder = fr & (2^shift-1).
                // Implement by repeated div2 capturing bits is costly; instead since
                // quotient < 10 we compute it by subtracting multiples is also costly.
                // Use: build pow2 = 2^shift bignum once, then quotient via compare/sub.
                int q = cm_big_divpow2(&fr, shift);
                frac_dig[frac_ndig++]=(char)('0'+q);
                if(big_is_zero(&fr)) break;     // exact terminate
            }
        }
    }

    // --- assemble integer digits ---
    char idig[400]; int indig=big_to_decimal(&ip, idig);
    // strip a possible single leading zero already handled (top limb path).
    // --- rounding at prec fraction digits (round-half-to-even) ---
    // frac_dig holds exact fraction digits (may be > prec). Round.
    int round_up=0;
    if(frac_ndig > prec){
        char g=frac_dig[prec];
        int rest_nonzero=0;
        for(int i=prec+1;i<frac_ndig;i++) if(frac_dig[i]!='0'){ rest_nonzero=1; break; }
        if(g>'5') round_up=1;
        else if(g<'5') round_up=0;
        else { // exactly 5 in guard slot? plus rest
            if(rest_nonzero) round_up=1;
            else { // half-way -> to even
                int prev = (prec>0)? (frac_dig[prec-1]-'0') : (idig[indig-1]-'0');
                round_up = prev & 1;
            }
        }
        frac_ndig=prec;
    } else {
        // pad with zeros to prec
        while(frac_ndig<prec) frac_dig[frac_ndig++]='0';
    }
    if(round_up){
        int i=prec-1;
        for(; i>=0; i--){ if(frac_dig[i]=='9') frac_dig[i]='0'; else { frac_dig[i]++; break; } }
        if(i<0){
            // carry into integer part
            int j=indig-1;
            for(; j>=0; j--){ if(idig[j]=='9') idig[j]='0'; else { idig[j]++; break; } }
            if(j<0){ for(int k=indig;k>0;k--) idig[k]=idig[k-1]; idig[0]='1'; indig++; }
        }
    }
    // emit
    for(int i=0;i<indig;i++) out[n++]=idig[i];
    if(prec>0){ out[n++]='.'; for(int i=0;i<prec;i++) out[n++]=frac_dig[i]; }
    else if(alt) out[n++]='.';
    return n;
}

// %f/%e/%g formatting. precision default 6. Handles inf/nan, rounding.
// alt = '#' flag: for %g it suppresses trailing-zero stripping (and keeps the
// decimal point); for %f/%e it forces a decimal point even at precision 0.
static int fmt_float(char *out, double v, int prec, char conv, int upper, int alt){
    int n=0;
    // Extract the IEEE-754 sign bit (so -0.0 and -nan print with '-' like musl).
    union { double d; unsigned long long u; } pun; pun.d=v;
    int sign = (int)(pun.u >> 63);
    if(v!=v){
        if(sign) out[n++]='-';
        const char *s=upper?"NAN":"nan"; for(int i=0;s[i];i++)out[n++]=s[i]; return n;
    }
    double av=v<0?-v:v;
    if(av>1.7976931348623157e308){ // inf
        if(sign) out[n++]='-';
        const char *s=upper?"INF":"inf"; for(int i=0;s[i];i++)out[n++]=s[i]; return n;
    }
    if(prec<0) prec=6;
    if(sign){ out[n++]='-'; v=-v; }

    if(conv=='f'){
        // EXACT bignum path — correct for the full double range incl. huge
        // magnitudes (closes the M9a gap where long-double scaling lost digits).
        n += fmt_f_exact(out+n, v, prec, alt);
        return n;
    }
    // %e
    if(conv=='e'){
        char digs[24]; int dexp;
        int sig=prec+1;
        int nd=gen_digits(v,sig,digs,&dexp);
        out[n++]=digs[0];
        if(prec>0){
            out[n++]='.';
            for(int k=1;k<=prec;k++) out[n++]= (k<nd)? digs[k] : '0';
        } else if(alt){ out[n++]='.'; }
        out[n++]= upper?'E':'e';
        int exp=dexp;
        out[n++]= exp<0?'-':'+';
        if(exp<0) exp=-exp;
        char eb[8]; int el=fmt_uint(eb,(unsigned)exp,10,0);
        if(el<2) out[n++]='0';
        for(int i=0;i<el;i++) out[n++]=eb[i];
        return n;
    }
    // %g: choose %e or %f by exponent; strip trailing zeros.
    {
        int P = prec==0?1:prec;
        char digs[24]; int dexp;
        gen_digits(v==0?0:v, P, digs, &dexp);
        int exp = (v==0)?0:dexp;
        char tmp[64]; int tn;
        if(exp < -4 || exp >= P){
            tn=fmt_float(tmp, v, P-1, 'e', upper, alt);
        } else {
            tn=fmt_float(tmp, v, P-1-exp, 'f', upper, alt);
        }
        // strip trailing zeros in fractional part (and dot) — %g default (no '#').
        // With '#' (alt) musl keeps all trailing zeros, so skip stripping.
        int dot=-1, ee=-1;
        for(int i=0;i<tn;i++){ if(tmp[i]=='.'){dot=i;} if(tmp[i]=='e'||tmp[i]=='E'){ee=i;break;} }
        if(dot>=0 && !alt){
            int end = ee<0?tn:ee;
            int last=end-1;
            while(last>dot && tmp[last]=='0') last--;
            if(last==dot) last--;  // drop the dot too
            // rebuild
            int w=0;
            for(int i=0;i<=last;i++) tmp[w++]=tmp[i];
            if(ee>=0) for(int i=ee;i<tn;i++) tmp[w++]=tmp[i];
            tn=w;
        }
        for(int i=0;i<tn;i++) out[n++]=tmp[i];
        return n;
    }
}

// UTF-8 encode one code point for %ls/%lc. Returns byte count, or -1 on an
// invalid code point. (Local copy so stdio.c does not depend on wchar.c's TU
// ordering in the umbrella.)
static int cm_stdio_wc2utf8(char *s, unsigned u){
    if(u < 0x80){ s[0]=(char)u; return 1; }
    if(u < 0x800){ s[0]=(char)(0xC0|(u>>6)); s[1]=(char)(0x80|(u&0x3F)); return 2; }
    if(u >= 0xD800 && u <= 0xDFFF) return -1;
    if(u < 0x10000){
        s[0]=(char)(0xE0|(u>>12)); s[1]=(char)(0x80|((u>>6)&0x3F));
        s[2]=(char)(0x80|(u&0x3F)); return 3;
    }
    if(u <= 0x10FFFF){
        s[0]=(char)(0xF0|(u>>18)); s[1]=(char)(0x80|((u>>12)&0x3F));
        s[2]=(char)(0x80|((u>>6)&0x3F)); s[3]=(char)(0x80|(u&0x3F)); return 4;
    }
    return -1;
}

static int do_vprintf(out_ctx *o, const char *fmt, va_list ap){
    char nb[400];
    for(const char *p=fmt; *p; p++){
        if(*p!='%'){ oc_putc(o,*p); continue; }
        p++;
        int left=0, zero=0, plus=0, space=0, alt=0;
        for(;;p++){
            if(*p=='-') left=1; else if(*p=='0') zero=1;
            else if(*p=='+') plus=1; else if(*p==' ') space=1;
            else if(*p=='#') alt=1; else break;
        }
        int width=0;
        if(*p=='*'){ width=va_arg(ap,int); if(width<0){left=1;width=-width;} p++; }
        else while(*p>='0'&&*p<='9'){ width=width*10+(*p-'0'); p++; }
        int prec=-1;
        if(*p=='.'){ p++; prec=0; if(*p=='*'){ prec=va_arg(ap,int); p++; } else while(*p>='0'&&*p<='9'){ prec=prec*10+(*p-'0'); p++; } }
        int lng=0; while(*p=='l'){ lng++; p++; } if(*p=='z'||*p=='t'||*p=='j'){ lng=2; p++; } while(*p=='h'){ p++; }

        char c=*p;
        const char *s=0; int slen=0; int isneg=0; int isnum=0; int isfloat=0;
        const char *prefix=0; int preflen=0;
        switch(c){
            case 's': {
                if(lng>=1){
                    // %ls: wide string -> UTF-8. prec bounds bytes (whole chars
                    // only). nb is large; bound output to nb capacity.
                    const int *ws = va_arg(ap,const int*);
                    if(!ws){ s="(null)"; slen=6; if(prec>=0&&slen>prec) slen=prec; break; }
                    int w=0; int cap=(int)sizeof(nb)-4;
                    for(int i=0; ws[i]; i++){
                        char tmp[4]; int en=cm_stdio_wc2utf8(tmp,(unsigned)ws[i]);
                        if(en<=0) break;
                        if(prec>=0 && w+en>prec) break;
                        if(w+en>cap) break;
                        for(int k=0;k<en;k++) nb[w++]=tmp[k];
                    }
                    s=nb; slen=w; break;
                }
                s = va_arg(ap,const char*); if(!s) s="(null)";
                while(s[slen]) slen++;
                if(prec>=0 && slen>prec) slen=prec;
                break;
            }
            case 'c': {
                if(lng>=1){
                    // %lc: a single wchar_t (passed as wint_t/int) -> UTF-8.
                    unsigned wc=(unsigned)va_arg(ap,int);
                    slen=cm_stdio_wc2utf8(nb,wc); if(slen<0) slen=0; s=nb; break;
                }
                nb[0]=(char)va_arg(ap,int); s=nb; slen=1; break;
            }
            case '%': { nb[0]='%'; s=nb; slen=1; break; }
            case 'd': case 'i': {
                long long v = (lng>=2)? va_arg(ap,long long) : (lng==1?va_arg(ap,long):(long long)va_arg(ap,int));
                unsigned long long u; if(v<0){ isneg=1; u=(unsigned long long)(-(unsigned long long)v);} else u=(unsigned long long)v;
                slen=fmt_uint(nb,u,10,0); s=nb; isnum=1; break;
            }
            case 'u': {
                unsigned long long v = (lng>=2)? va_arg(ap,unsigned long long) : (lng==1?va_arg(ap,unsigned long):(unsigned long long)va_arg(ap,unsigned));
                slen=fmt_uint(nb,v,10,0); s=nb; isnum=1; break;
            }
            case 'o': {
                unsigned long long v = (lng>=2)? va_arg(ap,unsigned long long) : (lng==1?va_arg(ap,unsigned long):(unsigned long long)va_arg(ap,unsigned));
                slen=fmt_uint(nb,v,8,0); s=nb; isnum=1;
                if(alt && nb[0]!='0'){ prefix="0"; preflen=1; }
                break;
            }
            case 'x': case 'X': {
                unsigned long long v = (lng>=2)? va_arg(ap,unsigned long long) : (lng==1?va_arg(ap,unsigned long):(unsigned long long)va_arg(ap,unsigned));
                slen=fmt_uint(nb,v,16,c=='X'); s=nb; isnum=1;
                if(alt && v){ prefix=(c=='X')?"0X":"0x"; preflen=2; }
                break;
            }
            case 'p': {
                unsigned long long v = (unsigned long long)(size_t_)va_arg(ap,void*);
                if(v==0){ s="0"; slen=1; break; }  // musl prints NULL as "0"
                nb[0]='0'; nb[1]='x'; slen=2+fmt_uint(nb+2,v,16,0); s=nb; break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
                double v=va_arg(ap,double);
                int up = (c=='F'||c=='E'||c=='G');
                char conv = (c=='F')?'f':(c=='E')?'e':(c=='G')?'g':c;
                slen=fmt_float(nb,v,prec,conv,up,alt); s=nb; isfloat=1;
                if(nb[0]=='-'){ isneg=1; s=nb+1; slen-=1; }
                break;
            }
            default: { oc_putc(o,'%'); if(c) oc_putc(o,c); continue; }
        }

        // integer precision: minimum digit count (zero-pad the number itself)
        char numbuf[420];
        if(isnum && prec>=0){
            int zeros = prec-slen; if(zeros<0) zeros=0;
            if(prec==0 && slen==1 && nb[0]=='0') slen=0; // %.0d of 0 -> empty
            int w=0;
            for(int i=0;i<zeros;i++) numbuf[w++]='0';
            for(int i=0;i<slen;i++) numbuf[w++]=nb[i];
            s=numbuf; slen=w; zero=0;
        }

        int signlen = (isneg||((plus||space)&&(isnum||isfloat))) ? 1 : 0;
        char signch = isneg?'-':(plus?'+':' ');
        int total = slen + signlen + preflen;
        int pad = width>total ? width-total : 0;

        if(!left && !zero){ for(int i=0;i<pad;i++){ oc_putc(o,' '); } }
        if(signlen){ oc_putc(o,signch); }
        if(preflen){ out_str(o,prefix,(size_t_)preflen); }
        if(!left && zero){ for(int i=0;i<pad;i++){ oc_putc(o,'0'); } }
        out_str(o,s,(size_t_)slen);
        if(left){ for(int i=0;i<pad;i++){ oc_putc(o,' '); } }
    }
    return (int)o->len;
}

int vfprintf(FILE *f, const char *fmt, va_list ap){ out_ctx o={f,0,0,0}; return do_vprintf(&o,fmt,ap); }
int fprintf(FILE *f, const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=vfprintf(f,fmt,ap); va_end(ap); return r; }
int printf(const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=vfprintf(stdout,fmt,ap); va_end(ap); return r; }
int vprintf(const char *fmt, va_list ap){ return vfprintf(stdout,fmt,ap); }

// snprintf — write directly into the caller buffer through the memory sink,
// which counts every byte (so the return is the full would-be length) but only
// stores up to cap-1 bytes, then NUL-terminates. C23 §7.23.6.5.
int vsnprintf(char *buf, size_t_ cap, const char *fmt, va_list ap){
    out_ctx o; o.f=0; o.buf=buf;
    o.cap = (cap>0)? cap-1 : 0;   // reserve a slot for the terminator
    o.len = 0;
    int n = do_vprintf(&o, fmt, ap);
    if(cap>0){
        size_t_ k = o.len < o.cap ? o.len : o.cap;
        buf[k]=0;
    }
    return n;
}
int snprintf(char *buf, size_t_ cap, const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=vsnprintf(buf,cap,fmt,ap); va_end(ap); return r; }
int vsprintf(char *buf, const char *fmt, va_list ap){ return vsnprintf(buf,(size_t_)-1,fmt,ap); }
int sprintf(char *buf, const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=vsnprintf(buf,(size_t_)-1,fmt,ap); va_end(ap); return r; }

// ---------------------------------------------------------------------------
// minimal scanf family (sscanf/vsscanf) — %d %u %x %s %c %f and width.
// ---------------------------------------------------------------------------
static int sc_space(int c){ return c==' '||c=='\t'||c=='\n'||c=='\v'||c=='\f'||c=='\r'; }
int vsscanf(const char *str, const char *fmt, va_list ap){
    extern long strtol(const char*,char**,int);
    extern unsigned long strtoul(const char*,char**,int);
    extern double strtod(const char*,char**);
    const char *s=str; int n=0;
    for(const char *p=fmt; *p; p++){
        if(sc_space((unsigned char)*p)){ while(sc_space((unsigned char)*s)) s++; continue; }
        if(*p!='%'){ if(*s!=*p) break; s++; continue; }
        p++;
        int suppress=0; if(*p=='*'){ suppress=1; p++; }
        int width=0; while(*p>='0'&&*p<='9'){ width=width*10+(*p-'0'); p++; }
        int lng=0; while(*p=='l'){ lng++; p++; } if(*p=='z'||*p=='j'||*p=='t'){lng=2;p++;}
        char c=*p;
        if(c!='c' && c!='[') while(sc_space((unsigned char)*s)) s++;
        // Input exhausted at the start of a conversion: this is an INPUT
        // failure. If no conversion has been assigned yet, return EOF(-1)
        // (C11 7.21.6.2p16), else return the count so far.
        if(!*s && c!='n') return n? n : -1;
        switch(c){
            case 'd': case 'i': case 'u': case 'x': {
                int base = (c=='x')?16:(c=='i')?0:10;
                char *e; long v=strtol(s,&e,base);
                if(e==s) goto done;
                if(!suppress){
                    if(lng>=2) *va_arg(ap,long long*)=v;
                    else if(lng==1) *va_arg(ap,long*)=v;
                    else *va_arg(ap,int*)=(int)v;
                    n++;
                }
                s=e; break;
            }
            case 'f': case 'e': case 'g': {
                char *e; double v=strtod(s,&e);
                if(e==s) goto done;
                if(!suppress){ if(lng>=1) *va_arg(ap,double*)=v; else *va_arg(ap,float*)=(float)v; n++; }
                s=e; break;
            }
            case 's': {
                char *out = suppress?0:va_arg(ap,char*);
                int k=0;
                while(*s && !sc_space((unsigned char)*s) && (width==0||k<width)){ if(out) out[k]=*s; k++; s++; }
                if(out) out[k]=0;
                if(k==0) goto done;
                if(!suppress) n++;
                break;
            }
            case 'c': {
                int cnt = width?width:1;
                char *out = suppress?0:va_arg(ap,char*);
                for(int i=0;i<cnt && *s;i++){ if(out) out[i]=*s; s++; }
                if(!suppress) n++;
                break;
            }
            case '%': { if(*s!='%') goto done; s++; break; }
            default: goto done;
        }
    }
done:
    return n;
}
int sscanf(const char *str, const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=vsscanf(str,fmt,ap); va_end(ap); return r; }
int fscanf(FILE *f, const char *fmt, ...){
    // read a line then sscanf it (sufficient for cm's needs)
    char line[1024]; va_list ap;
    if(!fgets(line,sizeof line,f)) return -1;
    va_start(ap,fmt); int r=vsscanf(line,fmt,ap); va_end(ap);
    return r;
}
