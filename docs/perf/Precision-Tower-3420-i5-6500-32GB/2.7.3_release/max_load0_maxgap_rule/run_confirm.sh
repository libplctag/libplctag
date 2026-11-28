#!/bin/bash
# Repeat Modbus 100 ms, 800 tags, delay 0, three times per version.  Run from the repo root.
D=docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0
build-release/bin_dist/modbus_server --listen=127.0.0.1:50210 --holding-registers=100 --debug=WARN >/dev/null 2>&1 &
S=$!; sleep 1
for i in 1 2 3; do for v in a b; do
  echo "$v run $i: $(perf/$v/perf_benchmark --mode=auto --groups=1 --threads=1 --tags=800 --duration=10 --auto-ms=100 --tag='protocol=modbus-tcp&gateway=127.0.0.1:50210&path=1&name=hr10' 2>/dev/null | grep '^auto,' | awk -F, '{printf "ops=%s cpu=%s%% max_gap_ms=%.0f p99_ms=%.0f", $7,$9,$17/1000,$16/1000}')"
done; done > $D/confirm_modbus_800.txt
kill $S
echo DONE >> $D/confirm_modbus_800.txt
