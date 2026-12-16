#ifndef METER_SCHEDULER_H
#define METER_SCHEDULER_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Time unit used across the Stage 4D scheduling simulation:
//   1 simulation tick = 1 ms of simulated CPU processing time for a meter/billing job.
// All time and duration fields use 64-bit signed integers (std::int64_t) with explicit
// overflow validation.
// Note: This module simulates CPU job scheduling on MeterJob workloads independently
// of Linux kernel scheduling of meter_controller, meter_worker, and billing_worker.

struct MeterJob {
    int job_id = 0;
    std::int64_t arrival_time = 0;
    std::int64_t burst_time = 0;
    std::int64_t remaining_time = 0;
    std::int64_t completion_time = 0;
    std::int64_t turnaround_time = 0;
    std::int64_t waiting_time = 0;
};

struct ScheduleResult {
    std::string algorithm_name;
    std::vector<MeterJob> jobs;
    std::int64_t total_execution_time = 0; // Makespan from t = 0 until last job completes
    std::int64_t cpu_busy_time = 0;        // Sum of burst times of all scheduled jobs
    double average_waiting_time = 0.0;
    double average_turnaround_time = 0.0;
};

// Preemptive Shortest Remaining Time First (SRTF).
// Tie-breaking rule when two available jobs have equal remaining_time:
//   1. Earlier arrival_time (keeps an already-running job over a new arrival)
//   2. Smaller job_id
bool schedule_srtf(const std::vector<MeterJob> &input,
                   ScheduleResult &result,
                   std::string &error_msg);

// Non-preemptive Highest Response Ratio Next (HRRN).
// Response Ratio = (Waiting Time + Burst Time) / Burst Time.
// Tie-breaking rule when two available jobs have equal response ratio:
//   1. Earlier arrival_time
//   2. Smaller job_id
bool schedule_hrrn(const std::vector<MeterJob> &input,
                   ScheduleResult &result,
                   std::string &error_msg);

// Generate a reproducible sequence of `num_jobs` meter/billing jobs using a
// fixed deterministic PRNG seed so SRTF and HRRN run on identical workloads.
std::vector<MeterJob> generate_meter_workload(std::size_t num_jobs);

// Print a formatted per-job scheduling table and summary metrics to stdout.
void print_schedule_table(const ScheduleResult &result);

#endif // METER_SCHEDULER_H
