/*
 * gen_cli.c - headless driver for the Generators module
 * Owner: Hamza (242812)
 *
 * Runs the same module code as the Qt tab, but in a terminal, which is
 * handy for testing over SSH/WSL and for the viva:
 *
 *   ./gen_cli [-c generators.conf]
 *
 * Commands (type `help`):
 *   status | start <unit> <prio> | stop <unit> | algo fcfs|prio
 *   burst <n> | usr1 | peak <deficit_mw> | release | sleep <ms> | quit
 * Ctrl+C (SIGINT) shuts the module down cleanly.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "generators.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static unsigned long last_seq;

static void print_new_events(void)
{
    static gen_snapshot_t s;      /* large: keep off the stack */
    gen_get_snapshot(&s);
    unsigned long first = s.last_event_seq > GEN_EVENT_RING
                              ? s.last_event_seq - GEN_EVENT_RING + 1 : 1;
    if (last_seq + 1 > first)
        first = last_seq + 1;
    for (unsigned long q = first; q <= s.last_event_seq; q++)
        printf("  %s\n", s.events[q % GEN_EVENT_RING].text);
    last_seq = s.last_event_seq;
    fflush(stdout);
}

static void print_status(void)
{
    static gen_snapshot_t s;
    gen_get_snapshot(&s);
    printf("\n  %-3s %-12s %8s %8s %6s  %s\n", "ID", "Unit", "Cap MW", "Out MW",
           "Ramp", "State");
    for (int i = 0; i < s.nunits; i++) {
        gen_unit_t *u = &s.units[i];
        printf("  %-3d %-12s %8.0f %8.0f %5dms  %s%s\n", u->id, u->name,
               u->capacity_mw, u->output_mw, u->ramp_ms, gen_state_name(u->state),
               u->peak_dispatched ? " (peak)" : "");
    }
    printf("  available %.0f MW | demand %s%.0f MW | reserve %.0f MW | standby %.0f MW\n",
           s.online_mw, s.demand_seen ? "" : "(none yet) ", s.demand_mw,
           s.reserve_mw, s.standby_mw);
    printf("  worker pid %d (%s, restarts %d) | algo %s | queue %d | ramping %d/%d"
           " | SIGUSR1 updates %d | dist %s\n",
           (int)s.worker_pid, s.worker_alive ? "alive" : "dead",
           s.worker_restarts, sched_algo_name(s.algo), s.qlen, s.inflight,
           GEN_START_SLOTS, s.capacity_updates,
           s.dist_connected ? "connected" : "not connected");
    for (int a = 0; a < 2; a++)
        if (s.live_wait_cnt[a])
            printf("  live avg wait %-8s %.0f ms over %d requests\n",
                   sched_algo_name((sched_algo_t)a),
                   s.live_wait_sum[a] / s.live_wait_cnt[a], s.live_wait_cnt[a]);
    for (int i = 0; i < s.qlen; i++)
        printf("  queue: #%d unit %d prio %d arrived %ld ms\n", s.queue[i].req_id,
               s.queue[i].unit_id, s.queue[i].job.priority,
               s.queue[i].job.arrival_ms);
    printf("\n");
}

static int handle(char *line)
{
    int a, b;
    double mw;
    char word[32];
    if (sscanf(line, "start %d %d", &a, &b) == 2) {
        int r = gen_submit_start(a, b);
        if (r < 0) printf("  start rejected (%d)\n", r);
    } else if (sscanf(line, "stop %d", &a) == 1) {
        int r = gen_submit_stop(a);
        if (r < 0) printf("  stop rejected (%d)\n", r);
    } else if (sscanf(line, "algo %31s", word) == 1) {
        gen_set_algorithm(word[0] == 'p' ? SCHED_PRIORITY : SCHED_FCFS);
    } else if (sscanf(line, "burst %d", &a) == 1) {
        printf("  queued %d requests\n", gen_submit_random_burst(a, 0));
    } else if (strncmp(line, "usr1", 4) == 0) {
        gen_request_capacity_update();
    } else if (sscanf(line, "peak %lf", &mw) == 1) {
        printf("  dispatched %.0f MW\n", gen_peak_response(mw));
    } else if (strncmp(line, "release", 7) == 0) {
        gen_peak_release();
    } else if (sscanf(line, "sleep %d", &a) == 1) {
        struct timespec ts = { a / 1000, (a % 1000) * 1000000L };
        while (nanosleep(&ts, &ts) < 0 && errno == EINTR && !gen_shutdown_requested())
            ;
        print_new_events();
    } else if (strncmp(line, "status", 6) == 0) {
        print_status();
    } else if (strncmp(line, "quit", 4) == 0) {
        return 1;
    } else if (strncmp(line, "help", 4) == 0) {
        printf("  status | start <unit> <prio 1-5> | stop <unit> | algo fcfs|prio\n"
               "  burst <n> | usr1 | peak <deficit_mw> | release | sleep <ms> | quit\n");
    } else if (line[0] && line[0] != '#') {
        printf("  unknown command (try help)\n");
    }
    return 0;
}

int main(int argc, char **argv)
{
    gen_config_t cfg = { NULL, NULL, 1 };
    int opt;
    while ((opt = getopt(argc, argv, "c:w:")) != -1) {
        if (opt == 'c') cfg.config_path = optarg;
        else if (opt == 'w') cfg.worker_path = optarg;
        else {
            fprintf(stderr, "usage: %s [-c config] [-w worker]\n", argv[0]);
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (gen_init(&cfg) < 0) {
        fprintf(stderr, "gen_init failed\n");
        return 1;
    }
    printf("Generators module running in pid %d. Type `help`. "
           "Try: kill -USR1 %d\n", (int)getpid(), (int)getpid());

    int stdin_open = 1;
    char line[256];
    size_t used = 0;
    while (!gen_shutdown_requested()) {
        struct pollfd p[2] = {
            { .fd = gen_notify_fd(), .events = POLLIN },
            { .fd = stdin_open ? STDIN_FILENO : -1, .events = POLLIN },
        };
        if (poll(p, 2, 500) < 0 && errno != EINTR)
            break;
        if (p[0].revents & POLLIN) {
            gen_drain_notify();
            print_new_events();
        }
        if (p[1].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(STDIN_FILENO, line + used, sizeof line - used - 1);
            if (n <= 0) {
                stdin_open = 0;          /* keep running until Ctrl+C */
                continue;
            }
            used += (size_t)n;
            line[used] = '\0';
            char *start = line, *nl;
            int quit = 0;
            while (!quit && (nl = strchr(start, '\n'))) {
                *nl = '\0';
                quit = handle(start);
                start = nl + 1;
            }
            used = strlen(start);
            memmove(line, start, used);
            if (quit)
                break;
        }
    }
    if (gen_shutdown_requested())
        printf("\nSIGINT received\n");
    gen_shutdown();
    print_new_events();
    return 0;
}
