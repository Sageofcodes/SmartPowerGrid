#include "meter_common.h"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace {

bool process_line(const std::string &line, int &record_count, double &total_bill) {
    if (line.empty()) {
        return true;
    }

    MeterRecord rec {};
    if (!parse_meter_record(line, rec)) {
        std::fprintf(stderr, "[billing_worker] Malformed record: '%s'\n", line.c_str());
        return false;
    }

    double bill = rec.consumption_kwh * rec.rate_per_kwh;
    total_bill += bill;
    record_count++;

    std::printf("[billing_worker] Meter %d | Consumption: %.2f kWh | Rate: $%.2f/kWh | Bill: $%.2f\n",
                rec.meter_id, rec.consumption_kwh, rec.rate_per_kwh, bill);
    return true;
}

} // namespace

int main() {
    // Data-flow direction:
    //   /tmp/grid_meters.fifo (named FIFO read end from meter_worker) -> billing output.

    // Open the named FIFO for reading; blocks until meter_worker opens it for writing.
    int fifo_fd = -1;
    while ((fifo_fd = open(GRID_METER_FIFO, O_RDONLY)) == -1) {
        if (errno == EINTR) {
            continue;
        }
        std::perror("billing_worker open FIFO");
        return 1;
    }

    char buffer[256];
    std::string pending;
    int record_count = 0;
    double total_bill = 0.0;
    bool ok = true;

    // Read meter records from the FIFO until EOF, handling partial reads and EINTR.
    while (true) {
        ssize_t n = read(fifo_fd, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("billing_worker read FIFO");
            ok = false;
            break;
        }
        if (n == 0) {
            // EOF: meter_worker closed the FIFO write end.
            break;
        }

        pending.append(buffer, static_cast<std::size_t>(n));

        std::size_t newline_pos = 0;
        while ((newline_pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline_pos);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!process_line(line, record_count, total_bill)) {
                ok = false;
            }
            pending.erase(0, newline_pos + 1);
        }
    }

    // Handle a trailing record if the stream ended without a final newline.
    if (ok && !pending.empty()) {
        if (!process_line(pending, record_count, total_bill)) {
            ok = false;
        }
    }

    // Descriptor closure: close the FIFO read descriptor cleanly.
    bool fifo_closed = close_fd(fifo_fd, "billing_worker close FIFO");

    if (!ok || !fifo_closed) {
        return 1;
    }

    std::printf("[billing_worker] Processed %d records | Total Billing Amount: $%.2f\n",
                record_count, total_bill);
    return 0;
}
