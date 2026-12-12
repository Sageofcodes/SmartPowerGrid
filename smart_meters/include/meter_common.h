#ifndef METER_COMMON_H
#define METER_COMMON_H

#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unistd.h>

// Named FIFO path shared between meter_worker (writer) and billing_worker (reader).
constexpr const char *GRID_METER_FIFO = "/tmp/grid_meters.fifo";

// Parsed representation of a meter reading record:
//   meter_id,consumption_kwh,rate_per_kwh
struct MeterRecord {
    int meter_id;
    double consumption_kwh;
    double rate_per_kwh;
};

// Write all `len` bytes from `buf` to `fd`, handling partial writes and EINTR.
inline bool write_all(int fd, const char *buf, std::size_t len) {
    std::size_t total_written = 0;
    while (total_written < len) {
        ssize_t n = write(fd, buf + total_written, len - total_written);
        if (n < 0) {
            if (errno == EINTR) {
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
