#!/bin/bash
cd /home/kyle/Projects/libplctag
for r in 1 2 3; do
  src/tests/scripts/perf_env.sh docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0_after/cip250/env_$r python3 src/tests/scripts/run_max_load.py \
    --bench=perf/b/perf_benchmark --server-dir=build-release/bin_dist --protocol=cip \
    --periods=250 --start=25600 --max-tags=200000 --delay-ms=0 > docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0_after/cip250/head_$r.txt 2>&1
  echo "round $r done rc=$?" >> docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0_after/cip250/progress
done
echo ALL DONE >> docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0_after/cip250/progress
