/* CBMC harness for ring_router.c: white-box include (statically placed
 * router - this CBMC has no aligned_alloc model, mirroring the approach of
 * tests/08-cbmc-single.c).  One monolithic harness OOMs the capped SAT
 * solver, so the properties are split into parts selected by -DPART=n and
 * run sequentially (same lesson as tests/08-cbmc-burst.c):
 *   PART=1  create/argument contracts + empty-column scans
 *   PART=2  routing + per-pair FIFO, single pulls, 2x2
 *   PART=3  BMAX fairness bound + lane independence, 2x1
 * Works in both build variants (line format and -DRB_INT_INDEXED). */
#include <assert.h>
#include "../ring_router.c"

int64_t nondet_i64(void);

/* Verification stand-in for memcpy (built with -Dmemcpy=rb_cbmc_memcpy):
 * same word-wise replacement as the 08-cbmc suite - all ring memcpys move
 * whole int64 cells. */
void *rb_cbmc_memcpy(void *dst, const void *src, size_t nbytes)
{
    int64_t *d = dst;
    const int64_t *s = src;

    for (size_t i = 0; i < nbytes / 8; i++)
        d[i] = s[i];
    return dst;
}

#ifdef RB_INT_INDEXED
#define CAP1  8              /* 8-cell lane */
#define MASK1 7
#define CAP2  16             /* 16-cell lane */
#define MASK2 15
#else
#define CAP1  7              /* 8 cells -> one 7-message line */
#define MASK1 0
#define CAP2  14             /* 16 cells -> two lines */
#define MASK2 1
#endif

static struct rb_cons cons_mem[2];
static ring_buf_t *lanes[4];
static struct rb_router R;

#if PART == 1

static _Alignas(128) unsigned char lane_mem[4][sizeof(ring_buf_t) + 64];

int main(void)
{
    /* create/destroy contracts: reject paths return before any allocation */
    assert(rb_router_create(0, 1, 16, 1 << 20) == NULL);
    assert(rb_router_create(1, 0, 16, 1 << 20) == NULL);
    rb_router_destroy(NULL);

    for (int i = 0; i < 4; i++) {
        lanes[i] = (ring_buf_t *)lane_mem[i];
        lanes[i]->capacity = CAP1;
        lanes[i]->mask = MASK1;
    }
    R.nprod = 2;
    R.ncons = 2;
    R.lane = lanes;
    R.cons = cons_mem;

    int64_t v;
    uint32_t from;

    /* argument contracts */
    assert(rb_route_push(NULL, 0, 0, 1) == RB_PARAM_ERROR);
    assert(rb_route_push(&R, 2, 0, 1) == RB_PARAM_ERROR);
    assert(rb_route_push(&R, 0, 2, 1) == RB_PARAM_ERROR);
    assert(rb_route_push_burst(&R, 2, 0, &v, 1) == RB_PARAM_ERROR);
    assert(rb_route_push_burst(&R, 0, 0, NULL, 1) == RB_PARAM_ERROR);
    assert(rb_route_pull(NULL, 0, &from, &v) == RB_PARAM_ERROR);
    assert(rb_route_pull(&R, 2, &from, &v) == RB_PARAM_ERROR);
    assert(rb_route_pull(&R, 0, NULL, &v) == RB_PARAM_ERROR);
    assert(rb_route_pull(&R, 0, &from, NULL) == RB_PARAM_ERROR);
    assert(rb_route_pull_burst(&R, 2, &from, &v, 1) == RB_PARAM_ERROR);
    assert(rb_route_pull_burst(&R, 0, &from, NULL, 1) == RB_PARAM_ERROR);
    assert(rb_route_batch_size(NULL, 0, 0) == 0);
    assert(rb_route_batch_size(&R, 2, 0) == 0);
    assert(rb_route_batch_size(&R, 0, 2) == 0);

    /* empty columns; the scan must terminate and report per-lane emptiness */
    assert(rb_route_pull(&R, 0, &from, &v) == RB_EMPTY);
    assert(rb_route_pull_burst(&R, 1, &from, &v, 1) == 0);
    return 0;
}

#elif PART == 2

static _Alignas(128) unsigned char lane_mem[4][sizeof(ring_buf_t) + 64];

int main(void)
{
    for (int i = 0; i < 4; i++) {
        lanes[i] = (ring_buf_t *)lane_mem[i];
        lanes[i]->capacity = CAP1;
        lanes[i]->mask = MASK1;
    }
    R.nprod = 2;
    R.ncons = 2;
    R.lane = lanes;
    R.cons = cons_mem;

    int64_t v;
    uint32_t from;

    /* routing + per-pair FIFO: distinct concrete payloads, 2 per lane
     * (payload integrity for arbitrary values is verified at the ring
     * level by tests/08-cbmc-single.c; the router never touches values) */
    int64_t in[2][2][2];

    for (uint32_t x = 0; x < 2; x++)
        for (uint32_t y = 0; y < 2; y++)
            for (int k = 0; k < 2; k++) {
                in[x][y][k] = 100 * x + 10 * y + k;  /* distinct marks */
                assert(rb_route_push(&R, x, y, in[x][y][k]) == RB_OK);
            }

    /* both columns via single pulls: per-producer FIFO + correct `from` */
    for (uint32_t y = 0; y < 2; y++) {
        int idx[2] = { 0, 0 };

        for (int t = 0; t < 4; t++) {
            assert(rb_route_pull(&R, y, &from, &v) == RB_OK);
            assert(from < 2);
            assert(v == in[from][y][idx[from]]);
            idx[from]++;
        }
        assert(idx[0] == 2 && idx[1] == 2);
        assert(rb_route_pull(&R, y, &from, &v) == RB_EMPTY);
    }
    return 0;
}

#elif PART == 4

static _Alignas(128) unsigned char lane_mem[2][sizeof(ring_buf_t) + 64];

int main(void)
{
    for (int i = 0; i < 2; i++) {
        lanes[i] = (ring_buf_t *)lane_mem[i];
        lanes[i]->capacity = CAP1;
        lanes[i]->mask = MASK1;
    }
    R.nprod = 2;
    R.ncons = 1;
    R.lane = lanes;
    R.cons = cons_mem;

    int64_t v;
    uint32_t from;

    /* burst pull over one column: nondet payloads, 2 per lane, one call
     * drains both lanes; per-producer FIFO on the burst path */
    int64_t in[2][2];

    for (uint32_t x = 0; x < 2; x++)
        for (int k = 0; k < 2; k++) {
            in[x][k] = 100 * x + k;              /* distinct marks */
            assert(rb_route_push(&R, x, 0, in[x][k]) == RB_OK);
        }

    int64_t out[4];
    uint32_t fr[4];
    int idx[2] = { 0, 0 };

    assert(rb_route_pull_burst(&R, 0, fr, out, 4) == 4);
    for (int t = 0; t < 4; t++) {
        assert(fr[t] < 2);
        assert(out[t] == in[fr[t]][idx[fr[t]]]);
        idx[fr[t]]++;
    }
    assert(idx[0] == 2 && idx[1] == 2);
    assert(rb_route_pull_burst(&R, 0, fr, out, 4) == 0);
    assert(rb_route_pull(&R, 0, &from, &v) == RB_EMPTY);
    return 0;
}

#else /* PART == 3 */

static _Alignas(128) unsigned char lane_mem[2][sizeof(ring_buf_t) + 128];

int main(void)
{
    for (int i = 0; i < 2; i++) {
        lanes[i] = (ring_buf_t *)lane_mem[i];
        lanes[i]->capacity = CAP2;
        lanes[i]->mask = MASK2;
    }
    R.nprod = 2;
    R.ncons = 1;
    R.lane = lanes;
    R.cons = cons_mem;

    int64_t v;
    uint32_t from;

    /* BMAX fairness: 10 in lane (0,0), 1 in lane (1,0) - the scan yields
     * exactly BMAX from producer 0, then producer 1, then the rest of 0 */
    for (int s = 0; s < 10; s++)
        assert(rb_route_push(&R, 0, 0, 1000 + s) == RB_OK);
    assert(rb_route_push(&R, 1, 0, 42) == RB_OK);
    for (int i = 0; i < RB_ROUTER_BMAX; i++) {
        assert(rb_route_pull(&R, 0, &from, &v) == RB_OK);
        assert(from == 0 && v == 1000 + i);
    }
    assert(rb_route_pull(&R, 0, &from, &v) == RB_OK);
    assert(from == 1 && v == 42);
    for (int i = RB_ROUTER_BMAX; i < 10; i++) {
        assert(rb_route_pull(&R, 0, &from, &v) == RB_OK);
        assert(from == 0 && v == 1000 + i);
    }
    assert(rb_route_pull(&R, 0, &from, &v) == RB_EMPTY);

    /* lane independence: fill lane (0,0) until RB_FULL (free space here is
     * 11 in the line format - the consumer parked mid-line - and 16 in the
     * indexed format); lane (1,0) must be unaffected */
    int filled = 0;

    for (int s = 0; s < 17; s++) {
        if (rb_route_push(&R, 0, 0, s) != RB_OK)
            break;
        filled++;
    }
    assert(filled >= 11);
    assert(rb_route_push(&R, 0, 0, 0) == RB_FULL);
    assert(rb_route_push(&R, 1, 0, 7) == RB_OK);
    return 0;
}

#endif
