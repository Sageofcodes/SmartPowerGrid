#ifndef METER_COMMON_H
#define METER_COMMON_H

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unistd.h>

// Named FIFO path shared between meter_worker (writer) and billing_worker (reader).
constexpr const char *GRID_METER_FIFO = "/tmp/grid_meters.fifo";

// Inter-module FIFOs (group integration, see README):
//   Distribution (Umair) -> Smart Meters: feeder states, allocated supply.
//   Smart Meters (Fahad) -> Generators (Hamza): aggregated demand, trend, forecast.
// The writer of a FIFO owns it: meter_controller unlinks GRID_METER_TO_GEN_FIFO,
// and unlinks GRID_DIST_TO_METER_FIFO only if this run had to create it.
constexpr const char *GRID_DIST_TO_METER_FIFO = "/tmp/grid_dist_to_meter.fifo";
constexpr const char *GRID_METER_TO_GEN_FIFO = "/tmp/grid_meter_to_gen.fifo";

// Distinct meter_worker exit status when SIGINT arrives before opening the FIFO.
// Tells meter_controller that no FIFO writer ever connected, so billing_worker
// may be blocked in open(O_RDONLY) and needs SIGINT to unblock cleanly.
constexpr int METER_EXIT_SIGINT_BEFORE_FIFO_OPEN = 2;

// Parsed representation of a meter reading record:
//   meter_id,consumption_kwh,rate_per_kwh
struct MeterRecord {
    int meter_id;
    double consumption_kwh;
    double rate_per_kwh;
};

// Write all `len` bytes from `buf` to `fd`, handling partial writes and EINTR.
// If `stop_flag` becomes non-zero, abort promptly with EINTR instead of retrying.
inline bool write_all(int fd, const char *buf, std::size_t len,
                      const volatile sig_atomic_t *stop_flag = nullptr) {
    std::size_t total_written = 0;
    while (total_written < len) {
        if (stop_flag != nullptr && *stop_flag != 0) {
            errno = EINTR;
            return false;
        }
        ssize_t n = write(fd, buf + total_written, len - total_written);
        if (n < 0) {
            if (errno == EINTR) {
                if (stop_flag != nullptr && *stop_flag != 0) {
                    return false;
                }
                continue;
            }
            return false;
        }
        if (n == 0) {
            errno = EIO;
            return false;
        }
        total_written += static_cast<std::size_t>(n);
    }
    return true;
}

// Close a file descriptor once. On Linux, close() always releases the
// descriptor even when interrupted by EINTR, so it must not be retried.
inline bool close_fd(int fd, const char *label) {
    if (close(fd) == -1) {
        if (errno == EINTR) {
            return true;
        }
        std::perror(label);
        return false;
    }
    return true;
}

// Parse a single "meter_id,consumption_kwh,rate_per_kwh" line into MeterRecord.
inline bool parse_meter_record(const std::string &line, MeterRecord &out) {
    std::size_t first_comma = line.find(',');
    if (first_comma == std::string::npos) {
        return false;
    }
    std::size_t second_comma = line.find(',', first_comma + 1);
    if (second_comma == std::string::npos) {
        return false;
    }
    if (line.find(',', second_comma + 1) != std::string::npos) {
        return false;
    }

    std::string id_str = line.substr(0, first_comma);
    std::string kwh_str = line.substr(first_comma + 1, second_comma - first_comma - 1);
    std::string rate_str = line.substr(second_comma + 1);

    if (id_str.empty() || kwh_str.empty() || rate_str.empty()) {
        return false;
    }

    char *endptr = nullptr;
    errno = 0;
    long parsed_id = std::strtol(id_str.c_str(), &endptr, 10);
    if (errno != 0 || endptr == id_str.c_str() || *endptr != '\0' ||
        parsed_id < 0 || parsed_id > static_cast<long>(std::numeric_limits<int>::max())) {
        return false;
    }

    errno = 0;
    double parsed_kwh = std::strtod(kwh_str.c_str(), &endptr);
    if (errno != 0 || endptr == kwh_str.c_str() || *endptr != '\0' ||
        !std::isfinite(parsed_kwh) || parsed_kwh < 0.0) {
        return false;
    }

    errno = 0;
    double parsed_rate = std::strtod(rate_str.c_str(), &endptr);
    if (errno != 0 || endptr == rate_str.c_str() || *endptr != '\0' ||
        !std::isfinite(parsed_rate) || parsed_rate < 0.0) {
        return false;
    }

    out.meter_id = static_cast<int>(parsed_id);
    out.consumption_kwh = parsed_kwh;
    out.rate_per_kwh = parsed_rate;
    return true;
}

#endif // METER_COMMON_H
