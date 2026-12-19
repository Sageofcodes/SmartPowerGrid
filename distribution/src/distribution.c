/*
 * distribution.c - Smart Power Grid Controller, Module 2: Distribution Controller
 * Owner: Umair Aslam (242791)
 *
 * Structure
 * ---------
 *   module (inside the Qt app or dist_cli)
 *     |-- pipe[1] --> feeder_worker 1 --.
 *     |-- pipe[2] --> feeder_worker 2 --+--> /tmp/grid_distribution.fifo --.
 *     |-- ...                           |                                   |
 *     |<------------------------------------------------------------------'
 *     |<-- /tmp/grid_gen_to_dist.fifo ----- Generators (Hamza)
 *     |--> /tmp/grid_dist_to_meter.fifo --> Smart Meters (Fahad)
 *     '--> notify pipe ---------------------> GUI (QSocketNotifier) / CLI
 *
 * Threads
 *   monitor   joinable, created with a NON-DEFAULT STACK SIZE
 *             (pthread_attr_setstacksize). poll()s the feeder FIFO and the
 *             Generators FIFO, handles the SIGUSR2 / SIGCHLD flags, routes
 *             supply to feeders and publishes to Smart Meters every second.
 *   dispatch  joinable. Takes the next feeder operation (Round Robin or
 *             SJF), sends WORK to that feeder's worker over its pipe and
 *             waits for DONE (condition variable signalled by the monitor).
 *
 * Synchronisation
 *   g_free_slots (sem, DIST_MAX_PENDING) + g_pending (sem, 0): bounded
 *       buffer of queued feeder operations (producer = operator/GUI/fault
 *       handler, consumer = dispatch thread). A full queue rejects new
 *       requests instead of blocking the GUI (sem_trywait).
 *   g_lock (mutex) + g_slice_cv: feeder states, routing data, queue,
 *       statistics, event log, pipe descriptors.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "distribution.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PUBLISH_EVERY_MS  1000
#define GEN_STALE_MS      3500
#define SLICE_GRACE_MS    3000
#define DEFAULT_SUPPLY_MW 900.0

/* ------------------------------------------------------------------ */
/* shared state (g_lock unless noted)                                  */
/* ------------------------------------------------------------------ */
static pthread_mutex_t g_lock     = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_slice_cv = PTHREAD_COND_INITIALIZER;
static sem_t g_free_slots;      /* free places in the operation queue */
static sem_t g_pending;         /* operations waiting for the crew    */

static feeder_t       g_fdr[DIST_MAX_FEEDERS];
static int            g_nfdr;
static int            g_pipe_w[DIST_MAX_FEEDERS];
static dist_request_t g_queue[DIST_MAX_PENDING];
static int            g_qlen;
static unsigned long  g_seq;
static int            g_next_req = 1;
static dsched_algo_t  g_algo = DSCHED_RR;
static int            g_busy_req, g_busy_feeder, g_slice_done;

static int    g_gen_connected;
static double g_gen_avail, g_gen_reserve;
static long   g_gen_last_ms;
static double g_assumed_supply = DEFAULT_SUPPLY_MW;
static double g_supply, g_total_demand, g_total_alloc, g_unserved;
static int    g_meter_connected;
static int    g_shed_counter;

static double g_live_wait[2], g_live_resp[2];
static int    g_live_cnt[2];
static int    g_completed, g_failed, g_rejected, g_faults;
static dist_event_t  g_events[DIST_EVENT_RING];
static unsigned long g_event_seq;

/* shared with signal handlers: lock-free atomics (async-signal-safe and
 * thread-safe) */
static atomic_int g_pid[DIST_MAX_FEEDERS];
static atomic_int g_reaped_status[DIST_MAX_FEEDERS];
static atomic_int g_reaped_mask;     /* bit i: worker of feeder index i  */
static atomic_int sig_fault_mask;    /* bit id: fault on feeder id; bit 0 = any */
static atomic_int sig_shutdown;
static atomic_int g_running;

/* owned by init/shutdown or a single thread */
static int  g_initialized;
static int  g_status_fifo_r = -1, g_gen_fifo_r = -1, g_meter_fifo_w = -1;
static int  g_notify[2] = { -1, -1 };
static int  g_created_gen_fifo;
static int  g_install_sigint;
static char g_worker_path[PATH_MAX];
static long g_t0;
static pthread_t g_th_monitor, g_th_dispatch;
static struct sigaction g_old_usr2, g_old_chld, g_old_int;

static const long op_burst[OP_COUNT] = { 400, 1000, 1500, 2500, 4000 };
static const char *op_names[OP_COUNT] = { "SWITCH", "TRANSFER", "INSPECT",
                                          "RESTORE", "MAINTENANCE" };

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */
static long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}
static long now_ms(void) { return mono_ms() - g_t0; }

static struct timespec deadline_in(long ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return ts;
}

static void notify_raw(void)            /* async-signal-safe */
{
    if (g_notify[1] >= 0) {
        int saved = errno;
        ssize_t r = write(g_notify[1], "!", 1);
        (void)r;
        errno = saved;
    }
}

static void log_locked(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_locked(const char *fmt, ...)
{
    unsigned long seq = g_event_seq + 1;
    dist_event_t *e = &g_events[seq % DIST_EVENT_RING];
    long t = now_ms();
    int n = snprintf(e->text, sizeof e->text, "[%5ld.%01ld] ", t / 1000,
                     (t % 1000) / 100);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->text + n, sizeof e->text - (size_t)n, fmt, ap);
    va_end(ap);
    e->seq = g_event_seq = seq;
    notify_raw();
}

#define LOG(...) do { pthread_mutex_lock(&g_lock); log_locked(__VA_ARGS__); \
                      pthread_mutex_unlock(&g_lock); } while (0)

static int fidx(int feeder_id)
{
    for (int i = 0; i < g_nfdr; i++)
        if (g_fdr[i].id == feeder_id)
            return i;
    return -1;
}

/* write one command line to a feeder worker; caller holds g_lock */
static int send_locked(int i, const char *cmd)
{
    if (g_pipe_w[i] < 0)
        return -1;
    size_t len = strlen(cmd);
    if (write(g_pipe_w[i], cmd, len) != (ssize_t)len) {
        log_locked("pipe to %s broken (%s): COMM LOST", g_fdr[i].name,
                   strerror(errno));          /* EPIPE: worker gone */
        close(g_pipe_w[i]);
        g_pipe_w[i] = -1;
        g_fdr[i].state = FDR_COMM_LOST;
        pthread_cond_broadcast(&g_slice_cv);
        return -1;
    }
    return 0;
}

const char *dist_state_name(feeder_state_t s)
{
    static const char *n[] = { "ENERGIZED", "UNDERSUPPLIED", "SHED", "ISOLATED",
                               "COMM LOST" };
    return (unsigned)s < 5 ? n[s] : "?";
}
const char *dist_op_name(feeder_op_t op)
{
    return (unsigned)op < OP_COUNT ? op_names[op] : "?";
}
long dist_op_burst_ms(feeder_op_t op)
{
    return (unsigned)op < OP_COUNT ? op_burst[op] : 0;
}

static void load_default_feeders(void)
{
    static const struct { const char *name; int prio, crit; double mw; } def[] = {
        { "Hospital-Grid", 1, 1,  80 },
        { "Water-Works",   1, 1,  60 },
        { "Residential-N", 3, 0, 250 },
        { "Commercial",    4, 0, 200 },
        { "Industrial",    5, 0, 300 },
        { "Residential-S", 3, 0, 220 },
    };
    g_nfdr = (int)(sizeof def / sizeof def[0]);
    for (int i = 0; i < g_nfdr; i++) {
        memset(&g_fdr[i], 0, sizeof g_fdr[i]);
        g_fdr[i].id = i + 1;
        snprintf(g_fdr[i].name, DIST_NAME_LEN, "%s", def[i].name);
        g_fdr[i].priority = def[i].prio;
        g_fdr[i].critical = def[i].crit;
        g_fdr[i].base_mw = def[i].mw;
        g_fdr[i].demand_mw = def[i].mw;
        g_fdr[i].state = FDR_COMM_LOST;   /* until its worker says HELLO */
        g_fdr[i].worker_pid = -1;
        g_pipe_w[i] = -1;
        g_pid[i] = -1;
    }
}

/* ------------------------------------------------------------------ */
/* routing: give the available supply to feeders by priority          */
/* caller holds g_lock                                                 */
/* ------------------------------------------------------------------ */
static void route_locked(void)
{
    g_supply = g_gen_connected ? g_gen_avail : g_assumed_supply;
    int order[DIST_MAX_FEEDERS];
    for (int i = 0; i < g_nfdr; i++)
        order[i] = i;
    for (int i = 1; i < g_nfdr; i++)             /* by priority, then id */
        for (int j = i; j > 0 && g_fdr[order[j]].priority <
                                     g_fdr[order[j - 1]].priority; j--) {
            int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }

    double left = g_supply;
    g_total_demand = g_total_alloc = 0;
    for (int k = 0; k < g_nfdr; k++) {
        feeder_t *f = &g_fdr[order[k]];
        if (f->state != FDR_COMM_LOST)
            g_total_demand += f->demand_mw;
        if (f->state == FDR_SHED || f->state == FDR_ISOLATED ||
            f->state == FDR_COMM_LOST) {
            f->alloc_mw = 0;
            continue;
        }
        f->alloc_mw = f->demand_mw < left ? f->demand_mw : (left > 0 ? left : 0);
        left -= f->alloc_mw;
        f->state = f->alloc_mw + 0.05 < f->demand_mw ? FDR_UNDERSUPPLIED
                                                     : FDR_ENERGIZED;
        g_total_alloc += f->alloc_mw;
    }
    g_unserved = g_total_demand - g_total_alloc;
}

/* ------------------------------------------------------------------ */
/* M3: signal handlers                                                 */
/* ------------------------------------------------------------------ */
static void chain(const struct sigaction *old, int sig, siginfo_t *si, void *ctx)
{
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction)
            old->sa_sigaction(sig, si, ctx);
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
    }
}

static void on_sigusr2(int sig, siginfo_t *si, void *ctx)
{
    /* sigqueue() carries the feeder id; a plain `kill -USR2` does not,
     * then the monitor picks the most heavily loaded feeder */
    int id = 0;
    if (si && si->si_code == SI_QUEUE)
        id = si->si_value.sival_int;
    if (id < 0 || id > DIST_MAX_FEEDERS)
        id = 0;
    atomic_fetch_or(&sig_fault_mask, 1 << id);
    notify_raw();
    chain(&g_old_usr2, sig, si, ctx);
}

static void on_sigchld(int sig, siginfo_t *si, void *ctx)
{
    int saved = errno;
    for (int i = 0; i < DIST_MAX_FEEDERS; i++) {
        int p = g_pid[i];
        int st;
        /* reap only OUR feeder workers; other modules reap their own */
        if (p > 0 && waitpid(p, &st, WNOHANG) == p) {
            g_reaped_status[i] = st;
            g_pid[i] = -1;
            atomic_fetch_or(&g_reaped_mask, 1 << i);
            notify_raw();
        }
    }
    chain(&g_old_chld, sig, si, ctx);
    errno = saved;
}

static void on_sigint(int sig, siginfo_t *si, void *ctx)
{
    sig_shutdown = 1;
    notify_raw();
    chain(&g_old_int, sig, si, ctx);
}

static void install_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sa.sa_sigaction = on_sigusr2;
    sigaction(SIGUSR2, &sa, &g_old_usr2);

    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NOCLDSTOP;
    sa.sa_sigaction = on_sigchld;
    sigaction(SIGCHLD, &sa, &g_old_chld);

    if (g_install_sigint) {
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sa.sa_sigaction = on_sigint;
        sigaction(SIGINT, &sa, &g_old_int);
    }
    struct sigaction ign;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, NULL);   /* broken pipe -> EPIPE, not death */
}

static void restore_handlers(void)
{
    sigaction(SIGUSR2, &g_old_usr2, NULL);
    sigaction(SIGCHLD, &g_old_chld, NULL);
    if (g_install_sigint)
        sigaction(SIGINT, &g_old_int, NULL);
}

/* ------------------------------------------------------------------ */
/* M1: one feeder_worker per feeder                                    */
/* ------------------------------------------------------------------ */
static int spawn_feeder(int i)
{
    char idb[16], mwb[32];
    snprintf(idb, sizeof idb, "%d", g_fdr[i].id);       /* before fork: no */
    snprintf(mwb, sizeof mwb, "%.1f", g_fdr[i].base_mw); /* malloc in child */

    int p[2];
    /* O_CLOEXEC matters with several children: without it, worker 2 would
     * inherit the write end of worker 1's pipe and worker 1 would never
     * see EOF when we close our end. */
    if (pipe2(p, O_CLOEXEC) < 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(p[0], STDIN_FILENO);
        execl(g_worker_path, "feeder_worker", idb, mwb, DIST_STATUS_FIFO,
              (char *)NULL);
        _exit(127);
    }
    close(p[0]);

    pthread_mutex_lock(&g_lock);
    g_pipe_w[i] = p[1];
    g_pid[i] = pid;
    g_fdr[i].worker_pid = pid;
    g_fdr[i].breaker_closed = 1;
    g_fdr[i].shed_order = 0;
    g_fdr[i].state = FDR_ENERGIZED;
    log_locked("fork+exec feeder_worker for %s: pid %d", g_fdr[i].name, (int)pid);
    pthread_mutex_unlock(&g_lock);

    int st;
    if (waitpid(pid, &st, WNOHANG) == pid) {   /* died before we noted pid */
        g_reaped_status[i] = st;
        g_pid[i] = -1;
        atomic_fetch_or(&g_reaped_mask, 1 << i);
    }
    return 0;
}

static void describe_status(int st, char *buf, size_t len)
{
    if (WIFEXITED(st))
        snprintf(buf, len, "exit code %d", WEXITSTATUS(st));
    else if (WIFSIGNALED(st))
        snprintf(buf, len, "killed by signal %d", WTERMSIG(st));
    else
        snprintf(buf, len, "status 0x%x", st);
}

/* monitor: SIGCHLD reaped one or more feeder workers */
static void handle_reaped(void)
{
    int mask = atomic_exchange(&g_reaped_mask, 0);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfdr; i++) {
        if (!(mask & (1 << i)))
            continue;
        char why[64];
        describe_status(g_reaped_status[i], why, sizeof why);
        log_locked("SIGCHLD: reaped feeder_worker %d of %s (%s)",
                   g_fdr[i].worker_pid, g_fdr[i].name, why);
        if (g_pipe_w[i] >= 0) {
            close(g_pipe_w[i]);
            g_pipe_w[i] = -1;
        }
        g_fdr[i].worker_pid = -1;
        g_fdr[i].state = FDR_COMM_LOST;
        g_fdr[i].alloc_mw = 0;
    }
    pthread_cond_broadcast(&g_slice_cv);   /* dispatcher may be waiting on it */
    route_locked();
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* operations queue (bounded buffer)                                   */
/* ------------------------------------------------------------------ */
static int enqueue_locked(int i, feeder_op_t op)
{
    /* producer: take a free slot without blocking the caller (GUI) */
    if (sem_trywait(&g_free_slots) != 0) {
        g_rejected++;
        log_locked("queue full (%d): %s on %s rejected", DIST_MAX_PENDING,
                   op_names[op], g_fdr[i].name);
        return -4;
    }
    dist_request_t *r = &g_queue[g_qlen++];
    memset(r, 0, sizeof *r);
    r->req_id = g_next_req++;
    r->feeder_id = g_fdr[i].id;
    r->op = op;
    r->job.id = r->req_id;
    r->job.arrival_ms = now_ms();
    r->job.burst_ms = op_burst[op];
    r->job.start_ms = r->job.finish_ms = -1;
    r->remaining_ms = op_burst[op];
    r->seq = ++g_seq;
    log_locked("queued #%d: %s on %s (%ld ms)", r->req_id, op_names[op],
               g_fdr[i].name, op_burst[op]);
    sem_post(&g_pending);                  /* wake the consumer */
    return r->req_id;
}

static void isolate_locked(int i)
{
    if (g_fdr[i].state == FDR_ISOLATED)
        return;
    g_faults++;
    if (send_locked(i, "ISOLATE\n") == 0) {
        g_fdr[i].state = FDR_ISOLATED;
        g_fdr[i].shed_order = 0;
        log_locked("SIGUSR2: fault on %s -> breaker opened, feeder ISOLATED",
                   g_fdr[i].name);
        enqueue_locked(i, OP_RESTORE);     /* crew restores it later */
    } else {
        log_locked("SIGUSR2: fault on %s but its channel is closed",
                   g_fdr[i].name);
    }
}

static void handle_faults(void)
{
    int mask = atomic_exchange(&sig_fault_mask, 0);
    if (!mask)
        return;
    pthread_mutex_lock(&g_lock);
    if (mask & 1) {                        /* plain kill -USR2: pick one */
        int best = -1;
        for (int i = 0; i < g_nfdr; i++)
            if ((g_fdr[i].state == FDR_ENERGIZED ||
                 g_fdr[i].state == FDR_UNDERSUPPLIED) &&
                (best < 0 || g_fdr[i].alloc_mw > g_fdr[best].alloc_mw))
                best = i;
        if (best >= 0)
            isolate_locked(best);
    }
    for (int id = 1; id <= DIST_MAX_FEEDERS; id++) {
        int i = fidx(id);
        if ((mask & (1 << id)) && i >= 0)
            isolate_locked(i);
    }
    route_locked();
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* monitor thread (non-default stack size)                             */
/* ------------------------------------------------------------------ */
static void handle_status_line(char *line)
{
    int id, req, br;
    double mw;
    pthread_mutex_lock(&g_lock);
    if (sscanf(line, "LOAD %d %lf %d", &id, &mw, &br) == 3) {
        int i = fidx(id);
        if (i >= 0) {
            g_fdr[i].demand_mw = mw;
            g_fdr[i].breaker_closed = br;
        }
    } else if (sscanf(line, "DONE %d %d", &id, &req) == 2) {
        if (req == g_busy_req) {
            g_slice_done = req;
            pthread_cond_broadcast(&g_slice_cv);
        }
    } else if (sscanf(line, "HELLO %d %d", &id, &req) == 2) {
        int i = fidx(id);
        if (i >= 0)
            log_locked("%s worker pid %d connected", g_fdr[i].name, req);
    } else if (sscanf(line, "BREAKER %d %d", &id, &br) == 2) {
        int i = fidx(id);
        if (i >= 0)
            g_fdr[i].breaker_closed = br;
    }
    pthread_mutex_unlock(&g_lock);
}

static void handle_gen_line(char *line)
{
    double avail, reserve, standby;
    int online, total;
    if (sscanf(line, "GEN %lf %lf %lf %d %d", &avail, &reserve, &standby,
               &online, &total) == 5) {
        pthread_mutex_lock(&g_lock);
        if (!g_gen_connected)
            log_locked("Generators feed connected: %.0f MW available", avail);
        g_gen_connected = 1;
        g_gen_avail = avail;
        g_gen_reserve = reserve;
        g_gen_last_ms = now_ms();
        pthread_mutex_unlock(&g_lock);
    }
}

/* read all complete lines from fd; returns 0 on EOF (no writers left) */
static int read_lines(int fd, char *buf, size_t cap, size_t *used,
                      void (*fn)(char *))
{
    for (;;) {
        ssize_t n = read(fd, buf + *used, cap - *used - 1);
        if (n == 0)
            return 0;
        if (n < 0)
            return 1;                      /* EAGAIN: drained */
        *used += (size_t)n;
        buf[*used] = '\0';
        char *s = buf, *nl;
        while ((nl = strchr(s, '\n'))) {
            *nl = '\0';
            fn(s);
            s = nl + 1;
        }
        *used = strlen(s);
        memmove(buf, s, *used);
        if (*used >= cap - 1)
            *used = 0;
    }
}

static int reopen_ro(const char *path, int fd)
{
    if (fd >= 0)
        close(fd);
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void publish_to_meters(void)
{
    if (g_meter_fifo_w < 0) {
        g_meter_fifo_w = open(DIST_METER_FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (g_meter_fifo_w < 0)
            return;                        /* ENXIO: Fahad's reader not open */
        LOG("Smart Meters module connected to %s", DIST_METER_FIFO);
    }
    char buf[1024];
    int len = 0, shed = 0, iso = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfdr; i++) {
        feeder_t *f = &g_fdr[i];
        shed += f->state == FDR_SHED;
        iso  += f->state == FDR_ISOLATED;
        len += snprintf(buf + len, sizeof buf - (size_t)len,
                        "FEEDER %d %s %.1f %.1f %d %d\n", f->id,
                        f->state == FDR_COMM_LOST ? "COMM_LOST"
                                                  : dist_state_name(f->state),
                        f->demand_mw, f->alloc_mw, f->priority, f->critical);
    }
    len += snprintf(buf + len, sizeof buf - (size_t)len,
                    "DIST %.1f %.1f %.1f %.1f %d %d\n", g_supply, g_total_demand,
                    g_total_alloc, g_unserved, shed, iso);
    pthread_mutex_unlock(&g_lock);

    /* one write() < PIPE_BUF: Fahad receives the whole block atomically */
    ssize_t w = write(g_meter_fifo_w, buf, (size_t)len);
    pthread_mutex_lock(&g_lock);
    if (w < 0 && errno == EPIPE) {
        close(g_meter_fifo_w);
        g_meter_fifo_w = -1;
        g_meter_connected = 0;
        log_locked("Smart Meters module disconnected");
    } else {
        g_meter_connected = 1;
    }
    pthread_mutex_unlock(&g_lock);
}

static void *monitor_thread(void *arg)
{
    (void)arg;
    static char sbuf[4096], gbuf[1024];
    size_t sused = 0, gused = 0;
    long last_pub = -PUBLISH_EVERY_MS;

    while (g_running) {
        struct pollfd p[2] = {
            { .fd = g_status_fifo_r, .events = POLLIN },
            { .fd = g_gen_fifo_r,    .events = POLLIN },
        };
        poll(p, 2, 200);

        if (p[0].revents & (POLLIN | POLLHUP)) {
            if (read_lines(g_status_fifo_r, sbuf, sizeof sbuf, &sused,
                           handle_status_line) == 0) {
                /* all feeder workers closed the FIFO: reopen to stop POLLHUP */
                g_status_fifo_r = reopen_ro(DIST_STATUS_FIFO, g_status_fifo_r);
                sused = 0;
            }
            notify_raw();
        }
        if (p[1].revents & (POLLIN | POLLHUP)) {
            if (read_lines(g_gen_fifo_r, gbuf, sizeof gbuf, &gused,
                           handle_gen_line) == 0) {
                g_gen_fifo_r = reopen_ro(DIST_GEN_FIFO, g_gen_fifo_r);
                gused = 0;
                pthread_mutex_lock(&g_lock);
                if (g_gen_connected)
                    log_locked("Generators feed closed: using assumed supply "
                               "%.0f MW", g_assumed_supply);
                g_gen_connected = 0;
                pthread_mutex_unlock(&g_lock);
            }
        }

        if (atomic_load(&g_reaped_mask))
            handle_reaped();
        if (atomic_load(&sig_fault_mask))
            handle_faults();

        pthread_mutex_lock(&g_lock);
        if (g_gen_connected && now_ms() - g_gen_last_ms > GEN_STALE_MS) {
            g_gen_connected = 0;
            log_locked("Generators feed stale: using assumed supply %.0f MW",
                       g_assumed_supply);
        }
        route_locked();
        pthread_mutex_unlock(&g_lock);

        if (now_ms() - last_pub >= PUBLISH_EVERY_MS) {
            publish_to_meters();
            last_pub = now_ms();
            notify_raw();
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* route/dispatch thread: Round Robin or SJF                           */
/* ------------------------------------------------------------------ */
static void finish_request_locked(dist_request_t *r, int i)
{
    r->job.finish_ms = now_ms();
    long wait = r->job.finish_ms - r->job.arrival_ms - r->job.burst_ms;
    long resp = r->job.start_ms - r->job.arrival_ms;
    if (wait < 0) wait = 0;
    g_live_wait[g_algo] += (double)wait;
    g_live_resp[g_algo] += (double)resp;
    g_live_cnt[g_algo]++;
    g_completed++;
    log_locked("done #%d %s on %s: waited %ld ms, first served after %ld ms",
               r->req_id, op_names[r->op], g_fdr[i].name, wait, resp);

    if (r->op == OP_RESTORE && g_fdr[i].state == FDR_ISOLATED &&
        send_locked(i, "RECLOSE\n") == 0) {
        g_fdr[i].state = FDR_ENERGIZED;    /* routing sets the real state */
        log_locked("%s restored: breaker reclosed", g_fdr[i].name);
        route_locked();
    }
}

static void *dispatch_thread(void *arg)
{
    (void)arg;
    while (g_running) {
        struct timespec dl = deadline_in(200);
        if (sem_timedwait(&g_pending, &dl) != 0)   /* consumer */
            continue;

        pthread_mutex_lock(&g_lock);
        if (g_qlen == 0) {                 /* defensive */
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        dsched_entry_t ent[DIST_MAX_PENDING];
        for (int k = 0; k < g_qlen; k++) {
            ent[k].remaining_ms = g_queue[k].remaining_ms;
            ent[k].seq = g_queue[k].seq;
        }
        int k = dsched_select(ent, g_qlen, g_algo);   /* M6 */
        dist_request_t r = g_queue[k];
        memmove(&g_queue[k], &g_queue[k + 1],
                (size_t)(g_qlen - k - 1) * sizeof g_queue[0]);
        g_qlen--;

        int i = fidx(r.feeder_id);
        dsched_algo_t algo = g_algo;
        long slice = (algo == DSCHED_RR && r.remaining_ms > DSCHED_QUANTUM_MS)
                         ? DSCHED_QUANTUM_MS : r.remaining_ms;
        if (r.job.start_ms < 0)
            r.job.start_ms = now_ms();

        char cmd[64];
        snprintf(cmd, sizeof cmd, "WORK %d %ld\n", r.req_id, slice);
        g_busy_req = r.req_id;
        g_busy_feeder = r.feeder_id;
        g_slice_done = 0;
        if (send_locked(i, cmd) != 0) {
            g_failed++;
            log_locked("#%d %s on %s FAILED: feeder channel closed", r.req_id,
                       op_names[r.op], g_fdr[i].name);
            g_busy_req = g_busy_feeder = 0;
            pthread_mutex_unlock(&g_lock);
            sem_post(&g_free_slots);
            continue;
        }
        log_locked("%s: #%d %s on %s, slice %ld ms (left %ld ms)",
                   dsched_algo_name(algo), r.req_id, op_names[r.op],
                   g_fdr[i].name, slice, r.remaining_ms);
        notify_raw();

        /* wait for DONE from the worker, without blocking anyone else */
        struct timespec until = deadline_in(slice + SLICE_GRACE_MS);
        int rc = 0;
        while (g_slice_done != r.req_id && g_running && g_pipe_w[i] >= 0 &&
               rc != ETIMEDOUT)
            rc = pthread_cond_timedwait(&g_slice_cv, &g_lock, &until);

        int post_free = 1;
        if (g_slice_done == r.req_id) {
            r.remaining_ms -= slice;
            if (r.remaining_ms > 0) {          /* RR: back of the queue */
                r.seq = ++g_seq;
                g_queue[g_qlen++] = r;
                sem_post(&g_pending);
                post_free = 0;
            } else {
                finish_request_locked(&r, i);
            }
        } else if (g_running) {
            g_failed++;
            log_locked("#%d %s on %s FAILED: %s", r.req_id, op_names[r.op],
                       g_fdr[i].name,
                       rc == ETIMEDOUT ? "no reply (timeout)"
                                       : "feeder channel closed");
        }
        g_busy_req = g_busy_feeder = 0;
        pthread_mutex_unlock(&g_lock);
        if (post_free)
            sem_post(&g_free_slots);           /* slot free again */
        notify_raw();
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */
static int make_fifo(const char *path, int *created)
{
    if (created)
        *created = 0;
    if (mkfifo(path, 0666) == 0) {
        if (created)
            *created = 1;
        return 0;
    }
    struct stat st;
    if (errno == EEXIST && stat(path, &st) == 0 && S_ISFIFO(st.st_mode))
        return 0;
    return -1;
}

static void resolve_worker_path(const char *given)
{
    if (given) {
        snprintf(g_worker_path, sizeof g_worker_path, "%s", given);
        return;
    }
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash)
            *slash = '\0';
        snprintf(g_worker_path, sizeof g_worker_path, "%.*s/feeder_worker",
                 (int)(sizeof g_worker_path - 20), exe);
    } else {
        snprintf(g_worker_path, sizeof g_worker_path, "./feeder_worker");
    }
}

int dist_init(const dist_config_t *cfg)
{
    if (g_initialized)
        return -1;
    g_t0 = mono_ms();
    dist_config_t def = { NULL, 1, 0 };
    if (!cfg)
        cfg = &def;
    g_install_sigint = cfg->install_sigint;
    if (cfg->assumed_supply_mw > 0)
        g_assumed_supply = cfg->assumed_supply_mw;
    resolve_worker_path(cfg->worker_path);
    if (access(g_worker_path, X_OK) != 0) {
        fprintf(stderr, "distribution: worker not executable: %s\n", g_worker_path);
        return -1;
    }

    load_default_feeders();
    g_qlen = 0;
    g_event_seq = 0;
    g_reaped_mask = sig_fault_mask = sig_shutdown = 0;

    if (pipe2(g_notify, O_NONBLOCK | O_CLOEXEC) < 0)
        return -1;
    sem_init(&g_free_slots, 0, DIST_MAX_PENDING);
    sem_init(&g_pending, 0, 0);

    if (make_fifo(DIST_STATUS_FIFO, NULL) < 0 ||
        make_fifo(DIST_METER_FIFO, NULL) < 0 ||
        make_fifo(DIST_GEN_FIFO, &g_created_gen_fifo) < 0) {
        perror("distribution: mkfifo");
        return -1;
    }
    /* our read ends first, non-blocking, so workers' open() succeeds */
    g_status_fifo_r = open(DIST_STATUS_FIFO, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    g_gen_fifo_r    = open(DIST_GEN_FIFO, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_status_fifo_r < 0 || g_gen_fifo_r < 0) {
        perror("distribution: open fifo");
        return -1;
    }

    install_handlers();
    g_running = 1;
    g_initialized = 1;
    LOG("Distribution module started (pid %d), %d feeders, queue limit %d",
        (int)getpid(), g_nfdr, DIST_MAX_PENDING);

    for (int i = 0; i < g_nfdr; i++)
        if (spawn_feeder(i) < 0)
            LOG("fork failed for %s: %s", g_fdr[i].name, strerror(errno));

    /* M4: monitor thread with a NON-DEFAULT stack size */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, DIST_MONITOR_STACK);
    pthread_create(&g_th_monitor, &attr, monitor_thread, NULL);
    pthread_attr_destroy(&attr);
    size_t got = 0;
    pthread_attr_t chk;
    if (pthread_getattr_np(g_th_monitor, &chk) == 0) {
        pthread_attr_getstacksize(&chk, &got);
        pthread_attr_destroy(&chk);
    }
    LOG("monitor thread stack size %zu KB (default is 8192 KB)", got / 1024);

    pthread_create(&g_th_dispatch, NULL, dispatch_thread, NULL);
    return 0;
}

void dist_shutdown(void)
{
    if (!g_initialized)
        return;
    g_initialized = 0;
    LOG("shutdown: stopping threads");
    g_running = 0;
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_slice_cv);
    pthread_mutex_unlock(&g_lock);
    pthread_join(g_th_dispatch, NULL);
    pthread_join(g_th_monitor, NULL);

    /* ask every worker to quit, then reap every child */
    int alive = 0;
    for (int i = 0; i < g_nfdr; i++)
        alive += g_pid[i] > 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfdr; i++)
        if (g_pipe_w[i] >= 0) {
            ssize_t r = write(g_pipe_w[i], "QUIT\n", 5);
            (void)r;
            close(g_pipe_w[i]);
            g_pipe_w[i] = -1;
        }
    pthread_mutex_unlock(&g_lock);

    int killed = 0;
    for (int i = 0; i < g_nfdr; i++) {
        int pid = g_pid[i];
        if (pid <= 0)
            continue;
        int st, done = 0;
        for (int t = 0; t < 40 && !done; t++) {
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD) || g_pid[i] != pid)
                done = 1;
            else
                usleep(50000);
        }
        if (!done) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            killed++;
        }
        g_pid[i] = -1;
    }
    restore_handlers();

    if (g_status_fifo_r >= 0) close(g_status_fifo_r);
    if (g_gen_fifo_r >= 0)    close(g_gen_fifo_r);
    if (g_meter_fifo_w >= 0)  close(g_meter_fifo_w);
    g_status_fifo_r = g_gen_fifo_r = g_meter_fifo_w = -1;
    unlink(DIST_STATUS_FIFO);
    unlink(DIST_METER_FIFO);
    if (g_created_gen_fifo)
        unlink(DIST_GEN_FIFO);

    sem_destroy(&g_free_slots);
    sem_destroy(&g_pending);
    LOG("shutdown complete: %d workers reaped (%d forced), FIFOs removed",
        alive, killed);
    close(g_notify[0]);
    close(g_notify[1]);
    g_notify[0] = g_notify[1] = -1;
}

int dist_is_running(void)         { return g_initialized && g_running; }
int dist_shutdown_requested(void) { return sig_shutdown; }
int dist_notify_fd(void)          { return g_notify[0]; }

void dist_drain_notify(void)
{
    char b[256];
    while (g_notify[0] >= 0 && read(g_notify[0], b, sizeof b) > 0)
        ;
}

void dist_get_snapshot(dist_snapshot_t *s)
{
    pthread_mutex_lock(&g_lock);
    memcpy(s->feeders, g_fdr, sizeof g_fdr);
    s->nfeeders = g_nfdr;
    s->supply_mw = g_supply;
    s->gen_connected = g_gen_connected;
    s->gen_available_mw = g_gen_avail;
    s->gen_reserve_mw = g_gen_reserve;
    s->assumed_supply_mw = g_assumed_supply;
    s->total_demand_mw = g_total_demand;
    s->total_alloc_mw = g_total_alloc;
    s->unserved_mw = g_unserved;
    s->meter_connected = g_meter_connected;
    memcpy(s->queue, g_queue, (size_t)g_qlen * sizeof g_queue[0]);
    s->qlen = g_qlen;
    int v = 0;
    if (g_initialized)
        sem_getvalue(&g_free_slots, &v);
    s->free_slots = v;
    s->busy_req = g_busy_req;
    s->busy_feeder = g_busy_feeder;
    s->algo = g_algo;
    memcpy(s->live_wait_sum, g_live_wait, sizeof g_live_wait);
    memcpy(s->live_resp_sum, g_live_resp, sizeof g_live_resp);
    memcpy(s->live_cnt, g_live_cnt, sizeof g_live_cnt);
    s->completed = g_completed;
    s->failed = g_failed;
    s->rejected = g_rejected;
    s->faults_handled = g_faults;
    s->shed_stages = 0;
    for (int i = 0; i < g_nfdr; i++)
        s->shed_stages += g_fdr[i].state == FDR_SHED;
    s->shutdown_requested = sig_shutdown;
    memcpy(s->events, g_events, sizeof g_events);
    s->last_event_seq = g_event_seq;
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* operator actions                                                    */
/* ------------------------------------------------------------------ */
int dist_submit_op(int feeder_id, feeder_op_t op)
{
    if (!dist_is_running())
        return -5;
    if ((unsigned)op >= OP_COUNT)
        return -1;
    pthread_mutex_lock(&g_lock);
    int i = fidx(feeder_id), r;
    if (i < 0)
        r = -1;
    else if (g_fdr[i].state == FDR_COMM_LOST)
        r = -6;
    else
        r = enqueue_locked(i, op);
    pthread_mutex_unlock(&g_lock);
    return r;
}

int dist_submit_random_burst(int n, unsigned seed)
{
    if (!dist_is_running())
        return 0;
    unsigned s = seed ? seed : (unsigned)mono_ms();
    int queued = 0;
    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < n; k++) {
        s = s * 1103515245u + 12345u;
        int i = (int)((s >> 16) % (unsigned)g_nfdr);
        s = s * 1103515245u + 12345u;
        feeder_op_t op = (feeder_op_t)((s >> 16) % OP_COUNT);
        if (g_fdr[i].state == FDR_COMM_LOST)
            continue;
        if (enqueue_locked(i, op) < 0)
            break;                         /* queue full */
        queued++;
    }
    pthread_mutex_unlock(&g_lock);
    return queued;
}

void dist_set_algorithm(dsched_algo_t a)
{
    pthread_mutex_lock(&g_lock);
    if (g_algo != a)
        log_locked("scheduling algorithm -> %s", dsched_algo_name(a));
    g_algo = a;
    pthread_mutex_unlock(&g_lock);
}

int dist_inject_fault(int feeder_id)
{
    union sigval v;
    v.sival_int = feeder_id;
    return sigqueue(getpid(), SIGUSR2, v);  /* same handler as kill -USR2 */
}

int dist_close_comm(int feeder_id)
{
    if (!dist_is_running())
        return -5;
    pthread_mutex_lock(&g_lock);
    int i = fidx(feeder_id), r = 0;
    if (i < 0 || g_pipe_w[i] < 0) {
        r = -1;
    } else {
        close(g_pipe_w[i]);                /* worker reads EOF and exits */
        g_pipe_w[i] = -1;
        g_fdr[i].state = FDR_COMM_LOST;
        log_locked("closed communication endpoint (pipe) of %s", g_fdr[i].name);
        pthread_cond_broadcast(&g_slice_cv);
        route_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

int dist_reconnect(int feeder_id)
{
    if (!dist_is_running())
        return -5;
    int i = fidx(feeder_id);
    if (i < 0)
        return -1;
    if (g_pid[i] > 0)
        return -2;                         /* old worker not reaped yet */
    pthread_mutex_lock(&g_lock);
    g_fdr[i].restarts++;
    pthread_mutex_unlock(&g_lock);
    return spawn_feeder(i);
}

void dist_set_assumed_supply(double mw)
{
    pthread_mutex_lock(&g_lock);
    g_assumed_supply = mw;
    route_locked();
    pthread_mutex_unlock(&g_lock);
    notify_raw();
}

/* ------------------------------------------------------------------ */
/* extra feature: feeder priority selection, staged shed / restore     */
/* ------------------------------------------------------------------ */
int dist_shed_stage(void)
{
    if (!dist_is_running())
        return -1;
    pthread_mutex_lock(&g_lock);
    int pick = -1;
    for (int i = 0; i < g_nfdr; i++) {
        feeder_t *f = &g_fdr[i];
        if (f->critical || (f->state != FDR_ENERGIZED &&
                            f->state != FDR_UNDERSUPPLIED))
            continue;
        /* lowest priority first; among equals the biggest load */
        if (pick < 0 || f->priority > g_fdr[pick].priority ||
            (f->priority == g_fdr[pick].priority &&
             f->demand_mw > g_fdr[pick].demand_mw))
            pick = i;
    }
    int id = -1;
    if (pick >= 0 && send_locked(pick, "SHED\n") == 0) {
        g_fdr[pick].state = FDR_SHED;
        g_fdr[pick].shed_order = ++g_shed_counter;
        log_locked("SHED stage %d: %s (priority %d, %.0f MW)",
                   g_fdr[pick].shed_order, g_fdr[pick].name,
                   g_fdr[pick].priority, g_fdr[pick].demand_mw);
        route_locked();
        id = g_fdr[pick].id;
    } else if (pick < 0) {
        log_locked("SHED: no eligible non-critical feeder left");
    }
    pthread_mutex_unlock(&g_lock);
    return id;
}

int dist_restore_stage(void)
{
    if (!dist_is_running())
        return -1;
    pthread_mutex_lock(&g_lock);
    int pick = -1;
    for (int i = 0; i < g_nfdr; i++)       /* last shed = most important */
        if (g_fdr[i].state == FDR_SHED &&
            (pick < 0 || g_fdr[i].shed_order > g_fdr[pick].shed_order))
            pick = i;
    int id = -1;
    if (pick >= 0 && send_locked(pick, "RECLOSE\n") == 0) {
        log_locked("RESTORE stage: %s reconnected", g_fdr[pick].name);
        g_fdr[pick].state = FDR_ENERGIZED;
        g_fdr[pick].shed_order = 0;
        route_locked();
        id = g_fdr[pick].id;
    }
    if (pick < 0)
        g_shed_counter = 0;
    pthread_mutex_unlock(&g_lock);
    return id;
}
