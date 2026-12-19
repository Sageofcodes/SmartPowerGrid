/*
 * feeder_worker.c - one child process per distribution feeder
 * Owner: Umair Aslam (242791)
 *
 * Started with fork() + execv() by distribution.c:
 *     feeder_worker <feeder_id> <base_mw> <status_fifo>
 *
 *   stdin = read end of this feeder's UNNAMED PIPE (commands)
 *   FIFO  = /tmp/grid_distribution.fifo, shared by all feeder workers;
 *           every line is < PIPE_BUF so writes from different workers
 *           never interleave.
 *
 * Commands:                    Replies:
 *   WORK <req> <ms>              DONE <id> <req>       (after <ms>)
 *   ISOLATE | SHED               BREAKER <id> 0
 *   RECLOSE                      BREAKER <id> 1
 *   QUIT                         BYE <id>
 * Periodic:                      LOAD <id> <demand_mw> <breaker 0|1>
 *                                HELLO <id> <pid>  (once at start)
 *
 * The worker simulates the feeder's customer demand: a slow daily-style
 * wave plus noise around <base_mw>.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int    fifo_fd = -1;
static int    feeder_id;
static double base_mw;
static int    breaker = 1;

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0 && write(fifo_fd, buf, (size_t)n) < 0 && errno == EPIPE)
        _exit(0);   /* module closed the FIFO: nothing left to report to */
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <id> <base_mw> <status_fifo>\n", argv[0]);
        return 2;
    }
    feeder_id = atoi(argv[1]);
    base_mw = atof(argv[2]);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN);    /* parent handles Ctrl+C and sends QUIT */

    fifo_fd = open(argv[3], O_WRONLY | O_CLOEXEC);
    if (fifo_fd < 0) {
        perror("feeder_worker: open fifo");
        return 1;
    }
    reply("HELLO %d %d\n", feeder_id, (int)getpid());

    unsigned seed = (unsigned)getpid() * 2654435761u;
    double phase = feeder_id * 1.3;
    long t0 = now_ms(), next_load = t0;
    long work_due = -1;
    int  work_req = 0;
    char buf[512];
    size_t used = 0;

    for (;;) {
        long now = now_ms();
        long timeout = next_load - now;
        if (work_due >= 0 && work_due - now < timeout)
            timeout = work_due - now;
        if (timeout < 0)
            timeout = 0;

        struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
        int pr = poll(&p, 1, (int)timeout);
        if (pr < 0 && errno != EINTR)
            break;
        if (pr > 0) {
            ssize_t n = read(STDIN_FILENO, buf + used, sizeof buf - used - 1);
            if (n <= 0)
                break;                 /* EOF: dispatcher closed our pipe */
            used += (size_t)n;
            buf[used] = '\0';
            char *s = buf, *nl;
            while ((nl = strchr(s, '\n'))) {
                *nl = '\0';
                int req;
                long ms;
                if (sscanf(s, "WORK %d %ld", &req, &ms) == 2) {
                    work_req = req;
                    work_due = now_ms() + ms;
                } else if (!strcmp(s, "ISOLATE") || !strcmp(s, "SHED")) {
                    breaker = 0;
                    reply("BREAKER %d 0\n", feeder_id);
                } else if (!strcmp(s, "RECLOSE")) {
                    breaker = 1;
                    reply("BREAKER %d 1\n", feeder_id);
                } else if (!strcmp(s, "QUIT")) {
                    reply("BYE %d\n", feeder_id);
                    return 0;
                }
                s = nl + 1;
            }
            used = strlen(s);
            memmove(buf, s, used);
        }

        now = now_ms();
        if (work_due >= 0 && now >= work_due) {
            reply("DONE %d %d\n", feeder_id, work_req);
            work_due = -1;
        }
        if (now >= next_load) {
            seed = seed * 1103515245u + 12345u;
            double noise = ((double)((seed >> 16) % 1000) / 1000.0 - 0.5) * 0.06;
            double t = (now - t0) / 1000.0;
            double demand = base_mw * (1.0 + 0.12 * sin(2 * M_PI * t / 60.0 + phase)
                                       + noise);
            reply("LOAD %d %.1f %d\n", feeder_id, demand, breaker);
            next_load = now + 1000;
        }
    }
    reply("BYE %d\n", feeder_id);
    return 0;
}
