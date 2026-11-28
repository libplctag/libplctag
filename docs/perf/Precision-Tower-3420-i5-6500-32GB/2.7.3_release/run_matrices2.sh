#!/bin/bash
cd /home/kyle/Projects/libplctag
OUT=/home/kyle/Projects/libplctag/docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release
while pgrep -f 'run_perf_compare.py.*scale-matrix=modbus' >/dev/null; do sleep 20; done
echo scale_modbus done $(date) >> $OUT/matrices.progress
CMP="python3 src/tests/scripts/run_perf_compare.py --a=perf/a/perf_benchmark --b=perf/b/perf_benchmark --server-dir=build-release/bin_dist"
run() { n=$1; shift; src/tests/scripts/perf_env.sh $OUT/$n $CMP "$@" --out=$OUT/$n/compare.csv --summary=$OUT/$n/summary.csv > $OUT/$n/run.log 2>&1; echo $n done $(date) >> $OUT/matrices.progress; }
run scale_logix --scale-matrix=logix --delay-ms=1 --rounds=3 --duration=5
run release_logix --release-matrix=logix --rounds=3
echo ALLDONE >> $OUT/matrices.progress
