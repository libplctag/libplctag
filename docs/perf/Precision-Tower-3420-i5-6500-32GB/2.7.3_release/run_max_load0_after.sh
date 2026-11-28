#!/bin/bash
# Maximum sustainable load, v2.7.2 (a) then HEAD (b), Modbus then CIP.  Run from the repo root.
D=docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0_after
for proto in modbus; do
  for v in b a; do
    src/tests/scripts/perf_env.sh $D/env_${proto}_$v python3 src/tests/scripts/run_max_load.py \
      --bench=perf/$v/perf_benchmark --server-dir=build-release/bin_dist --protocol=$proto \
      --max-tags=200000 --delay-ms=0 > $D/${proto}_$v.txt 2>&1
    echo "$proto $v done rc=$?" >> $D/progress
  done
done
echo ALL DONE >> $D/progress
