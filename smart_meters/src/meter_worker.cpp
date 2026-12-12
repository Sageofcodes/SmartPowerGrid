#include "meter_common.h"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

int main() {
    // Data-flow direction:
    //   STDIN_FILENO (unnamed pipe read end from meter_controller)
    //   -> /tmp/grid_meters.fifo (named FIFO write end to billing_worker).

    // Open the named FIFO for writing; blocks until billing_worker opens it for reading.
    int fifo_fd = -1;
    while ((fifo_fd = open(GRID_METER_FIFO, O_WRONLY)) == -1) {
        if (errno == EINTR) {
            continue;
        }
        std::perror("meter_worker open FIFO");
        close_fd(STDIN_FILENO, "meter_worker close pipe");
        return 1;
    }

    char buffer[256];
    std::size_t bytes_forwarded = 0;
    bool ok = true;

    // Read from unnamed pipe until EOF, forwarding every chunk to the FIFO.
    while (true) {
        ssize_t n = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("meter_worker read pipe");
            ok = false;
            break;
        }
        if (n == 0) {
            // EOF: meter_controller closed the write end of the unnamed pipe.
            break;
        }

        if (!write_all(fifo_fd, buffer, static_cast<std::size_t>(n))) {
            std::perror("meter_worker write FIFO");
            ok = false;
            break;
        }
        bytes_forwarded += static_cast<std::size_t>(n);
    }

    std::printf("[meter_worker] Forwarded %zu bytes from pipe to FIFO\n", bytes_forwarded);

    // Descriptor closure: close both pipe read end and FIFO write end (signals EOF to reader).
    bool pipe_closed = close_fd(STDIN_FILENO, "meter_worker close pipe");
    bool fifo_closed = close_fd(fifo_fd, "meter_worker close FIFO");

    if (!ok || !pipe_closed || !fifo_closed) {
        return 1;
    }
    return 0;
}
