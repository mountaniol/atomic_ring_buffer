#define _GNU_SOURCE  /* CPU_ZERO, CPU_SET, pthread_setaffinity_np */

/*
 * Column-scan constants for the SPSC-ring router (ring_router.c).
 *
 * A router consumer owns a column of N SPSC rings and discovers messages by
 * probing them in turn; the constants that price this scan are measured here
 * on the real rb_pull_int() call:
 *
 *   Phase A - quiescent probe: all rings empty, no producer running; the
 *   probed lines stay in the local cache (an empty probe of the line format
 *   touches no shared line by design).
 *
 *   Phase B - occupancy-1 sweep: a producer on another core puts exactly one
 *   message into every ring, then pushes a "go" token (its release/acquire
 *   edge makes all lane publications visible before the timed sweep starts),
 *   and the consumer drains the column - every visit pays the cross-core
 *   line transfer plus the pull itself.  After the drain, the still-hot
 *   column is swept EMPTY_SWEEPS more times while provably empty: the
 *   "empty probe right after traffic" cost, which the line format keeps
 *   local (the producer is parked on the ack ring, invalidating nothing).
 *
 * Placement mirrors the other benchmarks: --cores / --siblings or two
 * explicit CPUs.  No --same-core: a lockstep handshake on one CPU measures
 * context switches, not the scan.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <sched.h>
#include "ring_buf.h"

#define RING_CELLS   64    /* per lane; probe cost does not depend on depth */
#define N_MAX        64
#define EMPTY_SWEEPS 16    /* amortize the timer over the empty probes */
#define WARM_ROUNDS  1000  /* per phase, excluded from the accumulators */

/* Column widths and rounds; the producer replays the same schedule */
static const struct { int n; long rounds; } PH[] = {
    { 1, 100000 }, { 2, 100000 }, { 4, 100000 }, { 8, 100000 },
    { 16, 50000 }, { 32, 25000 }, { 64, 12000 },
};
#define PHASES (sizeof(PH) / sizeof(PH[0]))

static int cpu_a = 1, cpu_b = 2;
static ring_buf_t *ring[N_MAX], *go_ring, *ack_ring;

static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void set_cpu(int num)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(num, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0)
        perror("pthread_setaffinity_np");
}

static void set_fifo(void)
{
    struct sched_param p = { .sched_priority = 99 };

    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &p) != 0)
        perror("pthread_setschedparam");
}

/* Returns the HT sibling of a CPU, or -1 if it has none */
static int sibling_of(int cpu)
{
    char path[128];
    int a = -1, b = -1;
    FILE *fp;

    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    fp = fopen(path, "r");
    if (!fp) {
        perror(path);
        return -1;
    }
    if (fscanf(fp, "%d%*[-,]%d", &a, &b) < 2)  /* "2,8" or "2-3" or "2" */
        b = -1;
    fclose(fp);
    return (a == cpu) ? b : a;
}

static void *producer(__attribute__((unused)) void *arg)
{
    set_cpu(cpu_b);         /* priority is inherited from main */

    for (size_t ph = 0; ph < PHASES; ph++) {
        int n = PH[ph].n;

        for (long r = 0; r < PH[ph].rounds; r++) {
            int64_t v;

            for (int i = 0; i < n; i++)
                while (rb_push_int(ring[i], r) != RB_OK)
                    ;       /* one message per lane per round: never full */
            while (rb_push_int(go_ring, r) != RB_OK)
                ;
            while (rb_pull_int(ack_ring, &v) != RB_OK)
                ;           /* parked here during the consumer's sweeps */
        }
    }
    return NULL;
}

static void usage(const char *prog)
{
    printf("Usage: %s <placement>\n"
           "  --cores        two distinct physical cores (coherence floor)\n"
           "  --siblings     HT siblings of one physical core (shared L1)\n"
           "  <cpu_a> <cpu_b> explicit logical CPUs\n"
           "  --help         this text\n", prog);
}

int main(int argc, char **argv)
{
    if (argc == 3) {
        cpu_a = atoi(argv[1]);
        cpu_b = atoi(argv[2]);
    } else if (argc == 2 && 0 == strcmp(argv[1], "--cores")) {
        int sib = sibling_of(cpu_a);
        for (cpu_b = cpu_a + 1; cpu_b == sib; cpu_b++)
            ;  /* first CPU after cpu_a that is not its sibling */
    } else if (argc == 2 && 0 == strcmp(argv[1], "--siblings")) {
        cpu_b = sibling_of(cpu_a);
        if (cpu_b < 0) {
            fprintf(stderr, "CPU %d has no HT sibling\n", cpu_a);
            return EXIT_FAILURE;
        }
    } else {
        usage(argv[0]);
        return (argc == 2 && 0 == strcmp(argv[1], "--help")) ? EXIT_SUCCESS
                                                             : EXIT_FAILURE;
    }

    for (int i = 0; i < N_MAX; i++) {
        ring[i] = rb_alloc_init(RING_CELLS, 1 << 20);
        if (!ring[i]) {
            fprintf(stderr, "ring alloc failed\n");
            return EXIT_FAILURE;
        }
    }
    go_ring = rb_alloc_init(RING_CELLS, 1 << 20);
    ack_ring = rb_alloc_init(RING_CELLS, 1 << 20);
    if (!go_ring || !ack_ring) {
        fprintf(stderr, "ring alloc failed\n");
        return EXIT_FAILURE;
    }

    set_fifo();
    set_cpu(cpu_a);

    /* Cost of one back-to-back timestamp pair; subtracted per timed segment */
    double t_pair = 1e18;
    for (int i = 0; i < 1000; i++) {
        uint64_t t0 = now_ns();
        uint64_t t1 = now_ns();
        if ((double)(t1 - t0) < t_pair)
            t_pair = (double)(t1 - t0);
    }

    printf("bench_scan: column-scan constants, CPUs %d/%d, %d-cell lanes, "
           "timer pair ~%.0f ns (subtracted)\n\n", cpu_a, cpu_b, RING_CELLS,
           t_pair);

    /* Phase A - quiescent probe, single thread */
    double eq[PHASES];

    printf("Phase A - quiescent empty probe (single thread, cache-hot):\n");
    printf("   N    ns/probe\n");
    for (size_t ph = 0; ph < PHASES; ph++) {
        int n = PH[ph].n;
        long reps = 20000000 / n;
        int64_t v;

        for (int i = 0; i < n; i++)         /* warm */
            if (rb_pull_int(ring[i], &v) != RB_EMPTY)
                abort();

        uint64_t t0 = now_ns();

        for (long r = 0; r < reps; r++)
            for (int i = 0; i < n; i++)
                if (rb_pull_int(ring[i], &v) != RB_EMPTY)
                    abort();
        eq[ph] = ((double)(now_ns() - t0) - t_pair) / ((double)reps * n);
        printf("  %2d    %8.2f\n", n, eq[ph]);
    }

    /* Phase B - occupancy-1 sweep against a live producer */
    pthread_t t;

    if (pthread_create(&t, NULL, producer, NULL) != 0) {
        perror("pthread_create");
        return EXIT_FAILURE;
    }

    printf("\nPhase B - occupancy-1 column sweep (producer on CPU %d):\n",
           cpu_b);
    printf("   N    drain ns/visit    empty-after ns/probe\n");

    double dr[PHASES];

    for (size_t ph = 0; ph < PHASES; ph++) {
        int n = PH[ph].n;
        long rounds = PH[ph].rounds;
        double acc_drain = 0, acc_empty = 0;

        for (long r = 0; r < rounds; r++) {
            int64_t v;

            while (rb_pull_int(go_ring, &v) != RB_OK)
                ;                            /* untimed: wait for the round */
            if (v != r)
                abort();

            uint64_t t0 = now_ns();

            for (int i = 0; i < n; i++) {    /* go guarantees availability */
                if (rb_pull_int(ring[i], &v) != RB_OK)
                    abort();
                if (v != r)
                    abort();
            }

            uint64_t t1 = now_ns();

            for (int e = 0; e < EMPTY_SWEEPS; e++)
                for (int i = 0; i < n; i++)
                    if (rb_pull_int(ring[i], &v) != RB_EMPTY)
                        abort();

            uint64_t t2 = now_ns();

            if (r >= WARM_ROUNDS) {
                acc_drain += (double)(t1 - t0) - t_pair;
                acc_empty += (double)(t2 - t1) - t_pair;
            }
            while (rb_push_int(ack_ring, r) != RB_OK)
                ;
        }

        long m = rounds - WARM_ROUNDS;

        dr[ph] = acc_drain / ((double)m * n);
        printf("  %2d    %14.2f    %20.2f\n", n, dr[ph],
               acc_empty / ((double)m * n * EMPTY_SWEEPS));
    }

    if (pthread_join(t, NULL) != 0)
        perror("pthread_join");

    /* Break-even: a doorbell word saves the sweep but its every reload is
     * one cross-core transfer - the measured N=1 drain visit is exactly
     * that transfer plus a pull on this placement */
    size_t p1 = 0, p8 = 0;

    for (size_t i = 0; i < PHASES; i++) {
        if (PH[i].n == 1)
            p1 = i;
        if (PH[i].n == 8)
            p8 = i;
    }
    printf("\nDerived doorbell break-even (N* = drain(N=1) / e_quiescent, "
           "e at N=8): N* ~ %.0f\n", dr[p1] / eq[p8]);
    printf("\nWhat the numbers mean:\n"
           "  Phase A is the router's idle tax: the cost of asking one empty ring\n"
           "  \"anything for me?\" when nothing is happening - the whole sweep of a\n"
           "  column costs N times this.  Phase B 'drain' is the per-ring cost of a\n"
           "  sweep in which EVERY ring holds one fresh message from another core:\n"
           "  cache-line transfer plus the pull itself - the worst per-visit price.\n"
           "  'empty-after' shows that probing a just-drained ring is local again.\n"
           "  Below N* a flat sweep is cheaper than any shared notification word.\n");

    for (int i = 0; i < N_MAX; i++)
        rb_destroy(ring[i]);
    rb_destroy(go_ring);
    rb_destroy(ack_ring);
    return EXIT_SUCCESS;
}
