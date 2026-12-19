#!/usr/bin/env bash
# Automated tests for the Distribution Controller module (Umair Aslam, 242791)
#   T0  one fork+exec'd worker per feeder, monitor thread stack size
#   T1  multiple feeder requests under Round Robin and SJF: all processed,
#       waiting times measured                                (spec test 1)
#   T2  feeder fault via SIGUSR2, then close the feeder communication
#       endpoint: detected, worker reaped, no zombie, no hang (spec test 2)
#   T3  worker killed in the middle of an operation: request fails, no hang
#   T4  inter-module FIFOs: Generators -> us, us -> Smart Meters
#   T5  SIGINT: threads stop, every worker reaped, FIFOs removed
set -u
cd "$(dirname "$0")/.."
BIN=./bin
TMP=$(mktemp -d); LOG=$TMP/log; METER=$TMP/meter; CTL=$TMP/ctl
PASS=0; FAIL=0
ok()   { echo "  PASS  $1"; PASS=$((PASS+1)); }
bad()  { echo "  FAIL  $1"; FAIL=$((FAIL+1)); }
check(){ if grep -q -- "$2" "$LOG"; then ok "$1"; else bad "$1 (missing: $2)"; fi; }
cmd()  { echo "$*" >&3; }

rm -f /tmp/grid_distribution.fifo /tmp/grid_gen_to_dist.fifo /tmp/grid_dist_to_meter.fifo
mkfifo "$CTL"
$BIN/dist_cli < "$CTL" > "$LOG" 2>&1 &
CLI=$!
exec 3> "$CTL"            # our end of the CLI's stdin
sleep 0.6

echo "T0  processes and threads"
N=$(pgrep -P $CLI -f feeder_worker | wc -l)
[ "$N" -eq 6 ] && ok "6 feeder_worker children (fork+exec, one per feeder)" \
               || bad "expected 6 workers, found $N"
check "monitor thread has non-default stack" "monitor thread stack size 256 KB"

echo "T1  Round Robin vs SJF on the live dispatcher"
cmd algo rr
for f in 3 4 5 6; do cmd op $f inspect; done
cmd op 4 switch
sleep 7
cmd algo sjf
cmd op 3 maint; cmd op 4 switch; cmd op 5 transfer; cmd op 6 switch
sleep 7.5
cmd status; sleep 0.3
check "RR serves 500 ms slices"            "Round Robin: #1 INSPECT on Residential-N, slice 500 ms (left 1500 ms)"
check "RR re-queues unfinished request"    "Round Robin: #1 INSPECT on Residential-N, slice 500 ms (left 1000 ms)"
check "RR: short SWITCH not stuck behind"  "done #5 SWITCH on Commercial"
check "SJF runs shortest job first"        "SJF: #7 SWITCH on Commercial, slice 400 ms (left 400 ms)"
check "SJF runs longest job last"          "SJF: #6 MAINTENANCE on Residential-N, slice 4000 ms"
DONE=$(grep -c "done #" "$LOG")
[ "$DONE" -eq 9 ] && ok "all 9 requests completed" || bad "completed $DONE of 9"
grep -q "live Round Robin avg wait" "$LOG" && grep -q "live SJF  *avg wait" "$LOG" \
    && ok "waiting times measured for both algorithms" || bad "no live statistics"

echo "T4  inter-module FIFOs"
timeout 3 cat /tmp/grid_dist_to_meter.fifo > "$METER" &
CAT=$!
for i in 1 2; do echo "GEN 700.0 -350.0 820.0 3 6"; sleep 1; done > /tmp/grid_gen_to_dist.fifo
check "Generators feed received"        "Generators feed connected: 700 MW available"
wait $CAT 2>/dev/null
grep -q '^DIST 700.0 ' "$METER" && grep -q '^FEEDER 1 ' "$METER" \
    && ok "Smart Meters FIFO got: $(grep '^DIST' "$METER" | tail -1)" \
    || bad "nothing (or wrong supply) published to Smart Meters FIFO"
sleep 0.8
check "Generators writer closed -> detected" "Generators feed closed"

echo "T2  SIGUSR2 fault, then close the feeder communication endpoint"
kill -USR2 $CLI; sleep 0.6
check "kill -USR2: busiest feeder isolated" "SIGUSR2: fault on .* -> breaker opened, feeder ISOLATED"
check "RESTORE operation queued"           "RESTORE on"
cmd fault 2; sleep 0.6                       # sigqueue() with feeder id 2
check "sigqueue value picked feeder 2"     "SIGUSR2: fault on Water-Works"
W5=$(pgrep -P $CLI -f "feeder_worker 5 ")
cmd closecomm 5; sleep 0.8
check "endpoint closed"                    "closed communication endpoint (pipe) of Industrial"
check "worker saw EOF, exited, reaped"     "SIGCHLD: reaped feeder_worker $W5 of Industrial (exit code 0)"
cmd op 5 inspect; sleep 0.3
check "request to closed feeder rejected"  "op rejected (-6)"
Z=$(ps -o stat= --ppid $CLI | grep -c Z)
[ "$Z" -eq 0 ] && ok "no zombie children" || bad "$Z zombie(s)"
cmd reconnect 5; sleep 0.6
check "feeder reconnected (new fork+exec)" "fork+exec feeder_worker for Industrial"

echo "T3  worker killed during an operation"
sleep 6                                      # let the RESTOREs finish
cmd algo sjf; cmd op 4 maint; sleep 0.5
W4=$(pgrep -P $CLI -f "feeder_worker 4 ")
kill -9 "$W4"; sleep 0.8
check "in-flight request failed cleanly"   "MAINTENANCE on Commercial FAILED: feeder channel closed"
check "killed worker reaped"               "reaped feeder_worker $W4 of Commercial (killed by signal 9)"
kill -0 $CLI && ok "module still responsive" || bad "module died"

echo "T5  SIGINT"
kill -INT $CLI
for i in $(seq 1 60); do kill -0 $CLI 2>/dev/null || break; sleep 0.1; done
kill -0 $CLI 2>/dev/null && { bad "module did not exit"; kill -9 $CLI; } || ok "module exited after SIGINT"
check "every worker reaped"  "shutdown complete: 5 workers reaped (0 forced), FIFOs removed"
pgrep -f "feeder_worker [0-9]" >/dev/null && bad "workers still running" || ok "no worker left running"
ls /tmp/grid_distribution.fifo /tmp/grid_dist_to_meter.fifo >/dev/null 2>&1 \
    && bad "FIFOs still exist" || ok "module FIFOs removed"
exec 3>&-

echo; echo "---- module log ----"; cat "$LOG"; echo "--------------------"
echo "passed $PASS, failed $FAIL"
rm -rf "$TMP"
[ $FAIL -eq 0 ]
