/*
 * generators.h - Smart Power Grid Controller, Module 1: Generators
 * Owner: Hamza (242812)
 *
 * Public C API of the Generators module. The Qt tab (gui/) and the
 * command-line driver (src/gen_cli.c) both use only this header.
 *
 * OS concepts covered by this module:
 *   M1  fork + exec of generator_worker, reaped with waitpid
 *   M2  unnamed pipe (module -> worker commands)
 *       named FIFO   /tmp/grid_generators.fifo (worker -> module status)
 *       inter-module FIFOs /tmp/grid_gen_to_dist.fifo (out) and
 *       /tmp/grid_meter_to_gen.fifo (in)
 *   M3  SIGUSR1 (capacity update), SIGCHLD (reap worker), SIGINT (shutdown)
 *   M4  monitor thread (DETACHED attribute), dispatch thread, FIFO reader
 *   M5  semaphore = concurrent generator-start slots,
 *       mutex     = generator status, request queue and reserve data
 *   M6  FCFS vs non-preemptive Priority for generator start requests
 */
#ifndef GENERATORS_H
#define GENERATORS_H

#include <sys/types.h>
#include "scheduling.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GEN_MAX_UNITS      8
#define GEN_MAX_QUEUE      256
#define GEN_START_SLOTS    2      /* semaphore initial value               */
#define GEN_EVENT_RING     64
#define GEN_EVENT_LEN      160
#define GEN_NAME_LEN       24

/* FIFO paths agreed in the project specification */
#define GEN_STATUS_FIFO    "/tmp/grid_generators.fifo"    /* worker  -> module */
#define GEN_TO_DIST_FIFO   "/tmp/grid_gen_to_dist.fifo"   /* Hamza   -> Umair  */
#define METER_TO_GEN_FIFO  "/tmp/grid_meter_to_gen.fifo"  /* Fahad   -> Hamza  */

typedef enum {
    GEN_OFFLINE = 0,
    GEN_STARTING,
    GEN_ONLINE,
    GEN_STOPPING,
    GEN_FAULT
} gen_state_t;

typedef struct {
    int         id;
    char        name[GEN_NAME_LEN];
    double      capacity_mw;
    double      output_mw;
    int         ramp_ms;          /* simulated start-up time = CPU burst  */
    gen_state_t state;
    int         peak_dispatched;  /* started by the peak-demand response  */
} gen_unit_t;

typedef struct {
    int        req_id;
    int        unit_id;
    sched_job_t job;              /* arrival, burst, priority, start, end */
} gen_request_t;

typedef struct {
    unsigned long seq;
    char          text[GEN_EVENT_LEN];
} gen_event_t;

/* Copy of the module state for the GUI / CLI (taken under the mutex). */
typedef struct {
    gen_unit_t    units[GEN_MAX_UNITS];
    int           nunits;

    double        total_capacity_mw;
    double        online_mw;          /* available generation             */
    double        reserve_mw;         /* online - demand (spinning)       */
    double        standby_mw;         /* offline units that can start     */
    double        demand_mw;          /* from Smart Meters FIFO           */
    int           demand_seen;        /* 1 once Fahad's module has sent   */

    gen_request_t queue[GEN_MAX_QUEUE];
    int           qlen;
    int           inflight;           /* starts currently using a slot    */
    sched_algo_t  algo;

    pid_t         worker_pid;
    int           worker_alive;
    int           worker_restarts;
    int           capacity_updates;   /* SIGUSR1 count handled            */
    int           dist_connected;     /* Umair's module reading our FIFO  */

    /* live measurements from the real dispatcher (ms) */
    double        live_wait_sum[2];
    int           live_wait_cnt[2];

    int           shutdown_requested; /* SIGINT received                  */
    int           peak_active;

    gen_event_t   events[GEN_EVENT_RING];
    unsigned long last_event_seq;
} gen_snapshot_t;

typedef struct {
    const char *worker_path;   /* NULL = generator_worker next to the exe   */
    const char *config_path;   /* NULL = no unit file (built-in fleet)      */
    int         install_sigint;/* 1 = module installs its own SIGINT handler */
} gen_config_t;

/* lifecycle ------------------------------------------------------------ */
int  gen_init(const gen_config_t *cfg);   /* 0 on success, -1 on error     */
void gen_shutdown(void);                  /* idempotent, safe to call twice */
int  gen_is_running(void);
int  gen_shutdown_requested(void);        /* SIGINT seen                    */

/* GUI wake-up: readable whenever state changes. Drain it, then snapshot. */
int  gen_notify_fd(void);
void gen_drain_notify(void);
void gen_get_snapshot(gen_snapshot_t *out);

/* operator actions ----------------------------------------------------- */
int  gen_submit_start(int unit_id, int priority);  /* >0 req id, <0 error  */
int  gen_submit_stop(int unit_id);                  /* 0 ok, <0 error       */
void gen_set_algorithm(sched_algo_t algo);
int  gen_submit_random_burst(int n, unsigned seed); /* queue n requests     */
void gen_request_capacity_update(void);             /* raise(SIGUSR1)       */

/* extra feature: generation-side peak-demand response ------------------ */
double gen_peak_response(double deficit_mw);  /* MW of standby dispatched */
int    gen_peak_release(void);                /* units returned to standby */

const char *gen_state_name(gen_state_t s);

#ifdef __cplusplus
}
#endif
#endif /* GENERATORS_H */
