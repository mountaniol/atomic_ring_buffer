#ifndef RING_ROUTER_H
#define RING_ROUTER_H

#include "ring_buf.h"

/*
 * N:M message router over SPSC rings ("software VOQ").
 *
 * A matrix of nprod x ncons independent int64 SPSC rings: a message from
 * producer x addressed to consumer y travels in lane (x,y) and nothing is
 * ever shared between lanes, so every ring keeps its two-party contract and
 * the router adds no atomics, fences or RMW of its own.  N:1 fan-in is
 * ncons == 1; 1:N fan-out is nprod == 1.
 *
 * Threading contract (per index, not global): all pushes for producer index
 * x must come from one thread; all pulls for consumer index y must come
 * from one thread.  Distinct indices run concurrently without restriction.
 * Create/destroy must not overlap with any push/pull.
 *
 * Ordering contract: FIFO per (producer, consumer) pair; at each consumer,
 * per-producer FIFO.  There is NO total order across producers.
 *
 * Lanes are separate allocations: this object lives in one address space.
 */

/* Max consecutive messages rb_route_pull() takes from one lane before the
 * scan moves on: bounds the head-of-line wait of the other lanes.  7 = one
 * 64B line of the default ring format. */
#define RB_ROUTER_BMAX 7

typedef struct rb_router rb_router_t;

/**
 * @brief Create an nprod x ncons router of int64 SPSC rings
 * @param uint32_t nprod        Number of producers (rows), >= 1
 * @param uint32_t ncons        Number of consumers (columns), >= 1
 * @param size_t cells          Per-lane capacity; must be a power of 2
 *                              (usable capacity per lane: see rb_alloc_init)
 * @param size_t max_alloc_size Max allowed allocation size PER LANE
 * @return rb_router_t* Router, or NULL on error
 */
rb_router_t *rb_router_create(uint32_t nprod, uint32_t ncons, size_t cells,
                              size_t max_alloc_size);

/**
 * @brief Release the router and all its lanes
 * @param rb_router_t* r Router to free (NULL is a no-op)
 */
void rb_router_destroy(rb_router_t *r);

/**
 * @brief Push one value from producer `from` to consumer `to`
 * @param rb_router_t* r   Router
 * @param uint32_t from    Producer index, < nprod
 * @param uint32_t to      Consumer index, < ncons
 * @param int64_t msg      Value to send
 * @return int RB_OK, RB_FULL if lane (from,to) is full, RB_PARAM_ERROR
 */
int rb_route_push(rb_router_t *r, uint32_t from, uint32_t to, int64_t msg);

/**
 * @brief Push up to n values from producer `from` to consumer `to`
 * @param rb_router_t* r     Router
 * @param uint32_t from      Producer index, < nprod
 * @param uint32_t to        Consumer index, < ncons
 * @param const int64_t* msgs Values to send
 * @param size_t n           How many
 * @return int Number pushed (0 if lane full), RB_PARAM_ERROR on bad input
 */
int rb_route_push_burst(rb_router_t *r, uint32_t from, uint32_t to,
                        const int64_t *msgs, size_t n);

/**
 * @brief Producer-side adaptive batch size for lane (from,to)
 * Thin wrapper over rb_batch_size() of the lane - same contract: call once
 * per message from producer `from`, collect that many values before
 * rb_route_push_burst() to the same lane.
 * @param rb_router_t* r   Router
 * @param uint32_t from    Producer index, < nprod
 * @param uint32_t to      Consumer index, < ncons
 * @return uint32_t Recommended batch size >= 1, or 0 on bad input
 */
uint32_t rb_route_batch_size(rb_router_t *r, uint32_t from, uint32_t to);

/**
 * @brief Pull the next value addressed to consumer `to`
 * Round-robin scan over the column: stays on a delivering lane (up to
 * RB_ROUTER_BMAX in a row), otherwise advances.  One full circle finding
 * nothing returns RB_EMPTY - which is a per-lane snapshot, not an atomic
 * statement about the whole column.
 * @param rb_router_t* r   Router
 * @param uint32_t to      Consumer index, < ncons
 * @param uint32_t* from   Out: producer the value came from
 * @param int64_t* msg     Out: the value
 * @return int RB_OK, RB_EMPTY if no lane delivered, RB_PARAM_ERROR
 */
int rb_route_pull(rb_router_t *r, uint32_t to, uint32_t *from, int64_t *msg);

/**
 * @brief Pull up to n values addressed to consumer `to`
 * Visits each lane of the column at most once, draining every visited lane
 * into the caller's buffer; stops after the lane that fills the buffer.
 * The cursor always advances past a visited lane, so successive calls
 * round-robin the column and no saturated lane can starve the others.
 * @param rb_router_t* r   Router
 * @param uint32_t to      Consumer index, < ncons
 * @param uint32_t* from   Out: per-message producer index, n entries
 * @param int64_t* msgs    Out: pulled values, n entries
 * @param size_t n         Capacity of from/msgs
 * @return int Number pulled (0 if nothing found), RB_PARAM_ERROR on bad input
 */
int rb_route_pull_burst(rb_router_t *r, uint32_t to, uint32_t *from,
                        int64_t *msgs, size_t n);

#endif /* RING_ROUTER_H */
