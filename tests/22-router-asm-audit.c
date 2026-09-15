/* Anchor binary for the router codegen audit: taking every audited
 * function's address forces LTO to keep a standalone out-of-line copy -
 * the code an external caller of libnictus.a actually executes. */
#include "ring_router.h"

/* volatile: the loads below cannot be folded, so every address must be
 * materialized and every function emitted out of line */
void *volatile rtr_keep[] = {
    (void *)rb_router_create,   (void *)rb_router_destroy,
    (void *)rb_route_push,      (void *)rb_route_push_burst,
    (void *)rb_route_pull,      (void *)rb_route_pull_burst,
    (void *)rb_route_batch_size,
};

int main(void)
{
    int live = 0;
    for (unsigned i = 0; i < sizeof(rtr_keep) / sizeof(rtr_keep[0]); i++)
        live += rtr_keep[i] != 0;
    return live == 7 ? 0 : 1;
}
