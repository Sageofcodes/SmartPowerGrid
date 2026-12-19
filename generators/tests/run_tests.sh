#!/usr/bin/env bash
# Automated tests for the Generators module (Hamza, 242812)
# Covers the two specification test cases plus the integration FIFOs.
#   T1  start request -> fork/exec worker -> pipe/FIFO -> module status
#   T2  SIGUSR1 capacity update handler
#   T3  inter-module FIFOs: Smart Meters -> us, us -> Distribution
#   T4  worker killed unexpectedly -> SIGCHLD reaps it, no zombie, respawn
#   T5  SIGINT -> threads stop, worker reaped, FIFOs removed
set -u
cd "$(dirname "$0")/.."
BIN=./bin
LOG=$(mktemp) ; DIST=$(mktemp)
PASS=0 ; FAIL=0
ok()   { echo "  PASS  $1"; PASS=$((PASS+1)); }
bad()  { echo "  FAIL  $1"; FAIL=$((FAIL+1)); }
check(){ if grep -q -- "$2" "$LOG"; then ok "$1"; else bad "$1 (missing: $2)"; fi; }

rm -f /tmp/grid_generators.fifo /tmp/grid_gen_to_dist.fifo /tmp/grid_meter_to_gen.fifo

# commands are fed slowly through stdin; signals are sent with kill
( sleep 1;   echo "start 4 1"; echo "start 1 3"
  sleep 2.5; echo "start 2 2"
  sleep 1;   echo "status"
  sleep 60 ) | $BIN/gen_cli > "$LOG" 2>&1 &
CLI=$!
sleep 0.5

echo "T1  start request through worker"
WORKER=$(pgrep -P $CLI -f generator_worker)
[ -n "$WORKER" ] && ok "generator_worker is a child of the module (pid $WORKER)" \
                 || bad "no worker child"
# T3 part 1: act as Umair's module, read what we publish
timeout 3 cat /tmp/grid_gen_to_dist.fifo > "$DIST" &
sleep 2.5
check "unnamed pipe carried START to worker"     "worker ramping Gas-Peaker"
check "FIFO carried ONLINE back to module"       "Gas-Peaker ONLINE (+120 MW)"
check "semaphore: second start ran concurrently" "dispatch #2 Hydro-1"

echo "T2  SIGUSR1"
kill -USR1 $CLI ; sleep 0.6
check "SIGUSR1 handler -> capacity update" "SIGUSR1: capacity update #1"

echo "T3  inter-module FIFOs"
echo "DEMAND 400 5 420" > /tmp/grid_meter_to_gen.fifo
sleep 0.6
check "demand received from Smart Meters FIFO" "demand data from Smart Meters: 400 MW"
wait $! 2>/dev/null
grep -q '^GEN ' "$DIST" && ok "Distribution FIFO received: $(tail -1 "$DIST")" \
                         || bad "nothing published to Distribution FIFO"

echo "T4  worker killed unexpectedly (Coal-1 is ramping up)"
sleep 0.2
kill -9 "$WORKER" ; sleep 1
check "SIGCHLD reaped the killed worker" "reaped worker pid $WORKER (killed by signal 9"
check "in-flight start marked FAULT"     "Coal-1 start aborted -> FAULT"
ZOMBIES=$(ps -o stat= --ppid $CLI | grep -c Z)
[ "$ZOMBIES" -eq 0 ] && ok "no zombie children" || bad "$ZOMBIES zombie(s)"
NEW=$(pgrep -P $CLI -f generator_worker)
[ -n "$NEW" ] && [ "$NEW" != "$WORKER" ] && ok "worker respawned (pid $NEW)" \
                                         || bad "worker not respawned"

echo "T5  SIGINT clean shutdown"
kill -INT $CLI
for i in $(seq 1 50); do kill -0 $CLI 2>/dev/null || break; sleep 0.1; done
kill -0 $CLI 2>/dev/null && { bad "module did not exit"; kill -9 $CLI; } \
                         || ok "module exited after SIGINT"
check "SIGINT handler ran"           "SIGINT received"
check "shutdown completed"           "shutdown complete: worker reaped, FIFOs removed"
pgrep -f "generator_worker /tmp/grid" >/dev/null && bad "worker still running" \
                                                 || ok "no worker left running"
ls /tmp/grid_generators.fifo /tmp/grid_gen_to_dist.fifo >/dev/null 2>&1 \
    && bad "FIFOs still exist" || ok "module FIFOs removed"
pkill -P $$ sleep 2>/dev/null

echo
echo "---- module log ----"; cat "$LOG"
echo "--------------------"
echo "passed $PASS, failed $FAIL"
rm -f "$LOG" "$DIST"
[ $FAIL -eq 0 ]
