#!/usr/bin/env bash
# DESC: router functional + session harnesses under AddressSanitizer + UBSan, both variants
# EST_TIME: 2min
# TIMEOUT: 600
. "$(dirname "$0")/common.sh"

SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -O2 -g -Wall -Wextra -std=c11"
export ASAN_OPTIONS="allocator_may_return_null=1"

for var in "" "-DRB_INT_INDEXED"; do
    tag=${var:+idx}
    tag=${tag:-line}
    step "variant: $tag"
    build_bin "$BUILD/17-router-asan-$tag" gcc "$SAN $var" \
        "$TDIR/17-router-func.c" "$ROOT/ring_router.c" "$RB_SRC" || continue
    run_check "17-router $tag asan+ubsan" \
        timeout 240 "$BUILD/17-router-asan-$tag" 50000
    build_bin "$BUILD/18-router-asan-$tag" gcc "$SAN $var" \
        "$TDIR/18-router-tsan-modes.c" "$ROOT/ring_router.c" "$RB_SRC" \
        || continue
    run_check "18-router $tag asan+ubsan" \
        timeout 240 "$BUILD/18-router-asan-$tag" 20000
done

finish
