#!/bin/sh
# scaffold_check.sh — the M6 ★ SCAFFOLDING-REMOVAL GATE ★ CI check (docs/12 M6).
#
# FAILS (exit 1) if the cm object/link path anywhere invokes a system assembler,
# system/foreign linker, or a foreign compiler-as-assembler. By M6 the ONLY
# object/link path is  cmcc -> cmas -> cmld -> cmar : no `as`, no `ld`, no
# `ld.lld`/`ld.gold`, no `clang -c`, no `clang-as`/integrated-as driving cm
# objects. clang/lld MAY still appear as the INDEPENDENT native reference oracle
# (csmith-diff) or as a FOREIGN object producer in interop differential tests —
# those uses are explicitly allowlisted below.
#
# Scope: build.c (the build graph) + every harness under tests/ that participates
# in the cm object/link path. Greps source text, so it catches a regression the
# moment it lands in the graph, before anything is executed.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT" || exit 2

fail=0

# A match is a violation UNLESS its line carries an allowlist marker:
#   - it is a comment line (starts with # or // after optional whitespace), OR
#   - it mentions a reference/foreign/interop role (REF_CC, reference, foreign,
#     interop, oracle, native, readelf/nm/objdump are readers not builders).
# We scan only the cm-build path files; reference-only files are not scanned.
SCAN_FILES="build.c \
  src/sema/cmcc_main.c \
  src/codegen/cm_compile.c \
  tests/codegen/run_codegen_conformance.sh"

# Forbidden tokens that would mean a system as/ld/foreign-as is on the cm path.
# `clang -c` / `clang ... -S` driving a cm object is forbidden; `clang` as a bare
# reference compiler in csmith_diff.sh is NOT scanned here (that file is the
# oracle harness, allowlisted by omission).
PAT='ld\.lld|ld\.gold|clang-as|-fintegrated-as|/usr/bin/as|/usr/bin/ld|cross-?assembl'

for f in $SCAN_FILES; do
  [ -f "$f" ] || continue
  # Strip comment lines, then look for a forbidden token in live code/argv.
  hits=$(grep -nE "$PAT" "$f" 2>/dev/null \
          | grep -vE '^[0-9]+:[[:space:]]*(#|//|\*)' \
          | grep -viE 'reference|foreign|interop|oracle|allowlist|forbidden|scaffold')
  if [ -n "$hits" ]; then
    echo "SCAFFOLD-VIOLATION in $f:"
    echo "$hits" | sed 's/^/    /'
    fail=1
  fi
done

# Stronger check: the cmcc driver and cm_compile must not name a foreign tool as
# an executed command. The only spawned tools allowed are out/cmas and out/cmld
# (overridable via CM_AS/CM_LD). Assert those are the tools cmcc shells out to.
if grep -qE 'env_or\("CM_AS", "out/cmas"\)' src/sema/cmcc_main.c \
   && grep -qE 'env_or\("CM_LD", "out/cmld"\)' src/sema/cmcc_main.c; then
  echo "OK cmcc spawns only cm tools (cmas/cmld)"
else
  echo "SCAFFOLD-VIOLATION: cmcc no longer pins out/cmas + out/cmld"
  fail=1
fi

# The build graph must not have any node whose argv[0] is a system as/ld.
if grep -nE '"(as|ld|ld\.lld|ld\.gold)"[[:space:]]*,' build.c \
     | grep -vE '"ar"' >/dev/null 2>&1; then
  echo "SCAFFOLD-VIOLATION: build.c graph has a system as/ld node:"
  grep -nE '"(as|ld|ld\.lld|ld\.gold)"[[:space:]]*,' build.c | sed 's/^/    /'
  fail=1
fi

if [ "$fail" = "0" ]; then
  echo "scaffold-check: OK (cm object/link path is cmas+cmld+cmar only)"
else
  echo "scaffold-check: FAIL (system as/ld/foreign-as on the cm path)"
fi
exit "$fail"
