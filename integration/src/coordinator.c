/*
 * coordinator.c - central coordinator of the Peak-Demand Response
 * Smart Power Grid Controller (B19), group extra feature
 * (see coordinator.h for the protocol)
 *
 * Process  : response_control, fork + exec, reaped with waitpid
 * IPC      : a pair of unnamed pipes = full-duplex channel to that process
 * Thread   : one joinable coordinator thread (period 500 ms)
 * Sync     : c_lock (mutex) protects the snapshot/metrics read by the GUI;
 *            it is never held while calling into the Generators or
 *            Distribution modules (they have their own mutexes), so there
 *            is no lock-ordering deadlock between modules.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "coordinator.h"
#include "generators.h"
#include "distribution.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_RC_RESTARTS 5

static pthread_mutex_t c_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       c_thread;
static atomic_int      c_running;
static int             c_initialized;

static int   to_rc_w = -1, from_rc_r = -1;   /* our ends of the pipe pair */
static pid_t rc_pid = -1;
static char  rc_path[PATH_MAX];
static char  rc_buf[512];
static size_t rc_used;

static coord_snapshot_t S;    /* protected by c_lock */
static long t0_ms;

static long mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void ms_sleep(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR && c_running)
        ;
}

/* caller holds c_lock */
static void event_locked(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void event_locked(const char *fmt, ...)
{
    unsigned long seq = S.last_event_seq + 1;
    char *e = S.events[seq % COORD_EVENT_RING];
    long t = mono_ms() - t0_ms;
    int n = snprintf(e, COORD_EVENT_LEN, "[%5ld.%01ld] ", t / 1000, (t % 1000) / 100);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e + n, COORD_EVENT_LEN - (size_t)n, fmt, ap);
    va_end(ap);
    S.last_event_seq = seq;
}

#define EVENT(...) do { pthread_mutex_lock(&c_lock); event_locked(__VA_ARGS__); \
                        pthread_mutex_unlock(&c_lock); } while (0)

/* ------------------------------------------------------------------ */
/* response-control process and the full-duplex pipe pair              */
/* ------------------------------------------------------------------ */
static int spawn_rc(void)
{
    int to[2], from[2];
    if (pipe2(to, O_CLOEXEC) < 0)
        return -1;
    if (pipe2(from, O_CLOEXEC) < 0) {
        close(to[0]);
        close(to[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(to[0]); close(to[1]); close(from[0]); close(from[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(to[0], STDIN_FILENO);     /* coordinator -> response_control */
        dup2(from[1], STDOUT_FILENO);  /* response_control -> coordinator */
        execl(rc_path, "response_control", (char *)NULL);
        _exit(127);
    }
    close(to[0]);
    close(from[1]);
    to_rc_w = to[1];
    from_rc_r = from[0];
    rc_used = 0;
    rc_pid = pid;
    pthread_mutex_lock(&c_lock);
    S.rc_pid = pid;
    event_locked("fork+exec response_control pid %d (full-duplex pipe pair)", (int)pid);
    pthread_mutex_unlock(&c_lock);
    return 0;
}

/* close our pipe ends and reap the process (it exits on EOF) */
static void stop_rc(int quiet)
{
    if (to_rc_w >= 0) {
        ssize_t r = write(to_rc_w, "QUIT\n", 5);
        (void)r;
        close(to_rc_w);
        to_rc_w = -1;
    }
    if (from_rc_r >= 0) {
        close(from_rc_r);
        from_rc_r = -1;
    }
    if (rc_pid > 0) {
        int st = 0;
        for (int i = 0; i < 40; i++) {               /* <= 2 s */
            pid_t r = waitpid(rc_pid, &st, WNOHANG);
            if (r == rc_pid || (r < 0 && errno == ECHILD))
                break;
            if (i == 39) {
                kill(rc_pid, SIGKILL);
                waitpid(rc_pid, &st, 0);
            }
            ms_sleep(50);
        }
        if (!quiet)
            EVENT("response_control pid %d reaped", (int)rc_pid);
        rc_pid = -1;
    }
}

/* send one STATE line, read one ACTION line (bounded wait). 0 = ok */
static int exchange(const char *state, char *action, size_t len)
{
    size_t n = strlen(state);
    if (to_rc_w < 0 || write(to_rc_w, state, n) != (ssize_t)n)
        return -1;                                   /* EPIPE: process gone */
    long deadline = mono_ms() + 1000;
    for (;;) {
        char *nl = memchr(rc_buf, '\n', rc_used);
        if (nl) {
            size_t l = (size_t)(nl - rc_buf);
            if (l >= len)
                l = len - 1;
            memcpy(action, rc_buf, l);
            action[l] = '\0';
            rc_used -= (size_t)(nl - rc_buf) + 1;
            memmove(rc_buf, nl + 1, rc_used);
            return 0;
        }
        long left = deadline - mono_ms();
        if (left <= 0)
            return -1;
        struct pollfd p = { .fd = from_rc_r, .events = POLLIN };
        if (poll(&p, 1, (int)left) <= 0)
            continue;
        ssize_t r = read(from_rc_r, rc_buf + rc_used, sizeof rc_buf - rc_used - 1);
        if (r <= 0)
            return -1;                               /* EOF: process gone */
        rc_used += (size_t)r;
    }
}

/* ------------------------------------------------------------------ */
/* coordinator thread                                                  */
/* ------------------------------------------------------------------ */
static void *coordinator_thread(void *arg)
{
    (void)arg;
    gen_snapshot_t  *gs = malloc(sizeof *gs);     /* large: keep off stack */
    dist_snapshot_t *ds = malloc(sizeof *ds);

    while (c_running) {
        ms_sleep(COORD_PERIOD_MS);
        if (!c_running)
            break;
        gen_get_snapshot(gs);
        dist_get_snapshot(ds);

        /* demand: Smart Meters aggregate (Fahad -> Hamza FIFO). Fallback when
         * the meters pipeline is not running: Distribution's connected load. */
        double connected_dist = 0, curtailed = 0, next_restore = 0;
        int shed = 0, eligible = 0, last_order = 0;
        char list[256] = "";
        for (int i = 0; i < ds->nfeeders; i++) {
            const feeder_t *f = &ds->feeders[i];
            if (f->state == FDR_SHED || f->state == FDR_ISOLATED) {
                curtailed += f->demand_mw;
            } else if (f->state != FDR_COMM_LOST) {
                connected_dist += f->demand_mw;
            }
            if (f->state == FDR_SHED) {
                shed++;
                size_t l = strlen(list);
                snprintf(list + l, sizeof list - l, "%s%s (stage %d)", l ? ", " : "",
                         f->name, f->shed_order);
                if (f->shed_order > last_order) {
                    last_order = f->shed_order;
                    next_restore = f->demand_mw;
                }
            }
            if (!f->critical && (f->state == FDR_ENERGIZED || f->state == FDR_UNDERSUPPLIED))
                eligible++;
        }
        double demand = gs->demand_seen ? gs->demand_mw : connected_dist;
        double avail = gs->online_mw;
        double peak_online = 0;
        for (int i = 0; i < gs->nunits; i++)
            if (gs->units[i].state == GEN_ONLINE && gs->units[i].peak_dispatched)
                peak_online += gs->units[i].output_mw;

        pthread_mutex_lock(&c_lock);
        double reserve = S.reserve_mw, recovery = S.recovery_mw;
        int enabled = S.enabled;
        pthread_mutex_unlock(&c_lock);

        char state[256], action[128] = "ACTION HOLD no-reply";
        snprintf(state, sizeof state,
                 "STATE %ld %.1f %.1f %.1f %.1f %d %d %d %.1f %.1f\n",
                 mono_ms() - t0_ms, demand, avail, reserve, recovery, enabled,
                 shed, eligible, next_restore, peak_online);

        if (exchange(state, action, sizeof action) != 0 && c_running) {
            /* channel broken: reap, and restart the process */
            EVENT("response_control channel closed: restarting");
            stop_rc(0);
            pthread_mutex_lock(&c_lock);
            int may = S.rc_restarts < MAX_RC_RESTARTS;
            if (may)
                S.rc_restarts++;
            pthread_mutex_unlock(&c_lock);
            if (may)
                spawn_rc();
            continue;
        }

        /* carry out the decision (module locks only, not c_lock) */
        double deficit = 0;
        char done[96] = "";
        if (sscanf(action, "ACTION SHED %lf", &deficit) == 1) {
            int id = dist_shed_stage();
            double started = gen_peak_response(deficit);
            snprintf(done, sizeof done, "SHED feeder %d, deficit %.0f MW, +%.0f MW standby",
                     id, deficit, started);
        } else if (strcmp(action, "ACTION RESTORE") == 0) {
            int id = dist_restore_stage();
            snprintf(done, sizeof done, "RESTORE feeder %d", id);
        } else if (strcmp(action, "ACTION RELEASE") == 0) {
            int n = gen_peak_release();
            snprintf(done, sizeof done, "RELEASE %d peak unit(s)", n);
        }

        pthread_mutex_lock(&c_lock);
        S.demand_mw = demand;
        S.demand_seen = gs->demand_seen;
        S.available_mw = avail;
        S.peak_online_mw = peak_online;
        S.shed_threshold_mw = avail - reserve;
        S.shed_count = shed;
        S.eligible_count = eligible;
        snprintf(S.shed_list, sizeof S.shed_list, "%s", shed ? list : "none");
        int overload = demand > avail;
        if (!enabled)
            snprintf(S.status, sizeof S.status, "Response disabled%s",
                     overload ? " (OVERLOAD)" : "");
        else if (demand + reserve > avail)
            snprintf(S.status, sizeof S.status, "Overload: shedding in stages");
        else if (shed)
            snprintf(S.status, sizeof S.status, "Recovering: %d feeder(s) shed", shed);
        else
            snprintf(S.status, sizeof S.status, "Normal");
        if (done[0]) {
            snprintf(S.last_action, sizeof S.last_action, "%s", done);
            event_locked("%s", done);
            if (strncmp(done, "SHED", 4) == 0) S.sheds++;
            else if (strncmp(done, "RESTORE", 7) == 0) S.restores++;
            else S.releases++;
        }
        /* metrics (seconds and MW*s over the measurement window) */
        double dt = COORD_PERIOD_MS / 1000.0;
        double unserved = curtailed + (demand > avail ? demand - avail : 0);
        S.measured_s += dt;
        S.unserved_mw_s += unserved * dt;
        if (overload)
            S.overload_s += dt;
        if (S.nhistory == COORD_HISTORY) {
            memmove(S.history, S.history + 1, (COORD_HISTORY - 1) * sizeof S.history[0]);
            S.nhistory--;
        }
        S.history[S.nhistory].demand_mw = demand;
        S.history[S.nhistory].available_mw = avail;
        S.nhistory++;
        pthread_mutex_unlock(&c_lock);
    }
    free(gs);
    free(ds);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */
int coord_init(const char *path)
{
    if (c_initialized)
        return -1;
    t0_ms = mono_ms();
    if (path) {
        snprintf(rc_path, sizeof rc_path, "%s", path);
    } else {
        char exe[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n <= 0)
            return -1;
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash)
            *slash = '\0';
        snprintf(rc_path, sizeof rc_path, "%.*s/response_control",
                 (int)(sizeof rc_path - 20), exe);
    }
    if (access(rc_path, X_OK) != 0) {
        fprintf(stderr, "coordinator: not executable: %s\n", rc_path);
        return -1;
    }
    pthread_mutex_lock(&c_lock);
    memset(&S, 0, sizeof S);
    S.reserve_mw = 50;
    S.recovery_mw = 50;
    S.running = 1;
    snprintf(S.status, sizeof S.status, "Response disabled");
    snprintf(S.shed_list, sizeof S.shed_list, "none");
    pthread_mutex_unlock(&c_lock);

    /* a dead response_control must give EPIPE, not kill the application */
    signal(SIGPIPE, SIG_IGN);
    if (spawn_rc() < 0)
        return -1;
    c_running = 1;
    c_initialized = 1;
    pthread_create(&c_thread, NULL, coordinator_thread, NULL);
    return 0;
}

void coord_shutdown(void)
{
    if (!c_initialized)
        return;
    c_initialized = 0;
    c_running = 0;
    pthread_join(c_thread, NULL);
    stop_rc(0);
    pthread_mutex_lock(&c_lock);
    S.running = 0;
    event_locked("coordinator stopped");
    pthread_mutex_unlock(&c_lock);
}

void coord_set_enabled(int on)
{
    pthread_mutex_lock(&c_lock);
    if (S.enabled != !!on)
        event_locked("automatic response %s", on ? "ENABLED" : "disabled");
    S.enabled = !!on;
    pthread_mutex_unlock(&c_lock);
}

void coord_set_reserve(double mw)
{
    pthread_mutex_lock(&c_lock);
    S.reserve_mw = mw;
    pthread_mutex_unlock(&c_lock);
}

void coord_set_recovery(double mw)
{
    pthread_mutex_lock(&c_lock);
    S.recovery_mw = mw;
    pthread_mutex_unlock(&c_lock);
}

void coord_reset_metrics(void)
{
    pthread_mutex_lock(&c_lock);
    S.overload_s = S.unserved_mw_s = S.measured_s = 0;
    pthread_mutex_unlock(&c_lock);
}

void coord_get_snapshot(coord_snapshot_t *out)
{
    pthread_mutex_lock(&c_lock);
    *out = S;
    pthread_mutex_unlock(&c_lock);
}

double coord_unserved_now(void)
{
    coord_snapshot_t *s = malloc(sizeof *s);
    coord_get_snapshot(s);
    double v = s->measured_s > 0 ? s->unserved_mw_s / s->measured_s : 0;
    free(s);
    return v;
}
