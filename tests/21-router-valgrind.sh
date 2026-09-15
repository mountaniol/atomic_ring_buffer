#!/usr/bin/env bash
# DESC: valgrind memcheck (--fair-sched=yes, leak check) over the router functional test, both variants
# EST_TIME: 2min
# TIMEOUT: 900
. "$(dirname "$0")/common.sh"

command -v valgrind >/dev/null || skip_test "valgrind not installed"

make -C "$TDIR" -s "build/17-router-func-line" "build/17-router-func-idx" \
    || { fail "build"; finish; }

VG="valgrind --fair-sched=yes --error-exitcode=99 --leak-check=full"

vg_run() {  # <desc> <binary> <args>...
    local desc="$1"
    shift
    local out="$BUILD/21-vg.out.txt"
    echo "-- run: $VG $*"
    timeout 300 $VG "$@" > "$out" 2>&1
    local rc=$?
    tail -15 "$out"
    local lost
    lost=$(grep -c "definitely lost" "$out")
    if [ "$rc" -eq 0 ] && [ "$lost" -eq 0 ]; then
        ok "$desc"
    else
        fail "$desc (rc=$rc, definitely-lost lines=$lost)"
    fi
}

step "memcheck: router functional (both variants)"
vg_run "memcheck 17 line" "$BUILD/17-router-func-line" 20000
vg_run "memcheck 17 idx" "$BUILD/17-router-func-idx" 20000

finish
