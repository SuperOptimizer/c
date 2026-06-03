#!/bin/sh
# run_selfhost.sh — the full M7 self-host 3-stage bootstrap (x86_64).
#
#   stage1 (host) : stage0 cmcc cross-compiles every toolchain TU to Linux-ELF
#                   objects; cmlibc + crt are cross-built by host clang (bring-up
#                   scaffolding, docs/10); stage0 cmld links the four tool
#                   binaries cmcc1/cmas1/cmld1/cmar1 (static Linux ELF, run in VM).
#   stage2 (VM)   : cmcc1 -c every TU against musl+gcc-freestanding headers;
#                   cmld1 links cmcc2/cmas2/cmld2/cmar2.
#   stage3 (VM)   : cmcc2 -> cmcc3/cmas3/cmld3/cmar3.
#   GATE          : sha256 of every stage2 .o and tool == stage3. Byte-identical
#                   => determinism proven => self-host achieved.
set -eu

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
ARCH=x86_64
SR="/Users/forrest/cm-vm/sysroot-$ARCH"
OD="/tmp/cm_self_$ARCH"
VMSSH="/tmp/vmssh.sh"
VMSCP="/tmp/vmscp.sh"
GCC_INC="/usr/lib/gcc/x86_64-alpine-linux-musl/14.2.0/include"
rm -rf "$OD"; mkdir -p "$OD"

# Source list (excludes cmlibc — built by host clang).
TUS=$(find src -name '*.c' -not -path 'src/rt/cmlibc/*' -not -path 'src/rt/cmldso/*' | sort)

incs() {
  set -- -Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir \
         -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt
  echo "$@"
}

echo "== stage1: cross-compile every TU with stage0 cmcc =="
n=0
for f in $TUS; do
  b=$(basename "$f" .c)
  XD=""
  [ "$b" = "cm_sema" ] && XD="-DCM_SEMA_HAVE_CHECK_DECL=1 -DCM_SEMA_HAVE_TYPE_EXPR=1 -DCM_SEMA_HAVE_CHECK_STMT=1 -DCM_SEMA_HAVE_EVAL=1 -DCM_SEMA_HAVE_CHECK_INIT=1"
  # shellcheck disable=SC2046
  ./out/cmcc -c -O0 -target "$ARCH-linux" $XD $(incs) \
      -isystem "$SR/gcc-include" -isystem "$SR/include" \
      -o "$OD/$b.o" "$f"
  n=$((n+1))
done
echo "  stage1 objects: $n"

echo "== stage1: cross-build cmlibc + crt with host clang (bring-up scaffold) =="
clang -target x86_64-linux-gnu -c src/rt/cmlibc/crt_x86_64.s -o "$OD/_cmcrt.o"
clang -target x86_64-linux-gnu -ffreestanding -nostdinc -fno-stack-protector \
      -isystem "$SR/gcc-include" -std=c23 -O1 -c src/rt/cmlibc/cmlibc.c -o "$OD/_cmlibc.o"

echo "== stage1: link tool binaries with stage0 cmld =="
set --
for o in "$OD"/*.o; do
  case "$o" in */*_main.o|*/_cmcrt.o|*/_cmlibc.o) ;; *) set -- "$@" "$o" ;; esac
done
for tool in cmcc cmas cmld cmar; do
  ./out/cmld -m "$ARCH" -e _start -o "$OD/${tool}1" "$OD/_cmcrt.o" "$OD/${tool}_main.o" "$@" "$OD/_cmlibc.o"
  echo "  linked ${tool}1 ($(wc -c < "$OD/${tool}1") bytes)"
done

echo "== provision VM workspace =="
sh "$VMSSH" 'rm -rf ~/sh && mkdir -p ~/sh/src ~/sh/o2 ~/sh/o3'
# copy sources preserving layout
COPYFILE_DISABLE=1 tar czf "$OD/src.tgz" --exclude '._*' $TUS src/rt/cmlibc/crt_x86_64.s $(find src -name '*.h' -not -name '._*')
sh "$VMSCP" "$OD/src.tgz" "$OD/cmcc1" "$OD/cmas1" "$OD/cmld1" "$OD/cmar1" \
            "$OD/_cmcrt.o" "$OD/_cmlibc.o" cm@127.0.0.1:sh/ >/dev/null 2>&1
sh "$VMSSH" "cd ~/sh && tar xzf src.tgz && chmod +x cmcc1 cmas1 cmld1 cmar1"

# Build a remote stage driver: $1 = compiler, $2 = objdir, $3..$ = tool binaries dir prefix
cat > "$OD/vmstage.sh" <<'REMOTE'
#!/bin/sh
set -eu
CC="$1"; OUT="$2"; LD="$3"     # compiler, objdir, linker to use
GCC_INC=/usr/lib/gcc/x86_64-alpine-linux-musl/14.2.0/include
INC="-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt"
mkdir -p "$OUT"
for f in $(find src -name '*.c' -not -name '._*' -not -path 'src/rt/cmlibc/*' -not -path 'src/rt/cmldso/*' | sort); do
  b=$(basename "$f" .c)
  XD=""
  [ "$b" = cm_sema ] && XD="-DCM_SEMA_HAVE_CHECK_DECL=1 -DCM_SEMA_HAVE_TYPE_EXPR=1 -DCM_SEMA_HAVE_CHECK_STMT=1 -DCM_SEMA_HAVE_EVAL=1 -DCM_SEMA_HAVE_CHECK_INIT=1"
  if ! "$CC" -c -O0 -target x86_64-linux $XD $INC -isystem "$GCC_INC" -isystem /usr/include -o "$OUT/$b.o" "$f" 2>"$OUT/$b.err"; then
    echo "STAGE-FAIL compile $b" >&2; head -3 "$OUT/$b.err" >&2; exit 7
  fi
done
# link the four tools
SET=""
for o in "$OUT"/*.o; do
  case "$o" in *_main.o) ;; *) SET="$SET $o" ;; esac
done
for tool in cmcc cmas cmld cmar; do
  if ! "$LD" -m x86_64 -e _start -o "$OUT/$tool" _cmcrt.o "$OUT/${tool}_main.o" $SET _cmlibc.o 2>"$OUT/$tool.link.err"; then
    echo "STAGE-FAIL link $tool" >&2; head -3 "$OUT/$tool.link.err" >&2; exit 8
  fi
done
echo "objects=$(ls "$OUT"/*.o | wc -l)"
REMOTE
sh "$VMSCP" "$OD/vmstage.sh" cm@127.0.0.1:sh/ >/dev/null 2>&1
sh "$VMSSH" 'chmod +x ~/sh/vmstage.sh'

echo "== stage2 (in VM): cmcc1 -> cmcc2/cmas2/cmld2/cmar2 =="
sh "$VMSSH" 'cd ~/sh && ./vmstage.sh ./cmcc1 o2 ./cmld1'
echo "== stage3 (in VM): cmcc2 -> cmcc3/cmas3/cmld3/cmar3 =="
sh "$VMSSH" 'cd ~/sh && chmod +x o2/cmcc o2/cmld && ./vmstage.sh ./o2/cmcc o3 ./o2/cmld'

echo "== GATE: sha256 stage2 vs stage3 =="
sh "$VMSSH" 'cd ~/sh && sha256sum o2/*.o o2/cmcc o2/cmas o2/cmld o2/cmar | sed "s# o2/# #" | sort > s2.sha
             sha256sum o3/*.o o3/cmcc o3/cmas o3/cmld o3/cmar | sed "s# o3/# #" | sort > s3.sha
             if diff -q s2.sha s3.sha >/dev/null; then echo "BYTE-IDENTICAL: stage2 == stage3 (selfhost OK)"; else echo "MISMATCH:"; diff s2.sha s3.sha | head -40; fi'
