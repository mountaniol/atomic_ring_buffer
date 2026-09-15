#define _GNU_SOURCE  // Enables GNU extensions like CPU_ZERO, CPU_SET

/*
 * Throughput + ordering + latency benchmark for the N:M router - the router
 * counterpart of ring_buf_test_int.c, same measurement discipline:
 *
 *   Topology: --prod N x --cons M (default 2x2), N+M threads.  Each
 *   producer sends its messages round-robin over the M consumers (message i
 *   goes to consumer i%M carrying the PAIR-STREAM index i/M), so every
 *   (producer, consumer) pair is an independent monotonically increasing
 *   stream; every consumer receives its share and abort()s on the first
 *   per-pair out-of-order value.
 *
 *   Latency is sampled every LAT_STRIDE-th message of each pair stream
 *   (prime stride, same reasoning as the ring test); the producer stamps
 *   the send time into a per-pair slot array BEFORE the push and the
 *   consumer reads it AFTER pulling that message - the lane's own
 *   release/acquire publication orders the accesses.  Both sides enumerate
 *   the pair stream contiguously, so they agree without communicating.
 *   The consumers' histograms are pooled and printed as ONE machine-
 *   readable "LatHist v1" line in the exact format of ring_buf_test_int.c.
 *
 *   Modes: default spin (do_push/do_pull with sched_yield fallback counted
 *   as misses), --batch N / --auto-batch (per-lane bursts; auto uses
 *   rb_route_batch_size() of the lane).  The router has no blocking API,
 *   so there is no --wait mode.
 *
 *   Placement (least-busy cores picked from /proc/stat, like the ring
 *   test; the actual thread->CPU map is printed):
 *     --cores      one thread per distinct physical core while they last,
 *                  then HT siblings, then wrap over all logical CPUs
 *     --siblings   pack pairs: consumer k and producer k on the HT
 *                  siblings of one physical core, leftovers in order
 *     --same-core  all threads on one logical CPU
 */

#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <locale.h>
#include <sched.h>
#include <string.h>
#include <math.h>
#include <limits.h>
#include <unistd.h>

#include "ring_router.h"

const int loops_waiting = 10000;
long num_messages = 500 * 1000000L;  /* per producer; overridden by --samples */
int batch_n = 0;                     /* --batch N: fixed burst size, 0 = off */
int auto_batch = 0;                  /* --auto-batch: rb_route_batch_size() */
#define BATCH_MAX 256
size_t arr_size = 4096 * 2;          /* cells per lane */

uint32_t nprod = 2, ncons = 2;       /* --prod / --cons */
long n_pair = 0;                     /* messages per (producer,consumer) pair */

/* Latency sampling (see ring_buf_test_int.c for the full rationale): the
 * stride is PRIME so it does not phase-lock to batch size or lane capacity.
 * Max in-flight samples per pair = (7168 + BATCH_MAX)/1021 + 1 = 8 << 64. */
#define LAT_STRIDE 1021
#define LAT_SLOTS  64
uint64_t *lat_sent;                  /* [pair][slot], pair = x*ncons + y */

#define LAT_SLOT_AT(x, y, s) \
    lat_sent[((size_t)(x) * ncons + (y)) * LAT_SLOTS + ((s) & (LAT_SLOTS - 1))]

/* Latency histogram, HdrHistogram layout - identical to the ring test so
 * downstream parsers can re-bin archived runs */
#define LAT_EMIN 4
#define LAT_EMAX 24
#define LAT_SUB  8
#define LAT_NB   ((LAT_EMAX - LAT_EMIN) * LAT_SUB)
_Static_assert(8 == LAT_SUB, "the mantissa shift below assumes 3 bits");

static inline unsigned lat_bucket(uint64_t ns)
{
    unsigned e;
    if (ns < (1u << LAT_EMIN)) return 0;
    e = 63u - (unsigned)__builtin_clzll(ns);
    if (e >= LAT_EMAX) return LAT_NB - 1;
    return (e - LAT_EMIN) * LAT_SUB + (unsigned)((ns >> (e - 3)) & 7u);
}

/* CPU placement; filled by the placement logic in main() */
int *cpu_prod, *cpu_cons;

/* Per-thread miss counters (sched_yield fallbacks) */
int *miss_push, *miss_pull;

/* Per-consumer latency results, merged by main after the join */
struct lat_res {
    double sum, sum2, min, max;
    long n;
    uint32_t hist[LAT_NB];
};
struct lat_res *cons_lat;

rb_router_t *router = NULL;

inline uint64_t get_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1e9 + ts.tv_nsec;
}

__attribute__((hot))
/**
 * @brief Push one value into lane (x,y), spinning then yielding; yields are
 *        counted into miss_push[x]
 */
inline int do_push(rb_router_t *r, uint32_t x, uint32_t y, int64_t v)
{
    int rc = RB_FULL;

    for (int i = 0; i < loops_waiting; i++) {
        rc = rb_route_push(r, x, y, v);
        if (RB_OK == rc)
            return RB_OK;
    }
    do {
        sched_yield();
        rc = rb_route_push(r, x, y, v);
        if (rc != RB_OK)
            miss_push[x]++;
    } while (rc != RB_OK);
    return rc;
}

__attribute__((hot))
/**
 * @brief Pull the next value for consumer y, spinning then yielding; yields
 *        are counted into miss_pull[y]
 */
inline int do_pull(rb_router_t *r, uint32_t y, uint32_t *from, int64_t *v)
{
    int rc = RB_EMPTY;

    for (int i = 0; i < loops_waiting; i++) {
        rc = rb_route_pull(r, y, from, v);
        if (RB_OK == rc)
            return RB_OK;
    }
    do {
        rc = rb_route_pull(r, y, from, v);
        if (rc != RB_OK)
            miss_pull[y]++;
        sched_yield();
    } while (rc != RB_OK);
    return rc;
}

void set_my_cpu(int num)
{
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(num, &cpuset);
    if (pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) != 0) {
        perror("pthread_setaffinity_np () failed");
    }
}

void set_my_prio(void)
{
    struct sched_param fifo_param;

    fifo_param.sched_priority = 99;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &fifo_param) != 0) {
        perror("pthread_setschedparam");
    }
}

/**
 * @brief Producer x: n_pair messages to EACH consumer, round-robin
 *        (message i to consumer i%M with pair-stream value i/M)
 */
void *producer(void *arg)
{
    uint32_t x = (uint32_t)(uintptr_t)arg;

    set_my_cpu(cpu_prod[x]);   /* priority is inherited from main */

    /* Local copies: keep the hot loop free of global reloads (same
     * discipline as ring_buf_test_int.c) */
    rb_router_t *const r = router;
    const uint32_t m = ncons;
    const long total = n_pair * (long)m;
    int64_t *lat_next = calloc(ncons, sizeof(*lat_next));
    uint32_t *lat_slot = calloc(ncons, sizeof(*lat_slot));

    if (!lat_next || !lat_slot) {
        fprintf(stderr, "producer %u: alloc failed\n", x);
        abort();
    }

    uint64_t start_ns = get_time_ns();

    if (batch_n || auto_batch) {
        /* Batch mode: per-lane buffers; lanes take turns batch by batch.
         * The stamp is taken when a value is GENERATED, so mean/max include
         * the time it waits inside the batch. */
        /* One buffer is enough: a batch is filled and fully flushed
         * before the lane rotates */
        int64_t bbuf[BATCH_MAX];
        int64_t *next_s = calloc(m, sizeof(*next_s));
        const int bn = batch_n;
        uint32_t y = 0;
        long sent = 0;

        if (!next_s) {
            fprintf(stderr, "producer %u: alloc failed\n", x);
            abort();
        }
        while (sent < total) {
            long lane_left = n_pair - next_s[y];

            if (0 == lane_left) {       /* this lane is done: next lane */
                y = (y + 1 < m) ? y + 1 : 0;
                continue;
            }

            uint32_t b = bn ? (uint32_t)bn : rb_route_batch_size(r, x, y);
            int64_t *lb = bbuf;

            if (b > BATCH_MAX)
                b = BATCH_MAX;
            if ((long)b > lane_left)
                b = (uint32_t)lane_left;
            for (uint32_t t = 0; t < b; t++) {
                int64_t s = next_s[y] + t;
                if (s == lat_next[y]) {
                    LAT_SLOT_AT(x, y, lat_slot[y]) = get_time_ns();
                    lat_slot[y]++;
                    lat_next[y] += LAT_STRIDE;
                }
                lb[t] = s;
            }
            uint32_t done = 0;
            int spins = 0;
            while (done < b) {          /* burst never waits: retry the rest */
                done += (uint32_t)rb_route_push_burst(r, x, y,
                                                      lb + done, b - done);
                if (done < b && ++spins > loops_waiting) {
                    miss_push[x]++;
                    sched_yield();
                    spins = 0;
                }
            }
            next_s[y] += b;
            sent += b;
            y = (y + 1 < m) ? y + 1 : 0;
        }
        free(next_s);
    } else {
        /* Incremental round-robin counters: no per-message division in the
         * hot loop (a runtime-divisor idiv costs measurable throughput) */
        uint32_t y = 0;
        int64_t s = 0;

        for (int64_t i = 0; i < total; i++) {
            if (s == lat_next[y]) {
                LAT_SLOT_AT(x, y, lat_slot[y]) = get_time_ns();
                lat_slot[y]++;
                lat_next[y] += LAT_STRIDE;
            }
            do_push(r, x, y, s);
            if (++y == m) {
                y = 0;
                s++;
            }
        }
    }

    uint64_t end_ns = get_time_ns();
    double elapsed_sec = (end_ns - start_ns) / 1e9;

    printf("Producer %u finished in %.6f seconds, misses: %d\n",
           x, elapsed_sec, miss_push[x]);
    printf("Producer %u throughput: %'f messages/sec (%.3f ns/msg)\n",
           x, total / elapsed_sec, (double)(end_ns - start_ns) / total);
    free(lat_next);
    free(lat_slot);
    return NULL;
}

/**
 * @brief Consumer y: n_pair messages from EACH producer; verifies every
 *        pair stream is exactly 0,1,2,...
 */
void *consumer(void *arg)
{
    uint32_t y = (uint32_t)(uintptr_t)arg;

    set_my_cpu(cpu_cons[y]);   /* priority is inherited from main */

    struct lat_res *lr = &cons_lat[y];
    int64_t *expect = calloc(nprod, sizeof(*expect));
    int64_t *lat_next = calloc(nprod, sizeof(*lat_next));
    uint32_t *lat_slot = calloc(nprod, sizeof(*lat_slot));

    if (!expect || !lat_next || !lat_slot) {
        fprintf(stderr, "consumer %u: alloc failed\n", y);
        abort();
    }
    lr->min = 1e18;

    /* Local copies: keep the hot loop free of global reloads */
    rb_router_t *const r = router;
    const long total = n_pair * (long)nprod;
    uint64_t start_ns = get_time_ns();

    if (batch_n || auto_batch) {
        int64_t out[BATCH_MAX];
        uint32_t from[BATCH_MAX];
        const uint32_t want = batch_n ? (uint32_t)batch_n : BATCH_MAX;
        int spins = 0;

        for (long i = 0; i < total; ) {
            int k = rb_route_pull_burst(r, y, from, out, want);

            if (0 == k) {
                if (++spins > loops_waiting) {
                    miss_pull[y]++;
                    sched_yield();
                    spins = 0;
                }
                continue;
            }
            spins = 0;
            for (int t = 0; t < k; t++, i++) {
                uint32_t x = from[t];

                if (x >= nprod || out[t] != expect[x]) {
                    printf("Pair (%u,%u): expected %lld got %lld\n", x, y,
                           (long long)(x < nprod ? expect[x] : -1),
                           (long long)out[t]);
                    abort();
                }
                if (expect[x] == lat_next[x]) {
                    double d = (double)(get_time_ns() -
                                        LAT_SLOT_AT(x, y, lat_slot[x]));
                    lat_slot[x]++;
                    lat_next[x] += LAT_STRIDE;
                    lr->n++;
                    lr->sum += d;
                    lr->sum2 += d * d;
                    if (d < lr->min) lr->min = d;
                    if (d > lr->max) lr->max = d;
                    lr->hist[lat_bucket((uint64_t)d)]++;
                }
                expect[x]++;
            }
        }
    } else {
        for (long i = 0; i < total; i++) {
            uint32_t x = nprod;
            int64_t v = -1;

            do_pull(r, y, &x, &v);

            if (x >= nprod || v != expect[x]) {
                printf("Pair (%u,%u): expected %lld got %lld\n", x, y,
                       (long long)(x < nprod ? expect[x] : -1), (long long)v);
                abort();
            }
            if (expect[x] == lat_next[x]) {
                double d = (double)(get_time_ns() -
                                    LAT_SLOT_AT(x, y, lat_slot[x]));
                lat_slot[x]++;
                lat_next[x] += LAT_STRIDE;
                lr->n++;
                lr->sum += d;
                lr->sum2 += d * d;
                if (d < lr->min) lr->min = d;
                if (d > lr->max) lr->max = d;
                lr->hist[lat_bucket((uint64_t)d)]++;
            }
            expect[x]++;
        }
    }

    uint64_t end_ns = get_time_ns();
    double elapsed_sec = (end_ns - start_ns) / 1e9;

    /* Every pair stream must be complete */
    for (uint32_t x = 0; x < nprod; x++) {
        if (expect[x] != n_pair) {
            printf("Pair (%u,%u): got %lld of %ld\n", x, y,
                   (long long)expect[x], n_pair);
            abort();
        }
    }

    printf("Consumer %u finished in %.6f seconds, misses: %d\n",
           y, elapsed_sec, miss_pull[y]);
    printf("Consumer %u throughput: %'f messages/sec (%.3f ns/msg)\n",
           y, total / elapsed_sec, (double)(end_ns - start_ns) / total);
    free(expect);
    free(lat_next);
    free(lat_slot);
    return NULL;
}

typedef struct {
    long user, nice, system, idle, iowait, irq, softirq, steal;
} cpu_stats_t;

long total_time(cpu_stats_t *s)
{
    return s->user + s->nice + s->system + s->idle +
           s->iowait + s->irq + s->softirq + s->steal;
}

int get_cpu_stats(cpu_stats_t *stats, int num_cpus)
{
    FILE *fp = fopen("/proc/stat", "r");
    if (!fp) {
        perror("Error opening /proc/stat");
        return -1;
    }

    char line[256];
    int cpu_index;
    int filled = 0;

    memset(stats, 0, sizeof(*stats) * (size_t)num_cpus);

    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "cpu", 3) != 0) break;
        if (line[3] < '0' || line[3] > '9') continue;

        cpu_stats_t s;
        if (sscanf(line, "cpu%d %ld %ld %ld %ld %ld %ld %ld %ld",
                   &cpu_index, &s.user, &s.nice, &s.system, &s.idle,
                   &s.iowait, &s.irq, &s.softirq, &s.steal) != 9)
            continue;
        if (cpu_index < 0 || cpu_index >= num_cpus)
            continue;

        stats[cpu_index] = s;
        filled++;
    }

    fclose(fp);
    return filled > 0 ? 0 : -1;
}

/**
 * @brief Returns the HT sibling of a CPU, or -1 if it has none
 */
int sibling_of(int cpu)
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

/**
 * @brief Rank all CPUs by idleness over a 100 ms window (most idle first)
 * @param int* order   Out: CPU numbers, most idle first
 * @return int Number of ranked CPUs, or -1 on error
 */
int rank_idle_cores(int *order)
{
    int num_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    cpu_stats_t stats_before[num_cpus], stats_after[num_cpus];
    double ratio[num_cpus];

    if (get_cpu_stats(stats_before, num_cpus) < 0) return -1;
    usleep(100000);
    if (get_cpu_stats(stats_after, num_cpus) < 0) return -1;

    int m = 0;
    for (int i = 0; i < num_cpus; i++) {
        long total_delta = total_time(&stats_after[i]) -
                           total_time(&stats_before[i]);
        long idle_delta = stats_after[i].idle - stats_before[i].idle;

        if (total_delta == 0) continue;  /* offline core */
        ratio[m] = (double)idle_delta / total_delta;
        order[m] = i;
        m++;
    }
    /* Insertion sort by idle ratio, descending (m is small) */
    for (int i = 1; i < m; i++) {
        int c = order[i];
        double r = ratio[i];
        int j = i - 1;
        while (j >= 0 && ratio[j] < r) {
            ratio[j + 1] = ratio[j];
            order[j + 1] = order[j];
            j--;
        }
        ratio[j + 1] = r;
        order[j + 1] = c;
    }
    return m;
}

/**
 * @brief Build the thread->CPU slot list for one placement mode
 * @param const char* placement  --cores / --siblings / --same-core
 * @param const int* order       CPUs ranked most idle first
 * @param int ranked             How many CPUs in order[]
 * @param int* slots             Out: CPU slots, at least `need` entries
 *                               (wraps over the built list when short)
 * @param int need               Number of thread slots to fill
 * @return int 0 on success, -1 on error
 */
int build_slots(const char *placement, const int *order, int ranked,
                int *slots, long need)
{
    int built = 0;

    if (0 == strcmp(placement, "--same-core")) {
        slots[built++] = order[0];
    } else if (0 == strcmp(placement, "--siblings")) {
        /* Sibling-pairs-first: each physical core contributes both of its
         * logical CPUs adjacently, most idle physical core first.  Without
         * a single real pair the run would silently measure the cross-core
         * regime under the --siblings label: refuse, like the ring test. */
        int pairs = 0;

        for (int i = 0; i < ranked && built < need; i++) {
            int c = order[i];
            int dup = 0;

            for (int j = 0; j < built; j++)
                if (slots[j] == c)
                    dup = 1;
            if (dup)
                continue;
            slots[built++] = c;
            int sib = sibling_of(c);
            if (sib >= 0 && built < need) {
                for (int j = 0; j < built; j++)
                    if (slots[j] == sib)
                        dup = 1;
                if (!dup) {
                    slots[built++] = sib;
                    pairs++;
                }
            }
        }
        if (0 == pairs) {
            fprintf(stderr, "No HT sibling pairs found\n");
            return -1;
        }
    } else if (0 == strcmp(placement, "--cores")) {
        /* Distinct physical cores first, then the remaining logical CPUs */
        for (int i = 0; i < ranked && built < need; i++) {
            int dup = 0;

            for (int j = 0; j < built; j++)
                if (slots[j] == order[i] ||
                    sibling_of(slots[j]) == order[i])
                    dup = 1;
            if (!dup)
                slots[built++] = order[i];
        }
        for (int i = 0; i < ranked && built < need; i++) {
            int dup = 0;

            for (int j = 0; j < built; j++)
                if (slots[j] == order[i])
                    dup = 1;
            if (!dup)
                slots[built++] = order[i];
        }
    } else {
        return -1;
    }

    /* More threads than slots: wrap around the built list */
    for (long i = built; i < need; i++)
        slots[i] = slots[i % built];
    return 0;
}

void usage(const char *prog)
{
    printf("Usage: %s <placement> [options]\n"
           "  N x M router benchmark: per-pair FIFO check, misses, latency\n"
           "  --cores      one thread per distinct physical core, then siblings,\n"
           "               then wrap over all logical CPUs\n"
           "  --siblings   pack pairs: consumer k + producer k on the HT siblings\n"
           "               of one physical core\n"
           "  --same-core  all threads on one logical CPU\n"
           "  --prod N     number of producers, >= 1 (default 2)\n"
           "  --cons M     number of consumers, >= 1 (default 2)\n"
           "  --samples N[mM]  messages per producer, in millions (default 500m);\n"
           "               rounded down to a multiple of M\n"
           "  --batch N    push/pull in bursts of N messages (1..%d)\n"
           "  --auto-batch burst size chosen by rb_route_batch_size()\n"
           "  --help       this text\n", prog, BATCH_MAX);
}

/* Parse a positive long with optional m/M suffix handled by the caller */
static long parse_num(const char *s, long lo, long hi, const char *what)
{
    char *end;
    long v = strtol(s, &end, 10);

    if (v < lo || v > hi || *end != '\0') {
        fprintf(stderr, "Bad %s value: %s\n", what, s);
        exit(EXIT_FAILURE);
    }
    return v;
}

int main(int argc, char **argv)
{
    const char *placement = NULL;

    for (int i = 1; i < argc; i++) {
        if (0 == strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return EXIT_SUCCESS;
        } else if (0 == strcmp(argv[i], "--auto-batch")) {
            auto_batch = 1;
        } else if (0 == strcmp(argv[i], "--batch")) {
            if (++i >= argc) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            batch_n = (int)parse_num(argv[i], 1, BATCH_MAX, "--batch");
        } else if (0 == strcmp(argv[i], "--prod")) {
            if (++i >= argc) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            nprod = (uint32_t)parse_num(argv[i], 1, UINT32_MAX, "--prod");
        } else if (0 == strcmp(argv[i], "--cons")) {
            if (++i >= argc) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            ncons = (uint32_t)parse_num(argv[i], 1, UINT32_MAX, "--cons");
        } else if (0 == strcmp(argv[i], "--samples")) {
            char *end;
            long v;
            if (++i >= argc) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            v = strtol(argv[i], &end, 10);
            if (v <= 0 || v > LONG_MAX / 1000000L ||
                (*end != '\0' && strcmp(end, "m") && strcmp(end, "M"))) {
                fprintf(stderr, "Bad --samples value: %s\n", argv[i]);
                return EXIT_FAILURE;
            }
            num_messages = v * 1000000L;
        } else if (NULL == placement) {
            placement = argv[i];
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    if (NULL == placement) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    if (batch_n && auto_batch) {
        fprintf(stderr, "--batch and --auto-batch are mutually exclusive\n");
        return EXIT_FAILURE;
    }

    /* Messages per pair: every producer sends the same amount to every
     * consumer, so the per-producer count is a multiple of M */
    n_pair = num_messages / ncons;
    if (0 == n_pair) {
        fprintf(stderr, "--samples too small for %u consumers\n", ncons);
        return EXIT_FAILURE;
    }

    /* Placement: rank CPUs, build the slot list, consumers first (they get
     * the most idle CPUs, like the ring test) */
    int num_cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    int *order = malloc((size_t)num_cpus * sizeof(*order));

    if (!order) {
        fprintf(stderr, "alloc failed\n");
        return EXIT_FAILURE;
    }

    int ranked = rank_idle_cores(order);

    if (ranked < 1) {
        fprintf(stderr, "Cannot rank CPUs\n");
        return EXIT_FAILURE;
    }

    long need = (long)nprod + ncons;
    int *slots = malloc((size_t)need * sizeof(*slots));

    cpu_prod = malloc((size_t)nprod * sizeof(*cpu_prod));
    cpu_cons = malloc((size_t)ncons * sizeof(*cpu_cons));
    miss_push = calloc(nprod, sizeof(*miss_push));
    miss_pull = calloc(ncons, sizeof(*miss_pull));
    cons_lat = calloc(ncons, sizeof(*cons_lat));
    lat_sent = calloc((size_t)nprod * ncons * LAT_SLOTS, sizeof(*lat_sent));
    if (!slots || !cpu_prod || !cpu_cons || !miss_push || !miss_pull ||
        !cons_lat || !lat_sent) {
        fprintf(stderr, "alloc failed\n");
        return EXIT_FAILURE;
    }

    if (build_slots(placement, order, ranked, slots, need) < 0) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    /* --siblings interleaves C0,P0,C1,P1,... so pair k shares a physical
     * core; the other modes assign consumers first (most idle CPUs) */
    if (0 == strcmp(placement, "--siblings")) {
        uint32_t c = 0, p = 0;

        for (long i = 0; i < need; i++) {
            if ((0 == (i & 1) && c < ncons) || p >= nprod)
                cpu_cons[c++] = slots[i];
            else
                cpu_prod[p++] = slots[i];
        }
    } else {
        for (uint32_t i = 0; i < ncons; i++)
            cpu_cons[i] = slots[i];
        for (uint32_t i = 0; i < nprod; i++)
            cpu_prod[i] = slots[ncons + i];
    }
    free(slots);
    free(order);

    printf("Placement %s: router %ux%u, %ld cells per lane\n",
           placement, nprod, ncons, arr_size);
    printf("Producers on CPUs:");
    for (uint32_t i = 0; i < nprod; i++)
        printf(" %d", cpu_prod[i]);
    printf("\nConsumers on CPUs:");
    for (uint32_t i = 0; i < ncons; i++)
        printf(" %d", cpu_cons[i]);
    char modebuf[32] = "";
    if (auto_batch)
        snprintf(modebuf, sizeof(modebuf), ", mode: auto-batch");
    else if (batch_n)
        snprintf(modebuf, sizeof(modebuf), ", mode: batch %d", batch_n);
    printf("\nSamples: %ld per producer (%ld per pair)%s\n",
           n_pair * ncons, n_pair, modebuf);

    setlocale(LC_ALL, "");

    router = rb_router_create(nprod, ncons, arr_size, 1024 * 1024);
    if (NULL == router) {
        fprintf(stderr, "Failed to initialize the router.\n");
        return EXIT_FAILURE;
    }

    pthread_t *pt = malloc((size_t)nprod * sizeof(*pt));
    pthread_t *ct = malloc((size_t)ncons * sizeof(*ct));

    if (!pt || !ct) {
        fprintf(stderr, "alloc failed\n");
        return EXIT_FAILURE;
    }

    /* Raise priority BEFORE creating the threads (PTHREAD_INHERIT_SCHED) */
    set_my_prio();

    for (uint32_t i = 0; i < nprod; i++)
        if (pthread_create(&pt[i], NULL, producer, (void *)(uintptr_t)i) != 0) {
            perror("pthread_create");
            return EXIT_FAILURE;
        }
    for (uint32_t i = 0; i < ncons; i++)
        if (pthread_create(&ct[i], NULL, consumer, (void *)(uintptr_t)i) != 0) {
            perror("pthread_create");
            return EXIT_FAILURE;
        }
    for (uint32_t i = 0; i < nprod; i++)
        if (pthread_join(pt[i], NULL) != 0)
            perror("pthread_join");
    for (uint32_t i = 0; i < ncons; i++)
        if (pthread_join(ct[i], NULL) != 0)
            perror("pthread_join");

    /* Pooled latency over all consumers + ONE machine-readable line */
    double sum = 0, sum2 = 0, lmin = 1e18, lmax = 0;
    long ln = 0;
    uint32_t hist[LAT_NB] = { 0 };

    for (uint32_t y = 0; y < ncons; y++) {
        struct lat_res *lr = &cons_lat[y];
        sum += lr->sum;
        sum2 += lr->sum2;
        ln += lr->n;
        if (lr->n && lr->min < lmin) lmin = lr->min;
        if (lr->max > lmax) lmax = lr->max;
        for (int b = 0; b < LAT_NB; b++)
            hist[b] += lr->hist[b];
    }

    double mean = sum / ln;

    printf("Latency (every %dth msg per pair, %ld samples): min %.0f ns, "
           "mean %.0f ns, max %.0f ns, stddev %.0f ns\n", LAT_STRIDE, ln,
           lmin, mean, lmax, sqrt(sum2 / ln - mean * mean));

    char hb[2560];
    int hp = snprintf(hb, sizeof(hb), "LatHist v1 emin=%d sub=%d nb=%d "
                      "samples=%ld:", LAT_EMIN, LAT_SUB, LAT_NB, ln);
    for (int b = 0; b < LAT_NB && hp > 0 && (size_t)hp < sizeof(hb); b++)
        if (hist[b])
            hp += snprintf(hb + hp, sizeof(hb) - (size_t)hp, " %d:%u",
                           b, hist[b]);
    printf("%s\n", hb);

    rb_router_destroy(router);
    free(cpu_prod);
    free(cpu_cons);
    free(miss_push);
    free(miss_pull);
    free(cons_lat);
    free(lat_sent);
    free(pt);
    free(ct);
    return EXIT_SUCCESS;
}
