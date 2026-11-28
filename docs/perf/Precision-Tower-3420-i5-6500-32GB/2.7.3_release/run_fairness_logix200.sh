#!/bin/bash
cd /home/kyle/Projects/libplctag
OUT=/home/kyle/Projects/libplctag/docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release
src/tests/scripts/perf_env.sh $OUT/fairness_logix200 python3 src/tests/scripts/run_perf_compare.py --a=perf/a/perf_benchmark --b=perf/b/perf_benchmark --server-dir=build-release/bin_dist --fairness-matrix --only=logix --fairness-tags=200 --delay-ms=1 --rounds=3 --out=$OUT/fairness_logix200/compare.csv --summary=$OUT/fairness_logix200/summary.csv > $OUT/fairness_logix200/run.log 2>&1
echo fairness_logix200 done $(date) >> $OUT/matrices.progress
