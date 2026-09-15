#!/usr/bin/env bash
# DESC: router codegen gate - the router data path must add ZERO atomics of its own: no mfence/lock/xchg in any rb_route_* (x86)
# EST_TIME: 15s
# TIMEOUT: 300
. "$(dirname "$0")/common.sh"

# extract one function's disassembly from objdump output
xfunc() { awk -v fn="<$2>:" '$0 ~ fn {f=1} f && /^$/ {f=0} f' "$1"; }

# ALL router functions are audited (not just the hot path): the router's
# design contract is that every synchronization edge belongs to the rings,
# so even create/destroy must carry no barrier or RMW.
FNS="rb_router_create rb_router_destroy rb_route_push rb_route_push_burst \
rb_route_pull rb_route_pull_burst rb_route_batch_size"

step "x86_64: router functions free of mfence/lock/xchg (linked LTO binaries)"
for tag in line idx; do
    var=""
    [ "$tag" = idx ] && var="-DRB_INT_INDEXED"
    build_bin "$BUILD/22-audit-$tag" gcc "$CFLAGS_DEF $var" \
        "$TDIR/22-router-asm-audit.c" "$ROOT/ring_router.c" "$RB_SRC" \
        || continue
    dis="$BUILD/22-x86-$tag.dis"
    objdump -d "$BUILD/22-audit-$tag" > "$dis"
    for fn in $FNS; do
        body=$(xfunc "$dis" "$fn")
        if [ -z "$body" ]; then
            fail "x86 $tag: $fn not found in binary"
            continue
        fi
        bad=$(echo "$body" | grep -E 'mfence|lock |xchg' \
                           | grep -v 'xchg   %ax,%ax')
        if [ -z "$bad" ]; then
            ok "x86 $tag $fn: clean"
        else
            echo "$bad"
            fail "x86 $tag $fn: barrier/RMW in the router layer"
        fi
    done
done

finish
