#!/usr/bin/env bash
# Group tests (Smart Power Grid Controller, B19)
#   G1  run all three modules and verify the three inter-module FIFO flows
#   G2  peak-demand response: exceed the threshold, then lower demand ->
#       low-priority feeders shed and restored in stages, critical never shed
#   G3  the response-control process uses a pair of unnamed pipes
#   G4  Ctrl+C (SIGINT) during operation shuts every module down cleanly
set -u
cd "$(dirname "$0")/.."
ROOT=..
TMP=$(mktemp -d)
PASS=0; FAIL=0
ok()  { echo "  PASS  $1"; PASS=$((PASS+1)); }
bad() { echo "  FAIL  $1"; FAIL=$((FAIL+1)); }
has() { if grep -q -- "$2" "$1"; then ok "$3"; else bad "$3 (missing: $2)"; fi; }
fifos_gone() {
  ls /tmp/grid_*.fifo >/dev/null 2>&1 && bad "$1: FIFOs left: $(ls /tmp/grid_*.fifo)" \
                                      || ok "$1: no FIFOs left"
}
procs_gone() {
  pgrep -f "generator_worker /tmp|feeder_worker [0-9]|meter_controller|build/(meter|billing)_worker|response_control" \
    >/dev/null && bad "$1: processes left" || ok "$1: no module processes left"
}
rm -f /tmp/grid_*.fifo

echo "G1  three modules as separate programs, three FIFO flows"
mkfifo "$TMP/g" "$TMP/d"
$ROOT/generators/bin/gen_cli < "$TMP/g" > "$TMP/gen.log" 2>&1 & GP=$!; exec 4> "$TMP/g"
$ROOT/distribution/bin/dist_cli < "$TMP/d" > "$TMP/dist.log" 2>&1 & DP=$!; exec 5> "$TMP/d"
sleep 0.5
$ROOT/smart_meters/build/meter_controller --continuous --interval-ms 300 < /dev/null > "$TMP/met.log" 2>&1 & MP=$!
echo "start 1 1" >&4; echo "start 4 2" >&4
sleep 4
echo status >&4; echo status >&5; sleep 0.5
has "$TMP/dist.log" "Generators feed connected" "Hamza -> Umair: generation reached Distribution"
has "$TMP/met.log"  "Distribution feed connected" "Umair -> Fahad: feeder status reached Smart Meters"
has "$TMP/gen.log"  "demand data from Smart Meters" "Fahad -> Hamza: demand reached Generators"
grep -q "supply 420 MW (from Generators)" "$TMP/dist.log" && ok "Distribution routes Hydro+Peaker 420 MW" \
                                                       || bad "Distribution supply not from Generators"
kill -INT $MP; wait $MP; kill -INT $DP; wait $DP; kill -INT $GP; wait $GP; exec 4>&- 5>&-
fifos_gone "G1"; procs_gone "G1"

echo "G2/G3  peak-demand response (whole system, grid_headless --scenario)"
./bin/grid_headless --scenario > "$TMP/scn.log" 2>&1 & HP=$!
sleep 9
RC=$(pgrep -P $HP -f response_control)
if [ -n "$RC" ] && [ "$(readlink /proc/$RC/fd/0 | cut -d: -f1)" = pipe ] && \
   [ "$(readlink /proc/$RC/fd/1 | cut -d: -f1)" = pipe ] && \
   [ "$(readlink /proc/$RC/fd/0)" != "$(readlink /proc/$RC/fd/1)" ]; then
  ok "response_control (pid $RC): stdin and stdout are two different pipes (full duplex)"
else
  bad "response_control pipes not found"
fi
wait $HP
has "$TMP/scn.log" "SHED feeder" "overload -> feeder shed"
has "$TMP/scn.log" "RESTORE feeder" "demand lowered -> feeder restored"
grep -E "SHED feeder (1|2)," "$TMP/scn.log" >/dev/null && bad "a critical feeder was shed" \
                                                        || ok "critical feeders (1, 2) never shed"
has "$TMP/scn.log" "standby" "generation-side response started standby units"
has "$TMP/scn.log" "status: Normal | shed: none" "back to normal at the end"
fifos_gone "G2"; procs_gone "G2"

echo "G4  Ctrl+C during the peak"
./bin/grid_headless --scenario > "$TMP/int.log" 2>&1 & HP=$!
sleep 14
kill -INT $HP
for i in $(seq 1 100); do kill -0 $HP 2>/dev/null || break; sleep 0.1; done
kill -0 $HP 2>/dev/null && { bad "did not exit after SIGINT"; kill -9 $HP; } || ok "exited after SIGINT"
has "$TMP/int.log" "SIGINT received: shutting down all modules" "SIGINT handled"
has "$TMP/int.log" "all modules stopped" "every module stopped"
fifos_gone "G4"; procs_gone "G4"
Z=$(ps -eo stat,cmd | grep -E "^Z" | grep -cE "worker|meter|response")
[ "$Z" -eq 0 ] && ok "no zombies" || bad "$Z zombies"

echo; echo "passed $PASS, failed $FAIL"
rm -rf "$TMP"
[ $FAIL -eq 0 ]
