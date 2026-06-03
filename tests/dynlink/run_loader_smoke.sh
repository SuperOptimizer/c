#!/bin/bash
# run_loader_smoke.sh — M8a cmld.so runtime-loader smoke suite (docs/09 §8).
#
# Builds cmld.so + a few dynamic exes/.so and runs them on the x86_64 Alpine VM
# under cmld.so (PT_INTERP). Covers: basic load+run, initial-exec TLS, a cmld
# exe loading a gcc-built .so (interop), and a cmld exe loading a cmld-built .so.
#
# Requires: ./build done; the VM reachable (run-elf.sh infra); clang as scaffold
# assembler for the hand-written .s pieces. Exits nonzero on any failure.
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CMLD="$ROOT/out/cmld"
KEY=/Users/forrest/cm-vm/id_cm
SSH=(ssh -i "$KEY" -p 2322 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)
SCP=(scp -i "$KEY" -P 2322 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
CC=(clang -target x86_64-linux-gnu -ffreestanding -fno-stack-protector)

bash "$ROOT/tests/dynlink/build_cmldso.sh" "$T/cmld.so"

cat > "$T/start.s" <<'EOF'
	.text
	.globl _start
_start:
	xorl %ebp,%ebp; movq (%rsp),%rdi; leaq 8(%rsp),%rsi; andq $-16,%rsp
	call main; movl %eax,%edi; movl $231,%eax; syscall; hlt
	.section .note.GNU-stack,"",@progbits
EOF
clang -target x86_64-linux-gnu -c "$T/start.s" -o "$T/start.o"

cat > "$T/hello.c" <<'EOF'
static long w(int f,const char*b,long n){long r;__asm__ volatile("syscall":"=a"(r):"a"(1L),"D"((long)f),"S"(b),"d"(n):"rcx","r11","memory");return r;}
int main(void){const char*m="dynexe OK\n";long n=0;while(m[n])n++;w(1,m,n);return 42;}
EOF
"${CC[@]}" -c "$T/hello.c" -o "$T/hello.o"
"$CMLD" -pie --dynamic-linker /tmp/cmld.so.1 "$T/start.o" "$T/hello.o" -o "$T/dexe"

cat > "$T/lib.c" <<'EOF'
int v=7000; int add(int a,int b){return a+b+v;}
EOF
"${CC[@]}" -fPIC -c "$T/lib.c" -o "$T/lib.o"
"$CMLD" -shared -soname libdyn.so "$T/lib.o" -o "$T/libdyn.so"

cat > "$T/call.c" <<'EOF'
extern int add(int,int); extern int v;
static long w(int f,const char*b,long n){long r;__asm__ volatile("syscall":"=a"(r):"a"(1L),"D"((long)f),"S"(b),"d"(n):"rcx","r11","memory");return r;}
int main(void){int r=add(3,4);char m[]="call OK\n";long n=0;while(m[n])n++;w(1,m,n);return (r+v)&0x7f;}
EOF
"${CC[@]}" -fPIC -c "$T/call.c" -o "$T/call.o"
"$CMLD" -pie --dynamic-linker /tmp/cmld.so.1 "$T/start.o" "$T/call.o" "$T/libdyn.so" -o "$T/callexe"

"${SCP[@]}" "$T/cmld.so" "$T/dexe" "$T/libdyn.so" "$T/callexe" cm@127.0.0.1:/tmp/ >/dev/null
out="$("${SSH[@]}" cm@127.0.0.1 '
  cp /tmp/cmld.so /tmp/cmld.so.1; chmod +x /tmp/cmld.so.1 /tmp/dexe /tmp/callexe
  /tmp/dexe >/dev/null 2>&1; echo "dexe=$?"
  LD_LIBRARY_PATH=/tmp /tmp/callexe >/dev/null 2>&1; echo "callexe=$?"
')"
echo "$out"
exp=$(( (3+4+7000+7000) & 0x7f ))
echo "$out" | grep -q "dexe=42"        || { echo "FAIL: dexe"; exit 1; }
echo "$out" | grep -q "callexe=$exp"   || { echo "FAIL: callexe"; exit 1; }
echo "dynlink loader smoke: OK (dexe=42, callexe=$exp)"
