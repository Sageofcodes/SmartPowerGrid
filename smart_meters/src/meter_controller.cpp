#include "meter_common.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

// Signal-safe shutdown flag set only by the SIGINT handler.
volatile sig_atomic_t g_shutdown_requested = 0;

void handle_sigint(int /*sig*/) {
    g_shutdown_requested = 1;
}

bool install_sigint_handler() {
    struct sigaction sa {};
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    // Keep SA_RESTART disabled so blocking syscalls (waitpid/nanosleep/write)
    // wake immediately with EINTR when SIGINT arrives.
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, nullptr) == -1) {
        std::perror("sigaction SIGINT");
        return false;
    }
    return true;
}

// Resolve an executable located in the same directory as this program.
// /proc/self/exe is used first because argv[0] may be a bare name (when the
// controller is started through PATH or by another program); argv[0] is the
// fallback.
std::string resolve_sibling_exe(const char *self_path, const char *exe_name) {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        std::string dir(exe);
        std::size_t cut = dir.find_last_of('/');
        if (cut != std::string::npos) {
            return dir.substr(0, cut + 1) + exe_name;
        }
    }
    std::string path(self_path);
    std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return std::string("./") + exe_name;
    }
    return path.substr(0, slash + 1) + exe_name;
}

// Create the named FIFO, or validate that an existing path is actually a FIFO.
// Sets `created_fifo` to true only if this call created the FIFO.
bool setup_fifo(bool &created_fifo) {
    created_fifo = false;
    // FIFO creation: mkfifo() creates /tmp/grid_meters.fifo for meter_worker -> billing_worker.
    if (mkfifo(GRID_METER_FIFO, 0666) == -1) {
        if (errno != EEXIST) {
            std::perror("mkfifo");
            return false;
        }
        struct stat st {};
        if (lstat(GRID_METER_FIFO, &st) == -1) {
            std::perror("lstat");
            return false;
        }
        if (!S_ISFIFO(st.st_mode)) {
            std::fprintf(stderr, "[controller] Error: %s exists and is not a FIFO\n",
                         GRID_METER_FIFO);
            return false;
        }
        std::printf("[controller] Reusing existing FIFO %s\n", GRID_METER_FIFO);
    } else {
        created_fifo = true;
        std::printf("[controller] Created FIFO %s\n", GRID_METER_FIFO);
    }
    return true;
}

// Remove the named FIFO during cleanup only if this controller created it.
bool remove_fifo(bool created_fifo) {
    if (!created_fifo) {
        return true;
    }
    if (unlink(GRID_METER_FIFO) == -1) {
        if (errno != ENOENT) {
            std::perror("unlink FIFO");
            return false;
        }
    } else {
        std::printf("[controller] Removed FIFO %s\n", GRID_METER_FIFO);
    }
    return true;
}

// Send a signal to a child process, ignoring ESRCH if it already exited.
bool signal_child(pid_t pid, int sig, const char *label) {
    if (pid <= 0) {
        return true;
    }
    if (kill(pid, sig) == -1 && errno != ESRCH) {
        std::perror(label);
        return false;
    }
    return true;
}

bool report_child_status(pid_t pid, const char *name, int status,
                         int &exit_code_out, bool &exited_normally) {
    if (WIFEXITED(status)) {
        exit_code_out = WEXITSTATUS(status);
        exited_normally = true;
        std::printf("[controller] Child %s (pid=%d) exited with status %d\n",
                    name, static_cast<int>(pid), exit_code_out);
        return true;
    }
    exited_normally = false;
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        exit_code_out = 128 + sig;
        std::printf("[controller] Child %s (pid=%d) terminated by signal %d\n",
                    name, static_cast<int>(pid), sig);
        return false;
    }

    exit_code_out = 1;
    std::printf("[controller] Child %s (pid=%d) ended abnormally\n",
                name, static_cast<int>(pid));
    return false;
}

// Wait for a specific child PID, retrying on EINTR, and report its exit status.
bool wait_for_child(pid_t pid, const char *name, int &exit_code_out) {
    int status = 0;
    // Synchronization using waitpid(): block until the child terminates.
    while (waitpid(pid, &status, 0) == -1) {
        if (errno == EINTR) {
            continue;
        }
        std::perror("waitpid");
        return false;
    }

    bool exited_normally = false;
    return report_child_status(pid, name, status, exit_code_out, exited_normally);
}

// Wait for both children using waitpid(-1, ...).
// - On SIGINT, signal meter_worker first and let it finish cleanly:
//   * If meter_worker exits with METER_EXIT_SIGINT_BEFORE_FIFO_OPEN, no writer
//     ever opened the FIFO, so send SIGINT to billing_worker to unblock open().
//   * Otherwise (meter_worker opened and closed the FIFO), wait without any
//     timeout so billing_worker receives EOF and drains every queued record.
// - Never use SIGTERM on billing_worker during an ordinary SIGINT shutdown.
// - On unexpected non-SIGINT child failure, send SIGTERM to the sibling so it
//   cannot hang indefinitely on FIFO open().
bool wait_for_children(pid_t meter_pid, pid_t billing_pid,
                       int &meter_exit, int &billing_exit,
                       bool &meter_notified, bool &meter_exited_ok) {
    bool meter_done = false;
    bool billing_done = false;
    bool meter_status_ok = false;
    bool billing_status_ok = false;
    bool billing_notified = false;
    bool notify_ok = true;

    while (!meter_done || !billing_done) {
        if (g_shutdown_requested != 0 && !meter_notified && !meter_done) {
            meter_notified = true;
            if (!signal_child(meter_pid, SIGINT, "signal meter_worker SIGINT")) {
                notify_ok = false;
            }
        }

        int status = 0;
        // Synchronization using waitpid(): collect whichever child finishes first.
        pid_t finished = waitpid(-1, &status, 0);
        if (finished == -1) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("waitpid");
            if (!meter_done) {
                signal_child(meter_pid, SIGTERM, "kill meter_worker");
                wait_for_child(meter_pid, "meter_worker", meter_exit);
            }
            if (!billing_done) {
                signal_child(billing_pid, SIGTERM, "kill billing_worker");
                wait_for_child(billing_pid, "billing_worker", billing_exit);
            }
            return false;
        }

        if (finished == meter_pid) {
            meter_done = true;
            bool exited_normally = false;
            report_child_status(meter_pid, "meter_worker", status, meter_exit, exited_normally);

            bool early_sigint_exit =
                exited_normally &&
                meter_exit == METER_EXIT_SIGINT_BEFORE_FIFO_OPEN &&
                g_shutdown_requested != 0;

            meter_status_ok = exited_normally && (meter_exit == 0 || early_sigint_exit);

            if (early_sigint_exit) {
                if (!billing_done && !billing_notified) {
                    billing_notified = true;
                    std::printf("[controller] meter_worker exited before opening FIFO; sending SIGINT to billing_worker\n");
                    std::fflush(stdout);
                    if (!signal_child(billing_pid, SIGINT, "signal billing_worker SIGINT")) {
                        notify_ok = false;
                    }
                }
            } else if (!meter_status_ok && !billing_done && !billing_notified) {
                // meter_worker failed (e.g. killed). Use billing_worker's own
                // graceful SIGINT path instead of SIGTERM: it stops reading,
                // bills every record already queued and exits 0. SIGINT also
                // unblocks it if it is still waiting in open() on the FIFO.
                billing_notified = true;
                std::printf("[controller] meter_worker failed; sending SIGINT to billing_worker\n");
                std::fflush(stdout);
                if (!signal_child(billing_pid, SIGINT, "signal billing_worker SIGINT")) {
                    notify_ok = false;
                }
            }
        } else if (finished == billing_pid) {
            billing_done = true;
            bool exited_normally = false;
            report_child_status(billing_pid, "billing_worker", status, billing_exit, exited_normally);
            billing_status_ok = exited_normally && billing_exit == 0;

            if (!billing_status_ok && !meter_done) {
                if (g_shutdown_requested != 0) {
                    if (!meter_notified) {
                        meter_notified = true;
                        if (!signal_child(meter_pid, SIGINT, "signal meter_worker SIGINT")) {
                            notify_ok = false;
                        }
                    }
                } else {
                    signal_child(meter_pid, SIGTERM, "kill meter_worker");
                }
            }
        }
    }

    meter_exited_ok = meter_status_ok;
    return notify_ok && meter_status_ok && billing_status_ok;
}

bool sleep_interruptible_ms(long delay_ms) {
    if (delay_ms <= 0) {
        return true;
    }
    struct timespec req {};
    req.tv_sec = delay_ms / 1000;
    req.tv_nsec = (delay_ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1) {
        if (errno == EINTR) {
            if (g_shutdown_requested != 0) {
                return false;
            }
            continue;
        }
        std::perror("nanosleep");
        return false;
    }
    return true;
}

struct Options {
    long delay_ms = 0;          // one-shot mode: delay between sample readings
    bool continuous = false;    // integrated mode: generate readings until SIGINT
    long interval_ms = 1000;    // continuous mode: one round of readings per interval
    double scale = 1.0;         // continuous mode: demand scale (changeable at runtime)
};

bool parse_long_arg(const char *text, long &out, long min_value) {
    char *endptr = nullptr;
    errno = 0;
    long val = std::strtol(text, &endptr, 10);
    if (errno != 0 || endptr == text || *endptr != '\0' || val < min_value) {
        return false;
    }
    out = val;
    return true;
}

bool parse_args(int argc, char *argv[], Options &opt) {
    for (int i = 1; i < argc; i++) {
        const bool has_value = i + 1 < argc;
        if (std::strcmp(argv[i], "--delay-ms") == 0 && has_value) {
            if (!parse_long_arg(argv[++i], opt.delay_ms, 0)) {
                std::fprintf(stderr, "[controller] Invalid --delay-ms value: %s\n", argv[i]);
                return false;
            }
        } else if (std::strcmp(argv[i], "--interval-ms") == 0 && has_value) {
            if (!parse_long_arg(argv[++i], opt.interval_ms, 50)) {
                std::fprintf(stderr, "[controller] Invalid --interval-ms value: %s\n", argv[i]);
                return false;
            }
        } else if (std::strcmp(argv[i], "--scale") == 0 && has_value) {
            char *endptr = nullptr;
            opt.scale = std::strtod(argv[++i], &endptr);
            if (endptr == argv[i] || *endptr != '\0' || !(opt.scale >= 0.0)) {
                std::fprintf(stderr, "[controller] Invalid --scale value: %s\n", argv[i]);
                return false;
            }
        } else if (std::strcmp(argv[i], "--continuous") == 0) {
            opt.continuous = true;
        } else {
            std::fprintf(stderr,
                         "Usage: %s [--delay-ms <ms>] | --continuous [--interval-ms <ms>] [--scale <x>]\n",
                         argv[0]);
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Continuous mode (group integration)
//
// Twelve bulk smart meters, two per distribution feeder. Each reading is the
// energy (kWh) a meter recorded over one simulated minute, so a 40 MW load
// gives 40 * 1000 / 60 = 666.7 kWh per reading. The controller:
//   * reads feeder states from Umair's /tmp/grid_dist_to_meter.fifo
//   * sends 0 kWh for meters on SHED or ISOLATED feeders (curtailed load) and
//     scales meters on UNDERSUPPLIED feeders by the share actually supplied
//   * writes the readings into the unnamed pipe (-> meter_worker -> FIFO ->
//     billing_worker), exactly like the one-shot mode
//   * publishes "DEMAND <connected_mw> <trend_mw_per_min> <forecast_mw>" to
//     Hamza's /tmp/grid_meter_to_gen.fifo every round
//   * prints one "[controller] [Grid] ..." status line per round for the GUI
// ---------------------------------------------------------------------------
constexpr int kMeters = 12;
constexpr int kFeeders = 6;

struct FeederView {
    char state[16] = "ENERGIZED";   // as reported by Distribution
    double demand_mw = 0.0;
    double alloc_mw = 0.0;
};

struct GridLink {
    int dist_fd = -1;               // read end of dist_to_meter (non-blocking)
    int gen_fd = -1;                // write end of meter_to_gen (non-blocking)
    bool created_dist_fifo = false;
    bool created_gen_fifo = false;
    bool dist_seen = false;
    std::string dist_pending;
    FeederView feeders[kFeeders + 1];  // index 1..6
};

// Base load of each feeder in MW (same order as the Distribution module).
constexpr double kFeederBaseMw[kFeeders + 1] = {0, 80, 60, 250, 200, 300, 220};
// Tariff class per feeder ($/kWh): public/critical, residential, commercial, industrial.
constexpr double kFeederRate[kFeeders + 1] = {0, 0.10, 0.10, 0.15, 0.18, 0.12, 0.15};

int meter_feeder(int meter_index) { return meter_index / 2 + 1; }   // 0..11 -> 1..6
int meter_id_of(int meter_index) { return 101 + meter_index; }

bool make_fifo_if_missing(const char *path, bool &created) {
    created = false;
    if (mkfifo(path, 0666) == 0) {
        created = true;
        return true;
    }
    struct stat st {};
    if (errno == EEXIST && lstat(path, &st) == 0 && S_ISFIFO(st.st_mode)) {
        return true;
    }
    std::perror(path);
    return false;
}

bool grid_link_open(GridLink &g) {
    if (!make_fifo_if_missing(GRID_DIST_TO_METER_FIFO, g.created_dist_fifo) ||
        !make_fifo_if_missing(GRID_METER_TO_GEN_FIFO, g.created_gen_fifo)) {
        return false;
    }
    // Reader side opened non-blocking first, so Umair's writer can connect.
    g.dist_fd = open(GRID_DIST_TO_METER_FIFO, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (g.dist_fd == -1) {
        std::perror("open dist_to_meter FIFO");
        return false;
    }
    return true;
}

void grid_link_close(GridLink &g) {
    if (g.dist_fd != -1) {
        close_fd(g.dist_fd, "close dist_to_meter FIFO");
        g.dist_fd = -1;
    }
    if (g.gen_fd != -1) {
        close_fd(g.gen_fd, "close meter_to_gen FIFO");
        g.gen_fd = -1;
    }
    // The writer owns a FIFO: we always created-or-own meter_to_gen.
    if (g.created_gen_fifo && unlink(GRID_METER_TO_GEN_FIFO) == 0) {
        std::printf("[controller] Removed FIFO %s\n", GRID_METER_TO_GEN_FIFO);
    }
    if (g.created_dist_fifo && unlink(GRID_DIST_TO_METER_FIFO) == 0) {
        std::printf("[controller] Removed FIFO %s\n", GRID_DIST_TO_METER_FIFO);
    }
}

// Drain Distribution's FIFO without blocking and update the feeder view.
// Lines: "FEEDER <id> <state> <demand> <alloc> <prio> <critical>" and "DIST ...".
void grid_link_read(GridLink &g) {
    char buf[1024];
    for (;;) {
        ssize_t n = read(g.dist_fd, buf, sizeof(buf));
        if (n > 0) {
            g.dist_pending.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0 && g.dist_seen) {
            // Umair's module closed its write end: reopen so a restarted
            // Distribution module can connect again.
            close_fd(g.dist_fd, "close dist_to_meter FIFO");
            g.dist_fd = open(GRID_DIST_TO_METER_FIFO, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            g.dist_seen = false;
            std::printf("[controller] Distribution feed closed\n");
        }
        break;   // n == 0 with no writer yet, or EAGAIN: nothing more now
    }
    std::size_t nl = 0;
    while ((nl = g.dist_pending.find('\n')) != std::string::npos) {
        std::string line = g.dist_pending.substr(0, nl);
        g.dist_pending.erase(0, nl + 1);
        int id = 0;
        char state[16] = {0};
        double demand = 0.0, alloc = 0.0;
        if (std::sscanf(line.c_str(), "FEEDER %d %15s %lf %lf", &id, state, &demand, &alloc) == 4 &&
            id >= 1 && id <= kFeeders) {
            std::snprintf(g.feeders[id].state, sizeof(g.feeders[id].state), "%s", state);
            g.feeders[id].demand_mw = demand;
            g.feeders[id].alloc_mw = alloc;
            if (!g.dist_seen) {
                std::printf("[controller] Distribution feed connected\n");
            }
            g.dist_seen = true;
        }
    }
}

// Publish aggregated demand to Generators; never blocks.
void grid_link_publish(GridLink &g, double demand, double trend, double forecast) {
    if (g.gen_fd == -1) {
        g.gen_fd = open(GRID_METER_TO_GEN_FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (g.gen_fd == -1) {
            return;   // ENXIO: Hamza's reader is not open yet
        }
        std::printf("[controller] Generators module connected to %s\n", GRID_METER_TO_GEN_FIFO);
    }
    char line[128];
    int len = std::snprintf(line, sizeof(line), "DEMAND %.1f %.1f %.1f\n", demand, trend, forecast);
    if (write(g.gen_fd, line, static_cast<std::size_t>(len)) == -1 && errno == EPIPE) {
        close_fd(g.gen_fd, "close meter_to_gen FIFO");
        g.gen_fd = -1;
        std::printf("[controller] Generators module disconnected\n");
    }
}

// Runtime commands from stdin (the GUI writes "scale <x>"). Never blocks.
void read_stdin_commands(bool &stdin_open, double &scale) {
    if (!stdin_open) {
        return;
    }
    struct pollfd p {STDIN_FILENO, POLLIN, 0};
    if (poll(&p, 1, 0) <= 0) {
        return;
    }
    char buf[128];
    ssize_t n = read(STDIN_FILENO, buf, sizeof(buf) - 1);
    if (n <= 0) {
        stdin_open = false;   // EOF: no controlling GUI
        return;
    }
    buf[n] = '\0';
    double v = 0.0;
    if (std::sscanf(buf, "scale %lf", &v) == 1 && v >= 0.0 && v <= 5.0) {
        scale = v;
        std::printf("[controller] Demand scale set to %.2f\n", scale);
    }
}

// Continuous integrated mode. Returns false only on a real write error.
bool run_continuous(int pipe_wr, const Options &opt, std::size_t &sent_count) {
    GridLink g;
    if (!grid_link_open(g)) {
        grid_link_close(g);
        return false;
    }
    std::printf("[controller] Continuous mode: %d meters on %d feeders, one round every %ld ms\n",
                kMeters, kFeeders, opt.interval_ms);
    std::fflush(stdout);

    unsigned rng = static_cast<unsigned>(getpid()) * 2654435761U;
    double scale = opt.scale;
    bool stdin_open = true;
    double prev_demand = -1.0, trend = 0.0;
    bool ok = true;

    for (long round = 1; g_shutdown_requested == 0; round++) {
        read_stdin_commands(stdin_open, scale);
        grid_link_read(g);

        std::string batch;
        double demand_all = 0.0, connected = 0.0, served = 0.0;
        const double t = static_cast<double>(round) * static_cast<double>(opt.interval_ms) / 1000.0;
        for (int m = 0; m < kMeters; m++) {
            const int f = meter_feeder(m);
            rng = rng * 1103515245U + 12345U;
            const double noise = (static_cast<double>((rng >> 16) % 1000U) / 1000.0 - 0.5) * 0.06;
            const double mw = scale * kFeederBaseMw[f] / 2.0 *
                              (1.0 + 0.12 * std::sin(2.0 * M_PI * t / 60.0 + f * 1.3) + noise);
            const FeederView &fv = g.feeders[f];
            double share = 1.0;                          // fraction actually supplied
            if (std::strcmp(fv.state, "SHED") == 0 || std::strcmp(fv.state, "ISOLATED") == 0) {
                share = 0.0;
            } else if (std::strcmp(fv.state, "UNDERSUPPLIED") == 0 && fv.demand_mw > 0.0) {
                share = fv.alloc_mw / fv.demand_mw;
            }
            demand_all += mw;
            if (share > 0.0 || std::strcmp(fv.state, "UNDERSUPPLIED") == 0) {
                connected += mw;                         // still on the grid
            }
            served += mw * share;
            char rec[64];
            std::snprintf(rec, sizeof(rec), "%d,%.2f,%.2f\n", meter_id_of(m),
                          mw * share * 1000.0 / 60.0, kFeederRate[f]);
            batch += rec;
        }

        // One write per round; each line is a complete record.
        if (!write_all(pipe_wr, batch.data(), batch.size(), &g_shutdown_requested)) {
            if (!(g_shutdown_requested != 0 && errno == EINTR)) {
                std::perror("controller write pipe");
                ok = false;
            }
            break;
        }
        sent_count += kMeters;

        // Trend in MW per simulated minute (one round = one simulated minute),
        // smoothed; forecast five minutes ahead.
        if (prev_demand >= 0.0) {
            trend = 0.7 * trend + 0.3 * (connected - prev_demand);
        }
        prev_demand = connected;
        const double forecast = std::max(0.0, connected + 5.0 * trend);
        grid_link_publish(g, connected, trend, forecast);

        std::string states;
        for (int f = 1; f <= kFeeders; f++) {
            states += (f > 1 ? "," : "");
            states += g.feeders[f].state;
        }
        std::printf("[controller] [Grid] round=%ld demand=%.1f connected=%.1f served=%.1f "
                    "curtailed=%.1f trend=%.1f forecast=%.1f scale=%.2f dist=%d gen=%d feeders=%s\n",
                    round, demand_all, connected, served, demand_all - served, trend, forecast,
                    scale, g.dist_seen ? 1 : 0, g.gen_fd != -1 ? 1 : 0, states.c_str());
        std::fflush(stdout);

        if (!sleep_interruptible_ms(opt.interval_ms)) {
            break;
        }
    }
    grid_link_close(g);
    std::fflush(stdout);
    return ok;
}

} // namespace

int main(int argc, char *argv[]) {
    // Block SIGINT at the very start of main() before installing handlers or
    // performing any startup operations, and keep it blocked across both forks
    // so both children inherit SIGINT blocked until their handlers are ready.
    sigset_t sigint_set;
    sigset_t old_sigmask;
    sigemptyset(&sigint_set);
    sigaddset(&sigint_set, SIGINT);
    int mask_rc = pthread_sigmask(SIG_BLOCK, &sigint_set, &old_sigmask);
    if (mask_rc != 0) {
        std::fprintf(stderr, "[controller] pthread_sigmask(BLOCK SIGINT): %s\n",
                     std::strerror(mask_rc));
        return 1;
    }

    auto restore_parent_sigmask = [&old_sigmask]() -> bool {
        int restore_rc = pthread_sigmask(SIG_SETMASK, &old_sigmask, nullptr);
        if (restore_rc != 0) {
            std::fprintf(stderr, "[controller] pthread_sigmask(SETMASK): %s\n",
                         std::strerror(restore_rc));
            return false;
        }
        return true;
    };

    Options opt;
    if (!parse_args(argc, argv, opt)) {
        restore_parent_sigmask();
        return 1;
    }
    const long delay_ms = opt.delay_ms;

    std::printf("[controller] Starting Smart Meters & Billing pipeline\n");
    std::fflush(stdout);

    // Ignore SIGPIPE so a failed meter_worker returns EPIPE on write() instead of
    // terminating the controller before it can reap billing_worker and clean up.
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        std::perror("signal SIGPIPE");
        restore_parent_sigmask();
        return 1;
    }

    // Install controller SIGINT handler while SIGINT remains blocked.
    if (!install_sigint_handler()) {
        restore_parent_sigmask();
        return 1;
    }

    bool created_fifo = false;
    if (!setup_fifo(created_fifo)) {
        restore_parent_sigmask();
        return 1;
    }

    // Unnamed pipe creation:
    // Data-flow direction: meter_controller (pipefd[1]) -> meter_worker (pipefd[0]).
    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) == -1) {
        std::perror("pipe");
        restore_parent_sigmask();
        remove_fifo(created_fifo);
        return 1;
    }

    // Flush before fork() so buffered output is neither lost nor printed twice.
    std::fflush(stdout);

    std::string billing_exe = resolve_sibling_exe(argv[0], "billing_worker");
    std::string meter_exe = resolve_sibling_exe(argv[0], "meter_worker");

    // fork() #1: spawn billing_worker child process (FIFO reader -> billing output).
    pid_t billing_pid = fork();
    if (billing_pid == -1) {
        std::perror("fork billing_worker");
        restore_parent_sigmask();
        close_fd(pipefd[0], "close pipefd[0]");
        close_fd(pipefd[1], "close pipefd[1]");
        remove_fifo(created_fifo);
        return 1;
    }

    if (billing_pid == 0) {
        // Restore default signal dispositions safely while SIGINT remains blocked.
        std::signal(SIGPIPE, SIG_DFL);
        std::signal(SIGINT, SIG_DFL);
        // Descriptor closure in billing child: billing_worker does not use the unnamed pipe.
        close_fd(pipefd[0], "billing close pipefd[0]");
        close_fd(pipefd[1], "billing close pipefd[1]");

        char *billing_argv[] = {const_cast<char *>(billing_exe.c_str()), nullptr};
        // exec(): replace child image with billing_worker (inherits blocked SIGINT).
        execv(billing_exe.c_str(), billing_argv);
        std::perror("execv billing_worker");
        _exit(127);
    }

    // fork() #2: spawn meter_worker child process (pipe reader -> FIFO writer).
    pid_t meter_pid = fork();
    if (meter_pid == -1) {
        std::perror("fork meter_worker");
        restore_parent_sigmask();
        close_fd(pipefd[0], "close pipefd[0]");
        close_fd(pipefd[1], "close pipefd[1]");
        signal_child(billing_pid, SIGTERM, "kill billing_worker");
        int dummy = 0;
        wait_for_child(billing_pid, "billing_worker", dummy);
        remove_fifo(created_fifo);
        return 1;
    }

    if (meter_pid == 0) {
        // Restore default signal dispositions safely while SIGINT remains blocked.
        std::signal(SIGPIPE, SIG_DFL);
        std::signal(SIGINT, SIG_DFL);
        // Descriptor closure in meter child: close unused pipe write end.
        close_fd(pipefd[1], "meter close pipefd[1]");

        // Redirect pipe read end onto STDIN_FILENO so meter_worker reads from the pipe.
        if (pipefd[0] != STDIN_FILENO) {
            while (dup2(pipefd[0], STDIN_FILENO) == -1) {
                if (errno == EINTR) {
                    continue;
                }
                std::perror("dup2");
                close_fd(pipefd[0], "meter close pipefd[0]");
                _exit(126);
            }
            close_fd(pipefd[0], "meter close original pipefd[0]");
        }

        char *meter_argv[] = {const_cast<char *>(meter_exe.c_str()), nullptr};
        // exec(): replace child image with meter_worker (inherits blocked SIGINT).
        execv(meter_exe.c_str(), meter_argv);
        std::perror("execv meter_worker");
        _exit(127);
    }

    // Restore parent's previous signal mask now that both children have forked.
    if (!restore_parent_sigmask()) {
        close_fd(pipefd[0], "controller close pipefd[0]");
        close_fd(pipefd[1], "controller close pipefd[1]");
        signal_child(meter_pid, SIGTERM, "kill meter_worker");
        signal_child(billing_pid, SIGTERM, "kill billing_worker");
        int dummy = 0;
        wait_for_child(meter_pid, "meter_worker", dummy);
        wait_for_child(billing_pid, "billing_worker", dummy);
        remove_fifo(created_fifo);
        return 1;
    }

    // Descriptor closure in parent: controller only writes to pipefd[1], so close pipefd[0].
    if (!close_fd(pipefd[0], "controller close pipefd[0]")) {
        close_fd(pipefd[1], "controller close pipefd[1]");
        signal_child(meter_pid, SIGTERM, "kill meter_worker");
        signal_child(billing_pid, SIGTERM, "kill billing_worker");
        int dummy = 0;
        wait_for_child(meter_pid, "meter_worker", dummy);
        wait_for_child(billing_pid, "billing_worker", dummy);
        remove_fifo(created_fifo);
        return 1;
    }

    // Sample meter readings in "meter_id,consumption_kwh,rate_per_kwh" format.
    const std::vector<std::string> readings = {
        "101,12.50,0.15\n",
        "102,45.00,0.18\n",
        "103,8.75,0.12\n",
        "104,30.20,0.20\n",
    };

    bool write_ok = true;
    std::size_t sent_count = 0;
    if (opt.continuous) {
        write_ok = run_continuous(pipefd[1], opt, sent_count);
    }
    for (const std::string &record : readings) {
        if (opt.continuous) {
            break;   // continuous mode generated its own readings
        }
        if (g_shutdown_requested != 0) {
            break;
        }
        if (!write_all(pipefd[1], record.data(), record.size(), &g_shutdown_requested)) {
            if (g_shutdown_requested != 0 && errno == EINTR) {
                break;
            }
            std::perror("controller write pipe");
            write_ok = false;
            break;
        }
        sent_count++;
        if (delay_ms > 0 && sent_count < readings.size()) {
            if (!sleep_interruptible_ms(delay_ms)) {
                break;
            }
        }
    }

    if (g_shutdown_requested != 0 && opt.continuous) {
        std::printf("[controller] SIGINT received; stopping after %zu readings\n", sent_count);
        std::fflush(stdout);
    } else if (g_shutdown_requested != 0) {
        std::printf("[controller] SIGINT received; stopping after %zu/%zu readings\n",
                    sent_count, readings.size());
        std::fflush(stdout);
    } else if (write_ok) {
        std::printf("[controller] Sent %zu meter readings through unnamed pipe\n",
                    sent_count);
        std::fflush(stdout);
    }

    // Descriptor closure in parent: closing pipefd[1] signals EOF to meter_worker.
    bool close_write_ok = close_fd(pipefd[1], "controller close pipefd[1]");

    bool meter_notified = false;
    bool notify_ok = true;
    if (g_shutdown_requested != 0) {
        // Orderly SIGINT shutdown: signal meter_worker first so it finishes
        // forwarding complete records and closes the FIFO write end, allowing
        // billing_worker to drain to EOF before any SIGINT fallback.
        meter_notified = true;
        if (!signal_child(meter_pid, SIGINT, "signal meter_worker SIGINT")) {
            notify_ok = false;
        }
    }

    int meter_exit = 1;
    int billing_exit = 1;
    bool meter_exited_ok = false;
    bool children_waited = wait_for_children(meter_pid, billing_pid,
                                             meter_exit, billing_exit,
                                             meter_notified, meter_exited_ok);

    bool unlink_ok = remove_fifo(created_fifo);

    if (!write_ok || !close_write_ok || !notify_ok || !children_waited ||
        !meter_exited_ok || billing_exit != 0 || !unlink_ok) {
        return 1;
    }

    if (g_shutdown_requested != 0) {
        std::printf("[controller] Graceful shutdown completed\n");
    } else {
        std::printf("[controller] Pipeline completed successfully\n");
    }
    return 0;
}
