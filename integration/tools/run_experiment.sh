#!/usr/bin/env bash
# Extra-feature experiment: unserved/curtailed load and overload duration
# vs demand level, with the automatic response disabled and enabled.
# Each point is a real run of the whole system (grid_headless): base
# generation 1150 MW online, 370 MW of fast standby units available.
set -u
cd "$(dirname "$0")/.."
OUT=results/peak_response.csv
SECONDS_PER_RUN=${SECONDS_PER_RUN:-20}
echo "scale,response,avg_demand_mw,overload_s,avg_unserved_mw,sheds,restores" > "$OUT"
for scale in 0.90 1.00 1.10 1.20 1.30 1.40; do
  for resp in off on; do
    line=$(./bin/grid_headless --scale $scale --response $resp --seconds $SECONDS_PER_RUN --warmup 3)
    echo "$line" | tee -a "$OUT"
  done
done
python3 tools/plot_peak_response.py "$OUT" results/peak_response.png
