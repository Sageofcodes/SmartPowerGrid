#include "meter_scheduler.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <unordered_set>

namespace {

constexpr std::int64_t MAX_TIME = std::numeric_limits<std::int64_t>::max();

struct UInt128 {
    std::uint64_t hi = 0;
    std::uint64_t lo = 0;
};

bool checked_add_i64(std::int64_t a, std::int64_t b, std::int64_t &out) {
    if (b > 0 && a > MAX_TIME - b) {
        return false;
    }
    if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) {
        return false;
    }
    out = a + b;
    return true;
}

bool checked_sub_i64(std::int64_t a, std::int64_t b, std::int64_t &out) {
    if (b < 0 && a > MAX_TIME + b) {
        return false;
    }
    if (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b) {
        return false;
    }
    out = a - b;
    return true;
}

// Exact unsigned 64x64 -> 128-bit multiplication in portable standard C++17.
UInt128 mul_u64(std::uint64_t a, std::uint64_t b) {
    const std::uint64_t a_lo = a & 0xFFFFFFFFULL;
    const std::uint64_t a_hi = a >> 32;
    const std::uint64_t b_lo = b & 0xFFFFFFFFULL;
    const std::uint64_t b_hi = b >> 32;

    const std::uint64_t p0 = a_lo * b_lo;
    const std::uint64_t p1 = a_lo * b_hi;
    const std::uint64_t p2 = a_hi * b_lo;
    const std::uint64_t p3 = a_hi * b_hi;

    const std::uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);

    UInt128 res {};
    res.lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    res.hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    return res;
}

void add_u128_u64(UInt128 &acc, std::uint64_t val) {
    const std::uint64_t prev_lo = acc.lo;
    acc.lo += val;
    if (acc.lo < prev_lo) {
        acc.hi++;
    }
}

int compare_u128(const UInt128 &a, const UInt128 &b) {
    if (a.hi != b.hi) {
        return (a.hi > b.hi) ? 1 : -1;
    }
    if (a.lo != b.lo) {
        return (a.lo > b.lo) ? 1 : -1;
    }
    return 0;
}

double u128_to_double(const UInt128 &v) {
    // 2^64 == 18446744073709551616.0
    return static_cast<double>(v.hi) * 18446744073709551616.0 + static_cast<double>(v.lo);
}

bool validate_jobs(const std::vector<MeterJob> &input, std::string &error_msg) {
    std::unordered_set<int> seen_ids;
    seen_ids.reserve(input.size());

    std::int64_t burst_sum = 0;

    for (std::size_t i = 0; i < input.size(); i++) {
        const MeterJob &job = input[i];
        if (job.job_id < 0) {
            error_msg = "job_id must be non-negative";
            return false;
        }
        if (job.arrival_time < 0) {
            error_msg = "arrival_time must be non-negative";
            return false;
        }
        if (job.burst_time <= 0) {
            error_msg = "burst_time must be strictly positive";
            return false;
        }
        std::int64_t min_completion = 0;
        if (!checked_add_i64(job.arrival_time, job.burst_time, min_completion)) {
            error_msg = "job arrival_time + burst_time exceeds int64_t range";
            return false;
        }
        if (!checked_add_i64(burst_sum, job.burst_time, burst_sum)) {
            error_msg = "total CPU burst_time across workload exceeds int64_t range";
            return false;
        }
        if (!seen_ids.insert(job.job_id).second) {
            error_msg = "duplicate job_id in workload";
            return false;
        }
    }
    return true;
}

void finalize_metrics(ScheduleResult &result) {
    if (result.jobs.empty()) {
        result.total_execution_time = 0;
        result.cpu_busy_time = 0;
        result.average_waiting_time = 0.0;
        result.average_turnaround_time = 0.0;
        return;
    }

    UInt128 total_wait {};
    UInt128 total_turnaround {};
    std::int64_t total_burst = 0;
    std::int64_t max_completion = 0;

    for (const MeterJob &job : result.jobs) {
        add_u128_u64(total_wait, static_cast<std::uint64_t>(job.waiting_time));
        add_u128_u64(total_turnaround, static_cast<std::uint64_t>(job.turnaround_time));
        total_burst += job.burst_time;
        if (job.completion_time > max_completion) {
            max_completion = job.completion_time;
        }
    }

    const double count = static_cast<double>(result.jobs.size());
    result.total_execution_time = max_completion;
    result.cpu_busy_time = total_burst;
    result.average_waiting_time = u128_to_double(total_wait) / count;
    result.average_turnaround_time = u128_to_double(total_turnaround) / count;
}

// Comparator for SRTF ready-job selection:
//   1. Smaller remaining_time
//   2. Earlier arrival_time
//   3. Smaller job_id
bool srtf_better(const MeterJob &a, const MeterJob &b) {
    if (a.remaining_time != b.remaining_time) {
        return a.remaining_time < b.remaining_time;
    }
    if (a.arrival_time != b.arrival_time) {
        return a.arrival_time < b.arrival_time;
    }
    return a.job_id < b.job_id;
}

// Comparator for HRRN ready-job selection at `current_time`:
//   Response Ratio = (waiting + burst) / burst = 1 + waiting / burst.
// Compares waiting_a / burst_a vs waiting_b / burst_b using exact 128-bit
// cross-multiplication so large 64-bit times never overflow or lose precision:
//   1. Higher response ratio
//   2. Earlier arrival_time
//   3. Smaller job_id
bool hrrn_better(const MeterJob &a, const MeterJob &b, std::int64_t current_time) {
    const std::uint64_t wait_a = static_cast<std::uint64_t>(current_time - a.arrival_time);
    const std::uint64_t wait_b = static_cast<std::uint64_t>(current_time - b.arrival_time);

    const UInt128 lhs = mul_u64(wait_a, static_cast<std::uint64_t>(b.burst_time));
    const UInt128 rhs = mul_u64(wait_b, static_cast<std::uint64_t>(a.burst_time));

    const int cmp = compare_u128(lhs, rhs);
    if (cmp != 0) {
        return cmp > 0;
    }
    if (a.arrival_time != b.arrival_time) {
        return a.arrival_time < b.arrival_time;
    }
    return a.job_id < b.job_id;
}

} // namespace

bool schedule_srtf(const std::vector<MeterJob> &input,
                   ScheduleResult &result,
                   std::string &error_msg) {
    error_msg.clear();
    if (!validate_jobs(input, error_msg)) {
        result = ScheduleResult{};
        return false;
    }

    result = ScheduleResult{};
    result.algorithm_name = "SRTF (Preemptive)";
    result.jobs = input;

    for (MeterJob &job : result.jobs) {
        job.remaining_time = job.burst_time;
        job.completion_time = 0;
        job.turnaround_time = 0;
        job.waiting_time = 0;
    }

    if (result.jobs.empty()) {
        finalize_metrics(result);
        return true;
    }

    const std::size_t n = result.jobs.size();
    std::size_t completed = 0;
    std::int64_t current_time = 0;

    while (completed < n) {
        std::size_t selected = n;
        std::int64_t next_arrival = -1;

        for (std::size_t i = 0; i < n; i++) {
            const MeterJob &job = result.jobs[i];
            if (job.remaining_time == 0) {
                continue;
            }
            if (job.arrival_time <= current_time) {
                if (selected == n || srtf_better(job, result.jobs[selected])) {
                    selected = i;
                }
            } else if (next_arrival == -1 || job.arrival_time < next_arrival) {
                next_arrival = job.arrival_time;
            }
        }

        if (selected == n) {
            // CPU idle: jump directly to the next job arrival.
            current_time = next_arrival;
            continue;
        }

        MeterJob &active = result.jobs[selected];
        std::int64_t step = active.remaining_time;
        if (next_arrival != -1) {
            std::int64_t until_next = 0;
            if (!checked_sub_i64(next_arrival, current_time, until_next)) {
                error_msg = "simulation time difference overflow";
                result = ScheduleResult{};
                return false;
            }
            if (until_next < step) {
                step = until_next;
            }
        }

        if (!checked_add_i64(current_time, step, current_time)) {
            error_msg = "simulation makespan (completion_time) exceeds int64_t range";
            result = ScheduleResult{};
            return false;
        }
        active.remaining_time -= step;

        if (active.remaining_time == 0) {
            active.completion_time = current_time;
            if (!checked_sub_i64(active.completion_time, active.arrival_time, active.turnaround_time) ||
                !checked_sub_i64(active.turnaround_time, active.burst_time, active.waiting_time)) {
                error_msg = "job turnaround/waiting time exceeds int64_t range";
                result = ScheduleResult{};
                return false;
            }
            completed++;
        }
    }

    finalize_metrics(result);
    return true;
}

bool schedule_hrrn(const std::vector<MeterJob> &input,
                   ScheduleResult &result,
                   std::string &error_msg) {
    error_msg.clear();
    if (!validate_jobs(input, error_msg)) {
        result = ScheduleResult{};
        return false;
    }

    result = ScheduleResult{};
    result.algorithm_name = "HRRN (Non-Preemptive)";
    result.jobs = input;

    for (MeterJob &job : result.jobs) {
        job.remaining_time = job.burst_time;
        job.completion_time = 0;
        job.turnaround_time = 0;
        job.waiting_time = 0;
    }

    if (result.jobs.empty()) {
        finalize_metrics(result);
        return true;
    }

    const std::size_t n = result.jobs.size();
    std::vector<bool> done(n, false);
    std::size_t completed = 0;
    std::int64_t current_time = 0;

    while (completed < n) {
        std::size_t selected = n;
        std::int64_t next_arrival = -1;

        for (std::size_t i = 0; i < n; i++) {
            if (done[i]) {
                continue;
            }
            const MeterJob &job = result.jobs[i];
            if (job.arrival_time <= current_time) {
                if (selected == n || hrrn_better(job, result.jobs[selected], current_time)) {
                    selected = i;
                }
            } else if (next_arrival == -1 || job.arrival_time < next_arrival) {
                next_arrival = job.arrival_time;
            }
        }

        if (selected == n) {
            current_time = next_arrival;
            continue;
        }

        MeterJob &active = result.jobs[selected];
        if (!checked_add_i64(current_time, active.burst_time, current_time)) {
            error_msg = "simulation makespan (completion_time) exceeds int64_t range";
            result = ScheduleResult{};
            return false;
        }
        active.remaining_time = 0;
        active.completion_time = current_time;
        if (!checked_sub_i64(active.completion_time, active.arrival_time, active.turnaround_time) ||
            !checked_sub_i64(active.turnaround_time, active.burst_time, active.waiting_time)) {
            error_msg = "job turnaround/waiting time exceeds int64_t range";
            result = ScheduleResult{};
            return false;
        }
        done[selected] = true;
        completed++;
    }

    finalize_metrics(result);
    return true;
}

std::vector<MeterJob> generate_meter_workload(std::size_t num_jobs) {
    std::vector<MeterJob> jobs;
    jobs.reserve(num_jobs);

    // Deterministic 64-bit LCG (Knuth MMIX constants) with fixed seed so every
    // benchmark run generates the exact same arrival and burst sequence.
    std::uint64_t rng = 42ULL;
    std::int64_t current_arrival = 0;

    for (std::size_t i = 0; i < num_jobs; i++) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        const std::int64_t arrival_delta = static_cast<std::int64_t>((rng >> 32) % 5U); // 0..4 ms gap

        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        const std::int64_t burst = static_cast<std::int64_t>((rng >> 32) % 24U) + 2; // 2..25 ms burst

        if (i > 0) {
            current_arrival += arrival_delta;
        }

        MeterJob job {};
        job.job_id = static_cast<int>(101 + i);
        job.arrival_time = current_arrival;
        job.burst_time = burst;
        job.remaining_time = burst;
        jobs.push_back(job);
    }

    return jobs;
}

void print_schedule_table(const ScheduleResult &result) {
    std::printf("\n=== %s ===\n", result.algorithm_name.c_str());
    std::printf("%-8s %-10s %-10s %-12s %-12s %-10s\n",
                "JobID", "Arrival", "Burst", "Completion", "Turnaround", "Waiting");
    std::printf("------------------------------------------------------------------\n");

    for (const MeterJob &job : result.jobs) {
        std::printf("%-8d %-10" PRId64 " %-10" PRId64 " %-12" PRId64 " %-12" PRId64 " %-10" PRId64 "\n",
                    job.job_id,
                    job.arrival_time,
                    job.burst_time,
                    job.completion_time,
                    job.turnaround_time,
                    job.waiting_time);
    }

    std::printf("Total Execution Time (Makespan): %" PRId64 " ms | CPU Busy Time: %" PRId64 " ms\n",
                result.total_execution_time, result.cpu_busy_time);
    std::printf("Average Waiting Time: %.2f ms | Average Turnaround Time: %.2f ms\n",
                result.average_waiting_time, result.average_turnaround_time);
}
