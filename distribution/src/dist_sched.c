/*
 * dist_sched.c - Round Robin vs SJF for feeder service requests
 * Owner: Umair Aslam (242791)
 */
#include "dist_sched.h"
#include <math.h>
#include <stdlib.h>

const char *dsched_algo_name(dsched_algo_t a)
{
    return a == DSCHED_SJF ? "SJF" : "Round Robin";
}

int dsched_select(const dsched_entry_t *q, int n, dsched_algo_t algo)
{
    if (n <= 0)
        return -1;
    int best = 0;
    for (int i = 1; i < n; i++) {
        if (algo == DSCHED_SJF && q[i].remaining_ms != q[best].remaining_ms) {
            if (q[i].remaining_ms < q[best].remaining_ms)
                best = i;
        } else if (q[i].seq < q[best].seq) {
            best = i;            /* RR: front of the queue; SJF tie-break */
        }
    }
    return best;
}

dsched_result_t dsched_simulate(dsched_job_t *jobs, int n, dsched_algo_t algo,
                                long quantum_ms)
{
    dsched_result_t r = {0};
    if (n <= 0)
        return r;

    long          *rem   = malloc((size_t)n * sizeof *rem);
    int           *ready = malloc((size_t)n * sizeof *ready);   /* job idx */
    dsched_entry_t *ent  = malloc((size_t)n * sizeof *ent);
    int nready = 0, next = 0, done = 0;
    unsigned long seq = 0;
    long t = 0;

    for (int i = 0; i < n; i++) {
        rem[i] = jobs[i].burst_ms;
        jobs[i].start_ms = jobs[i].finish_ms = -1;
    }

#define ADMIT_UNTIL(time)                                              \
    while (next < n && jobs[next].arrival_ms <= (time)) {              \
        ready[nready] = next;                                          \
        ent[nready].remaining_ms = rem[next];                          \
        ent[nready].seq = seq++;                                       \
        nready++; next++;                                              \
    }

    while (done < n) {
        if (nready == 0 && t < jobs[next].arrival_ms)
            t = jobs[next].arrival_ms;            /* crew idles */
        ADMIT_UNTIL(t);

        int k = dsched_select(ent, nready, algo);
        int j = ready[k];
        ready[k] = ready[nready - 1];              /* remove from ready */
        ent[k] = ent[nready - 1];
        nready--;

        if (jobs[j].start_ms < 0)
            jobs[j].start_ms = t;
        long run = (algo == DSCHED_RR && rem[j] > quantum_ms) ? quantum_ms : rem[j];
        t += run;
        rem[j] -= run;
        r.dispatches++;

        ADMIT_UNTIL(t);                            /* arrivals first ... */
        if (rem[j] > 0) {                          /* ... then requeue   */
            ready[nready] = j;
            ent[nready].remaining_ms = rem[j];
            ent[nready].seq = seq++;
            nready++;
        } else {
            jobs[j].finish_ms = t;
            done++;
        }
    }
#undef ADMIT_UNTIL

    double w = 0, resp = 0, ta = 0;
    for (int i = 0; i < n; i++) {
        ta   += (double)(jobs[i].finish_ms - jobs[i].arrival_ms);
        w    += (double)(jobs[i].finish_ms - jobs[i].arrival_ms - jobs[i].burst_ms);
        resp += (double)(jobs[i].start_ms - jobs[i].arrival_ms);
        if (jobs[i].finish_ms > r.makespan_ms)
            r.makespan_ms = jobs[i].finish_ms;
    }
    r.avg_wait_ms = w / n;
    r.avg_response_ms = resp / n;
    r.avg_turnaround_ms = ta / n;
    free(rem);
    free(ready);
    free(ent);
    return r;
}

/* service times (ms) of the feeder operation types, same order and
 * values as dist_op_burst_ms[] in distribution.c:
 * SWITCH, TRANSFER, INSPECT, RESTORE, MAINTENANCE */
static const long op_burst_ms[] = { 400, 1000, 1500, 2500, 4000 };

static unsigned next_rand(unsigned *s)
{
    unsigned x = *s ? *s : 2463534242u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

void dsched_make_workload(dsched_job_t *jobs, int n, unsigned seed,
                          double mean_interarrival_ms)
{
    unsigned s = seed * 2654435761u + 7u;
    long t = 0;
    for (int i = 0; i < n; i++) {
        double u = (next_rand(&s) % 1000000u + 1u) / 1000001.0;
        t += (long)(-mean_interarrival_ms * log(u));
        jobs[i].id = i + 1;
        jobs[i].arrival_ms = t;
        jobs[i].burst_ms = op_burst_ms[next_rand(&s) % 5u];
        jobs[i].start_ms = jobs[i].finish_ms = -1;
    }
}
