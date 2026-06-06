#!/bin/sh
# build.sh — build the CMsub partial evaluator + its gates (self-contained).
# Additive: builds with clang directly, touches nothing in the default toolchain.
set -e
cd "$(dirname "$0")"
CC="${CC:-clang}"
FLAGS="-std=c23 -pedantic-errors -Wall -Wextra -Wconversion -Wshadow -O2 -g"
CORE="cmpe_parse.c cmpe_interp.c cmpe_mix.c"
SELF="cmpe_encode.c"

echo "building cmpe (driver)..."
$CC $FLAGS $CORE cmpe_main.c    -o cmpe
echo "building cmpe_harness (differential gate)..."
$CC $FLAGS $CORE cmpe_harness.c -o cmpe_harness
echo "building cmpe_proj (1st-projection demo)..."
$CC $FLAGS $CORE cmpe_proj.c    -o cmpe_proj
echo "building cmpe_selfcheck (sint.cm + mix.cm correctness gates)..."
$CC $FLAGS $CORE $SELF cmpe_selfcheck.c -o cmpe_selfcheck
echo "OK. run: ./cmpe_harness   ./cmpe_proj   ./cmpe_selfcheck"
