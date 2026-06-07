#!/bin/sh
# build.sh — build the CMsub partial evaluator + its gates (self-contained).
# Additive: builds with clang directly, touches nothing in the default toolchain.
set -e
cd "$(dirname "$0")"
CC="${CC:-clang}"
FLAGS="-std=c23 -pedantic-errors -Wall -Wextra -Wconversion -Wshadow -O2 -g"
CORE="cmpe_parse.c cmpe_interp.c cmpe_mix.c"
SELF="cmpe_encode.c"
OFF="cmpe_bta.c cmpe_mix_offline.c"
POLY="cmpe_bta_poly.c"

echo "building cmpe (driver)..."
$CC $FLAGS $CORE cmpe_main.c    -o cmpe
echo "building cmpe_harness (differential gate)..."
$CC $FLAGS $CORE cmpe_harness.c -o cmpe_harness
echo "building cmpe_proj (1st-projection demo)..."
$CC $FLAGS $CORE cmpe_proj.c    -o cmpe_proj
echo "building cmpe_selfcheck (sint.cm + mix.cm correctness gates)..."
$CC $FLAGS $CORE $SELF cmpe_selfcheck.c -o cmpe_selfcheck
echo "building cmpe_bta_gate (PE2 offline BTA + differential gate)..."
$CC $FLAGS $CORE $OFF cmpe_bta_gate.c -o cmpe_bta_gate
echo "building cmpe_proj_offline (1st projection through offline pipeline)..."
$CC $FLAGS $CORE $OFF cmpe_proj_offline.c -o cmpe_proj_offline
echo "building cmpe_selfapp (PE3 self-application: mix(sint,p), the trick, mix(mix,*))..."
$CC $FLAGS $CORE $SELF $OFF cmpe_selfapp.c -o cmpe_selfapp
echo "building cmpe_cogen (FUTAMURA SUMMIT: mix_sl.cm self-applies -> 2nd-projection compiler)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen.c -o cmpe_cogen
echo "building cmpe_cogen_ts (LITERAL 3RD PROJECTION: mix_ts.cm + The Trick -> cogen)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_ts.c -o cmpe_cogen_ts
echo "building cmpe_cogen_dc (DATA-DEPENDENT CONTROL: mix_dc.cm subject IF/dyn-SET -> cogen)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_dc.c -o cmpe_cogen_dc
echo "building cmpe_cogen_w (SUBJECT WHILE: mix_w.cm residual-while + force-dyn pre-walk -> cogen)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_w.c -o cmpe_cogen_w
echo "building cmpe_cogen_c (SUBJECT CALL: mix_c.cm inlining/unfolding multi-function -> cogen)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_c.c -o cmpe_cogen_c
echo "building cmpe_cogen_m (MEMOIZED POLYVARIANCE: mix_m.cm residual variants + recursion)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_m.c -o cmpe_cogen_m
echo "building cmpe_cogen_m2 (FULL SELF-APPLICABLE MEMOIZED MIX: mix_m2.cm pattern-keyed memo -> LITERAL 3rd projection WITH RECURSION + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_m2.c -o cmpe_cogen_m2
echo "building cmpe_cogen_a (SUBJECT ARRAYS: mix_a.cm anew/aref/aset + dynamic-index lift -> LITERAL 3rd projection WITH ARRAYS + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_a.c -o cmpe_cogen_a
echo "building cmpe_cogen_aparam (ARRAY-VALUED per-leaf-INDEPENDENT cogen inputs: item b -> M-AP + M-IND)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_aparam.c -o cmpe_cogen_aparam
echo "building cmpe_ptr_oracle (POINTER rung-1 oracle: interp addr/deref vs hand-computed)..."
$CC $FLAGS $CORE cmpe_ptr_oracle.c -o cmpe_ptr_oracle
echo "building cmpe_cogen_p (SUBJECT POINTERS: mix_p.cm &local/*p rung 1 -> LITERAL 3rd projection WITH POINTERS + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_p.c -o cmpe_cogen_p
echo "building cmpe_ptr_store_oracle (POINTER rung-2 oracle: interp setp/*p=e + aliasing read-back vs hand-computed)..."
$CC $FLAGS $CORE cmpe_ptr_store_oracle.c -o cmpe_ptr_store_oracle
echo "building cmpe_cogen_ps (SUBJECT POINTER STORE: mix_ps.cm *p=e rung 2 -> LITERAL 3rd projection WITH STORES + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_ps.c -o cmpe_cogen_ps
echo "building cmpe_struct_oracle (STRUCT oracle: interp snew/sget/sset round-trips incl partially-static + field-in-loop)..."
$CC $FLAGS $CORE cmpe_struct_oracle.c -o cmpe_struct_oracle
echo "building cmpe_cogen_st (SUBJECT STRUCTS: mix_st.cm snew/sget/sset PARTIALLY-STATIC per-field BTs -> LITERAL 3rd projection WITH STRUCTS + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_st.c -o cmpe_cogen_st
echo "building cmpe_cogen_ll (DYNAMIC LET-LOCALS: mix_ll.cm residual-(let) emission -> LITERAL 3rd projection + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_ll.c -o cmpe_cogen_ll
echo "building cmpe_mt_oracle (MULTI-TARGET oracle: interp weak-update / may-{x,y} deref+store vs hand-computed)..."
$CC $FLAGS $CORE cmpe_mt_oracle.c -o cmpe_mt_oracle
echo "building cmpe_cogen_mt (SUBJECT MULTI-TARGET POINTERS: mix_mt.cm (if c &x &y) rung 3 weak-update -> LITERAL 3rd projection WITH ALIASING AMBIGUITY + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_mt.c -o cmpe_cogen_mt
echo "building cmpe_hp_oracle (HEAP oracle: concrete cons/car/cdr/setcar/setcdr round-trips + static-shape/dynamic-contents list sum)..."
$CC $FLAGS $CORE cmpe_hp_oracle.c -o cmpe_hp_oracle
echo "building cmpe_cogen_hp (THE HEAP RUNG / THE WALL: mix_hp.cm cons/car/cdr/setcar/setcdr k=0 allocation-site SUMMARY nodes -> LITERAL 3rd projection WITH A HEAP + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_hp.c -o cmpe_cogen_hp
echo "building cmpe_hp2_oracle (UNBOUNDED-HEAP oracle: cons-in-a-loop build + dynamic-length cdr-walk + n=0 edge, concrete)..."
$CC $FLAGS $CORE cmpe_hp2_oracle.c -o cmpe_hp2_oracle
echo "building cmpe_cogen_hp2 (RUNG 2 UNBOUNDED HEAP: mix_hp2.cm cons-INSIDE-a-loop = runtime-many cells at one summary SITE -> LITERAL 3rd projection + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_hp2.c -o cmpe_cogen_hp2
echo "building cmpe_hp3_oracle (k>=1 precise-cell oracle: fresh-cell fields vs hand-computed, concrete)..."
$CC $FLAGS $CORE cmpe_hp3_oracle.c -o cmpe_hp3_oracle
echo "building cmpe_cogen_hp3 (RUNG 3 k>=1 PRECISE FRESH CELLS: mix_hp3.cm fresh cons folds like a struct while summaries still residualize -> LITERAL 3rd projection + mirage check)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_cogen_hp3.c -o cmpe_cogen_hp3
echo "building cmpe_probe (diagnostic: the monovariant array-BTA wall + the fix)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_probe.c -o cmpe_probe
echo "building cmpe_bta_poly_gate (POLYVARIANT BTA route 2: param-pattern polyvariance + M-3P)..."
$CC $FLAGS $CORE $SELF $OFF $POLY cmpe_bta_poly_gate.c -o cmpe_bta_poly_gate

# ---------------------------------------------------------------------------
# PATH C — THE TRUFFLE MOVE: lower a PE residual to CMIR (cm's own SSA IR) and
# run it through cm's REAL backend (-O0 .. -Omax), emitting native machine code
# instead of interpreting the residual.  This gate (cmpe_cmir_gate) CALLS the
# public cm IR/codegen API, so it must LINK against the compiled cm objects in
# the toolchain's out dir (built by `clang build.c && ./build`).  It is ADDITIVE
# (only references those objects; never rebuilds/edits src/).  Skipped with a
# notice if the objects are not present, so this build.sh stays self-contained
# for every other gate.
CM_OUT="${CM_OUT:-../../out}"
if [ -d "$CM_OUT" ] && ls "$CM_OUT"/cm_objemit.o >/dev/null 2>&1; then
  echo "building cmpe_cmir_gate (PATH C: residual -> CMIR -> cm backend -> native ELF)..."
  CM_OBJS="$(ls "$CM_OUT"/*.o | grep -v '_main\.o$')"
  CM_INC="-I$CM_OUT/../src/support -I$CM_OUT/../src/diag -I$CM_OUT/../src/ir \
          -I$CM_OUT/../src/opt -I$CM_OUT/../src/codegen -I$CM_OUT/../src/object"
  # -Wconversion is dropped for this TU: the cm public headers' fixed-width API
  # legitimately mixes widths at call boundaries; the rest of the flags hold.
  $CC -std=c23 -pedantic-errors -Wall -Wextra -Wshadow -O2 -g $CM_INC \
      cmpe_cmir_gate.c cmpe_cmir.c $CORE $CM_OBJS -o cmpe_cmir_gate
  PATHC="   ./cmpe_cmir_gate"
else
  echo "skipping cmpe_cmir_gate (Path C): cm objects not found in $CM_OUT"
  echo "  (build the toolchain first: clang -std=c23 build.c -o build && ./build)"
  PATHC=""
fi

echo "OK. run: ./cmpe_harness   ./cmpe_proj   ./cmpe_selfcheck   ./cmpe_bta_gate   ./cmpe_proj_offline   ./cmpe_selfapp   ./cmpe_cogen   ./cmpe_cogen_ts   ./cmpe_cogen_dc   ./cmpe_cogen_w   ./cmpe_cogen_c   ./cmpe_cogen_m   ./cmpe_cogen_m2   ./cmpe_cogen_a   ./cmpe_cogen_aparam   ./cmpe_ptr_oracle   ./cmpe_cogen_p   ./cmpe_ptr_store_oracle   ./cmpe_cogen_ps   ./cmpe_struct_oracle   ./cmpe_cogen_st   ./cmpe_cogen_ll   ./cmpe_mt_oracle   ./cmpe_cogen_mt   ./cmpe_hp_oracle   ./cmpe_cogen_hp   ./cmpe_hp2_oracle   ./cmpe_cogen_hp2   ./cmpe_hp3_oracle   ./cmpe_cogen_hp3   ./cmpe_bta_poly_gate$PATHC"
