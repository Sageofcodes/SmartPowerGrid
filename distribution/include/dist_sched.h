/*
 * dist_sched.h - M6 algorithms for feeder service requests
 * Owner: Umair Aslam (242791)
 *
 * ROUND ROBIN : preemptive. Requests are served in arrival order, at most
 *               one quantum at a time; an unfinished request goes to the
 *               back of the queue (behind anything that arrived meanwhile).
 * SJF         : non-preemptive Shortest Job First. The request with the
 *               shortest (remaining) service time runs to completion;
 *               ties go to the earlier arrival.
 *
 * One crew (the dispatcher) serves one request at a time.
 *   dsched_select()   is used by the live dispatch thread.
 *   dsched_simulate() replays a workload on a simulated clock for the
 *                     experiment graph (same selection rule).
 */
#ifndef DIST_SCHED_H
#define DIST_SCHED_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { DSCHED_RR = 0, DSCHED_SJF = 1 } dsched_algo_t;

#define DSCHED_QUANTUM_MS 500

typedef struct {
    int  id;
    long arrival_ms;
    long burst_ms;      /* total service time of the feeder operation */
    long start_ms;      /* first time it got the crew (response)      */
    long finish_ms;
} dsched_job_t;

/* what the selector needs to know about a queued request */
typedef struct {
    long          remaining_ms;
    unsigned long seq;   /* enqueue order; re-queued RR jobs get a new seq */
} dsched_entry_t;

typedef struct {
    double avg_wait_ms;        /* finish - arrival - burst  */
    double avg_response_ms;    /* first run - arrival       */
    double avg_turnaround_ms;  /* finish - arrival          */
    long   makespan_ms;
    int    dispatches;         /* slices handed to the crew */
} dsched_result_t;

const char *dsched_algo_name(dsched_algo_t a);

/* index of the entry to serve next, or -1 if n == 0 */
int dsched_select(const dsched_entry_t *q, int n, dsched_algo_t algo);

/* simulate jobs[0..n-1] (sorted by arrival) on one server */
dsched_result_t dsched_simulate(dsched_job_t *jobs, int n, dsched_algo_t algo,
                                long quantum_ms);

/* n requests, exponential inter-arrival with the given mean, service
 * times drawn from the feeder operation types. Reentrant PRNG. */
void dsched_make_workload(dsched_job_t *jobs, int n, unsigned seed,
                          double mean_interarrival_ms);

#ifdef __cplusplus
}
#endif
#endif
