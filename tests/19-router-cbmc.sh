#!/usr/bin/env bash
# DESC: CBMC bounded verification of the router - contracts, per-pair FIFO, BMAX bound, burst path; 4 parts x both variants
# EST_TIME: 8min
# TIMEOUT: 3600
. "$(dirname "$0")/common.sh"

command -v cbmc >/dev/null || skip_test "cbmc not installed - run deploy-tests-ubuntu.sh"

# Owner rule: CBMC always capped (ulimit -v 4G, nice 19) and strictly
# sequential - run_cbmc in common.sh enforces this.  The harness is split
# into parts: one monolithic run OOMs the capped SAT solver (same lesson
# as 08-cbmc-burst.c).
CHECKS="--bounds-check --pointer-check"

for var in "" "-DRB_INT_INDEXED"; do
    tag=${var:+idx}
    tag=${tag:-line}

    step "[$tag] part 1: create/argument contracts + empty-column scans"
    run_cbmc "router $tag p1" "$TDIR/19-router-cbmc.c" "$RB_SRC" -I"$ROOT" \
        $var -DPART=1 -Dmemcpy=rb_cbmc_memcpy $CHECKS \
        --unwind 24 --unwinding-assertions

    step "[$tag] part 2: routing + per-pair FIFO, single pulls, 2x2"
    run_cbmc "router $tag p2" "$TDIR/19-router-cbmc.c" "$RB_SRC" -I"$ROOT" \
        $var -DPART=2 -Dmemcpy=rb_cbmc_memcpy $CHECKS \
        --unwind 24 --unwinding-assertions

    step "[$tag] part 3: BMAX fairness bound + lane independence"
    run_cbmc "router $tag p3" "$TDIR/19-router-cbmc.c" "$RB_SRC" -I"$ROOT" \
        $var -DPART=3 -Dmemcpy=rb_cbmc_memcpy $CHECKS \
        --unwind 24 --unwinding-assertions

    step "[$tag] part 4: burst pull drains a column, per-producer FIFO"
    run_cbmc "router $tag p4" "$TDIR/19-router-cbmc.c" "$RB_SRC" -I"$ROOT" \
        $var -DPART=4 -Dmemcpy=rb_cbmc_memcpy $CHECKS \
        --unwind 24 --unwinding-assertions
done

finish
