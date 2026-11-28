#!/bin/bash
cd /home/kyle/Projects/libplctag
OUT=/home/kyle/Projects/libplctag/docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release
src/tests/scripts/perf_env.sh $OUT/ramp_cip python3 src/tests/scripts/run_tag_ramp.py --bin-dir=build-release/bin_dist --idle-s=10 > $OUT/ramp_cip/ramp.log 2>&1
for g in 1 8; do
  src/tests/scripts/perf_env.sh $OUT/ramp_modbus_g$g python3 src/tests/scripts/run_tag_ramp.py --protocol=modbus --groups=$g --bin-dir=build-release/bin_dist --idle-s=10 > $OUT/ramp_modbus_g$g/ramp.log 2>&1
done
for p in cip modbus; do
  src/tests/scripts/perf_env.sh $OUT/alloc_$p python3 src/tests/scripts/run_tag_ramp.py --protocol=$p --bin-dir=build-release-dyn/bin_dist --alloc-count=build-release-dyn/bin_dist/liballoc_count.so > $OUT/alloc_$p/ramp.log 2>&1
done
echo ALLDONE > $OUT/ramps.done
