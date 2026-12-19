/*
 * dist_cli.c - headless driver for the Distribution Controller module
 * Owner: Umair Aslam (242791)
 *
 *   ./dist_cli [-s assumed_supply_mw]
 *
 * Commands (type `help`):
 *   status | op <feeder> <switch|transfer|inspect|restore|maint>
 *   burst <n> | algo rr|sjf | fault <feeder> | closecomm <feeder>
 *   reconnect <feeder> | shed | restore | supply <mw> | sleep <ms> | quit
 * Signals: kill -USR2 <pid> (fault on busiest feeder), Ctrl+C (shutdown)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "distribution.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static unsigned long last_seq;

static void print_new_events(void)
{
    static dist_snapshot_t s;
    dist_get_snapshot(&s);
    unsigned long first = s.last_event_seq > DIST_EVENT_RING
                              ? s.last_event_seq - DIST_EVENT_RING + 1 : 1;
    if (last_seq + 1 > first)
        first = last_seq + 1;
    for (unsigned long q = first; q <= s.last_event_seq; q++)
        printf("  %s\n", s.events[q % DIST_EVENT_RING].text);
    last_seq = s.last_event_seq;
    fflush(stdout);
}

static void print_status(void)
{
    static dist_snapshot_t s;
    dist_get_snapshot(&s);
    printf("\n  %-3s %-14s %4s %8s %8s  %-13s %s\n", "ID", "Feeder", "Prio",
           "Demand", "Alloc", "State", "Worker");
    for (int i = 0; i < s.nfeeders; i++) {
        feeder_t *f = &s.feeders[i];
        printf("  %-3d %-14s %3d%s %8.0f %8.0f  %-13s %d\n", f->id, f->name,
               f->priority, f->critical ? "*" : " ", f->demand_mw, f->alloc_mw,
               dist_state_name(f->state), (int)f->worker_pid);
    }
    printf("  supply %.0f MW (%s) | demand %.0f | allocated %.0f | unserved %.0f MW\n",
           s.supply_mw, s.gen_connected ? "from Generators" : "assumed",
           s.total_demand_mw, s.total_alloc_mw, s.unserved_mw);
    printf("  algo %s | queue %d (free slots %d/%d) | crew %s | done %d failed %d"
           " rejected %d | faults %d | meters %s\n",
           dsched_algo_name(s.algo), s.qlen, s.free_slots, DIST_MAX_PENDING,
           s.busy_req ? "busy" : "idle", s.completed, s.failed, s.rejected,
           s.faults_handled, s.meter_connected ? "connected" : "not connected");
    for (int a = 0; a < 2; a++)
        if (s.live_cnt[a])
            printf("  live %-11s avg wait %.0f ms, avg response %.0f ms (%d req)\n",
                   dsched_algo_name((dsched_algo_t)a),
                   s.live_wait_sum[a] / s.live_cnt[a],
                   s.live_resp_sum[a] / s.live_cnt[a], s.live_cnt[a]);
    printf("\n");
}

static int parse_op(const char *w)
{
    static const char *names[] = { "switch", "transfer", "inspect", "restore",
                                   "maint" };
    for (int i = 0; i < OP_COUNT; i++)
        if (!strncasecmp(w, names[i], strlen(names[i])))
            return i;
    return -1;
}

static int handle(char *line)
{
    int a;
    double mw;
    char word[32];
    if (sscanf(line, "op %d %31s", &a, word) == 2) {
        int op = parse_op(word);
        int r = op < 0 ? -1 : dist_submit_op(a, (feeder_op_t)op);
        if (r < 0) printf("  op rejected (%d)\n", r);
    } else if (sscanf(line, "burst %d", &a) == 1) {
        printf("  queued %d requests\n", dist_submit_random_burst(a, 0));
    } else if (sscanf(line, "algo %31s", word) == 1) {
        dist_set_algorithm(!strncasecmp(word, "sjf", 3) ? DSCHED_SJF : DSCHED_RR);
    } else if (sscanf(line, "fault %d", &a) == 1) {
        dist_inject_fault(a);
    } else if (sscanf(line, "closecomm %d", &a) == 1) {
        if (dist_close_comm(a) < 0) printf("  no open channel\n");
    } else if (sscanf(line, "reconnect %d", &a) == 1) {
        int r = dist_reconnect(a);
        if (r < 0) printf("  reconnect failed (%d)\n", r);
    } else if (!strncmp(line, "shed", 4)) {
        dist_shed_stage();
    } else if (!strncmp(line, "restore", 7)) {
        dist_restore_stage();
    } else if (sscanf(line, "supply %lf", &mw) == 1) {
        dist_set_assumed_supply(mw);
    } else if (sscanf(line, "sleep %d", &a) == 1) {
        struct timespec ts = { a / 1000, (a % 1000) * 1000000L };
        while (nanosleep(&ts, &ts) < 0 && errno == EINTR &&
               !dist_shutdown_requested())
            ;
        print_new_events();
    } else if (!strncmp(line, "status", 6)) {
        print_status();
    } else if (!strncmp(line, "quit", 4)) {
        return 1;
    } else if (!strncmp(line, "help", 4)) {
        printf("  status | op <feeder> switch|transfer|inspect|restore|maint\n"
               "  burst <n> | algo rr|sjf | fault <feeder> | closecomm <feeder>\n"
               "  reconnect <feeder> | shed | restore | supply <mw> | sleep <ms> | quit\n");
    } else if (line[0] && line[0] != '#') {
        printf("  unknown command (try help)\n");
    }
    return 0;
}

int main(int argc, char **argv)
{
    dist_config_t cfg = { NULL, 1, 0 };
    int opt;
    while ((opt = getopt(argc, argv, "s:w:")) != -1) {
        if (opt == 's') cfg.assumed_supply_mw = atof(optarg);
        else if (opt == 'w') cfg.worker_path = optarg;
        else {
            fprintf(stderr, "usage: %s [-s supply_mw] [-w worker]\n", argv[0]);
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (dist_init(&cfg) < 0) {
        fprintf(stderr, "dist_init failed\n");
        return 1;
    }
    printf("Distribution module running in pid %d. Type `help`. "
           "Try: kill -USR2 %d\n", (int)getpid(), (int)getpid());

    int stdin_open = 1;
    char line[256];
    size_t used = 0;
    while (!dist_shutdown_requested()) {
        struct pollfd p[2] = {
            { .fd = dist_notify_fd(), .events = POLLIN },
            { .fd = stdin_open ? STDIN_FILENO : -1, .events = POLLIN },
        };
        if (poll(p, 2, 500) < 0 && errno != EINTR)
            break;
        if (p[0].revents & POLLIN) {
            dist_drain_notify();
            print_new_events();
        }
        if (p[1].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(STDIN_FILENO, line + used, sizeof line - used - 1);
            if (n <= 0) {
                stdin_open = 0;
                continue;
            }
            used += (size_t)n;
            line[used] = '\0';
            char *s = line, *nl;
            int quit = 0;
            while (!quit && (nl = strchr(s, '\n'))) {
                *nl = '\0';
                quit = handle(s);
                s = nl + 1;
            }
            used = strlen(s);
            memmove(line, s, used);
            if (quit)
                break;
        }
    }
    if (dist_shutdown_requested())
        printf("\nSIGINT received\n");
    dist_shutdown();
    print_new_events();
    return 0;
}
