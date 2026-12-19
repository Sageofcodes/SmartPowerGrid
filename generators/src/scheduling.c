/*
 * scheduling.c - FCFS vs Priority scheduling of generator start requests
 * Owner: Hamza (242812)
 */
#include "scheduling.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

const char *sched_algo_name(sched_algo_t a)
{
    return a == SCHED_PRIORITY ? "Priority" : "FCFS";
}

/* return 1 if a should run before b */
static int before(const sched_job_t *a, const sched_job_t *b, sched_algo_t algo)
{
    if (algo == SCHED_PRIORITY && a->priority != b->priority)
        return a->priority < b->priority;
    if (a->arrival_ms != b->arrival_ms)
        return a->arrival_ms < b->arrival_ms;
    return a->id < b->id;
}

int sched_select(const sched_job_t *q, int n, sched_algo_t algo)
{
    if (n <= 0)
        return -1;
    int best = 0;
    for (int i = 1; i < n; i++)
        if (before(&q[i], &q[best], algo))
            best = i;
    return best;
}

sched_result_t sched_simulate(sched_job_t *jobs, int n, sched_algo_t algo,
                              int slots)
{
    sched_result_t r;
    memset(&r, 0, sizeof r);
    if (n <= 0 || slots <= 0)
        return r;

    long *slot_free = calloc((size_t)slots, sizeof(long)); /* time slot frees */
    char *done      = calloc((size_t)n, 1);
    sched_job_t *ready = malloc((size_t)n * sizeof *ready);
    int *ready_idx  = malloc((size_t)n * sizeof *ready_idx);

    for (int i = 0; i < n; i++)
        jobs[i].start_ms = jobs[i].finish_ms = -1;

    for (int scheduled = 0; scheduled < n; scheduled++) {
        /* earliest free slot */
        int s = 0;
        for (int k = 1; k < slots; k++)
            if (slot_free[k] < slot_free[s])
                s = k;
        long now = slot_free[s];

        /* collect jobs that have arrived by `now` */
        int nr = 0;
        for (int i = 0; i < n; i++)
            if (!done[i] && jobs[i].arrival_ms <= now) {
                ready[nr] = jobs[i];
                ready_idx[nr++] = i;
            }
        if (nr == 0) {               /* slot idles until next arrival */
            long next = -1;
            for (int i = 0; i < n; i++)
                if (!done[i] && (next < 0 || jobs[i].arrival_ms < next))
                    next = jobs[i].arrival_ms;
            now = next;
            for (int i = 0; i < n; i++)
                if (!done[i] && jobs[i].arrival_ms <= now) {
                    ready[nr] = jobs[i];
                    ready_idx[nr++] = i;
                }
        }

        int pick = ready_idx[sched_select(ready, nr, algo)];
        jobs[pick].start_ms  = now;
        jobs[pick].finish_ms = now + jobs[pick].burst_ms;
        slot_free[s] = jobs[pick].finish_ms;
        done[pick] = 1;
    }

    double wsum = 0, tsum = 0, csum = 0, lsum = 0;
    for (int i = 0; i < n; i++) {
        long w = jobs[i].start_ms - jobs[i].arrival_ms;
        wsum += (double)w;
        tsum += (double)(jobs[i].finish_ms - jobs[i].arrival_ms);
        if (jobs[i].priority == SCHED_MIN_PRIO) {
            csum += (double)w;
            r.critical_count++;
        }
        if (jobs[i].priority == SCHED_MAX_PRIO) {
            lsum += (double)w;
            r.low_count++;
        }
        if (jobs[i].finish_ms > r.makespan_ms)
            r.makespan_ms = jobs[i].finish_ms;
    }
    r.avg_wait_ms       = wsum / n;
    r.avg_turnaround_ms = tsum / n;
    r.avg_wait_critical_ms = r.critical_count ? csum / r.critical_count : 0.0;
    r.avg_wait_low_ms = r.low_count ? lsum / r.low_count : 0.0;

    free(slot_free);
    free(done);
    free(ready);
    free(ready_idx);
    return r;
}

/* ramp-up times (ms) of the default fleet: hydro, coal, CCGT, peaker,
 * solar, wind. Same values as the built-in units in generators.c */
static const long fleet_ramp_ms[] = { 1500, 5000, 3500, 800, 1200, 1000 };

static unsigned next_rand(unsigned *s)   /* xorshift32, reentrant */
{
    unsigned x = *s ? *s : 2463534242u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

void sched_make_workload(sched_job_t *jobs, int n, unsigned seed,
                         double mean_interarrival_ms)
{
    unsigned s = seed * 2654435761u + 1u;
    long t = 0;
    int nf = (int)(sizeof fleet_ramp_ms / sizeof fleet_ramp_ms[0]);
    for (int i = 0; i < n; i++) {
        double u = (next_rand(&s) % 1000000u + 1u) / 1000001.0;
        t += (long)(-mean_interarrival_ms * log(u));
        jobs[i].id         = i + 1;
        jobs[i].arrival_ms = t;
        jobs[i].burst_ms   = fleet_ramp_ms[next_rand(&s) % (unsigned)nf];
        jobs[i].priority   = SCHED_MIN_PRIO + (int)(next_rand(&s) % 5u);
        jobs[i].start_ms   = jobs[i].finish_ms = -1;
    }
}
