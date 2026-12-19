/*
 * distribution.h - Smart Power Grid Controller, Module 2: Distribution Controller
 * Owner: Umair Aslam (242791)
 *
 * OS concepts covered by this module:
 *   M1  fork + exec of ONE feeder_worker PER FEEDER; the dispatcher reaps
 *       every child with waitpid (SIGCHLD handler + shutdown)
 *   M2  unnamed pipe per feeder (dispatcher -> feeder worker commands)
 *       named FIFO /tmp/grid_distribution.fifo (feeder workers -> module)
 *       inter-module: reads  /tmp/grid_gen_to_dist.fifo  (from Hamza)
 *                     writes /tmp/grid_dist_to_meter.fifo (to Fahad)
 *   M3  SIGUSR2 = feeder fault / isolation request (sigqueue value = feeder
 *       id), SIGCHLD = reap feeder workers, SIGINT = clean shutdown
 *   M4  feeder monitor thread (NON-DEFAULT STACK SIZE attribute) and
 *       route/dispatch thread
 *   M5  semaphores limit queued feeder operations (bounded buffer:
 *       free-slot and pending-count semaphores); mutex protects feeder
 *       states and routing data
 *   M6  Round Robin vs SJF for feeder service requests
 */
#ifndef DISTRIBUTION_H
#define DISTRIBUTION_H

#include <sys/types.h>
#include "dist_sched.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DIST_MAX_FEEDERS   8
#define DIST_MAX_PENDING   16      /* semaphore: max queued feeder ops  */
#define DIST_EVENT_RING    64
#define DIST_EVENT_LEN     160
#define DIST_NAME_LEN      24
#define DIST_MONITOR_STACK (256 * 1024)   /* non-default thread stack */

#define DIST_STATUS_FIFO   "/tmp/grid_distribution.fifo"  /* workers -> module */
#define DIST_GEN_FIFO      "/tmp/grid_gen_to_dist.fifo"   /* Hamza  -> Umair   */
#define DIST_METER_FIFO    "/tmp/grid_dist_to_meter.fifo" /* Umair  -> Fahad   */

typedef enum {
    FDR_ENERGIZED = 0,   /* fully supplied                         */
    FDR_UNDERSUPPLIED,   /* gets less than its demand              */
    FDR_SHED,            /* disconnected by load shedding          */
    FDR_ISOLATED,        /* disconnected because of a fault        */
    FDR_COMM_LOST        /* worker / channel gone                  */
} feeder_state_t;

typedef enum {
    OP_SWITCH = 0, OP_TRANSFER, OP_INSPECT, OP_RESTORE, OP_MAINTENANCE, OP_COUNT
} feeder_op_t;

typedef struct {
    int            id;
    char           name[DIST_NAME_LEN];
    int            priority;      /* 1 = most important                 */
    int            critical;      /* never shed (hospital, water works)  */
    double         base_mw;
    double         demand_mw;     /* reported by the feeder worker       */
    double         alloc_mw;      /* supply routed to it                 */
    feeder_state_t state;
    int            breaker_closed;
    int            shed_order;    /* 0 = not shed, else stage number     */
    pid_t          worker_pid;
    int            restarts;
} feeder_t;

typedef struct {
    int          req_id;
    int          feeder_id;
    feeder_op_t  op;
    dsched_job_t job;             /* arrival, burst, first run, finish   */
    long         remaining_ms;
    unsigned long seq;            /* RR queue position                    */
} dist_request_t;

typedef struct {
    unsigned long seq;
    char          text[DIST_EVENT_LEN];
} dist_event_t;

typedef struct {
    feeder_t       feeders[DIST_MAX_FEEDERS];
    int            nfeeders;

    double         supply_mw;          /* what is being routed            */
    int            gen_connected;      /* live data from Generators?      */
    double         gen_available_mw, gen_reserve_mw;
    double         assumed_supply_mw;  /* used when there is no gen data  */
    double         total_demand_mw, total_alloc_mw, unserved_mw;
    int            meter_connected;    /* Fahad's reader is open          */

    dist_request_t queue[DIST_MAX_PENDING];
    int            qlen;
    int            free_slots;         /* semaphore value                 */
    int            busy_req;           /* request on the crew, 0 = idle   */
    int            busy_feeder;
    dsched_algo_t  algo;

    double         live_wait_sum[2], live_resp_sum[2];
    int            live_cnt[2];
    int            completed, failed, rejected;
    int            faults_handled;
    int            shed_stages;

    int            shutdown_requested;
    dist_event_t   events[DIST_EVENT_RING];
    unsigned long  last_event_seq;
} dist_snapshot_t;

typedef struct {
    const char *worker_path;     /* NULL = feeder_worker next to the exe  */
    int         install_sigint;  /* 1 = module installs a SIGINT handler  */
    double      assumed_supply_mw; /* 0 = default (900 MW)                */
} dist_config_t;

/* lifecycle */
int  dist_init(const dist_config_t *cfg);
void dist_shutdown(void);
int  dist_is_running(void);
int  dist_shutdown_requested(void);

/* GUI wake-up */
int  dist_notify_fd(void);
void dist_drain_notify(void);
void dist_get_snapshot(dist_snapshot_t *out);

/* operator actions */
int  dist_submit_op(int feeder_id, feeder_op_t op);   /* >0 req id, <0 error */
int  dist_submit_random_burst(int n, unsigned seed);  /* number queued       */
void dist_set_algorithm(dsched_algo_t algo);
int  dist_inject_fault(int feeder_id);   /* sigqueue(SIGUSR2, feeder id) */
int  dist_close_comm(int feeder_id);     /* test: close the pipe endpoint */
int  dist_reconnect(int feeder_id);      /* fork+exec a new worker        */
void dist_set_assumed_supply(double mw);

/* extra feature: staged shed / restore (Umair's part) */
int  dist_shed_stage(void);      /* feeder id shed, or -1 if none eligible   */
int  dist_restore_stage(void);   /* feeder id restored, or -1 if none shed   */

const char *dist_state_name(feeder_state_t s);
const char *dist_op_name(feeder_op_t op);
long        dist_op_burst_ms(feeder_op_t op);

#ifdef __cplusplus
}
#endif
#endif
