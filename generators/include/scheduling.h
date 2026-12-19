/*
 * scheduling.h - M6 algorithms for generator start requests
 * Owner: Hamza (242812)
 *
 * FCFS     : the request that arrived first is started first.
 * PRIORITY : non-preemptive; lowest priority number (1 = critical) first,
 *            ties broken by arrival time (i.e. FCFS inside a priority).
 *
 * Both are used in two places:
 *   - sched_select() is called by the live dispatch thread to choose the
 *     next queued request whenever a start slot (semaphore) is free.
 *   - sched_simulate() replays a workload on a simulated clock with the
 *     same number of slots, used by the experiment and the GUI graph.
 */
#ifndef SCHEDULING_H
#define SCHEDULING_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { SCHED_FCFS = 0, SCHED_PRIORITY = 1 } sched_algo_t;

#define SCHED_MIN_PRIO 1   /* critical   */
#define SCHED_MAX_PRIO 5   /* lowest     */

typedef struct {
    int  id;
    int  priority;     /* 1..5, 1 = highest                        */
    long arrival_ms;
    long burst_ms;     /* generator ramp-up time                   */
    long start_ms;     /* filled by scheduler, -1 while waiting    */
    long finish_ms;
} sched_job_t;

typedef struct {
    double avg_wait_ms;
    double avg_turnaround_ms;
    double avg_wait_critical_ms;   /* priority 1 jobs only */
    int    critical_count;
    double avg_wait_low_ms;        /* priority 5 jobs only */
    int    low_count;
    long   makespan_ms;
} sched_result_t;

const char *sched_algo_name(sched_algo_t a);

/* index of the job to run next among q[0..n-1], or -1 if n == 0 */
int sched_select(const sched_job_t *q, int n, sched_algo_t algo);

/* run jobs[0..n-1] non-preemptively on `slots` parallel start crews.
 * jobs[].start_ms / finish_ms are filled in. Returns summary metrics. */
sched_result_t sched_simulate(sched_job_t *jobs, int n, sched_algo_t algo,
                              int slots);

/* reproducible workload: n requests, exponential inter-arrival with the
 * given mean, bursts drawn from the generator fleet ramp times,
 * priorities uniform in 1..5. Uses its own PRNG state (thread-safe). */
void sched_make_workload(sched_job_t *jobs, int n, unsigned seed,
                         double mean_interarrival_ms);

#ifdef __cplusplus
}
#endif
#endif
