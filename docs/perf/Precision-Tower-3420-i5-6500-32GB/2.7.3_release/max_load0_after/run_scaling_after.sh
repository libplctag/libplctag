#!/bin/bash
# Create/prime time against tag count, Modbus 1000 ms, delay 0, fresh server per run, stderr kept.  Run from the repo root.
D=docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0_after/scaling
mkdir -p $D; : > $D/summary.txt
TAG='protocol=modbus-tcp&gateway=127.0.0.1:50210&path=1&name=hr10'
for n in 6400 12800 19200 25600 38400; do for v in b; do
  build-release/bin_dist/modbus_server --listen=127.0.0.1:50210 --holding-registers=100 --debug=WARN >/dev/null 2>&1 & S=$!; sleep 1
  start=$SECONDS
  timeout -k 10 300 perf/$v/perf_benchmark --mode=auto --groups=1 --threads=1 --tags=$n --duration=10 --auto-ms=1000 --tag="$TAG" >$D/$v$n.out 2>$D/$v$n.err; rc=$?
  kill $S; wait $S 2>/dev/null
  echo "$v tags=$n rc=$rc total_s=$((SECONDS-start)) $(grep -o 'Create/prime: .*' $D/$v$n.err) reads=$(grep '^auto,' $D/$v$n.out | cut -d, -f7) unmatched=$(grep -c 'No tag matched' $D/$v$n.err)" >> $D/summary.txt
done; done
echo DONE >> $D/summary.txt
