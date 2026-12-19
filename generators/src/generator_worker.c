/*
 * generator_worker.c - child process started by the Generators module
 * Owner: Hamza (242812)
 *
 * Started with fork() + execv() by generators.c:
 *     generator_worker <status_fifo_path>
 *
 *   stdin  = read end of the UNNAMED PIPE (commands from the module)
 *   FIFO   = /tmp/grid_generators.fifo   (status lines back to the module)
 *
 * Commands (one per line):
 *   START <req_id> <unit_id> <mw> <ramp_ms>   bring a unit online
 *   STOP  <unit_id> <ramp_ms>                 take a unit offline
 *   QUIT                                      exit normally
 * Replies written to the FIFO:
 *   HELLO <pid>
 *   RAMPING <req_id> <unit_id>
 *   ONLINE <req_id> <unit_id> <mw>
 *   OFFLINE <unit_id>
 *   HEARTBEAT <pid> <active_jobs>
 *   BYE <pid>
 *
 * The worker is single-threaded: it keeps a small table of jobs with due
 * times and uses poll() on stdin with a timeout equal to the next due
 * time, so several generators can ramp up at the same time (one per
 * semaphore slot in the module).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_JOBS 16

typedef struct {
    int    used;
    int    is_start;
    int    req_id, unit_id;
    double mw;
    long   due_ms;
} job_t;

static job_t jobs[MAX_JOBS];
static int   fifo_fd = -1;

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    /* lines are < PIPE_BUF, so each write() is atomic on the FIFO */
    if (write(fifo_fd, buf, (size_t)n) < 0 && errno == EPIPE)
        _exit(0);                       /* module went away */
}

static int add_job(int is_start, int req, int unit, double mw, long ramp)
{
    for (int i = 0; i < MAX_JOBS; i++)
        if (!jobs[i].used) {
            jobs[i] = (job_t){1, is_start, req, unit, mw, now_ms() + ramp};
            return 0;
        }
    return -1;
}

static int active_jobs(void)
{
    int c = 0;
    for (int i = 0; i < MAX_JOBS; i++)
        c += jobs[i].used;
    return c;
}

static void handle_line(char *line)
{
    int req, unit;
    double mw;
    long ramp;
    if (sscanf(line, "START %d %d %lf %ld", &req, &unit, &mw, &ramp) == 4) {
        if (add_job(1, req, unit, mw, ramp) == 0)
            reply("RAMPING %d %d\n", req, unit);
    } else if (sscanf(line, "STOP %d %ld", &unit, &ramp) == 2) {
        add_job(0, 0, unit, 0, ramp);
    } else if (strncmp(line, "QUIT", 4) == 0) {
        reply("BYE %d\n", (int)getpid());
        exit(0);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <status_fifo>\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN);   /* Ctrl+C is handled by the parent, which
                                  then sends QUIT: the worker exits cleanly */

    fifo_fd = open(argv[1], O_WRONLY | O_CLOEXEC);  /* blocks until reader */
    if (fifo_fd < 0) {
        perror("generator_worker: open fifo");
        return 1;
    }
    reply("HELLO %d\n", (int)getpid());

    char   buf[1024];
    size_t used = 0;
    long   next_hb = now_ms() + 1000;

    for (;;) {
        long now = now_ms();
        long timeout = next_hb - now;
        for (int i = 0; i < MAX_JOBS; i++)
            if (jobs[i].used && jobs[i].due_ms - now < timeout)
                timeout = jobs[i].due_ms - now;
        if (timeout < 0)
            timeout = 0;

        struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
        int pr = poll(&p, 1, (int)timeout);
        if (pr < 0 && errno != EINTR)
            break;

        if (pr > 0) {
            ssize_t n = read(STDIN_FILENO, buf + used, sizeof buf - used - 1);
            if (n == 0)          /* pipe closed: parent is gone or done */
                break;
            if (n > 0) {
                used += (size_t)n;
                buf[used] = '\0';
                char *start = buf, *nl;
                while ((nl = strchr(start, '\n'))) {
                    *nl = '\0';
                    handle_line(start);
                    start = nl + 1;
                }
                used = strlen(start);
                memmove(buf, start, used);
            }
        }

        now = now_ms();
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!jobs[i].used || jobs[i].due_ms > now)
                continue;
            if (jobs[i].is_start)
                reply("ONLINE %d %d %.1f\n", jobs[i].req_id, jobs[i].unit_id,
                      jobs[i].mw);
            else
                reply("OFFLINE %d\n", jobs[i].unit_id);
            jobs[i].used = 0;
        }
        if (now >= next_hb) {
            reply("HEARTBEAT %d %d\n", (int)getpid(), active_jobs());
            next_hb = now + 1000;
        }
    }
    reply("BYE %d\n", (int)getpid());
    return 0;
}
