/*
 * N:M router over SPSC rings ("software VOQ") - see ring_router.h for the
 * contracts.  The whole layer is plain single-threaded code around the
 * rings: lane (x,y) is pushed by one thread and pulled by one thread, so
 * every synchronization edge in the router IS the ring's own release/
 * acquire pair - the router itself adds none.  Per-consumer scan state is
 * written by its consumer only and 128B-strided against false sharing.
 */

#include <string.h>
#include "ring_router.h"

struct rb_cons {
    uint32_t cursor;                 /* next lane to probe */
    uint32_t run;                    /* consecutive pulls from that lane */
    uint8_t  _pad[RB_SEC - 2 * sizeof(uint32_t)];
};
_Static_assert(sizeof(struct rb_cons) == RB_SEC, "one section per consumer");

struct rb_router {
    uint32_t nprod, ncons;           /* read-only after create */
    ring_buf_t **lane;               /* nprod x ncons, lane[x * ncons + y] */
    struct rb_cons *cons;            /* per-consumer scan state */
};

static inline ring_buf_t *lane(const rb_router_t *r, uint32_t x, uint32_t y)
{
    return r->lane[(size_t)x * r->ncons + y];
}

rb_router_t *rb_router_create(uint32_t nprod, uint32_t ncons, size_t cells,
                              size_t max_alloc_size)
{
    if (0 == nprod || 0 == ncons)
        return NULL;

    rb_router_t *r = calloc(1, sizeof(*r));

    if (NULL == r)
        return NULL;
    r->nprod = nprod;
    r->ncons = ncons;
    r->lane = calloc((size_t)nprod * ncons, sizeof(*r->lane));
    r->cons = aligned_alloc(RB_SEC, (size_t)ncons * sizeof(struct rb_cons));
    if (NULL == r->lane || NULL == r->cons) {
        rb_router_destroy(r);
        return NULL;
    }
    memset(r->cons, 0, (size_t)ncons * sizeof(struct rb_cons));

    for (size_t i = 0; i < (size_t)nprod * ncons; i++) {
        r->lane[i] = rb_alloc_init(cells, max_alloc_size);
        if (NULL == r->lane[i]) {
            rb_router_destroy(r);    /* frees the lanes created so far */
            return NULL;
        }
    }
    return r;
}

void rb_router_destroy(rb_router_t *r)
{
    if (NULL == r)
        return;
    if (r->lane) {
        for (size_t i = 0; i < (size_t)r->nprod * r->ncons; i++)
            if (r->lane[i])
                rb_destroy(r->lane[i]);
        free(r->lane);
    }
    free(r->cons);
    free(r);
}

int rb_route_push(rb_router_t *r, uint32_t from, uint32_t to, int64_t msg)
{
    if (__builtin_expect(!r || from >= r->nprod || to >= r->ncons, 0))
        return RB_PARAM_ERROR;
    return rb_push_int(lane(r, from, to), msg);
}

int rb_route_push_burst(rb_router_t *r, uint32_t from, uint32_t to,
                        const int64_t *msgs, size_t n)
{
    if (__builtin_expect(!r || from >= r->nprod || to >= r->ncons, 0))
        return RB_PARAM_ERROR;
    return rb_push_int_burst(lane(r, from, to), msgs, n);
}

uint32_t rb_route_batch_size(rb_router_t *r, uint32_t from, uint32_t to)
{
    if (__builtin_expect(!r || from >= r->nprod || to >= r->ncons, 0))
        return 0;
    return rb_batch_size(lane(r, from, to));
}

int rb_route_pull(rb_router_t *r, uint32_t to, uint32_t *from, int64_t *msg)
{
    if (__builtin_expect(!r || !from || !msg || to >= r->ncons, 0))
        return RB_PARAM_ERROR;

    struct rb_cons *cs = &r->cons[to];
    uint32_t n = r->nprod;

    /* One full circle; +1 probe covers a BMAX-capped skip of the entry lane
     * (64-bit counter: i <= n must not wrap at nprod == UINT32_MAX) */
    for (uint64_t i = 0; i <= n; i++) {
        uint32_t x = cs->cursor;

        if (cs->run < RB_ROUTER_BMAX &&
            rb_pull_int(lane(r, x, to), msg) == RB_OK) {
            cs->run++;
            *from = x;
            return RB_OK;
        }
        cs->cursor = (x + 1 < n) ? x + 1 : 0;
        cs->run = 0;
    }
    return RB_EMPTY;
}

int rb_route_pull_burst(rb_router_t *r, uint32_t to, uint32_t *from,
                        int64_t *msgs, size_t n)
{
    if (__builtin_expect(!r || !from || !msgs || to >= r->ncons, 0))
        return RB_PARAM_ERROR;
    if (n > INT32_MAX)
        n = INT32_MAX;

    struct rb_cons *cs = &r->cons[to];
    size_t got = 0;

    for (uint32_t i = 0; i < r->nprod && got < n; i++) {
        uint32_t x = cs->cursor;
        int k = rb_pull_int_burst(lane(r, x, to), msgs + got, n - got);

        if (k > 0) {
            for (int j = 0; j < k; j++)
                from[got + j] = x;
            got += (size_t)k;
        }
        /* Always advance - even past the lane that filled the buffer:
         * successive calls round-robin the column, so no saturated lane
         * can starve the others across calls */
        cs->cursor = (x + 1 < r->nprod) ? x + 1 : 0;
        cs->run = 0;
    }
    return (int)got;
}
