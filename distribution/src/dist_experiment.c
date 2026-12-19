/*
 * dist_experiment.c - M6 experiment: Round Robin vs SJF for feeder requests
 * Owner: Umair Aslam (242791)
 *
 *   X axis: number of feeder service requests (5 .. 160)
 *   Y axis: average waiting time in ms (time in the queue, not being served)
 *   also  : average response time (arrival -> first served), where RR wins
 *
 * For every X, TRIALS random workloads (identical for both algorithms)
 * run through dsched_simulate() with one crew and a 500 ms quantum,
 * exactly what the live dispatcher does.
 *
 * CSV: n,rr_wait,sjf_wait,rr_response,sjf_response,rr_turnaround,sjf_turnaround
 */
#include "dist_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TRIALS 50
#define MEAN_INTERARRIVAL_MS 2000.0

int main(int argc, char **argv)
{
    const char *out = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "o:")) != -1)
        if (opt == 'o') out = optarg;
    FILE *f = out ? fopen(out, "w") : stdout;
    if (!f) { perror(out); return 1; }

    static const int sizes[] = { 5, 10, 20, 40, 80, 160 };
    fprintf(f, "n,rr_wait,sjf_wait,rr_response,sjf_response,rr_turnaround,"
               "sjf_turnaround\n");
    for (unsigned k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
        int n = sizes[k];
        dsched_job_t *a = malloc((size_t)n * sizeof *a);
        dsched_job_t *b = malloc((size_t)n * sizeof *b);
        double m[6] = {0};
        for (int t = 0; t < TRIALS; t++) {
            dsched_make_workload(a, n, (unsigned)(7000 * n + t), MEAN_INTERARRIVAL_MS);
            memcpy(b, a, (size_t)n * sizeof *a);
            dsched_result_t rr  = dsched_simulate(a, n, DSCHED_RR, DSCHED_QUANTUM_MS);
            dsched_result_t sjf = dsched_simulate(b, n, DSCHED_SJF, DSCHED_QUANTUM_MS);
            m[0] += rr.avg_wait_ms;       m[1] += sjf.avg_wait_ms;
            m[2] += rr.avg_response_ms;   m[3] += sjf.avg_response_ms;
            m[4] += rr.avg_turnaround_ms; m[5] += sjf.avg_turnaround_ms;
        }
        fprintf(f, "%d", n);
        for (int j = 0; j < 6; j++)
            fprintf(f, ",%.1f", m[j] / TRIALS);
        fprintf(f, "\n");
        free(a);
        free(b);
    }
    if (out) {
        fclose(f);
        fprintf(stderr, "wrote %s\n", out);
    }
    return 0;
}
