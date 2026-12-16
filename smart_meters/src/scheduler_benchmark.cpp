#include "meter_scheduler.h"

#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

bool approx_equal(double a, double b, double eps = 1e-9) {
    return std::fabs(a - b) <= eps;
}

bool check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        return false;
    }
    std::printf("PASS: %s\n", label);
    return true;
}

const MeterJob *find_job(const ScheduleResult &res, int job_id) {
    for (const MeterJob &j : res.jobs) {
        if (j.job_id == job_id) {
            return &j;
        }
    }
    return nullptr;
}

bool verify_job_metrics(const MeterJob *j,
                        std::int64_t exp_c,
                        std::int64_t exp_tat,
                        std::int64_t exp_wt,
                        const char *label) {
    if (j == nullptr) {
        std::fprintf(stderr, "FAIL: missing job for %s\n", label);
        return false;
    }
    bool ok = (j->completion_time == exp_c &&
               j->turnaround_time == exp_tat &&
               j->waiting_time == exp_wt &&
               j->remaining_time == 0);
    if (!ok) {
        std::fprintf(stderr,
                     "FAIL: %s (got C=%" PRId64 " TAT=%" PRId64 " WT=%" PRId64
                     ", expected C=%" PRId64 " TAT=%" PRId64 " WT=%" PRId64 ")\n",
                     label, j->completion_time, j->turnaround_time, j->waiting_time,
                     exp_c, exp_tat, exp_wt);
        return false;
    }
    return true;
}

bool run_unit_tests() {
    std::printf("=== Stage 4D Scheduler Unit Tests ===\n");
    bool all_ok = true;
    std::string err;

    // 1. Empty job input
    {
        std::vector<MeterJob> empty;
        ScheduleResult srtf_res, hrrn_res;
        all_ok &= check(schedule_srtf(empty, srtf_res, err) &&
                        srtf_res.jobs.empty() &&
                        srtf_res.total_execution_time == 0 &&
                        approx_equal(srtf_res.average_waiting_time, 0.0) &&
                        approx_equal(srtf_res.average_turnaround_time, 0.0),
                        "SRTF empty input");
        all_ok &= check(schedule_hrrn(empty, hrrn_res, err) &&
                        hrrn_res.jobs.empty() &&
                        hrrn_res.total_execution_time == 0 &&
                        approx_equal(hrrn_res.average_waiting_time, 0.0) &&
                        approx_equal(hrrn_res.average_turnaround_time, 0.0),
                        "HRRN empty input");
    }

    // 2. Single job (with non-zero arrival time)
    {
        std::vector<MeterJob> one = {{1, 5, 8, 8, 0, 0, 0}};
        ScheduleResult srtf_res, hrrn_res;
        bool ok = schedule_srtf(one, srtf_res, err) &&
                  verify_job_metrics(find_job(srtf_res, 1), 13, 8, 0, "SRTF single job") &&
                  srtf_res.total_execution_time == 13 &&
                  srtf_res.cpu_busy_time == 8;
        all_ok &= check(ok, "SRTF single job");

        ok = schedule_hrrn(one, hrrn_res, err) &&
             verify_job_metrics(find_job(hrrn_res, 1), 13, 8, 0, "HRRN single job") &&
             hrrn_res.total_execution_time == 13 &&
             hrrn_res.cpu_busy_time == 8;
        all_ok &= check(ok, "HRRN single job");
    }

    // 3 & 6. Multiple jobs + SRTF preemption
    {
        std::vector<MeterJob> jobs = {
            {1, 0, 8, 8, 0, 0, 0},
            {2, 1, 4, 4, 0, 0, 0},
            {3, 2, 9, 9, 0, 0, 0},
            {4, 3, 5, 5, 0, 0, 0},
        };
        ScheduleResult srtf_res, hrrn_res;
        bool ok = schedule_srtf(jobs, srtf_res, err) &&
                  verify_job_metrics(find_job(srtf_res, 1), 17, 17, 9, "SRTF preemption J1") &&
                  verify_job_metrics(find_job(srtf_res, 2), 5, 4, 0, "SRTF preemption J2") &&
                  verify_job_metrics(find_job(srtf_res, 3), 26, 24, 15, "SRTF preemption J3") &&
                  verify_job_metrics(find_job(srtf_res, 4), 10, 7, 2, "SRTF preemption J4") &&
                  approx_equal(srtf_res.average_waiting_time, 6.5) &&
                  approx_equal(srtf_res.average_turnaround_time, 13.0);
        all_ok &= check(ok, "SRTF preemption & calculations");

        ok = schedule_hrrn(jobs, hrrn_res, err) &&
             verify_job_metrics(find_job(hrrn_res, 1), 8, 8, 0, "HRRN J1") &&
             verify_job_metrics(find_job(hrrn_res, 2), 12, 11, 7, "HRRN J2") &&
             verify_job_metrics(find_job(hrrn_res, 4), 17, 14, 9, "HRRN J4") &&
             verify_job_metrics(find_job(hrrn_res, 3), 26, 24, 15, "HRRN J3") &&
             approx_equal(hrrn_res.average_waiting_time, 7.75) &&
             approx_equal(hrrn_res.average_turnaround_time, 14.25);
        all_ok &= check(ok, "HRRN non-preemptive & calculations");
    }

    // 4. Simultaneous arrivals (tie-breaking by smaller job_id when tied)
    {
        std::vector<MeterJob> sim = {
            {30, 2, 6, 6, 0, 0, 0},
            {10, 2, 3, 3, 0, 0, 0},
            {20, 2, 3, 3, 0, 0, 0},
        };
        ScheduleResult srtf_res, hrrn_res;
        bool ok = schedule_srtf(sim, srtf_res, err) &&
                  verify_job_metrics(find_job(srtf_res, 10), 5, 3, 0, "SRTF sim J10") &&
                  verify_job_metrics(find_job(srtf_res, 20), 8, 6, 3, "SRTF sim J20") &&
                  verify_job_metrics(find_job(srtf_res, 30), 14, 12, 6, "SRTF sim J30");
        all_ok &= check(ok, "SRTF simultaneous arrivals tie-break");

        ok = schedule_hrrn(sim, hrrn_res, err) &&
             verify_job_metrics(find_job(hrrn_res, 10), 5, 3, 0, "HRRN sim J10") &&
             verify_job_metrics(find_job(hrrn_res, 20), 8, 6, 3, "HRRN sim J20") &&
             verify_job_metrics(find_job(hrrn_res, 30), 14, 12, 6, "HRRN sim J30");
        all_ok &= check(ok, "HRRN simultaneous arrivals tie-break");
    }

    // 5. Equal burst times (earlier arrival, then smaller job_id)
    {
        std::vector<MeterJob> eq = {
            {1, 0, 5, 5, 0, 0, 0},
            {2, 2, 5, 5, 0, 0, 0},
            {3, 2, 5, 5, 0, 0, 0},
        };
        ScheduleResult srtf_res, hrrn_res;
        bool ok = schedule_srtf(eq, srtf_res, err) &&
                  verify_job_metrics(find_job(srtf_res, 1), 5, 5, 0, "SRTF eq J1") &&
                  verify_job_metrics(find_job(srtf_res, 2), 10, 8, 3, "SRTF eq J2") &&
                  verify_job_metrics(find_job(srtf_res, 3), 15, 13, 8, "SRTF eq J3");
        all_ok &= check(ok, "SRTF equal burst times");

        ok = schedule_hrrn(eq, hrrn_res, err) &&
             verify_job_metrics(find_job(hrrn_res, 1), 5, 5, 0, "HRRN eq J1") &&
             verify_job_metrics(find_job(hrrn_res, 2), 10, 8, 3, "HRRN eq J2") &&
             verify_job_metrics(find_job(hrrn_res, 3), 15, 13, 8, "HRRN eq J3");
        all_ok &= check(ok, "HRRN equal burst times");
    }

    // 7. HRRN response-ratio selection beats pure shortest-burst when an older job ages
    {
        std::vector<MeterJob> aging = {
            {1, 0, 10, 10, 0, 0, 0},
            {2, 1, 5, 5, 0, 0, 0},
            {3, 8, 3, 3, 0, 0, 0},
        };
        ScheduleResult hrrn_res;
        bool ok = schedule_hrrn(aging, hrrn_res, err) &&
                  verify_job_metrics(find_job(hrrn_res, 1), 10, 10, 0, "HRRN aging J1") &&
                  verify_job_metrics(find_job(hrrn_res, 2), 15, 14, 9, "HRRN aging J2") &&
                  verify_job_metrics(find_job(hrrn_res, 3), 18, 10, 7, "HRRN aging J3");
        all_ok &= check(ok, "HRRN response-ratio aging selection");
    }

    // 8. Large 64-bit values beyond 32-bit int range & 128-bit exact HRRN comparison
    //    (would overflow int32, int64 cross-multiplication, and lose precision in double)
    {
        constexpr std::int64_t T_RUN = 4000000000000000000LL;   // 4e18
        constexpr std::int64_t B2    = 2000000000000000001LL;   // 2e18 + 1 (ratio = 1 + 4e18/(2e18+1))
        constexpr std::int64_t B3    = 2000000000000000000LL;   // 2e18     (ratio = 1 + 4e18/2e18 = 3.0)
        std::vector<MeterJob> large = {
            {1, 0, T_RUN, T_RUN, 0, 0, 0},
            {2, 0, B2, B2, 0, 0, 0},
            {3, 0, B3, B3, 0, 0, 0},
        };
        // At t=0: J3 has smallest burst (2e18) -> both SRTF and HRRN pick J3 first [0..2e18],
        // wait let's test HRRN at t=4e18 by giving J1 a smaller burst so J1 runs at t=0,
        // and J2/J3 arrive at t=0 after J1 starts? At t=0, J1 must be chosen first:
        // let J1 burst = 1000000000000LL, arrive at 0; J2 arrive at 1, burst=2e18+1; J3 arrive at 1, burst=2e18?
        // Better: J1 arrives at 0 with burst = 4e18 (sole job at t=0!), J2 and J3 arrive at t=1!
        large = {
            {1, 0, T_RUN, T_RUN, 0, 0, 0},
            {2, 1, B2, B2, 0, 0, 0},
            {3, 1, B3, B3, 0, 0, 0},
        };
        // Under HRRN:
        //   t=0: only J1 is ready -> J1 runs [0 .. 4e18]
        //   t=4e18: J2 wait = 4e18-1, burst = 2e18+1; J3 wait = 4e18-1, burst = 2e18.
        //   J3 has strictly higher ratio (smaller burst, same wait) -> J3 runs [4e18 .. 6e18],
        //   then J2 runs [6e18 .. 8e18+1]. Both complete > INT32_MAX, total makespan = 8e18+1 < INT64_MAX.
        ScheduleResult srtf_res, hrrn_res;
        bool ok = schedule_hrrn(large, hrrn_res, err) &&
                  verify_job_metrics(find_job(hrrn_res, 1), T_RUN, T_RUN, 0, "HRRN 64-bit J1") &&
                  verify_job_metrics(find_job(hrrn_res, 3), T_RUN + B3, T_RUN + B3 - 1, T_RUN - 1, "HRRN 64-bit J3") &&
                  verify_job_metrics(find_job(hrrn_res, 2), T_RUN + B3 + B2, T_RUN + B3 + B2 - 1, T_RUN + B3 - 1, "HRRN 64-bit J2") &&
                  hrrn_res.total_execution_time == (T_RUN + B3 + B2);
        all_ok &= check(ok, "HRRN extreme 64-bit values & exact 128-bit ratio");

        // Under SRTF:
        //   t=0: J1 runs [0..1] (rem = 4e18-1); at t=1: J3 (2e18) < J2 (2e18+1) < J1 (4e18-1)
        //   J3 runs [1 .. 2e18+1], J2 runs [2e18+1 .. 4e18+2], J1 runs [4e18+2 .. 8e18+1].
        ok = schedule_srtf(large, srtf_res, err) &&
             verify_job_metrics(find_job(srtf_res, 3), 1 + B3, B3, 0, "SRTF 64-bit J3") &&
             verify_job_metrics(find_job(srtf_res, 2), 1 + B3 + B2, B3 + B2, B3, "SRTF 64-bit J2") &&
             verify_job_metrics(find_job(srtf_res, 1), T_RUN + B3 + B2, T_RUN + B3 + B2, B3 + B2, "SRTF 64-bit J1") &&
             srtf_res.total_execution_time == (T_RUN + B3 + B2);
        all_ok &= check(ok, "SRTF extreme 64-bit values & preemption");
    }

    // 9. Input validation & overflow rejection checks
    {
        constexpr std::int64_t I64_MAX = std::numeric_limits<std::int64_t>::max();
        constexpr std::int64_t I64_MIN = std::numeric_limits<std::int64_t>::min();
        ScheduleResult res;

        std::vector<MeterJob> bad_burst = {{1, 0, 0, 0, 0, 0, 0}};
        std::vector<MeterJob> bad_arrival = {{1, -1, 4, 4, 0, 0, 0}};
        std::vector<MeterJob> min_arrival = {{1, I64_MIN, 4, 4, 0, 0, 0}};
        std::vector<MeterJob> dup_id = {{1, 0, 3, 3, 0, 0, 0}, {1, 2, 4, 4, 0, 0, 0}};
        std::vector<MeterJob> single_overflow = {{1, I64_MAX, 1, 1, 0, 0, 0}};
        std::vector<MeterJob> sum_burst_overflow = {
            {1, 0, (I64_MAX / 2) + 10, (I64_MAX / 2) + 10, 0, 0, 0},
            {2, 0, (I64_MAX / 2) + 10, (I64_MAX / 2) + 10, 0, 0, 0},
        };
        std::vector<MeterJob> makespan_overflow = {
            {1, I64_MAX - 10, 5, 5, 0, 0, 0},
            {2, I64_MAX - 10, 6, 6, 0, 0, 0},
        };

        all_ok &= check(!schedule_srtf(bad_burst, res, err) && !err.empty(), "Reject zero burst time");
        all_ok &= check(!schedule_hrrn(bad_arrival, res, err) && !err.empty(), "Reject negative arrival time");
        all_ok &= check(!schedule_srtf(min_arrival, res, err) && !err.empty(), "Reject INT64_MIN arrival time");
        all_ok &= check(!schedule_srtf(dup_id, res, err) && !err.empty(), "Reject duplicate job_id");
        all_ok &= check(!schedule_srtf(single_overflow, res, err) && !err.empty(),
                        "SRTF rejects arrival + burst > INT64_MAX");
        all_ok &= check(!schedule_hrrn(single_overflow, res, err) && !err.empty(),
                        "HRRN rejects arrival + burst > INT64_MAX");
        all_ok &= check(!schedule_srtf(sum_burst_overflow, res, err) && !err.empty(),
                        "SRTF rejects total burst sum > INT64_MAX");
        all_ok &= check(!schedule_hrrn(sum_burst_overflow, res, err) && !err.empty(),
                        "HRRN rejects total burst sum > INT64_MAX");
        all_ok &= check(!schedule_srtf(makespan_overflow, res, err) && !err.empty(),
                        "SRTF rejects makespan > INT64_MAX");
        all_ok &= check(!schedule_hrrn(makespan_overflow, res, err) && !err.empty(),
                        "HRRN rejects makespan > INT64_MAX");
    }

    return all_ok;
}

bool ensure_results_dir() {
    struct stat st {};
    if (stat("results", &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    return mkdir("results", 0755) == 0;
}

bool run_comparison_and_export_csv() {
    // Print sample comparison table on a 6-job meter/billing workload.
    const std::vector<MeterJob> sample_jobs = {
        {101, 0, 12, 12, 0, 0, 0},
        {102, 2, 5, 5, 0, 0, 0},
        {103, 3, 8, 8, 0, 0, 0},
        {104, 5, 3, 3, 0, 0, 0},
        {105, 8, 10, 10, 0, 0, 0},
        {106, 10, 4, 4, 0, 0, 0},
    };

    ScheduleResult sample_srtf, sample_hrrn;
    std::string err;
    if (!schedule_srtf(sample_jobs, sample_srtf, err) ||
        !schedule_hrrn(sample_jobs, sample_hrrn, err)) {
        std::fprintf(stderr, "Sample schedule error: %s\n", err.c_str());
        return false;
    }

    std::printf("\n=== Sample 6-Job Meter/Billing Schedule Comparison (time unit: ms) ===\n");
    print_schedule_table(sample_srtf);
    print_schedule_table(sample_hrrn);

    if (!ensure_results_dir()) {
        std::perror("create results directory");
        return false;
    }

    const char *csv_path = "results/scheduling_comparison.csv";
    FILE *fp = std::fopen(csv_path, "w");
    if (fp == nullptr) {
        std::perror("fopen scheduling_comparison.csv");
        return false;
    }

    std::fprintf(fp,
                 "num_jobs,srtf_avg_wait_ms,srtf_avg_turnaround_ms,srtf_makespan_ms,"
                 "hrrn_avg_wait_ms,hrrn_avg_turnaround_ms,hrrn_makespan_ms\n");

    std::printf("\n=== Workload Scaling Comparison (SRTF vs HRRN) ===\n");
    std::printf("%-10s %-14s %-16s %-14s %-16s\n",
                "Jobs", "SRTF_AvgWT", "SRTF_AvgTAT", "HRRN_AvgWT", "HRRN_AvgTAT");
    std::printf("--------------------------------------------------------------------------\n");

    const std::vector<std::size_t> workload_sizes = {5, 10, 20, 40, 60, 80, 100};
    for (std::size_t count : workload_sizes) {
        std::vector<MeterJob> workload = generate_meter_workload(count);
        ScheduleResult srtf_res, hrrn_res;
        if (!schedule_srtf(workload, srtf_res, err) ||
            !schedule_hrrn(workload, hrrn_res, err)) {
            std::fprintf(stderr, "Workload %zu failed: %s\n", count, err.c_str());
            std::fclose(fp);
            return false;
        }

        std::printf("%-10zu %-14.2f %-16.2f %-14.2f %-16.2f\n",
                    count,
                    srtf_res.average_waiting_time,
                    srtf_res.average_turnaround_time,
                    hrrn_res.average_waiting_time,
                    hrrn_res.average_turnaround_time);

        std::fprintf(fp, "%zu,%.4f,%.4f,%" PRId64 ",%.4f,%.4f,%" PRId64 "\n",
                     count,
                     srtf_res.average_waiting_time,
                     srtf_res.average_turnaround_time,
                     srtf_res.total_execution_time,
                     hrrn_res.average_waiting_time,
                     hrrn_res.average_turnaround_time,
                     hrrn_res.total_execution_time);
    }

    if (std::fclose(fp) != 0) {
        std::perror("fclose scheduling_comparison.csv");
        return false;
    }

    std::printf("\nExported benchmark CSV: %s\n", csv_path);
    return true;
}

} // namespace

int main() {
    if (!run_unit_tests()) {
        std::fprintf(stderr, "Unit tests FAILED\n");
        return 1;
    }
    std::printf("ALL SCHEDULER UNIT TESTS PASSED\n");

    if (!run_comparison_and_export_csv()) {
        return 1;
    }
    return 0;
}
