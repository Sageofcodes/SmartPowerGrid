/*
 * coordinator.h - Group extra feature: Automatic Peak-Demand Response
 * Smart Power Grid Controller (B19): Hamza 242812, Umair 242791, Fahad 242836
 *
 * The central coordinator runs inside the application (Qt or headless). It
 * fork+execs the response-control process and talks to it over a PAIR of
 * unnamed pipes (full duplex, the new IPC mechanism of the extra feature):
 *
 *      coordinator --- to_rc pipe   ---> response_control (stdin)
 *      coordinator <-- from_rc pipe ---- response_control (stdout)
 *
 * Every 500 ms the coordinator sends one STATE line built from the three
 * modules and reads back one ACTION line:
 *
 *   STATE <t_ms> <demand> <available> <reserve> <recovery> <enabled>
 *         <shed_count> <eligible> <next_restore_mw> <peak_online_mw>
 *   ACTION SHED <deficit_mw> | ACTION RESTORE | ACTION RELEASE
 *   ACTION HOLD <reason>
 *
 * Inputs:  demand    = Smart Meters aggregate (Fahad -> Hamza FIFO), read
 *                      from the Generators module
 *          available = online generation (Hamza)
 *          feeders   = states and shed stages (Umair)
 * Actions: SHED    -> dist_shed_stage()  (Umair, lowest priority first)
 *                     + gen_peak_response(deficit) (Hamza, start standby)
 *          RESTORE -> dist_restore_stage() (Umair, reverse order)
 *          RELEASE -> gen_peak_release()   (Hamza, peakers back to standby)
 * Critical feeders are never shed (Umair's dist_shed_stage skips them).
 */
#ifndef COORDINATOR_H
#define COORDINATOR_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COORD_EVENT_RING 64
#define COORD_EVENT_LEN  160
#define COORD_HISTORY    240      /* samples kept for the live chart (2 min) */
#define COORD_PERIOD_MS  500

typedef struct {
    double demand_mw;
    double available_mw;
} coord_sample_t;

typedef struct {
    int    running;
    int    enabled;
    double reserve_mw;            /* required spinning reserve            */
    double recovery_mw;           /* extra margin before restoring        */
    double shed_threshold_mw;     /* available - reserve                  */

    double demand_mw, available_mw, peak_online_mw;
    int    demand_seen;           /* Smart Meters data has arrived        */
    int    shed_count, eligible_count;
    char   shed_list[256];        /* e.g. "Industrial (stage 1), ..."     */
    char   last_action[96];
    char   status[96];            /* "Normal", "Overload: shedding", ...  */

    pid_t  rc_pid;
    int    rc_restarts;
    int    sheds, restores, releases;

    /* metrics since the response was last enabled or reset */
    double overload_s;            /* time with demand > available         */
    double unserved_mw_s;         /* integral of unserved+curtailed MW    */
    double measured_s;

    coord_sample_t history[COORD_HISTORY];
    int    nhistory;              /* oldest first                         */

    char   events[COORD_EVENT_RING][COORD_EVENT_LEN];
    unsigned long last_event_seq;
} coord_snapshot_t;

/* Start the coordinator thread and the response_control process.
 * rc_path: NULL = "response_control" next to the executable.
 * The Generators and Distribution modules must already be running. */
int  coord_init(const char *rc_path);
void coord_shutdown(void);                 /* idempotent */

void coord_set_enabled(int enabled);
void coord_set_reserve(double reserve_mw);
void coord_set_recovery(double recovery_mw);
void coord_reset_metrics(void);
void coord_get_snapshot(coord_snapshot_t *out);

/* unserved + curtailed load right now, in MW (used by the experiment) */
double coord_unserved_now(void);

#ifdef __cplusplus
}
#endif
#endif
