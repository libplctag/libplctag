#!/bin/bash
# Repeat the cells where HEAD and v2.7.2 differ most: 3 runs per version at each version's limit.  Delay 0.
D=docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release/max_load0
OUT=$D/repeat.txt; : > $OUT
B=build-release/bin_dist
MB='protocol=modbus-tcp&gateway=127.0.0.1:50210&path=1&name=hr10'
CP='protocol=ab-eip&gateway=127.0.0.1:44870&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]'
cell() { # proto period tags...
  local proto=$1 period=$2; shift 2
  for tags in "$@"; do for i in 1 2 3; do for v in a b; do
    [ $proto = modbus ] && tag=$MB || tag=$CP
    echo "$proto period=$period tags=$tags $v run$i: $(perf/$v/perf_benchmark --mode=auto --groups=1 --threads=1 --tags=$tags --duration=10 --auto-ms=$period --tag="$tag" 2>/dev/null | grep '^auto,' | awk -F, -v t=$tags -v p=$period '{e=t*(10000/p-1); printf "reads=%s of %d (%.0f%%) cpu=%s%% p99_ms=%.0f", $7,e,100*$7/e,$9,$16/1000}')" >> $OUT
  done; done; done
}
$B/modbus_server --listen=127.0.0.1:50210 --holding-registers=100 --debug=WARN >/dev/null 2>&1 & S=$!; sleep 1
cell modbus 100 4000 1900
cell modbus 1000 35200 12800
kill $S; sleep 1
$B/ab_server --plc=ControlLogix --port=44870 --path=1,0 --tag=TestBigArray:DINT[1000] >/dev/null 2>&1 & S=$!; sleep 1
cell cip 250 60800 35200
kill $S
echo DONE >> $OUT
