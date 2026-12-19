/*
 * generators.c - Smart Power Grid Controller, Module 1: Generators
 * Owner: Hamza (242812)
 *
 * Structure
 * ---------
 *   module (this file, runs inside the Qt app or gen_cli)
 *     |-- unnamed pipe --------------------> generator_worker (fork+exec)
 *     |<-- /tmp/grid_generators.fifo ------- generator_worker
 *     |--> /tmp/grid_gen_to_dist.fifo -----> Distribution module (Umair)
 *     |<-- /tmp/grid_meter_to_gen.fifo ----- Smart Meters module (Fahad)
 *     '-- notify pipe ---------------------> GUI (QSocketNotifier) / CLI
 *
 * Threads
 *   monitor    DETACHED. Handles SIGUSR1/SIGCHLD flags, reads demand,
 *              recomputes reserve, publishes to Distribution every 1 s,
 *              respawns the worker if it dies.
 *   dispatcher joinable. Waits for a free start slot (semaphore), picks
 *              the next request with FCFS or Priority, sends START.
 *   reader     joinable. Reads worker status lines from the FIFO,
 *              marks units ONLINE/OFFLINE and releases start slots.
 *
 * Synchronisation
 *   g_lock (mutex)        units, request queue, in-flight list, reserve,
 *                         demand, statistics, event log, pipe fd
 *   g_start_slots (sem)   at most GEN_START_SLOTS generators ramp up at
 *                         once (start crews / grid stability limit)
 *   g_monitor_exited(sem) lets shutdown wait for the detached thread
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "generators.h"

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

#define STOP_RAMP_MS      600
#define MAX_RESTARTS      5
#define PUBLISH_EVERY_MS  1000

/* ------------------------------------------------------------------ */
/* shared state (protected by g_lock unless marked otherwise)          */
/* ------------------------------------------------------------------ */
static pthread_mutex_t g_lock     = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_queue_cv = PTHREAD_COND_INITIALIZER;
static sem_t           g_start_slots;
static sem_t           g_monitor_exited;

static gen_unit_t    g_units[GEN_MAX_UNITS];
static int           g_nunits;
static gen_request_t g_queue[GEN_MAX_QUEUE];
static int           g_qlen;
static struct { int req_id, unit_id; } g_inflight[GEN_START_SLOTS];
static int           g_ninflight;
static sched_algo_t  g_algo = SCHED_FCFS;
static int           g_next_req = 1;
static double        g_demand_mw;
static int           g_demand_seen;
static int           g_worker_restarts;
static int           g_capacity_updates;
static int           g_dist_connected;
static int           g_peak_active;
static double        g_live_wait_sum[2];
static int           g_live_wait_cnt[2];
static gen_event_t   g_events[GEN_EVENT_RING];
static unsigned long g_event_seq;
static int           g_cmd_pipe_w = -1;     /* write end of unnamed pipe */

/* Flags shared between signal handlers and threads. C11 atomics are
 * lock-free (so async-signal-safe) AND safe across threads, which plain
 * `volatile sig_atomic_t` is not (it only covers handler vs. same thread). */
static atomic_int sig_capacity_update;
static atomic_int sig_child_reaped;
static atomic_int sig_shutdown;
static atomic_int g_running;
static atomic_int g_worker_pid = -1;
static atomic_int g_reaped_status;
static atomic_int g_reaped_pid;

/* owned by single threads / init+shutdown */
static int  g_initialized;
static int  g_status_fifo_r = -1;   /* reader thread  */
static int  g_dist_fifo_w   = -1;   /* monitor thread */
static int  g_meter_fifo_r  = -1;   /* monitor thread */
static int  g_notify[2]     = { -1, -1 };
static int  g_created_meter_fifo;
static int  g_install_sigint;
static char g_worker_path[PATH_MAX];
static char g_config_path[PATH_MAX];
static long g_t0;
static pthread_t g_th_dispatch, g_th_reader, g_th_monitor;
static struct sigaction g_old_chld, g_old_usr1, g_old_int;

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

static void ms_sleep(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        ;
}

static struct timespec deadline_in(long ms)   /* for sem_timedwait etc. */
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return ts;
}

/* async-signal-safe: wakes the GUI / CLI */
static void notify_raw(void)
{
    if (g_notify[1] >= 0) {
        int saved = errno;
        ssize_t r = write(g_notify[1], "!", 1);  /* O_NONBLOCK: never blocks */
        (void)r;
        errno = saved;
    }
}

/* caller holds g_lock */
static void log_locked(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_locked(const char *fmt, ...)
{
    unsigned long seq = g_event_seq + 1;   /* event `seq` lives at seq % RING */
    gen_event_t *e = &g_events[seq % GEN_EVENT_RING];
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

static gen_unit_t *unit_by_id(int id)
{
    for (int i = 0; i < g_nunits; i++)
        if (g_units[i].id == id)
            return &g_units[i];
    return NULL;
}

static int queued_index_for_unit(int unit_id)
{
    for (int i = 0; i < g_qlen; i++)
        if (g_queue[i].unit_id == unit_id)
            return i;
    return -1;
}

static void queue_remove(int idx)
{
    memmove(&g_queue[idx], &g_queue[idx + 1],
            (size_t)(g_qlen - idx - 1) * sizeof g_queue[0]);
    g_qlen--;
}

static void inflight_remove_unit(int unit_id)
{
    for (int i = 0; i < g_ninflight; i++)
        if (g_inflight[i].unit_id == unit_id) {
            g_inflight[i] = g_inflight[--g_ninflight];
            return;
        }
}

const char *gen_state_name(gen_state_t s)
{
    static const char *n[] = { "OFFLINE", "STARTING", "ONLINE", "STOPPING",
                               "FAULT" };
    return (unsigned)s < 5 ? n[s] : "?";
}

/* ------------------------------------------------------------------ */
/* generator fleet                                                     */
/* ------------------------------------------------------------------ */
static void load_default_units(void)
{
    static const struct { const char *name; double mw; int ramp; } def[] = {
        { "Hydro-1",     300.0, 1500 },
        { "Coal-1",      500.0, 5000 },
        { "Gas-CCGT",    350.0, 3500 },
        { "Gas-Peaker",  120.0,  800 },
        { "Solar-Farm",  150.0, 1200 },
        { "Wind-Farm",   100.0, 1000 },
    };
    g_nunits = (int)(sizeof def / sizeof def[0]);
    for (int i = 0; i < g_nunits; i++) {
        memset(&g_units[i], 0, sizeof g_units[i]);
        g_units[i].id = i + 1;
        snprintf(g_units[i].name, GEN_NAME_LEN, "%s", def[i].name);
        g_units[i].capacity_mw = def[i].mw;
        g_units[i].ramp_ms = def[i].ramp;
        g_units[i].state = GEN_OFFLINE;
    }
}

/* config line: <name> <capacity_mw> <ramp_ms>; '#' starts a comment.
 * Caller holds g_lock (or is single-threaded init). Returns units read. */
static int load_config_locked(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256], name[GEN_NAME_LEN];
    double mw;
    int ramp, n = 0;
    while (fgets(line, sizeof line, f) && n < GEN_MAX_UNITS) {
        if (line[0] == '#' || sscanf(line, "%23s %lf %d", name, &mw, &ramp) != 3)
            continue;
        gen_unit_t *u = &g_units[n];
        if (n >= g_nunits) {                     /* new unit */
            memset(u, 0, sizeof *u);
            u->id = n + 1;
            u->state = GEN_OFFLINE;
        }
        snprintf(u->name, GEN_NAME_LEN, "%s", name);
        u->capacity_mw = mw;
        u->ramp_ms = ramp;
        if (u->state == GEN_ONLINE && u->output_mw > mw)
            u->output_mw = mw;                   /* derated while online */
        n++;
    }
    fclose(f);
    if (n > 0)
        g_nunits = n;
    return n;
}

/* ------------------------------------------------------------------ */
/* M3: signal handlers (only async-signal-safe calls inside)           */
/* ------------------------------------------------------------------ */
static void chain(const struct sigaction *old, int sig, siginfo_t *si, void *ctx)
{
    /* Other modules in the same process may have installed a handler for
     * the same signal before us; call it too so nobody's handler is lost. */
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction)
            old->sa_sigaction(sig, si, ctx);
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
    }
}

static void on_sigusr1(int sig, siginfo_t *si, void *ctx)
{
    sig_capacity_update = 1;            /* monitor thread does the work */
    notify_raw();
    chain(&g_old_usr1, sig, si, ctx);
}

static void on_sigchld(int sig, siginfo_t *si, void *ctx)
{
    int saved = errno;
    pid_t p = g_worker_pid;
    if (p > 0) {
        int st;
        /* reap ONLY our worker so other modules' children are left for
         * their own waitpid() calls */
        if (waitpid(p, &st, WNOHANG) == p) {
            g_reaped_status = st;
            g_reaped_pid = p;
            g_worker_pid = -1;
            sig_child_reaped = 1;
            notify_raw();
        }
    }
    chain(&g_old_chld, sig, si, ctx);
    errno = saved;
}

static void on_sigint(int sig, siginfo_t *si, void *ctx)
{
    sig_shutdown = 1;                   /* owner thread calls gen_shutdown */
    notify_raw();
    chain(&g_old_int, sig, si, ctx);
}

static void install_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESTART;

    sa.sa_sigaction = on_sigusr1;
    sigaction(SIGUSR1, &sa, &g_old_usr1);

    sa.sa_flags |= SA_NOCLDSTOP;        /* only exits, not stops */
    sa.sa_sigaction = on_sigchld;
    sigaction(SIGCHLD, &sa, &g_old_chld);

    if (g_install_sigint) {
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sa.sa_sigaction = on_sigint;
        sigaction(SIGINT, &sa, &g_old_int);
    }

    /* a write to a dead worker's pipe must give EPIPE, not kill the app */
    struct sigaction ign;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, NULL);
}

static void restore_handlers(void)
{
    sigaction(SIGUSR1, &g_old_usr1, NULL);
    sigaction(SIGCHLD, &g_old_chld, NULL);
    if (g_install_sigint)
        sigaction(SIGINT, &g_old_int, NULL);
}

/* ------------------------------------------------------------------ */
/* M1: fork + exec the worker                                          */
/* ------------------------------------------------------------------ */
static int spawn_worker(void)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0)        /* M2: unnamed pipe */
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        /* child: only async-signal-safe calls between fork and exec */
        dup2(p[0], STDIN_FILENO);       /* dup2 clears FD_CLOEXEC on fd 0 */
        execl(g_worker_path, "generator_worker", GEN_STATUS_FIFO, (char *)NULL);
        _exit(127);                     /* exec failed */
    }

    close(p[0]);                        /* parent keeps only the write end */
    pthread_mutex_lock(&g_lock);
    g_cmd_pipe_w = p[1];
    g_worker_pid = pid;
    log_locked("fork+exec generator_worker pid %d", (int)pid);
    pthread_mutex_unlock(&g_lock);

    /* the child may have died before g_worker_pid was set, in which case
     * SIGCHLD found nothing to reap: check once ourselves (no zombie) */
    int st;
    if (waitpid(pid, &st, WNOHANG) == pid) {
        g_reaped_status = st;
        g_reaped_pid = pid;
        g_worker_pid = -1;
        sig_child_reaped = 1;
    }
    return 0;
}

static void describe_status(int st, char *buf, size_t len)
{
    if (WIFEXITED(st))
        snprintf(buf, len, "exit code %d", WEXITSTATUS(st));
    else if (WIFSIGNALED(st))
        snprintf(buf, len, "killed by signal %d (%s)", WTERMSIG(st),
                 strsignal(WTERMSIG(st)));
    else
        snprintf(buf, len, "status 0x%x", st);
}

/* monitor thread: worker died while the module is running */
static void handle_worker_exit(void)
{
    char why[96];
    int st = g_reaped_status;
    describe_status(st, why, sizeof why);

    pthread_mutex_lock(&g_lock);
    log_locked("SIGCHLD: reaped worker pid %d (%s)", (int)g_reaped_pid, why);
    if (g_cmd_pipe_w >= 0) {
        close(g_cmd_pipe_w);
        g_cmd_pipe_w = -1;
    }
    /* units that were ramping up can't complete: mark FAULT, free slots */
    int freed = g_ninflight;
    for (int i = 0; i < g_ninflight; i++) {
        gen_unit_t *u = unit_by_id(g_inflight[i].unit_id);
        if (u) {
            u->state = GEN_FAULT;
            u->output_mw = 0;
            log_locked("%s start aborted -> FAULT", u->name);
        }
    }
    g_ninflight = 0;
    for (int i = 0; i < g_nunits; i++)
        if (g_units[i].state == GEN_STOPPING) {
            g_units[i].state = GEN_OFFLINE;
            g_units[i].output_mw = 0;
        }
    int may_restart = g_running && g_worker_restarts < MAX_RESTARTS &&
                      !(WIFEXITED(st) && WEXITSTATUS(st) == 127);
    if (may_restart)
        g_worker_restarts++;
    else if (g_running)
        log_locked("worker NOT restarted (limit reached or exec failed)");
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < freed; i++)
        sem_post(&g_start_slots);

    if (may_restart)
        spawn_worker();
}

/* ------------------------------------------------------------------ */
/* threads                                                             */
/* ------------------------------------------------------------------ */

/* parse one status line from the worker FIFO */
static void handle_worker_line(const char *line)
{
    int a, b;
    double mw;
    if (sscanf(line, "ONLINE %d %d %lf", &a, &b, &mw) == 3) {
        pthread_mutex_lock(&g_lock);
        gen_unit_t *u = unit_by_id(b);
        int was_inflight = 0;
        for (int i = 0; i < g_ninflight; i++)
            if (g_inflight[i].req_id == a)
                was_inflight = 1;
        if (u && was_inflight) {
            u->state = GEN_ONLINE;
            u->output_mw = mw < u->capacity_mw ? mw : u->capacity_mw;
            inflight_remove_unit(b);
            log_locked("%s ONLINE (+%.0f MW), request #%d done", u->name,
                       u->output_mw, a);
        }
        pthread_mutex_unlock(&g_lock);
        if (was_inflight)
            sem_post(&g_start_slots);   /* M5: release a start slot */
    } else if (sscanf(line, "OFFLINE %d", &b) == 1) {
        pthread_mutex_lock(&g_lock);
        gen_unit_t *u = unit_by_id(b);
        if (u && u->state == GEN_STOPPING) {
            u->state = GEN_OFFLINE;
            u->output_mw = 0;
            u->peak_dispatched = 0;
            log_locked("%s OFFLINE", u->name);
        }
        pthread_mutex_unlock(&g_lock);
    } else if (sscanf(line, "HELLO %d", &a) == 1) {
        LOG("worker pid %d connected to %s", a, GEN_STATUS_FIFO);
    } else if (sscanf(line, "RAMPING %d %d", &a, &b) == 2) {
        pthread_mutex_lock(&g_lock);
        gen_unit_t *u = unit_by_id(b);
        if (u)
            log_locked("worker ramping %s (request #%d)", u->name, a);
        pthread_mutex_unlock(&g_lock);
    } else if (sscanf(line, "BYE %d", &a) == 1) {
        LOG("worker pid %d said BYE", a);
    }
    /* HEARTBEAT lines are accepted silently */
}

static void *reader_thread(void *arg)
{
    (void)arg;
    char   buf[2048];
    size_t used = 0;
    while (g_running) {
        struct pollfd p = { .fd = g_status_fifo_r, .events = POLLIN };
        int r = poll(&p, 1, 200);
        if (r <= 0)
            continue;
        ssize_t n = read(g_status_fifo_r, buf + used, sizeof buf - used - 1);
        if (n > 0) {
            used += (size_t)n;
            buf[used] = '\0';
            char *start = buf, *nl;
            while ((nl = strchr(start, '\n'))) {
                *nl = '\0';
                handle_worker_line(start);
                start = nl + 1;
            }
            used = strlen(start);
            memmove(buf, start, used);
            notify_raw();
        } else if (n == 0) {
            /* every writer closed (worker died): reopen so poll() stops
             * reporting POLLHUP and the respawned worker can connect */
            close(g_status_fifo_r);
            g_status_fifo_r = open(GEN_STATUS_FIFO, O_RDONLY | O_NONBLOCK |
                                                    O_CLOEXEC);
            used = 0;
            if (g_status_fifo_r < 0) {
                LOG("cannot reopen status FIFO: %s", strerror(errno));
                break;
            }
        }
    }
    return NULL;
}

static void *dispatch_thread(void *arg)
{
    (void)arg;
    while (g_running) {
        pthread_mutex_lock(&g_lock);
        while (g_qlen == 0 && g_running) {
            struct timespec dl = deadline_in(500);
            pthread_cond_timedwait(&g_queue_cv, &g_lock, &dl);
        }
        pthread_mutex_unlock(&g_lock);
        if (!g_running)
            break;

        /* M5: wait for a free start slot; time out so shutdown is seen */
        struct timespec dl = deadline_in(200);
        if (sem_timedwait(&g_start_slots, &dl) != 0)
            continue;

        pthread_mutex_lock(&g_lock);
        if (g_qlen == 0 || g_cmd_pipe_w < 0) {
            pthread_mutex_unlock(&g_lock);
            sem_post(&g_start_slots);
            ms_sleep(100);              /* worker restarting */
            continue;
        }

        /* M6: choose the next request with the selected algorithm */
        sched_job_t jobs[GEN_MAX_QUEUE];
        for (int i = 0; i < g_qlen; i++)
            jobs[i] = g_queue[i].job;
        int idx = sched_select(jobs, g_qlen, g_algo);
        gen_request_t req = g_queue[idx];
        queue_remove(idx);

        gen_unit_t *u = unit_by_id(req.unit_id);
        long wait = now_ms() - req.job.arrival_ms;
        g_live_wait_sum[g_algo] += (double)wait;
        g_live_wait_cnt[g_algo]++;
        u->state = GEN_STARTING;
        g_inflight[g_ninflight].req_id = req.req_id;
        g_inflight[g_ninflight].unit_id = req.unit_id;
        g_ninflight++;

        char cmd[96];
        int len = snprintf(cmd, sizeof cmd, "START %d %d %.1f %d\n", req.req_id,
                           u->id, u->capacity_mw, u->ramp_ms);
        if (write(g_cmd_pipe_w, cmd, (size_t)len) != len) {
            log_locked("pipe write failed (%s): %s -> FAULT", strerror(errno),
                       u->name);
            u->state = GEN_FAULT;
            inflight_remove_unit(u->id);
            pthread_mutex_unlock(&g_lock);
            sem_post(&g_start_slots);
            continue;
        }
        log_locked("%s: dispatch #%d %s (prio %d) after waiting %ld ms",
                   sched_algo_name(g_algo), req.req_id, u->name,
                   req.job.priority, wait);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* Smart Meters -> Generators:  "DEMAND <mw> [trend] [forecast]\n" */
static void read_meter_fifo(void)
{
    static char   buf[1024];
    static size_t used;
    if (g_meter_fifo_r < 0)
        return;
    for (;;) {
        ssize_t n = read(g_meter_fifo_r, buf + used, sizeof buf - used - 1);
        if (n <= 0)
            break;                      /* EAGAIN (no data) or no writer */
        used += (size_t)n;
        buf[used] = '\0';
        char *start = buf, *nl;
        while ((nl = strchr(start, '\n'))) {
            *nl = '\0';
            double mw;
            if (sscanf(start, "DEMAND %lf", &mw) == 1) {
                pthread_mutex_lock(&g_lock);
                if (!g_demand_seen)
                    log_locked("demand data from Smart Meters: %.0f MW", mw);
                g_demand_mw = mw;
                g_demand_seen = 1;
                pthread_mutex_unlock(&g_lock);
                notify_raw();
            }
            start = nl + 1;
        }
        used = strlen(start);
        memmove(buf, start, used);
        if (used >= sizeof buf - 1)
            used = 0;                   /* garbage line: drop it */
    }
}

/* Generators -> Distribution:
 *   "GEN <available_mw> <reserve_mw> <standby_mw> <online_units> <units>\n" */
static void publish_to_dist(void)
{
    if (g_dist_fifo_w < 0) {
        g_dist_fifo_w = open(GEN_TO_DIST_FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (g_dist_fifo_w < 0)          /* ENXIO: Umair's reader not open */
            return;
        LOG("Distribution module connected to %s", GEN_TO_DIST_FIFO);
    }
    gen_snapshot_t s;
    gen_get_snapshot(&s);
    int online = 0;
    for (int i = 0; i < s.nunits; i++)
        online += s.units[i].state == GEN_ONLINE;
    char line[128];
    int len = snprintf(line, sizeof line, "GEN %.1f %.1f %.1f %d %d\n",
                       s.online_mw, s.reserve_mw, s.standby_mw, online,
                       s.nunits);
    ssize_t w = write(g_dist_fifo_w, line, (size_t)len);
    pthread_mutex_lock(&g_lock);
    if (w < 0 && errno == EPIPE) {      /* reader went away */
        close(g_dist_fifo_w);
        g_dist_fifo_w = -1;
        g_dist_connected = 0;
        log_locked("Distribution module disconnected");
    } else {
        g_dist_connected = 1;           /* EAGAIN = full, just skip a tick */
    }
    pthread_mutex_unlock(&g_lock);
}

static void capacity_update(void)
{
    pthread_mutex_lock(&g_lock);
    g_capacity_updates++;
    int n = g_config_path[0] ? load_config_locked(g_config_path) : -1;
    if (n > 0)
        log_locked("SIGUSR1: capacity update #%d, reloaded %d units from %s",
                   g_capacity_updates, n, g_config_path);
    else
        log_locked("SIGUSR1: capacity update #%d, capacity re-read",
                   g_capacity_updates);
    pthread_mutex_unlock(&g_lock);
}

static void *monitor_thread(void *arg)
{
    (void)arg;
    long last_pub = -PUBLISH_EVERY_MS;
    while (g_running) {
        ms_sleep(200);
        if (sig_child_reaped) {
            sig_child_reaped = 0;
            handle_worker_exit();
        }
        int published_now = 0;
        if (sig_capacity_update) {
            sig_capacity_update = 0;
            capacity_update();
            publish_to_dist();          /* push new capacity immediately */
            published_now = 1;
        }
        read_meter_fifo();
        if (!published_now && now_ms() - last_pub >= PUBLISH_EVERY_MS) {
            publish_to_dist();
            last_pub = now_ms();
        }
    }
    sem_post(&g_monitor_exited);        /* detached: tell shutdown we're out */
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
        return 0;                       /* left over / created by peer */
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
        snprintf(g_worker_path, sizeof g_worker_path, "%.*s/generator_worker",
                 (int)(sizeof g_worker_path - 20), exe);
    } else {
        snprintf(g_worker_path, sizeof g_worker_path, "./generator_worker");
    }
}

int gen_init(const gen_config_t *cfg)
{
    if (g_initialized)
        return -1;
    g_t0 = mono_ms();
    gen_config_t def = { NULL, NULL, 1 };
    if (!cfg)
        cfg = &def;
    g_install_sigint = cfg->install_sigint;
    resolve_worker_path(cfg->worker_path);
    if (access(g_worker_path, X_OK) != 0) {
        fprintf(stderr, "generators: worker not executable: %s\n", g_worker_path);
        return -1;
    }

    load_default_units();
    g_config_path[0] = '\0';
    if (cfg->config_path) {
        snprintf(g_config_path, sizeof g_config_path, "%s", cfg->config_path);
        load_config_locked(g_config_path);
    }
    g_qlen = g_ninflight = 0;
    g_event_seq = 0;
    sig_capacity_update = sig_child_reaped = sig_shutdown = 0;

    if (pipe2(g_notify, O_NONBLOCK | O_CLOEXEC) < 0)
        return -1;
    sem_init(&g_start_slots, 0, GEN_START_SLOTS);
    sem_init(&g_monitor_exited, 0, 0);

    if (make_fifo(GEN_STATUS_FIFO, NULL) < 0 ||
        make_fifo(GEN_TO_DIST_FIFO, NULL) < 0 ||
        make_fifo(METER_TO_GEN_FIFO, &g_created_meter_fifo) < 0) {
        perror("generators: mkfifo");
        return -1;
    }
    /* open our read ends non-blocking BEFORE the worker opens its write
     * end, so neither side blocks forever in open() */
    g_status_fifo_r = open(GEN_STATUS_FIFO, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    g_meter_fifo_r  = open(METER_TO_GEN_FIFO, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_status_fifo_r < 0) {
        perror("generators: open status fifo");
        return -1;
    }

    install_handlers();
    g_running = 1;
    g_initialized = 1;
    LOG("Generators module started (pid %d), %d units, %d start slots",
        (int)getpid(), g_nunits, GEN_START_SLOTS);

    if (spawn_worker() < 0) {
        perror("generators: fork");
        gen_shutdown();
        return -1;
    }

    pthread_create(&g_th_reader, NULL, reader_thread, NULL);
    pthread_create(&g_th_dispatch, NULL, dispatch_thread, NULL);

    /* M4: non-default attribute -> monitor thread is DETACHED */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&g_th_monitor, &attr, monitor_thread, NULL);
    pthread_attr_destroy(&attr);
    return 0;
}

static void stop_worker(void)
{
    pthread_mutex_lock(&g_lock);
    int fd = g_cmd_pipe_w;
    g_cmd_pipe_w = -1;
    pid_t pid = g_worker_pid;
    pthread_mutex_unlock(&g_lock);

    if (fd >= 0) {
        ssize_t r = write(fd, "QUIT\n", 5);   /* ask nicely ...            */
        (void)r;
        close(fd);                            /* ... and EOF as backup     */
    }
    if (pid <= 0)
        return;

    int st;
    for (int i = 0; i < 40 && g_worker_pid == pid; i++) {   /* <= 2 s */
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD))
            return;                      /* reaped here or by SIGCHLD */
        ms_sleep(50);
    }
    if (g_worker_pid != pid)
        return;
    kill(pid, SIGTERM);
    ms_sleep(300);
    if (waitpid(pid, &st, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
    }
}

void gen_shutdown(void)
{
    if (!g_initialized)
        return;
    g_initialized = 0;

    LOG("shutdown: stopping threads");
    g_running = 0;
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_queue_cv);
    pthread_mutex_unlock(&g_lock);

    pthread_join(g_th_dispatch, NULL);
    struct timespec dl = deadline_in(3000);
    sem_timedwait(&g_monitor_exited, &dl);   /* detached monitor */

    stop_worker();                            /* waitpid: no zombie */
    pthread_join(g_th_reader, NULL);
    restore_handlers();

    if (g_status_fifo_r >= 0) close(g_status_fifo_r);
    if (g_dist_fifo_w   >= 0) close(g_dist_fifo_w);
    if (g_meter_fifo_r  >= 0) close(g_meter_fifo_r);
    g_status_fifo_r = g_dist_fifo_w = g_meter_fifo_r = -1;

    unlink(GEN_STATUS_FIFO);                  /* FIFOs removed on exit */
    unlink(GEN_TO_DIST_FIFO);
    if (g_created_meter_fifo)
        unlink(METER_TO_GEN_FIFO);

    sem_destroy(&g_start_slots);
    sem_destroy(&g_monitor_exited);
    LOG("shutdown complete: worker reaped, FIFOs removed");
    close(g_notify[0]);
    close(g_notify[1]);
    g_notify[0] = g_notify[1] = -1;
}

int gen_is_running(void)         { return g_initialized && g_running; }
int gen_shutdown_requested(void) { return sig_shutdown; }
int gen_notify_fd(void)          { return g_notify[0]; }

void gen_drain_notify(void)
{
    char b[256];
    while (g_notify[0] >= 0 && read(g_notify[0], b, sizeof b) > 0)
        ;
}

void gen_get_snapshot(gen_snapshot_t *s)
{
    pthread_mutex_lock(&g_lock);
    memcpy(s->units, g_units, sizeof g_units);
    s->nunits = g_nunits;
    s->total_capacity_mw = s->online_mw = s->standby_mw = 0;
    for (int i = 0; i < g_nunits; i++) {
        s->total_capacity_mw += g_units[i].capacity_mw;
        if (g_units[i].state == GEN_ONLINE)
            s->online_mw += g_units[i].output_mw;
        else if (g_units[i].state == GEN_OFFLINE || g_units[i].state == GEN_FAULT)
            s->standby_mw += g_units[i].capacity_mw;
    }
    s->demand_mw   = g_demand_mw;
    s->demand_seen = g_demand_seen;
    s->reserve_mw  = s->online_mw - (g_demand_seen ? g_demand_mw : 0.0);
    memcpy(s->queue, g_queue, (size_t)g_qlen * sizeof g_queue[0]);
    s->qlen = g_qlen;
    s->inflight = g_ninflight;
    s->algo = g_algo;
    s->worker_pid = g_worker_pid;
    s->worker_alive = g_worker_pid > 0;
    s->worker_restarts = g_worker_restarts;
    s->capacity_updates = g_capacity_updates;
    s->dist_connected = g_dist_connected;
    memcpy(s->live_wait_sum, g_live_wait_sum, sizeof g_live_wait_sum);
    memcpy(s->live_wait_cnt, g_live_wait_cnt, sizeof g_live_wait_cnt);
    s->shutdown_requested = sig_shutdown;
    s->peak_active = g_peak_active;
    memcpy(s->events, g_events, sizeof g_events);
    s->last_event_seq = g_event_seq;
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* operator actions                                                    */
/* ------------------------------------------------------------------ */
static int submit_start_locked(int unit_id, int priority, int peak)
{
    gen_unit_t *u = unit_by_id(unit_id);
    if (!u)
        return -1;
    if (u->state != GEN_OFFLINE && u->state != GEN_FAULT)
        return -2;                      /* already starting / online */
    if (queued_index_for_unit(unit_id) >= 0)
        return -3;                      /* already queued */
    if (g_qlen >= GEN_MAX_QUEUE)
        return -4;
    if (priority < SCHED_MIN_PRIO) priority = SCHED_MIN_PRIO;
    if (priority > SCHED_MAX_PRIO) priority = SCHED_MAX_PRIO;

    gen_request_t *r = &g_queue[g_qlen++];
    r->req_id = g_next_req++;
    r->unit_id = unit_id;
    r->job.id = r->req_id;
    r->job.priority = priority;
    r->job.arrival_ms = now_ms();
    r->job.burst_ms = u->ramp_ms;
    r->job.start_ms = r->job.finish_ms = -1;
    u->peak_dispatched = peak;
    log_locked("queued #%d: start %s (prio %d, ramp %d ms)%s", r->req_id,
               u->name, priority, u->ramp_ms, peak ? " [peak response]" : "");
    pthread_cond_signal(&g_queue_cv);
    return r->req_id;
}

int gen_submit_start(int unit_id, int priority)
{
    if (!gen_is_running())
        return -5;
    pthread_mutex_lock(&g_lock);
    int r = submit_start_locked(unit_id, priority, 0);
    pthread_mutex_unlock(&g_lock);
    return r;
}

static int stop_locked(gen_unit_t *u)
{
    int qi = queued_index_for_unit(u->id);
    if (qi >= 0) {                      /* not started yet: just cancel */
        log_locked("cancelled queued request #%d for %s", g_queue[qi].req_id,
                   u->name);
        queue_remove(qi);
        u->peak_dispatched = 0;
        return 0;
    }
    if (u->state != GEN_ONLINE)
        return -2;
    if (g_cmd_pipe_w < 0)
        return -6;
    char cmd[64];
    int len = snprintf(cmd, sizeof cmd, "STOP %d %d\n", u->id, STOP_RAMP_MS);
    if (write(g_cmd_pipe_w, cmd, (size_t)len) != len)
        return -6;
    u->state = GEN_STOPPING;
    log_locked("stopping %s", u->name);
    return 0;
}

int gen_submit_stop(int unit_id)
{
    if (!gen_is_running())
        return -5;
    pthread_mutex_lock(&g_lock);
    gen_unit_t *u = unit_by_id(unit_id);
    int r = u ? stop_locked(u) : -1;
    pthread_mutex_unlock(&g_lock);
    return r;
}

void gen_set_algorithm(sched_algo_t a)
{
    pthread_mutex_lock(&g_lock);
    if (g_algo != a)
        log_locked("scheduling algorithm -> %s", sched_algo_name(a));
    g_algo = a;
    pthread_mutex_unlock(&g_lock);
}

int gen_submit_random_burst(int n, unsigned seed)
{
    if (!gen_is_running())
        return 0;
    unsigned s = seed ? seed : (unsigned)mono_ms();
    int queued = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nunits && queued < n; i++) {
        s = s * 1103515245u + 12345u;
        int prio = SCHED_MIN_PRIO + (int)((s >> 16) % 5u);
        if (submit_start_locked(g_units[i].id, prio, 0) > 0)
            queued++;
    }
    pthread_mutex_unlock(&g_lock);
    return queued;
}

void gen_request_capacity_update(void)
{
    kill(getpid(), SIGUSR1);   /* same path as `kill -USR1 <pid>` */
}

/* ------------------------------------------------------------------ */
/* extra feature: generation-side response to shed / restore           */
/* ------------------------------------------------------------------ */
double gen_peak_response(double deficit_mw)
{
    if (!gen_is_running() || deficit_mw <= 0)
        return 0;
    pthread_mutex_lock(&g_lock);
    /* fastest-ramping standby units first, all as critical (prio 1) */
    int order[GEN_MAX_UNITS], n = 0;
    for (int i = 0; i < g_nunits; i++)
        if ((g_units[i].state == GEN_OFFLINE || g_units[i].state == GEN_FAULT) &&
            queued_index_for_unit(g_units[i].id) < 0)
            order[n++] = i;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && g_units[order[j]].ramp_ms <
                                     g_units[order[j - 1]].ramp_ms; j--) {
            int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }
    double covered = 0;
    for (int i = 0; i < n && covered < deficit_mw; i++)
        if (submit_start_locked(g_units[order[i]].id, SCHED_MIN_PRIO, 1) > 0)
            covered += g_units[order[i]].capacity_mw;
    g_peak_active = 1;
    log_locked("PEAK response: deficit %.0f MW, dispatched %.0f MW standby",
               deficit_mw, covered);
    pthread_mutex_unlock(&g_lock);
    return covered;
}

int gen_peak_release(void)
{
    if (!gen_is_running())
        return 0;
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nunits; i++)
        if (g_units[i].peak_dispatched && stop_locked(&g_units[i]) == 0)
            n++;
    g_peak_active = 0;
    log_locked("PEAK release: %d peak units returned to standby", n);
    pthread_mutex_unlock(&g_lock);
    return n;
}
