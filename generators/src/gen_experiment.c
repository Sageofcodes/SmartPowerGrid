/*
 * gen_experiment.c - M6 experiment: FCFS vs Priority for generator starts
 * Owner: Hamza (242812)
 *
 *   X axis: number of generator start requests (5 .. 160)
 *   Y axis: average waiting time in ms (arrival -> start of ramp-up)
 *
 * For every X, TRIALS random workloads are generated (same seeds for
 * both algorithms so the comparison is fair) and run through
 * sched_simulate() with GEN_START_SLOTS parallel start slots, exactly
 * the limit the semaphore enforces in the live module.
 *
 * Output: CSV on stdout (or -o file). tools/plot_experiment.py draws it.
 *   n,fcfs_wait,prio_wait,fcfs_wait_critical,prio_wait_critical,
 *   fcfs_turnaround,prio_turnaround,fcfs_wait_low,prio_wait_low
 * (critical = priority 1 requests, low = priority 5 requests)
 */
#include "generators.h"
#include "scheduling.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TRIALS 50
#define MEAN_INTERARRIVAL_MS 1000.0

int main(int argc, char **argv)
{
    const char *out = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "o:")) != -1)
        if (opt == 'o') out = optarg;
    FILE *f = out ? fopen(out, "w") : stdout;
    if (!f) { perror(out); return 1; }

    static const int sizes[] = { 5, 10, 20, 40, 80, 160 };
    int ns = (int)(sizeof sizes / sizeof sizes[0]);

    fprintf(f, "n,fcfs_wait,prio_wait,fcfs_wait_critical,prio_wait_critical,"
               "fcfs_turnaround,prio_turnaround,fcfs_wait_low,prio_wait_low\n");
    for (int k = 0; k < ns; k++) {
        int n = sizes[k];
        sched_job_t *a = malloc((size_t)n * sizeof *a);
        sched_job_t *b = malloc((size_t)n * sizeof *b);
        double fw = 0, pw = 0, fc = 0, pc = 0, ft = 0, pt = 0, fl = 0, pl = 0;
        int crit_trials = 0, low_trials = 0;
        for (int t = 0; t < TRIALS; t++) {
            sched_make_workload(a, n, (unsigned)(1000 * n + t), MEAN_INTERARRIVAL_MS);
            memcpy(b, a, (size_t)n * sizeof *a);
            sched_result_t rf = sched_simulate(a, n, SCHED_FCFS, GEN_START_SLOTS);
            sched_result_t rp = sched_simulate(b, n, SCHED_PRIORITY, GEN_START_SLOTS);
            fw += rf.avg_wait_ms;         pw += rp.avg_wait_ms;
            ft += rf.avg_turnaround_ms;   pt += rp.avg_turnaround_ms;
            if (rf.critical_count) {
                fc += rf.avg_wait_critical_ms;
                pc += rp.avg_wait_critical_ms;
                crit_trials++;
            }
            if (rf.low_count) {
                fl += rf.avg_wait_low_ms;
                pl += rp.avg_wait_low_ms;
                low_trials++;
            }
        }
        if (!crit_trials) crit_trials = 1;
        if (!low_trials) low_trials = 1;
        fprintf(f, "%d,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n", n, fw / TRIALS,
                pw / TRIALS, fc / crit_trials, pc / crit_trials, ft / TRIALS,
                pt / TRIALS, fl / low_trials, pl / low_trials);
        free(a);
        free(b);
    }
    if (out) {
        fclose(f);
        fprintf(stderr, "wrote %s\n", out);
    }
    return 0;
}
