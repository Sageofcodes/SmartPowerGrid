#include "meter_common.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

// Resolve an executable located in the same directory as argv[0].
std::string resolve_sibling_exe(const char *self_path, const char *exe_name) {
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
            } else if (!meter_status_ok && !billing_done) {
                signal_child(billing_pid, SIGTERM, "kill billing_worker");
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

bool parse_delay_arg(int argc, char *argv[], long &delay_ms) {
    delay_ms = 0;
    if (argc == 1) {
        return true;
    }
    if (argc == 3 && std::strcmp(argv[1], "--delay-ms") == 0) {
        char *endptr = nullptr;
        errno = 0;
        long val = std::strtol(argv[2], &endptr, 10);
        if (errno != 0 || endptr == argv[2] || *endptr != '\0' || val < 0) {
            std::fprintf(stderr, "[controller] Invalid --delay-ms value: %s\n", argv[2]);
            return false;
        }
        delay_ms = val;
        return true;
    }
    std::fprintf(stderr, "Usage: %s [--delay-ms <ms>]\n", argv[0]);
    return false;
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

    long delay_ms = 0;
    if (!parse_delay_arg(argc, argv, delay_ms)) {
        restore_parent_sigmask();
        return 1;
    }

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
    for (const std::string &record : readings) {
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

    if (g_shutdown_requested != 0) {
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
