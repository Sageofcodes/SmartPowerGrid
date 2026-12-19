#!/usr/bin/env bash
# Automated tests for the Smart Meters & Billing module (Fahad, 242836)
#   F1  many readings for many meters: none lost or duplicated, totals consistent
#       (200,000 records straight into billing_worker, and a continuous run)  [spec test 1]
#   F2  meter_worker killed during collection, then SIGINT during billing:
#       worker reaped, billing exits safely, no deadlock, FIFOs removed       [spec test 2]
#   F3  threads: detached reporter runs and prints the customer summary
#   F4  inter-module FIFOs: Distribution -> meters, meters -> Generators
set -u
cd "$(dirname "$0")/.."
B=./build
TMP=$(mktemp -d)
PASS=0; FAIL=0
ok()  { echo "  PASS  $1"; PASS=$((PASS+1)); }
bad() { echo "  FAIL  $1"; FAIL=$((FAIL+1)); }
has() { if grep -q -- "$2" "$1"; then ok "$3"; else bad "$3 (missing: $2)"; fi; }
gone(){ ls /tmp/grid_meters.fifo /tmp/grid_meter_to_gen.fifo /tmp/grid_dist_to_meter.fifo >/dev/null 2>&1 \
          && bad "$1: FIFOs left behind" || ok "$1: all FIFOs removed"; }
rm -f /tmp/grid_meters.fifo /tmp/grid_meter_to_gen.fifo /tmp/grid_dist_to_meter.fifo

echo "F1  readings not lost or duplicated"
awk 'BEGIN{srand(1); t=0; for(i=0;i<200000;i++){k=int(rand()*5000)/100+1; r=(i%4==0)?0.12:(i%4==1)?0.15:(i%4==2)?0.18:0.20;
      printf "%d,%.2f,%.2f\n", 1000+i%500, k, r > "'$TMP'/rec"; t+=sprintf("%.2f",k)*r}; printf "%.2f\n", t > "'$TMP'/expect"}'
mkfifo /tmp/grid_meters.fifo
$B/billing_worker > "$TMP/bill" 2>&1 & BW=$!
cat "$TMP/rec" > /tmp/grid_meters.fifo; wait $BW; rm -f /tmp/grid_meters.fifo
N=$(grep -c '^\[billing_worker\] Meter ' "$TMP/bill")
[ "$N" -eq 200000 ] && ok "200000 records in, $N invoices out" || bad "invoices: $N"
has "$TMP/bill" "Processed 200000 records | Total Billing Amount: \$$(cat $TMP/expect)" "billed total matches expected \$$(cat $TMP/expect)"
SUMR=$(grep '\[Customer\]' "$TMP/bill" | awk '{s+=$7} END{print s}')
[ "$SUMR" = "200000" ] && ok "per-customer readings add up to 200000 (500 customers)" || bad "customer readings sum $SUMR"

$B/meter_controller --continuous --interval-ms 100 < /dev/null > "$TMP/cont" 2>&1 & P=$!
sleep 3; kill -INT $P; wait $P; RC=$?
SENT=$(sed -n 's/.*stopping after \([0-9]*\) readings.*/\1/p' "$TMP/cont")
GOT=$(sed -n 's/.*Processed \([0-9]*\) records.*/\1/p' "$TMP/cont")
[ -n "$SENT" ] && [ "$SENT" = "$GOT" ] && ok "continuous run: sent $SENT readings, billed $GOT" \
                                      || bad "continuous run: sent '$SENT' billed '$GOT'"
[ $RC -eq 0 ] && ok "continuous run ended cleanly on SIGINT" || bad "exit status $RC"
gone "continuous run"

echo "F2  meter_worker killed during collection, SIGINT during billing"
$B/meter_controller --continuous --interval-ms 100 < /dev/null > "$TMP/kill" 2>&1 & P=$!
sleep 1; MW=$(pgrep -P $P -f meter_worker); kill -9 "$MW"
for i in $(seq 1 50); do kill -0 $P 2>/dev/null || break; sleep 0.1; done
kill -0 $P 2>/dev/null && { bad "controller hung after worker died"; kill -9 $P; } || ok "controller noticed and finished (no deadlock)"
wait $P 2>/dev/null
has "$TMP/kill" "Child meter_worker (pid=$MW) terminated by signal 9" "killed meter_worker reaped"
has "$TMP/kill" "Child billing_worker (pid=[0-9]*) exited with status 0" "billing_worker exited safely"
pgrep -f "build/(meter|billing)_worker" >/dev/null && bad "children left running" || ok "no children left"
gone "worker killed"

$B/meter_controller --continuous --interval-ms 50 < /dev/null > "$TMP/sigint" 2>&1 & P=$!
sleep 1.5; kill -INT $P
for i in $(seq 1 50); do kill -0 $P 2>/dev/null || break; sleep 0.1; done
kill -0 $P 2>/dev/null && { bad "SIGINT shutdown hung"; kill -9 $P; } || ok "SIGINT during billing: exited"
wait $P 2>/dev/null
has "$TMP/sigint" "Graceful shutdown completed" "graceful shutdown"
gone "SIGINT"

echo "F3  threads"
has "$TMP/cont" "\[billing_worker\] \[Totals\] records=" "detached reporter printed running totals"
has "$TMP/cont" "\[Final customer summary\]" "final per-customer summary printed"

echo "F4  inter-module FIFOs"
mkfifo "$TMP/ctl"
$B/meter_controller --continuous --interval-ms 200 < "$TMP/ctl" > "$TMP/link" 2>&1 & P=$!
exec 3> "$TMP/ctl"; sleep 0.4
timeout 1.5 cat /tmp/grid_meter_to_gen.fifo > "$TMP/gen" &
for i in 1 2 3 4; do printf 'FEEDER 5 SHED 300 0 5 0\n'; sleep 0.2; done > /tmp/grid_dist_to_meter.fifo
sleep 0.6; kill -INT $P; wait $P; exec 3>&-
grep -q '^DEMAND [0-9.]* ' "$TMP/gen" && ok "Generators FIFO received: $(head -1 $TMP/gen)" || bad "no DEMAND lines"
has "$TMP/link" "Distribution feed connected" "Distribution feed read"
grep -q "feeders=ENERGIZED,ENERGIZED,ENERGIZED,ENERGIZED,SHED" "$TMP/link" && \
  grep "feeders=.*SHED" "$TMP/link" | grep -q "curtailed=[1-9]" && ok "shed feeder's meters counted as curtailed" || bad "shed feeder not applied"
gone "integration"

echo; echo "passed $PASS, failed $FAIL"
rm -rf "$TMP"
[ $FAIL -eq 0 ]
