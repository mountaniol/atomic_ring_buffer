/* Router race harness for ThreadSanitizer: three concurrent 2x2 sessions
 * on fresh routers - all-single APIs, all-burst APIs, mixed - each with
 * per-pair FIFO verification.  argv[1] (optional) = messages per pair,
 * default 100000.  Works in both build variants. */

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

static long K = 100000;
static rb_router_t *rt;

/* arg encodes index | (burst_flag << 8) */
static void *prod_fn(void *arg)
{
    uint32_t x = (uint32_t)(uintptr_t)arg & 0xFF;
    int burst = (int)((uintptr_t)arg >> 8);

    if (burst) {
        int64_t buf[2][16];
        uint32_t fill[2] = { 0, 0 };

        for (int64_t s = 0; s < K; s++)
            for (uint32_t y = 0; y < 2; y++) {
                buf[y][fill[y]] = s;
                if (16 == ++fill[y]) {
                    uint32_t done = 0;

                    while (done < 16) {
                        int k = rb_route_push_burst(rt, x, y, buf[y] + done,
                                                    16 - done);
                        CHECK(k >= 0);
                        done += (uint32_t)k;
                        if (done < 16)
                            sched_yield();
                    }
                    fill[y] = 0;
                }
            }
        for (uint32_t y = 0; y < 2; y++) {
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
    } else {
        for (int64_t s = 0; s < K; s++)
            for (uint32_t y = 0; y < 2; y++)
                while (rb_route_push(rt, x, y, s) != RB_OK)
                    sched_yield();
    }
    return NULL;
}

static void *cons_fn(void *arg)
{
    uint32_t y = (uint32_t)(uintptr_t)arg & 0xFF;
    int burst = (int)((uintptr_t)arg >> 8);
    int64_t expect[2] = { 0, 0 };
    long got = 0;

    while (got < 2 * K) {
        uint32_t from[32];
        int64_t v[32];
        int k;

        if (burst) {
            k = rb_route_pull_burst(rt, y, from, v, 32);
            CHECK(k >= 0);
        } else {
            int rc = rb_route_pull(rt, y, from, v);

            CHECK(RB_OK == rc || RB_EMPTY == rc);
            k = (RB_OK == rc) ? 1 : 0;
        }
        for (int j = 0; j < k; j++) {
            CHECK(from[j] < 2);
            CHECK(v[j] == expect[from[j]]);
            expect[from[j]]++;
        }
        got += k;
        if (0 == k)
            sched_yield();
    }
    CHECK(expect[0] == K && expect[1] == K);
    return NULL;
}

static void session(int pburst0, int pburst1, int cburst0, int cburst1)
{
    uint32_t from;
    int64_t v;
    pthread_t p0, p1, c0, c1;

    rt = rb_router_create(2, 2, 256, 1 << 20);
    CHECK(rt != NULL);

    CHECK(0 == pthread_create(&p0, NULL, prod_fn,
                              (void *)(uintptr_t)(0 | pburst0 << 8)));
    CHECK(0 == pthread_create(&p1, NULL, prod_fn,
                              (void *)(uintptr_t)(1 | pburst1 << 8)));
    CHECK(0 == pthread_create(&c0, NULL, cons_fn,
                              (void *)(uintptr_t)(0 | cburst0 << 8)));
    CHECK(0 == pthread_create(&c1, NULL, cons_fn,
                              (void *)(uintptr_t)(1 | cburst1 << 8)));
    CHECK(0 == pthread_join(p0, NULL));
    CHECK(0 == pthread_join(p1, NULL));
    CHECK(0 == pthread_join(c0, NULL));
    CHECK(0 == pthread_join(c1, NULL));

    CHECK(rb_route_pull(rt, 0, &from, &v) == RB_EMPTY);
    CHECK(rb_route_pull(rt, 1, &from, &v) == RB_EMPTY);
    rb_router_destroy(rt);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        K = atol(argv[1]);
        if (K <= 0)
            K = 100000;
    }

    session(0, 0, 0, 0);
    printf("PASS: all-single session\n");
    session(1, 1, 1, 1);
    printf("PASS: all-burst session\n");
    session(0, 1, 1, 0);
    printf("PASS: mixed session\n");
    return EXIT_SUCCESS;
}
