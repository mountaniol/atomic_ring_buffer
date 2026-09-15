#define _GNU_SOURCE  /* sched_yield */

/*
 * AFL++ persistent-mode harness for the N:M router (ring_router.c) - the
 * router counterpart of ring_buf_afl2.c, same speed design: the process
 * persists across testcases (__AFL_LOOP, shared memory) and the worker
 * threads persist too, parked on a spin barrier between sessions.
 *
 * Each testcase derives one scenario:
 *   - topology 1..3 producers x 1..3 consumers (covers N:1, 1:N, N:M)
 *   - lane size 2..1024 cells: tiny lanes stress RB_FULL and the BMAX skip
 *   - per-worker single-call vs burst API mix (all four data-path calls)
 *   - per-phase busy delays on EVERY worker: the fuzzer controls producer/
 *     consumer speed ratios over time (lockstep, backpressure, skew)
 *   - allocator fault injection (fail the k-th allocation): drives every
 *     rb_router_create() failure-unwind path, unreachable any other way.
 *     The harness is built with -Dcalloc=fz_calloc
 *     -Daligned_alloc=fz_aligned_alloc so library allocations route through
 *     the failable wrappers below.
 *
 * Invariants (any violation -> abort -> AFL crash):
 *   - per-pair FIFO and payload integrity: value == ((from+1) << 40) + seq,
 *     seq strictly consecutive per (producer, consumer) pair
 *   - `from` is always a valid producer index
 *   - push returns only RB_OK/RB_FULL, pull only RB_OK/RB_EMPTY,
 *     bursts only counts >= 0
 *   - per-pair delivered == sent; every column empty after the session
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>
#include <sched.h>
#include <unistd.h>

/* The -D renames hit <stdlib.h> too, so the real allocator functions lost
 * their declarations: undo the rename here and declare them explicitly -
 * the wrappers below must call the real ones */
#undef calloc
#undef aligned_alloc
void *calloc(size_t nmemb, size_t size);
void *aligned_alloc(size_t alignment, size_t size);

#include "ring_router.h"

#ifndef __AFL_FUZZ_TESTCASE_LEN
/* Plain-gcc fallback: one testcase from stdin (smoke testing without AFL) */
static ssize_t fuzz_len;
static unsigned char fuzz_buf[4096];
#define __AFL_FUZZ_TESTCASE_LEN fuzz_len
#define __AFL_FUZZ_TESTCASE_BUF fuzz_buf
#define __AFL_FUZZ_INIT() void rb_afl_dummy(void)
#define __AFL_INIT() (void)0
#define __AFL_LOOP(x) ((fuzz_len = read(0, fuzz_buf, sizeof(fuzz_buf))) > 0)
#endif

__AFL_FUZZ_INIT();

#define MAXP 3
#define MAXC 3
#define MAX_ALLOC ((size_t)1 << 20)

/* Scenario parameters, clamped from raw fuzz input */
typedef struct {
    uint32_t num_messages;      /* per (producer, consumer) pair, 0..512 */
    uint32_t cells_pow2;        /* lane size = 2^(1..10) */
    uint32_t spin_limit;        /* tries before sched_yield, 1..1024 */
    uint32_t start_order;       /* who gets the extra initial delay */
    uint32_t nprod, ncons;      /* 1..3 x 1..3 */
    uint32_t phase_len;         /* messages per speed phase, 1..256 */
    uint32_t fail_alloc;        /* contract phase: fail the k-th allocation */
    uint8_t  p_delay[MAXP][4];  /* producer busy-delay per phase, 0..31 */
    uint8_t  c_delay[MAXC][4];  /* consumer busy-delay per phase, 0..31 */
    uint8_t  p_burst[MAXP];     /* 0: single push; else burst of 2..32 */
    uint8_t  c_burst[MAXC];     /* 0: single pull; else burst cap 2..32 */
} afl_input_t;

static afl_input_t in, raw;  /* raw = pre-clamp copy: entropy for contracts */
static uint32_t use_bsz;     /* spare start_order bits: producer x flushes at
                              * rb_route_batch_size() when bit x is set */
static rb_router_t *rt;
static uint64_t sent_cnt[MAXP], rcvd_cnt[MAXC];

/* Failable allocator wrappers; countdown 0 = disarmed.  Single-threaded
 * use only (armed and consumed inside the contract phase, main thread). */
static uint32_t fail_countdown;

void *fz_calloc(size_t n, size_t sz)
{
    if (fail_countdown && 0 == --fail_countdown)
        return NULL;
    return calloc(n, sz);
}

void *fz_aligned_alloc(size_t align, size_t sz)
{
    if (fail_countdown && 0 == --fail_countdown)
        return NULL;
    return aligned_alloc(align, sz);
}

/* Session control: main release-bumps go_seq to start all workers; each
 * worker release-increments done_cnt when its role is finished. */
static _Atomic uint32_t go_seq, done_cnt;
static volatile int quit;

static void delay_loop(uint32_t n)
{
    for (volatile uint32_t i = 0; i < n; i++)
        ;
}

static int64_t mk_val(uint32_t x, int64_t s)
{
    return ((int64_t)(x + 1) << 40) + s;
}

static void fz_push(uint32_t x, uint32_t y, int64_t v)
{
    for (uint32_t s = 0; s < in.spin_limit; s++) {
        int rc = rb_route_push(rt, x, y, v);
        if (RB_OK == rc)
            return;
        if (RB_FULL != rc) {
            fprintf(stderr, "route_push rc %d\n", rc);
            abort();
        }
    }
    for (;;) {
        sched_yield();
        int rc = rb_route_push(rt, x, y, v);
        if (RB_OK == rc)
            return;
        if (RB_FULL != rc) {
            fprintf(stderr, "route_push rc %d\n", rc);
            abort();
        }
    }
}

/* Push a whole burst, retrying the remainder; count must be 0..n */
static void fz_push_burst(uint32_t x, uint32_t y, const int64_t *msgs,
                          uint32_t n)
{
    uint32_t done = 0;
    uint32_t spins = 0;

    while (done < n) {
        int k = rb_route_push_burst(rt, x, y, msgs + done, n - done);

        if (k < 0 || (uint32_t)k > n - done) {
            fprintf(stderr, "route_push_burst rc %d\n", k);
            abort();
        }
        done += (uint32_t)k;
        if (done < n && ++spins > in.spin_limit) {
            sched_yield();
            spins = 0;
        }
    }
}

static void produce(uint32_t x)
{
    if (0 == in.start_order)
        delay_loop(1024);  /* staggered start: consumers go first */

    uint32_t total = in.num_messages * in.ncons;
    uint8_t bs = in.p_burst[x];

    if (bs) {
        /* Per-lane accumulation buffers flushed at burst size */
        int64_t buf[MAXC][32];
        uint32_t fill[MAXC] = { 0, 0, 0 };

        for (uint32_t i = 0; i < total; i++) {
            uint32_t y = i % in.ncons;
            int64_t s = i / in.ncons;

            delay_loop(in.p_delay[x][(i / in.phase_len) & 3]);
            buf[y][fill[y]] = mk_val(x, s);

            /* Flush threshold: fixed burst size, or live adaptive
             * rb_route_batch_size() when the fuzz input selects it */
            uint32_t thr = bs;

            if (use_bsz >> x & 1) {
                uint32_t a = rb_route_batch_size(rt, x, y);

                if (0 == a) {
                    fprintf(stderr, "batch_size 0 on a live lane\n");
                    abort();
                }
                thr = a > 32 ? 32 : a;
            }
            if (++fill[y] >= thr) {
                fz_push_burst(x, y, buf[y], fill[y]);
                fill[y] = 0;
            }
        }
        for (uint32_t y = 0; y < in.ncons; y++)   /* final partial flush */
            if (fill[y])
                fz_push_burst(x, y, buf[y], fill[y]);
    } else {
        for (uint32_t i = 0; i < total; i++) {
            uint32_t y = i % in.ncons;
            int64_t s = i / in.ncons;

            delay_loop(in.p_delay[x][(i / in.phase_len) & 3]);
            fz_push(x, y, mk_val(x, s));
        }
    }
    sent_cnt[x] = total;
}

static void consume(uint32_t y)
{
    if (1 == in.start_order)
        delay_loop(1024);  /* staggered start: producers go first */

    uint32_t total = in.num_messages * in.nprod;
    int64_t expect[MAXP] = { 0, 0, 0 };
    uint8_t bc = in.c_burst[y];
    uint32_t got = 0;
    uint32_t spins = 0;

    while (got < total) {
        uint32_t from[32];
        int64_t v[32];
        int k;

        delay_loop(in.c_delay[y][(got / in.phase_len) & 3]);
        if (bc) {
            uint32_t want = bc;
            if (want > total - got)
                want = total - got;
            k = rb_route_pull_burst(rt, y, from, v, want);
            if (k < 0 || (uint32_t)k > want) {
                fprintf(stderr, "route_pull_burst rc %d\n", k);
                abort();
            }
        } else {
            int rc = rb_route_pull(rt, y, from, v);
            if (RB_OK == rc) {
                k = 1;
            } else if (RB_EMPTY == rc) {
                k = 0;
            } else {
                fprintf(stderr, "route_pull rc %d\n", rc);
                abort();
            }
        }

        if (0 == k) {
            if (++spins > in.spin_limit) {
                sched_yield();
                spins = 0;
            }
            continue;
        }
        spins = 0;
        for (int t = 0; t < k; t++) {
            if (from[t] >= in.nprod) {
                fprintf(stderr, "bad from %u\n", from[t]);
                abort();
            }
            if (v[t] != mk_val(from[t], expect[from[t]])) {
                fprintf(stderr, "pair (%u,%u) FIFO broken at %lld: got %lld\n",
                        from[t], y, (long long)expect[from[t]],
                        (long long)v[t]);
                abort();
            }
            expect[from[t]]++;
        }
        got += (uint32_t)k;
    }

    for (uint32_t x = 0; x < in.nprod; x++)
        if (expect[x] != (int64_t)in.num_messages) {
            fprintf(stderr, "pair (%u,%u): %lld of %u\n", x, y,
                    (long long)expect[x], in.num_messages);
            abort();
        }
    rcvd_cnt[y] = total;
}

/* Mirror of the per-lane allocation-size formula (int64 ring) */
static size_t lane_total(uint32_t pow2)
{
    size_t cells = (size_t)1 << pow2;
#ifdef RB_INT_INDEXED
    size_t bytes = cells * sizeof(int64_t);
#else
    size_t bytes = (cells / 8 ? cells / 8 : 1) * 64;
#endif
    return (384 + bytes + 127) & ~(size_t)127;
}

#define CONTRACT(cond) do { \
    if (!(cond)) { fprintf(stderr, "contract failed: %s\n", #cond); abort(); } \
} while (0)

/* Exercise every argument-validation and creation-failure path with
 * fuzz-varied values; a wrong result is a bug and aborts. */
static void contract_phase(void)
{
    int64_t v;
    uint32_t from;

    /* NULL-router contracts */
    CONTRACT(rb_route_push(NULL, 0, 0, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_push_burst(NULL, 0, 0, &v, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull(NULL, 0, &from, &v) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull_burst(NULL, 0, &from, &v, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_batch_size(NULL, 0, 0) == 0);
    rb_router_destroy(NULL);

    /* Zero dimensions are rejected before any allocation */
    CONTRACT(rb_router_create(0, 1, 8, MAX_ALLOC) == NULL);
    CONTRACT(rb_router_create(1, 0, 8, MAX_ALLOC) == NULL);

    /* Not-a-power-of-two cells: the first lane constructor rejects */
    size_t np = raw.phase_len % 65536;
    if (np < 3)
        np = 3;
    while (0 == (np & (np - 1)))
        np += 3;
    CONTRACT(rb_router_create(1, 1, np, MAX_ALLOC) == NULL);
    CONTRACT(rb_router_create(2, 2, 0, MAX_ALLOC) == NULL);

    /* Per-lane max_alloc_size boundary: limit = size-1 rejects, = size works */
    uint32_t bp = raw.num_messages % 10 + 1;
    size_t need = lane_total(bp);
    rb_router_t *b;

    CONTRACT(rb_router_create(2, 1, (size_t)1 << bp, need - 1) == NULL);
    b = rb_router_create(2, 1, (size_t)1 << bp, need);
    CONTRACT(NULL != b);

    /* Index/argument contracts on a live router */
    CONTRACT(rb_route_push(b, 2, 0, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_push(b, 0, 1, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_push_burst(b, 0, 0, NULL, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_push_burst(b, 2, 0, &v, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_push_burst(b, 0, 1, &v, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull_burst(b, 0, NULL, &v, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull(b, 1, &from, &v) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull(b, 0, NULL, &v) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull(b, 0, &from, NULL) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull_burst(b, 0, &from, NULL, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_pull_burst(b, 1, &from, &v, 1) == RB_PARAM_ERROR);
    CONTRACT(rb_route_batch_size(b, 2, 0) == 0);
    CONTRACT(rb_route_batch_size(b, 0, 1) == 0);
    CONTRACT(rb_route_batch_size(b, 0, 0) >= 1);
    CONTRACT(rb_route_pull(b, 0, &from, &v) == RB_EMPTY);
    CONTRACT(rb_route_pull_burst(b, 0, &from, &v, 1) == 0);
    /* Oversized n exercises the INT32_MAX clamp; the router is empty, so
     * nothing is ever written through the one-element buffers */
    CONTRACT(rb_route_pull_burst(b, 0, &from, &v,
                                 (size_t)INT32_MAX + 2) == 0);
    rb_router_destroy(b);

    /* Allocator fault injection: fail the k-th allocation of a 2x2 create.
     * Allocation order: router struct, lane array, cons array, then 4 lanes
     * (each one aligned_alloc) - k in 1..7 drives every unwind path. */
    fail_countdown = raw.fail_alloc % 7 + 1;
    CONTRACT(rb_router_create(2, 2, 8, MAX_ALLOC) == NULL);
    fail_countdown = 0;
}

/* Deterministic route-phase: single-threaded walk of every rb_route_*
 * path class that the concurrent sessions reach only probabilistically
 * (or not at all).  Each CONTRACT is route-forcing: it is satisfiable only
 * via the specific CFG route named in the comment, so a passing run is a
 * reachability proof and a routing regression becomes an AFL crash.
 * Mechanically verified in both build variants.  Runs every iteration. */
static int64_t rp_seq;
static int64_t rp_buf[64];
static uint32_t rp_fr[64];

static void rp_push1(rb_router_t *r, uint32_t x, int n)
{
    for (int i = 0; i < n; i++)
        CONTRACT(rb_route_push(r, x, 0, rp_seq++) == RB_OK);
}

static void rp_pull_expect(rb_router_t *r, uint32_t want_from, int n)
{
    for (int i = 0; i < n; i++) {
        int64_t v;
        uint32_t f;

        CONTRACT(rb_route_pull(r, 0, &f, &v) == RB_OK);
        CONTRACT(f == want_from);
    }
}

static void route_phase(void)
{
    int64_t v;
    uint32_t f;

    /* ---- Phase P: push / push_burst / batch_size, deterministic ---- */
    rb_router_t *dp = rb_router_create(3, 1, 16, (size_t)1 << 20);

    CONTRACT(dp != NULL);

    int cap = 0, rc;

    while ((rc = rb_route_push(dp, 0, 0, rp_seq++)) == RB_OK)
        cap++;
    CONTRACT(rc == RB_FULL);                       /* push -> RB_FULL      */
    CONTRACT(cap >= 14 && cap <= 16);              /* line 14 / idx 16     */
    CONTRACT(rb_route_push_burst(dp, 0, 0, rp_buf, 3) == 0); /* full -> 0  */
    CONTRACT(rb_route_batch_size(dp, 0, 0) >= 1);  /* batch_size, full     */
    CONTRACT(rb_route_batch_size(dp, 2, 0) >= 1);  /* batch_size, empty    */
    rp_pull_expect(dp, 0, 7);     /* drain one whole line: 7 slots free    */
    CONTRACT(rb_route_push_burst(dp, 0, 0, rp_buf, 9) == 7); /* 0 < k < n  */
    rb_router_destroy(dp);

    /* ---- Phase A: rb_route_pull, n = 1 (every advance is a wrap) ---- */
    rb_router_t *da = rb_router_create(1, 1, 16, (size_t)1 << 20);

    CONTRACT(da != NULL);
    rp_push1(da, 0, 9);
    rp_pull_expect(da, 0, 7);                      /* run -> 7, hits at i=0 */
    CONTRACT(rb_route_pull(da, 0, &f, &v) == RB_OK && f == 0);
                                    /* skip at i=0, hit at i == n == 1     */
    rp_pull_expect(da, 0, 1);                      /* 9th msg, run back low */
    CONTRACT(rb_route_pull(da, 0, &f, &v) == RB_EMPTY);
                                    /* no skip, entry probed twice         */
    rb_router_destroy(da);

    /* ---- Phase B: rb_route_pull, n = 3 ---- */
    rb_router_t *db = rb_router_create(3, 1, 16, (size_t)1 << 20);

    CONTRACT(db != NULL);

    while (rb_route_push(db, 0, 0, rp_seq++) == RB_OK)
        ;                                          /* fill lane 0 (14|16)  */
    rp_pull_expect(db, 0, 7);                      /* run -> 7             */
    CONTRACT(rb_route_pull(db, 0, &f, &v) == RB_OK && f == 0);
                     /* skip, E@1, E@2 (wrap), hit entry at i == n == 3    */
    rp_pull_expect(db, 0, 6);                      /* run -> 7 again       */
    rp_push1(db, 1, 1);
    CONTRACT(rb_route_pull(db, 0, &f, &v) == RB_OK && f == 1);
                                    /* skip at i=0, hit next lane at i=1   */
    /* cursor=1, run=1; lane0 holds capb-14 (0 or 2), lanes 1,2 empty */
    rp_push1(db, 0, 2);                            /* lane0 non-empty      */
    CONTRACT(rb_route_pull(db, 0, &f, &v) == RB_OK && f == 0);
                            /* E@1, E@2 (wrap mid-scan), hit after k=2 E   */
    while ((rc = rb_route_pull(db, 0, &f, &v)) == RB_OK)
        CONTRACT(f == 0);                          /* drain the rest       */
    CONTRACT(rc == RB_EMPTY);       /* full circle, no skip                */
    /* empty scan did n+1 = 4 advances: cursor = (0 + 4) % 3 = 1, run = 0 */
    rp_push1(db, 1, 7);                            /* exactly BMAX         */
    rp_pull_expect(db, 1, 7);                      /* run -> 7, lane1 empty */
    CONTRACT(rb_route_pull(db, 0, &f, &v) == RB_EMPTY);
                            /* skip at i=0 THEN full empty circle          */
    rb_router_destroy(db);

    /* ---- Phase C: rb_route_pull_burst, n = 3 ---- */
    rb_router_t *dc = rb_router_create(3, 1, 16, (size_t)1 << 20);

    CONTRACT(dc != NULL);
    rp_push1(dc, 0, 1);
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 0) == 0);
                            /* n == 0: zero-iteration loop, data present   */
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 8) == 1 &&
             rp_fr[0] == 0);
                            /* proves n==0 moved nothing; C E E exhaustion */
    /* cursor = 0+3 = 0 */
    rp_push1(dc, 0, 5);
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 3) == 3);
    CONTRACT(rp_fr[0] == 0 && rp_fr[2] == 0);
                            /* got == n early-break on the FIRST lane      */
    /* cursor advanced past the filling lane -> 1; lane0 keeps 2 */
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 8) == 2 &&
             rp_fr[0] == 0);
                            /* E-prefix: E@1, E@2 (wrap), C@0; exhaustion  */
    /* cursor = 1+3 = 1 */
    rp_push1(dc, 1, 2);
    rp_push1(dc, 0, 3);
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 8) == 5);
    CONTRACT(rp_fr[0] == 1 && rp_fr[1] == 1 && rp_fr[2] == 0 &&
             rp_fr[4] == 0);
                            /* C E C: empty lane between two contributors  */
    /* cursor = 1 */
    rp_push1(dc, 1, 2);
    rp_push1(dc, 2, 4);
    rp_push1(dc, 0, 5);
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 6) == 6);
    CONTRACT(rp_fr[0] == 1 && rp_fr[2] == 2 && rp_fr[5] == 2);
                            /* exact fill at MIDDLE lane, early-break;
                               lane0 (5 msgs) never probed                 */
    /* cursor = 1+2 = 0 */
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 8) == 5 &&
             rp_fr[0] == 0);
                            /* C E E, partial, wrap                        */
    /* cursor = 0 */
    rp_push1(dc, 0, 1);
    rp_push1(dc, 1, 1);
    rp_push1(dc, 2, 2);
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 4) == 4);
    CONTRACT(rp_fr[0] == 0 && rp_fr[1] == 1 && rp_fr[2] == 2 &&
             rp_fr[3] == 2);
                            /* exact fill by the LAST lane, exit i==nprod  */
    /* cursor = 0 */
    rp_push1(dc, 0, 3);
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf,
                                 (size_t)INT32_MAX + 2) == 3);
                            /* INT32_MAX clamp taken WITH data present     */
    CONTRACT(rb_route_pull_burst(dc, 0, rp_fr, rp_buf, 8) == 0);
                            /* full scan, nothing found                    */
    rb_router_destroy(dc);
}

/* Persistent worker: parks on the spin barrier between sessions */
static void *worker_fn(void *arg)
{
    int id = (int)(intptr_t)arg;   /* 0..2 producers, 3..5 consumers */
    uint32_t last = 0;

    for (;;) {
        while (atomic_load_explicit(&go_seq, memory_order_acquire) == last)
            sched_yield();
        last++;

        if (quit)
            break;

        if (id < MAXP) {
            if ((uint32_t)id < in.nprod)
                produce((uint32_t)id);
        } else {
            if ((uint32_t)(id - MAXP) < in.ncons)
                consume((uint32_t)(id - MAXP));
        }

        atomic_fetch_add_explicit(&done_cnt, 1, memory_order_release);
    }
    return NULL;
}

int main(void)
{
    pthread_t th[MAXP + MAXC];

#ifdef __AFL_HAVE_MANUAL_CONTROL
    __AFL_INIT();
#endif

    /* Workers MUST be created after __AFL_INIT(): the forkserver's fork()
     * clones only the calling thread. */
    for (int i = 0; i < MAXP + MAXC; i++)
        if (pthread_create(&th[i], NULL, worker_fn, (void *)(intptr_t)i) != 0) {
            fprintf(stderr, "pthread_create failed\n");
            abort();
        }

    unsigned char *buf = __AFL_FUZZ_TESTCASE_BUF;

    while (__AFL_LOOP(10000)) {
        if ((size_t)__AFL_FUZZ_TESTCASE_LEN < sizeof(afl_input_t))
            continue;
        memcpy(&raw, buf, sizeof(raw));
        in = raw;

        in.num_messages = in.num_messages % 513;       /* 0 is a scenario */
        in.cells_pow2 = in.cells_pow2 % 10 + 1;        /* 2 .. 1024 cells */
        in.spin_limit = in.spin_limit % 1024 + 1;
        use_bsz = (in.start_order >> 1) & 7;
        in.start_order &= 1;
        in.nprod = in.nprod % MAXP + 1;
        in.ncons = in.ncons % MAXC + 1;
        in.phase_len = in.phase_len % 256 + 1;
        for (int i = 0; i < MAXP; i++) {
            for (int p = 0; p < 4; p++)
                in.p_delay[i][p] &= 31;
            in.p_burst[i] = in.p_burst[i] & 1 ? in.p_burst[i] % 32 + 1 : 0;
        }
        for (int i = 0; i < MAXC; i++) {
            for (int p = 0; p < 4; p++)
                in.c_delay[i][p] &= 31;
            in.c_burst[i] = in.c_burst[i] & 1 ? in.c_burst[i] % 32 + 1 : 0;
        }

        contract_phase();
        route_phase();

        rt = rb_router_create(in.nprod, in.ncons, (size_t)1 << in.cells_pow2,
                              MAX_ALLOC);
        if (NULL == rt) {
            fprintf(stderr, "create failed, pow2 %u\n", in.cells_pow2);
            abort();
        }

        memset(sent_cnt, 0, sizeof(sent_cnt));
        memset(rcvd_cnt, 0, sizeof(rcvd_cnt));

        /* Run the session on the persistent workers */
        atomic_store_explicit(&done_cnt, 0, memory_order_relaxed);
        atomic_fetch_add_explicit(&go_seq, 1, memory_order_release);
        while (atomic_load_explicit(&done_cnt, memory_order_acquire)
               != MAXP + MAXC)
            sched_yield();

        for (uint32_t x = 0; x < in.nprod; x++)
            if (sent_cnt[x] != (uint64_t)in.num_messages * in.ncons)
                abort();
        for (uint32_t y = 0; y < in.ncons; y++)
            if (rcvd_cnt[y] != (uint64_t)in.num_messages * in.nprod)
                abort();

        /* The session consumed everything: every column must be empty */
        for (uint32_t y = 0; y < in.ncons; y++) {
            uint32_t from;
            int64_t v;

            if (rb_route_pull(rt, y, &from, &v) != RB_EMPTY)
                abort();
            if (rb_route_pull_burst(rt, y, &from, &v, 1) != 0)
                abort();
        }

        rb_router_destroy(rt);
    }

    quit = 1;
    atomic_fetch_add_explicit(&go_seq, 1, memory_order_release);
    for (int i = 0; i < MAXP + MAXC; i++)
        if (pthread_join(th[i], NULL) != 0)
            perror("pthread_join");
    return EXIT_SUCCESS;
}
