#include "meter_common.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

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

// Terminate a child process so a sibling cannot remain blocked indefinitely on the FIFO.
void terminate_child(pid_t pid, const char *name) {
    if (pid <= 0) {
        return;
    }
    if (kill(pid, SIGTERM) == -1 && errno != ESRCH) {
        std::perror(name);
    }
}

bool report_child_status(pid_t pid, const char *name, int status, int &exit_code_out) {
    if (WIFEXITED(status)) {
        exit_code_out = WEXITSTATUS(status);
        std::printf("[controller] Child %s (pid=%d) exited with status %d\n",
                    name, static_cast<int>(pid), exit_code_out);
        return true;
    }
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

    return report_child_status(pid, name, status, exit_code_out);
}

// Wait for both children using waitpid(-1, ...). If one exits with an error
// (e.g., exec() failure), terminate the remaining sibling so it cannot hang
// indefinitely on FIFO open().
bool wait_for_children(pid_t meter_pid, pid_t billing_pid,
                       int &meter_exit, int &billing_exit) {
    bool meter_done = false;
    bool billing_done = false;
    bool meter_ok = false;
    bool billing_ok = false;

    while (!meter_done || !billing_done) {
        int status = 0;
        // Synchronization using waitpid(): collect whichever child finishes first.
        pid_t finished = waitpid(-1, &status, 0);
        if (finished == -1) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("waitpid");
            if (!meter_done) {
                terminate_child(meter_pid, "kill meter_worker");
                wait_for_child(meter_pid, "meter_worker", meter_exit);
            }
            if (!billing_done) {
                terminate_child(billing_pid, "kill billing_worker");
                wait_for_child(billing_pid, "billing_worker", billing_exit);
            }
            return false;
        }

        if (finished == meter_pid) {
            meter_done = true;
            meter_ok = report_child_status(meter_pid, "meter_worker", status, meter_exit);
            if ((!meter_ok || meter_exit != 0) && !billing_done) {
                terminate_child(billing_pid, "kill billing_worker");
            }
        } else if (finished == billing_pid) {
            billing_done = true;
            billing_ok = report_child_status(billing_pid, "billing_worker", status, billing_exit);
            if ((!billing_ok || billing_exit != 0) && !meter_done) {
                terminate_child(meter_pid, "kill meter_worker");
            }
        }
    }

    return meter_ok && billing_ok;
}

} // namespace

int main(int argc, char *argv[]) {
    (void)argc;

    std::printf("[controller] Starting Smart Meters & Billing pipeline\n");
    std::fflush(stdout);

    // Ignore SIGPIPE so a failed meter_worker returns EPIPE on write() instead of
    // terminating the controller before it can reap billing_worker and clean up.
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        std::perror("signal SIGPIPE");
        return 1;
    }

    bool created_fifo = false;
    if (!setup_fifo(created_fifo)) {
        return 1;
    }

    // Unnamed pipe creation:
    // Data-flow direction: meter_controller (pipefd[1]) -> meter_worker (pipefd[0]).
    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) == -1) {
        std::perror("pipe");
        remove_fifo(created_fifo);
        return 1;
    }

    std::string billing_exe = resolve_sibling_exe(argv[0], "billing_worker");
    std::string meter_exe = resolve_sibling_exe(argv[0], "meter_worker");

    // fork() #1: spawn billing_worker child process (FIFO reader -> billing output).
    pid_t billing_pid = fork();
    if (billing_pid == -1) {
        std::perror("fork billing_worker");
        close_fd(pipefd[0], "close pipefd[0]");
        close_fd(pipefd[1], "close pipefd[1]");
        remove_fifo(created_fifo);
        return 1;
    }

    if (billing_pid == 0) {
        // Restore default SIGPIPE handling before exec().
        std::signal(SIGPIPE, SIG_DFL);
        // Descriptor closure in billing child: billing_worker does not use the unnamed pipe.
        close_fd(pipefd[0], "billing close pipefd[0]");
        close_fd(pipefd[1], "billing close pipefd[1]");

        char *billing_argv[] = {const_cast<char *>(billing_exe.c_str()), nullptr};
        // exec(): replace child image with billing_worker.
        execv(billing_exe.c_str(), billing_argv);
        std::perror("execv billing_worker");
        _exit(127);
    }

    // fork() #2: spawn meter_worker child process (pipe reader -> FIFO writer).
    pid_t meter_pid = fork();
    if (meter_pid == -1) {
        std::perror("fork meter_worker");
        close_fd(pipefd[0], "close pipefd[0]");
        close_fd(pipefd[1], "close pipefd[1]");
        terminate_child(billing_pid, "kill billing_worker");
        int dummy = 0;
        wait_for_child(billing_pid, "billing_worker", dummy);
        remove_fifo(created_fifo);
        return 1;
    }

    if (meter_pid == 0) {
        // Restore default SIGPIPE handling before exec().
        std::signal(SIGPIPE, SIG_DFL);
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
        // exec(): replace child image with meter_worker.
        execv(meter_exe.c_str(), meter_argv);
        std::perror("execv meter_worker");
        _exit(127);
    }

    // Descriptor closure in parent: controller only writes to pipefd[1], so close pipefd[0].
    if (!close_fd(pipefd[0], "controller close pipefd[0]")) {
        close_fd(pipefd[1], "controller close pipefd[1]");
        terminate_child(meter_pid, "kill meter_worker");
        terminate_child(billing_pid, "kill billing_worker");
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
    for (const std::string &record : readings) {
        if (!write_all(pipefd[1], record.data(), record.size())) {
            std::perror("controller write pipe");
            write_ok = false;
            break;
        }
    }
    if (write_ok) {
        std::printf("[controller] Sent %zu meter readings through unnamed pipe\n",
                    readings.size());
        std::fflush(stdout);
    }

    // Descriptor closure in parent: closing pipefd[1] signals EOF to meter_worker.
    bool close_write_ok = close_fd(pipefd[1], "controller close pipefd[1]");

    int meter_exit = 1;
    int billing_exit = 1;
    bool children_waited = wait_for_children(meter_pid, billing_pid, meter_exit, billing_exit);

    bool unlink_ok = remove_fifo(created_fifo);

    if (!write_ok || !close_write_ok || !children_waited ||
        meter_exit != 0 || billing_exit != 0 || !unlink_ok) {
        return 1;
    }

    std::printf("[controller] Pipeline completed successfully\n");
    return 0;
}
