/* Router functional test: creation/argument contracts, routing with
 * per-pair FIFO on both pull APIs, exact BMAX fairness sequence, cross-call
 * round-robin (starvation regression), variant-aware capacity + lane
 * independence, create/destroy leak loop, and a concurrent 2x2 session
 * mixing single and burst APIs.  argv[1] (optional) = messages per pair in
 * the concurrent phase, default 200000.
 * Works in both build variants (line format and -DRB_INT_INDEXED). */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sched.h>
#include "ring_router.h"

#define CHECK(cond) do {                                                   \
    if (!(cond)) {                                                         \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        exit(EXIT_FAILURE);                                                \
    }                                                                      \
} while (0)

static long K = 200000;      /* messages per (producer, consumer) pair */
static rb_router_t *rt;

static void *prod_single(void *arg)
{
    uint32_t x = (uint32_t)(uintptr_t)arg;

    for (int64_t s = 0; s < K; s++)
        for (uint32_t y = 0; y < 2; y++) {
            int spins = 0;

            while (rb_route_push(rt, x, y, s) != RB_OK)
                if (0 == (++spins & 1023))
                    sched_yield();
        }
    return NULL;
}

static void *prod_burst(void *arg)
{
    uint32_t x = (uint32_t)(uintptr_t)arg;
    int64_t buf[2][16];
    uint32_t fill[2] = { 0, 0 };

    for (int64_t s = 0; s < K; s++)
        for (uint32_t y = 0; y < 2; y++) {
            buf[y][fill[y]] = s;
            if (16 == ++fill[y]) {
                uint32_t done = 0;
                int spins = 0;

                while (done < 16) {
                    int k = rb_route_push_burst(rt, x, y, buf[y] + done,
                                                16 - done);
                    CHECK(k >= 0);
                    done += (uint32_t)k;
                    if (done < 16 && 0 == (++spins & 1023))
                        sched_yield();
                }
                fill[y] = 0;
            }
        }
    for (uint32_t y = 0; y < 2; y++) {   /* final partial flush */
        uint32_t done = 0;

        while (done < fill[y]) {
            int k = rb_route_push_burst(rt, x, y, buf[y] + done,
                                        fill[y] - done);
            CHECK(k >= 0);
            done += (uint32_t)k;
            if (done < fill[y])
                sched_yield();
        }
    }
    return NULL;
}

static void *cons_single(void *arg)
{
    uint32_t y = (uint32_t)(uintptr_t)arg;
    int64_t expect[2] = { 0, 0 };
    long got = 0;
    int spins = 0;

    while (got < 2 * K) {
        uint32_t from;
        int64_t v;
        int rc = rb_route_pull(rt, y, &from, &v);

        if (RB_OK == rc) {
            CHECK(from < 2);
            CHECK(v == expect[from]);
            expect[from]++;
            got++;
        } else {
            CHECK(RB_EMPTY == rc);
            if (0 == (++spins & 1023))
                sched_yield();
        }
    }
    CHECK(expect[0] == K && expect[1] == K);
    return NULL;
}

static void *cons_burst(void *arg)
{
    uint32_t y = (uint32_t)(uintptr_t)arg;
    int64_t expect[2] = { 0, 0 };
    long got = 0;
    int spins = 0;

    while (got < 2 * K) {
        uint32_t from[32];
        int64_t v[32];
        int k = rb_route_pull_burst(rt, y, from, v, 32);

        CHECK(k >= 0);
        for (int j = 0; j < k; j++) {
            CHECK(from[j] < 2);
            CHECK(v[j] == expect[from[j]]);
            expect[from[j]]++;
        }
        got += k;
        if (0 == k && 0 == (++spins & 1023))
            sched_yield();
    }
    CHECK(expect[0] == K && expect[1] == K);
    return NULL;
}

int main(int argc, char **argv)
{
    uint32_t from;
    int64_t v;

    if (argc > 1) {
        K = atol(argv[1]);
        if (K <= 0)
            K = 200000;
    }

    /* creation contracts */
    CHECK(rb_router_create(0, 1, 16, 1 << 20) == NULL);
    CHECK(rb_router_create(1, 0, 16, 1 << 20) == NULL);
    CHECK(rb_router_create(2, 2, 24, 1 << 20) == NULL);  /* not a power of 2 */
    CHECK(rb_router_create(2, 2, 0, 1 << 20) == NULL);
    CHECK(rb_router_create(1, 1, 1 << 10, 100) == NULL); /* alloc limit */
    rb_router_destroy(NULL);                             /* must be a no-op */

    rb_router_t *r = rb_router_create(2, 2, 16, 1 << 20);

    CHECK(r != NULL);

    /* argument contracts, every sub-condition separately */
    CHECK(rb_route_push(NULL, 0, 0, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_push(r, 2, 0, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_push(r, 0, 2, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_push_burst(NULL, 0, 0, &v, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_push_burst(r, 2, 0, &v, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_push_burst(r, 0, 2, &v, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_push_burst(r, 0, 0, NULL, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_pull(NULL, 0, &from, &v) == RB_PARAM_ERROR);
    CHECK(rb_route_pull(r, 2, &from, &v) == RB_PARAM_ERROR);
    CHECK(rb_route_pull(r, 0, NULL, &v) == RB_PARAM_ERROR);
    CHECK(rb_route_pull(r, 0, &from, NULL) == RB_PARAM_ERROR);
    CHECK(rb_route_pull_burst(NULL, 0, &from, &v, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_pull_burst(r, 2, &from, &v, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_pull_burst(r, 0, NULL, &v, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_pull_burst(r, 0, &from, NULL, 1) == RB_PARAM_ERROR);
    CHECK(rb_route_batch_size(NULL, 0, 0) == 0);
    CHECK(rb_route_batch_size(r, 2, 0) == 0);
    CHECK(rb_route_batch_size(r, 0, 2) == 0);
    CHECK(rb_route_batch_size(r, 0, 0) >= 1);

    /* empty columns; oversized n exercises the INT32_MAX clamp (empty
     * router: nothing is written through the one-element buffers) */
    CHECK(rb_route_pull(r, 0, &from, &v) == RB_EMPTY);
    CHECK(rb_route_pull_burst(r, 0, &from, &v, 1) == 0);
    CHECK(rb_route_pull_burst(r, 0, &from, &v, (size_t)INT32_MAX + 2) == 0);
    CHECK(rb_route_push_burst(r, 0, 0, &v, 0) == 0);

    /* routing + per-pair FIFO: 3 messages into each of the 4 lanes */
    for (uint32_t x = 0; x < 2; x++)
        for (uint32_t y = 0; y < 2; y++)
            for (int64_t s = 0; s < 3; s++)
                CHECK(rb_route_push(r, x, y, 100 * x + 10 * y + s) == RB_OK);

    /* column 0 via single pulls: per-producer order and correct `from` */
    int64_t next[2] = { 0, 0 };

    for (int i = 0; i < 6; i++) {
        CHECK(rb_route_pull(r, 0, &from, &v) == RB_OK);
        CHECK(from < 2);
        CHECK(v == 100 * from + next[from]);
        next[from]++;
    }
    CHECK(next[0] == 3 && next[1] == 3);
    CHECK(rb_route_pull(r, 0, &from, &v) == RB_EMPTY);

    /* column 1 via burst */
    uint32_t bfrom[8];
    int64_t bv[8];
    int got = 0;

    next[0] = next[1] = 0;
    while (got < 6) {
        int k = rb_route_pull_burst(r, 1, bfrom + got, bv + got, 8 - got);

        CHECK(k > 0);
        got += k;
    }
    for (int i = 0; i < 6; i++) {
        CHECK(bfrom[i] < 2);
        CHECK(bv[i] == 100 * bfrom[i] + 10 + next[bfrom[i]]);
        next[bfrom[i]]++;
    }
    CHECK(rb_route_pull_burst(r, 1, bfrom, bv, 8) == 0);
    rb_router_destroy(r);

    /* BMAX fairness: 10 in lane (0,0), 1 in lane (1,0); the scan yields
     * exactly BMAX from producer 0, then producer 1, then the rest of 0.
     * Fresh router: the exact sequence needs a virgin scan cursor. */
    rb_router_t *r2 = rb_router_create(2, 1, 16, 1 << 20);

    CHECK(r2 != NULL);
    for (int64_t s = 0; s < 10; s++)
        CHECK(rb_route_push(r2, 0, 0, s) == RB_OK);
    CHECK(rb_route_push(r2, 1, 0, 42) == RB_OK);
    for (int i = 0; i < RB_ROUTER_BMAX; i++) {
        CHECK(rb_route_pull(r2, 0, &from, &v) == RB_OK);
        CHECK(from == 0 && v == i);
    }
    CHECK(rb_route_pull(r2, 0, &from, &v) == RB_OK);
    CHECK(from == 1 && v == 42);
    for (int i = RB_ROUTER_BMAX; i < 10; i++) {
        CHECK(rb_route_pull(r2, 0, &from, &v) == RB_OK);
        CHECK(from == 0 && v == i);
    }
    CHECK(rb_route_pull(r2, 0, &from, &v) == RB_EMPTY);
    rb_router_destroy(r2);

    /* full lane on fresh rings: usable 16-cell capacity is 14 in the line
     * format, 16 with -DRB_INT_INDEXED; sibling lane unaffected; then the
     * cross-call round-robin regression: a lane that fills the burst buffer
     * must NOT keep the cursor (starvation fix) */
#ifdef RB_INT_INDEXED
#define LANE16_CAP 16
#else
#define LANE16_CAP 14
#endif
    rb_router_t *r3 = rb_router_create(2, 1, 16, 1 << 20);
    int64_t arr[20];

    CHECK(r3 != NULL);
    for (int i = 0; i < 20; i++)
        arr[i] = i;
    CHECK(rb_route_push_burst(r3, 0, 0, arr, 20) == LANE16_CAP);
    CHECK(rb_route_push(r3, 0, 0, 0) == RB_FULL);
    CHECK(rb_route_push(r3, 1, 0, 7) == RB_OK);

    uint32_t rfrom[7];
    int64_t rv[7];

    CHECK(rb_route_pull_burst(r3, 0, rfrom, rv, 7) == 7);
    for (int i = 0; i < 7; i++)
        CHECK(rfrom[i] == 0 && rv[i] == i);
    CHECK(rb_route_pull_burst(r3, 0, rfrom, rv, 7) == 7);
    CHECK(rfrom[0] == 1 && rv[0] == 7);      /* producer 1 served first */
    for (int i = 1; i < 7; i++)
        CHECK(rfrom[i] == 0 && rv[i] == 7 + (i - 1));
    rb_router_destroy(r3);

    /* create/destroy loop: leaks surface under ASan/valgrind */
    for (int i = 0; i < 32; i++) {
        rb_router_t *t = rb_router_create(3, 3, 64, 1 << 20);

        CHECK(t != NULL);
        CHECK(rb_route_push(t, 2, 2, 1) == RB_OK);
        rb_router_destroy(t);
    }

    printf("PASS: contracts, routing, per-pair FIFO, BMAX, RR regression, "
           "capacity, leak loop\n");

    /* concurrent 2x2: producer 0 single, producer 1 burst; consumer 0
     * single, consumer 1 burst - all four data-path APIs under load */
    rt = rb_router_create(2, 2, 1024, 1 << 20);
    CHECK(rt != NULL);

    pthread_t p0, p1, c0, c1;

    CHECK(0 == pthread_create(&p0, NULL, prod_single, (void *)(uintptr_t)0));
    CHECK(0 == pthread_create(&p1, NULL, prod_burst, (void *)(uintptr_t)1));
    CHECK(0 == pthread_create(&c0, NULL, cons_single, (void *)(uintptr_t)0));
    CHECK(0 == pthread_create(&c1, NULL, cons_burst, (void *)(uintptr_t)1));
    CHECK(0 == pthread_join(p0, NULL));
    CHECK(0 == pthread_join(p1, NULL));
    CHECK(0 == pthread_join(c0, NULL));
    CHECK(0 == pthread_join(c1, NULL));

    CHECK(rb_route_pull(rt, 0, &from, &v) == RB_EMPTY);
    CHECK(rb_route_pull(rt, 1, &from, &v) == RB_EMPTY);
    rb_router_destroy(rt);

    printf("PASS: concurrent 2x2, %ld msgs per pair, mixed APIs\n", K);
    return EXIT_SUCCESS;
}
