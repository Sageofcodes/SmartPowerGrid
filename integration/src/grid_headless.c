/*
 * grid_headless.c - the whole Smart Power Grid without the GUI
 * Smart Power Grid Controller (B19): Hamza 242812, Umair 242791, Fahad 242836
 *
 * Runs Generators + Distribution (in this process), the Smart Meters
 * pipeline (meter_controller --continuous as a child process) and the
 * Peak-Demand Response coordinator. Used for the extra-feature experiment
 * and the group tests; Ctrl+C (SIGINT) shuts everything down cleanly.
 *
 *   grid_headless --scale 1.3 --response on --seconds 20      one experiment run
 *   grid_headless --scenario                                  shed/restore demo
 *
 * Experiment run output (one CSV line on stdout):
 *   scale,response,avg_demand_mw,overload_s,avg_unserved_mw,sheds,restores
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "coordinator.h"
#include "distribution.h"
#include "generators.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pid_t meter_pid = -1;
static int   meter_stdin = -1;
static int   verbose;

static int interrupted(void)
{
    return gen_shutdown_requested() || dist_shutdown_requested();
}

/* sleep in small steps so Ctrl+C is noticed quickly; returns 0 if interrupted */
static int nap(double seconds)
{
    long steps = (long)(seconds * 10 + 0.5);
    for (long i = 0; i < steps; i++) {
        if (interrupted())
            return 0;
        struct timespec ts = { 0, 100000000L };
        nanosleep(&ts, NULL);
    }
    return !interrupted();
}

static void exe_dir(char *out, size_t len)
{
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = '\0';
    char *slash = strrchr(exe, '/');
    if (slash)
        *slash = '\0';
    snprintf(out, len, "%s", exe);
}

/* fork + exec Fahad's pipeline; we keep a pipe to its stdin for "scale" */
static int start_meters(const char *controller, double scale, const char *log)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0)
        return -1;
    char sc[32];
    snprintf(sc, sizeof sc, "%.2f", scale);
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        dup2(p[0], STDIN_FILENO);
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
        }
        execl(controller, "meter_controller", "--continuous", "--interval-ms", "500",
              "--scale", sc, (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    meter_stdin = p[1];
    meter_pid = pid;
    return 0;
}

static void set_scale(double scale)
{
    char cmd[32];
    int n = snprintf(cmd, sizeof cmd, "scale %.2f\n", scale);
    if (meter_stdin >= 0 && write(meter_stdin, cmd, (size_t)n) < 0)
        perror("scale");
}

static void stop_meters(void)
{
    if (meter_pid <= 0)
        return;
    kill(meter_pid, SIGINT);                 /* Fahad's graceful path */
    int st = 0;
    for (int i = 0; i < 100; i++) {          /* <= 10 s */
        if (waitpid(meter_pid, &st, WNOHANG) == meter_pid) {
            meter_pid = -1;
            break;
        }
        struct timespec ts = { 0, 100000000L };
        nanosleep(&ts, NULL);
    }
    if (meter_pid > 0) {
        kill(meter_pid, SIGKILL);
        waitpid(meter_pid, &st, 0);
        meter_pid = -1;
    }
    if (meter_stdin >= 0)
        close(meter_stdin);
    meter_stdin = -1;
}

static unsigned long last_ev;
static void print_coord_events(void)
{
    static coord_snapshot_t s;
    coord_get_snapshot(&s);
    unsigned long first = s.last_event_seq > COORD_EVENT_RING
                              ? s.last_event_seq - COORD_EVENT_RING + 1 : 1;
    if (last_ev + 1 > first)
        first = last_ev + 1;
    for (unsigned long q = first; q <= s.last_event_seq; q++)
        printf("  coordinator %s\n", s.events[q % COORD_EVENT_RING]);
    last_ev = s.last_event_seq;
}

static void print_status(const char *tag)
{
    static coord_snapshot_t s;
    coord_get_snapshot(&s);
    printf("  [%s] demand %.0f MW%s | available %.0f MW | status: %s | shed: %s\n", tag,
           s.demand_mw, s.demand_seen ? " (meters)" : " (feeders)", s.available_mw,
           s.status, s.shed_list);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    double scale = 1.0, seconds = 20, warmup = 4;
    int response = 1, scenario = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atof(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--warmup") && i + 1 < argc) warmup = atof(argv[++i]);
        else if (!strcmp(argv[i], "--response") && i + 1 < argc) response = !strcmp(argv[++i], "on");
        else if (!strcmp(argv[i], "--scenario")) scenario = 1;
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else {
            fprintf(stderr, "usage: %s [--scale x] [--response on|off] [--seconds s] "
                            "[--warmup s] [--scenario] [-v]\n", argv[0]);
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (scenario)
        verbose = 1;

    char dir[PATH_MAX], path[PATH_MAX + 64], log[PATH_MAX + 64];
    exe_dir(dir, sizeof dir);
    snprintf(path, sizeof path, "%s/../../smart_meters/build/meter_controller", dir);
    snprintf(log, sizeof log, "%s/../results/headless_meters.log", dir);

    gen_config_t gcfg = { NULL, NULL, 1 };
    dist_config_t dcfg = { NULL, 1, 0 };
    if (gen_init(&gcfg) < 0 || dist_init(&dcfg) < 0 || coord_init(NULL) < 0) {
        fprintf(stderr, "init failed (did you run make in every module?)\n");
        gen_shutdown();
        dist_shutdown();
        return 1;
    }
    if (access(path, X_OK) != 0 || start_meters(path, scenario ? 1.0 : scale, log) < 0) {
        fprintf(stderr, "cannot start %s\n", path);
    }
    if (verbose)
        printf("grid_headless pid %d: Generators + Distribution + Meters (pid %d) + "
               "coordinator\n", (int)getpid(), (int)meter_pid);

    /* base generation: hydro, coal and CCGT = 1150 MW */
    gen_submit_start(1, 1);
    gen_submit_start(2, 1);
    gen_submit_start(3, 1);
    for (int i = 0; i < 100 && !interrupted(); i++) {      /* <= 10 s */
        static gen_snapshot_t g;
        gen_get_snapshot(&g);
        if (g.online_mw >= 1150 && g.demand_seen)
            break;
        nap(0.1);
    }
    coord_set_enabled(response);   /* only once base generation is online */
    if (verbose)
        print_status("base generation online");

    if (scenario) {
        struct { double scale, secs; const char *what; } steps[] = {
            { 1.00, 8, "normal demand" },
            { 1.45, 16, "PEAK: demand above generation" },
            { 0.80, 16, "demand falls again" },
        };
        for (unsigned k = 0; k < 3 && !interrupted(); k++) {
            printf("--- demand x%.2f: %s\n", steps[k].scale, steps[k].what);
            set_scale(steps[k].scale);
            for (double t = 0; t < steps[k].secs && nap(1.0); t += 1.0) {
                print_coord_events();
                if ((int)t % 4 == 3)
                    print_status("status");
            }
        }
        print_coord_events();
        print_status("final");
    } else if (nap(warmup)) {
        coord_reset_metrics();
        double sum = 0;
        int n = 0;
        for (double t = 0; t < seconds && nap(0.5); t += 0.5) {
            static coord_snapshot_t s;
            coord_get_snapshot(&s);
            sum += s.demand_mw;
            n++;
            if (verbose)
                print_coord_events();
        }
        static coord_snapshot_t s;
        coord_get_snapshot(&s);
        if (!interrupted())
            printf("%.2f,%s,%.1f,%.1f,%.1f,%d,%d\n", scale, response ? "on" : "off",
                   n ? sum / n : 0, s.overload_s,
                   s.measured_s > 0 ? s.unserved_mw_s / s.measured_s : 0,
                   s.sheds, s.restores);
    }

    if (interrupted())
        printf("SIGINT received: shutting down all modules\n");
    /* reverse order of start-up */
    coord_shutdown();
    stop_meters();
    dist_shutdown();
    gen_shutdown();
    if (verbose)
        printf("all modules stopped: workers reaped, FIFOs removed\n");
    return 0;
}
