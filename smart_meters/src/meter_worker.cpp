#include "meter_common.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/time.h>
#include <unistd.h>

namespace {

constexpr suseconds_t SNAPSHOT_INTERVAL_USEC = 200000; // 200 ms

// Signal-safe flags modified only by signal handlers.
volatile sig_atomic_t g_snapshot_requested = 0;
volatile sig_atomic_t g_shutdown_requested = 0;

void handle_sigalrm(int /*sig*/) {
    g_snapshot_requested = 1;
}

void handle_sigint(int /*sig*/) {
    g_shutdown_requested = 1;
}

bool install_signal_handler(int signum, void (*handler)(int)) {
    struct sigaction sa {};
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    // Keep SA_RESTART disabled so SIGALRM/SIGINT interrupt blocking open/read
    // calls immediately with EINTR.
    sa.sa_flags = 0;
    if (sigaction(signum, &sa, nullptr) == -1) {
        std::perror("meter_worker sigaction");
        return false;
    }
    return true;
}

bool disable_alarm_timer() {
    struct itimerval stop_timer {};
    if (setitimer(ITIMER_REAL, &stop_timer, nullptr) == -1) {
        std::perror("meter_worker disable setitimer");
        return false;
    }
    return true;
}

void maybe_report_snapshot(std::size_t forwarded_readings) {
    if (g_snapshot_requested != 0) {
        g_snapshot_requested = 0;
        std::printf("[meter_worker] [Snapshot] Readings forwarded so far: %zu\n",
                    forwarded_readings);
        std::fflush(stdout);
    }
}

} // namespace

int main() {
    // Data-flow direction:
    //   STDIN_FILENO (unnamed pipe read end from meter_controller)
    //   -> /tmp/grid_meters.fifo (named FIFO write end to billing_worker).

    // SIGINT is inherited blocked during process startup; install both handlers
    // before unblocking SIGINT so any pending startup SIGINT is delivered safely
    // to handle_sigint rather than terminating the process.
    if (!install_signal_handler(SIGALRM, handle_sigalrm) ||
        !install_signal_handler(SIGINT, handle_sigint)) {
        close_fd(STDIN_FILENO, "meter_worker close pipe");
        return 1;
    }

    sigset_t sigint_set;
    sigemptyset(&sigint_set);
    sigaddset(&sigint_set, SIGINT);
    int mask_rc = pthread_sigmask(SIG_UNBLOCK, &sigint_set, nullptr);
    if (mask_rc != 0) {
        std::fprintf(stderr, "[meter_worker] pthread_sigmask(UNBLOCK SIGINT): %s\n",
                     std::strerror(mask_rc));
        close_fd(STDIN_FILENO, "meter_worker close pipe");
        return 1;
    }

    if (g_shutdown_requested != 0) {
        std::printf("[meter_worker] SIGINT received during startup before FIFO open; exiting cleanly\n");
        bool pipe_closed = close_fd(STDIN_FILENO, "meter_worker close pipe");
        return pipe_closed ? METER_EXIT_SIGINT_BEFORE_FIFO_OPEN : 1;
    }

    // Start periodic SIGALRM timer for meter snapshots.
    struct itimerval timer {};
    timer.it_value.tv_sec = 0;
    timer.it_value.tv_usec = SNAPSHOT_INTERVAL_USEC;
    timer.it_interval.tv_sec = 0;
    timer.it_interval.tv_usec = SNAPSHOT_INTERVAL_USEC;
    if (setitimer(ITIMER_REAL, &timer, nullptr) == -1) {
        std::perror("meter_worker setitimer");
        close_fd(STDIN_FILENO, "meter_worker close pipe");
        return 1;
    }

    // Open the named FIFO for writing; blocks until billing_worker opens it for reading.
    int fifo_fd = -1;
    while (g_shutdown_requested == 0) {
        fifo_fd = open(GRID_METER_FIFO, O_WRONLY);
        if (fifo_fd != -1) {
            break;
        }
        if (errno == EINTR) {
            maybe_report_snapshot(0);
            continue;
        }
        std::perror("meter_worker open FIFO");
        disable_alarm_timer();
        close_fd(STDIN_FILENO, "meter_worker close pipe");
        return 1;
    }

    if (g_shutdown_requested != 0 && fifo_fd == -1) {
        std::printf("[meter_worker] SIGINT received before FIFO open; exiting cleanly\n");
        bool timer_stopped = disable_alarm_timer();
        bool pipe_closed = close_fd(STDIN_FILENO, "meter_worker close pipe");
        return (timer_stopped && pipe_closed) ? METER_EXIT_SIGINT_BEFORE_FIFO_OPEN : 1;
    }

    char buffer[256];
    std::string pending;
    std::size_t bytes_forwarded = 0;
    std::size_t readings_forwarded = 0;
    bool ok = true;

    // Read from unnamed pipe until EOF or SIGINT, forwarding only complete records
    // ('\n'-delimited) so already-forwarded records remain valid on shutdown.
    while (g_shutdown_requested == 0) {
        maybe_report_snapshot(readings_forwarded);

        ssize_t n = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) {
                maybe_report_snapshot(readings_forwarded);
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

        pending.append(buffer, static_cast<std::size_t>(n));

        std::size_t newline_pos = 0;
        while (g_shutdown_requested == 0 &&
               (newline_pos = pending.find('\n')) != std::string::npos) {
            std::string record = pending.substr(0, newline_pos + 1);
            if (!write_all(fifo_fd, record.data(), record.size(), &g_shutdown_requested)) {
                if (g_shutdown_requested != 0 && errno == EINTR) {
                    break;
                }
                std::perror("meter_worker write FIFO");
                ok = false;
                break;
            }
            bytes_forwarded += record.size();
            readings_forwarded++;
            pending.erase(0, newline_pos + 1);
            maybe_report_snapshot(readings_forwarded);
        }
        if (!ok) {
            break;
        }
    }

    // Forward any trailing record only on normal EOF (not during SIGINT shutdown).
    if (ok && g_shutdown_requested == 0 && !pending.empty()) {
        if (!write_all(fifo_fd, pending.data(), pending.size(), &g_shutdown_requested)) {
            if (!(g_shutdown_requested != 0 && errno == EINTR)) {
                std::perror("meter_worker write trailing FIFO");
                ok = false;
            }
        } else {
            bytes_forwarded += pending.size();
            readings_forwarded++;
        }
    }

    // Disable periodic timer during normal cleanup before reporting final totals.
    bool timer_stopped = disable_alarm_timer();
    maybe_report_snapshot(readings_forwarded);

    if (g_shutdown_requested != 0) {
        std::printf("[meter_worker] SIGINT shutdown: forwarded %zu complete readings (%zu bytes)\n",
                    readings_forwarded, bytes_forwarded);
    } else {
        std::printf("[meter_worker] Forwarded %zu readings (%zu bytes) from pipe to FIFO\n",
                    readings_forwarded, bytes_forwarded);
    }

    // Descriptor closure: close both pipe read end and FIFO write end (signals EOF to reader).
    bool pipe_closed = close_fd(STDIN_FILENO, "meter_worker close pipe");
    bool fifo_closed = true;
    if (fifo_fd != -1) {
        fifo_closed = close_fd(fifo_fd, "meter_worker close FIFO");
        fifo_fd = -1;
    }

    if (!ok || !timer_stopped || !pipe_closed || !fifo_closed) {
        return 1;
    }
    return 0;
}
