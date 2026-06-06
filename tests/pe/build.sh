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
echo "building cmpe_probe (diagnostic: the monovariant array-BTA wall + the fix)..."
$CC $FLAGS $CORE $SELF $OFF cmpe_probe.c -o cmpe_probe
echo "building cmpe_bta_poly_gate (POLYVARIANT BTA route 2: param-pattern polyvariance + M-3P)..."
$CC $FLAGS $CORE $SELF $OFF $POLY cmpe_bta_poly_gate.c -o cmpe_bta_poly_gate
echo "OK. run: ./cmpe_harness   ./cmpe_proj   ./cmpe_selfcheck   ./cmpe_bta_gate   ./cmpe_proj_offline   ./cmpe_selfapp   ./cmpe_cogen   ./cmpe_cogen_ts   ./cmpe_cogen_dc   ./cmpe_cogen_w   ./cmpe_cogen_c   ./cmpe_cogen_m   ./cmpe_cogen_m2   ./cmpe_cogen_a   ./cmpe_bta_poly_gate"
