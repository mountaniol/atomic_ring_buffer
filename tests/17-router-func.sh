#!/usr/bin/env bash
# DESC: router functional test (contracts, per-pair FIFO, BMAX, RR regression, concurrent 2x2), both variants
# EST_TIME: 20s
# TIMEOUT: 300
. "$(dirname "$0")/common.sh"

make -C "$TDIR" -s "build/17-router-func-line" "build/17-router-func-idx" \
    || { fail "build"; finish; }

step "line format"
run_check "17 line" "$BUILD/17-router-func-line"

step "RB_INT_INDEXED"
run_check "17 idx" "$BUILD/17-router-func-idx"

finish
