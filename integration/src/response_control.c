/*
 * response_control.c - response-control process of the Peak-Demand Response
 * Smart Power Grid Controller (B19), group extra feature
 *
 * Started by the coordinator with fork + exec. Talks to it over a pair of
 * unnamed pipes:  stdin  <- STATE lines from the coordinator
 *                 stdout -> ACTION lines back to the coordinator
 * One ACTION line is written for every STATE line (request/response), so
 * the coordinator always knows which state a decision belongs to.
 *
 * Decision rules (staged, with hysteresis so it does not oscillate):
 *   overload  : demand + reserve > available
 *   SHED      : overload, an eligible feeder exists, >= 1.5 s since the
 *               last action. One feeder per stage.
 *   RESTORE   : no overload even after adding back the next shed feeder's
 *               load plus the recovery margin, >= 3 s since the last action.
 *   RELEASE   : nothing shed, and the peak units started for the overload
 *               are no longer needed (still no overload without them).
 *   HOLD      : otherwise (reason given).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#define SHED_GAP_MS    1500
#define RESTORE_GAP_MS 3000

int main(void)
{
    signal(SIGINT, SIG_IGN);           /* the coordinator decides when we stop */
    setvbuf(stdout, NULL, _IOLBF, 0);  /* one ACTION line per write */

    char line[256];
    long last_action_ms = -100000;
    while (fgets(line, sizeof line, stdin)) {          /* EOF -> exit */
        long t;
        double demand, avail, reserve, recovery, next_restore, peak_online;
        int enabled, shed, eligible;
        if (sscanf(line, "STATE %ld %lf %lf %lf %lf %d %d %d %lf %lf", &t,
                   &demand, &avail, &reserve, &recovery, &enabled, &shed,
                   &eligible, &next_restore, &peak_online) != 10) {
            if (strncmp(line, "QUIT", 4) == 0)
                break;
            printf("ACTION HOLD bad-state\n");
            continue;
        }

        int overload = demand + reserve > avail;
        long since = t - last_action_ms;

        if (!enabled) {
            printf("ACTION HOLD disabled\n");
        } else if (overload && eligible > 0) {
            if (since >= SHED_GAP_MS) {
                printf("ACTION SHED %.1f\n", demand + reserve - avail);
                last_action_ms = t;
            } else {
                printf("ACTION HOLD waiting-next-stage\n");
            }
        } else if (overload) {
            printf("ACTION HOLD no-eligible-feeder\n");
        } else if (shed > 0 &&
                   demand + next_restore + reserve + recovery <= avail) {
            if (since >= RESTORE_GAP_MS) {
                printf("ACTION RESTORE\n");
                last_action_ms = t;
            } else {
                printf("ACTION HOLD waiting-to-restore\n");
            }
        } else if (shed > 0) {
            printf("ACTION HOLD restore-would-overload\n");
        } else if (peak_online > 0 &&
                   demand + reserve + recovery <= avail - peak_online &&
                   since >= RESTORE_GAP_MS) {
            printf("ACTION RELEASE\n");
            last_action_ms = t;
        } else {
            printf("ACTION HOLD normal\n");
        }
    }
    return 0;
}
