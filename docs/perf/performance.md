# libplctag performance

How libplctag performance and fairness are measured, and what each release is compared against.

## What is compared

- **Library versions, nothing else.** Each comparison is release N-1 (A) against the candidate
  (B). The servers, the machine, the benchmark source and the load are the same for both sides.
  - The current comparison is v2.7.2 (A) against the 2.7.3 release branch `ready_next_release_v2_7_3` (B).
  - Earlier releases (2.7.0, 2.7.1) build with the same benchmark and can be added as rows.
- **Three protocol paths**, all on local simulators:

  | Name | Server | What it exercises |
  |---|---|---|
  | ControlLogix | `ab_server --plc=ControlLogix` | CIP with request packing (many tags per packet). |
  | Micro800 | `ab_server --plc=Micro800` | CIP without packing (one tag per packet). |
  | Modbus | `modbus_server` | Modbus TCP, one register per request. |

  - ControlLogix / Micro800 is the packing gain.
  - Micro800 vs Modbus is the unpacked maximum of two protocols. It also compares two server
    designs (ab_server: one thread per session; modbus_server: one protothread loop), so a gap
    that grows with connections must be checked against server CPU before it is blamed on the
    library.
- **Two properties:**
  1. Throughput and cost: operations per second, client CPU per operation, latency.
  2. Fairness: every tag and every thread gets its share of the connection (see below).
- HEAD must beat v2.7.2 on all three client measures: higher `ops_per_sec`, lower
  `cpu_us_per_op` and lower `peak_rss_kb`. A cell that loses on any one of them is a regression,
  even when it wins on the other two.

## Where to measure

Only the Linux machine gives release numbers.

| Platform | Use | Why not for measurements |
|---|---|---|
| Linux, Precision Tower 3420 | All release numbers | Four identical cores, deep idle blocked. |
| MacBook Air M1 | Functional checks: does the test run, are the logs right | Performance and efficiency cores differ in speed, so a thread's speed depends on which core it lands on. macOS cannot pin threads or block deep idle. |
| CI (GitHub Actions) | Correctness tests, including `test_fairness` | Shared, overcommitted hosts: a process can lose its CPU for long stretches, so timing and CPU time are not repeatable. |

- A test that runs in CI must not depend on timing or CPU time. `test_fairness` qualifies: it counts
  reads per tag within one connection (every tag within 1 of the median), not rates.
- The throughput, CPU per op and fairness matrices run by hand on the Linux machine before a release.

## Test setup

### Machine

- **Release numbers:** Linux, Dell Precision Tower 3420 (i5-6500, 4 cores, 32 GB, Debian), with
  deep idle blocked.
- **Functional checks only:** MacBook Air M1 (MacBookAir10,1), 4 performance + 4 efficiency cores,
  16 GB, macOS. It has no fan and throttles under sustained load, and macOS cannot block deep idle.
- Client and server run on the same machine. Results are relative (A vs B on the same day), not
  absolute capacity figures.
- Conditions are enforced by `src/tests/scripts/perf_env.sh <out_dir> <command...>`:
  - On macOS it refuses to start on battery, in Low Power Mode, or under a thermal warning.
  - It sets `ulimit -n 1024`.
  - It writes `<out_dir>/perf_env.txt`: command, commit, host info, Wi-Fi state, and thermal state
    before and after the run.
- Runs are started under `caffeinate -i` so the machine does not sleep.
- Linux: every run needs deep CPU idle states blocked. `perf_env.sh` refuses to start otherwise,
  and records `deep_idle_before` and `deep_idle_after` in `perf_env.txt`. A wake from deep idle
  costs 50-200 µs, which favors a client that spins over one that blocks. To block them for 24 h
  (needs root):

  ```sh
  sudo sh -c 'exec 3>/dev/cpu_dma_latency; printf "\0\0\0\0" >&3; exec sleep 86400' &
  ```

  The block ends when that `sleep` exits or is killed. The check counts entries into idle states
  with an exit latency over 10 µs for 1 s; there must be none. macOS gives no such control.
- macOS has no thread affinity API. Above 4 busy threads, efficiency cores join and per-thread
  speed differs by core type. Thread fairness thresholds must allow for that.

### Builds

- Every library version is a **Release** build of `plctag_dyn` with no sanitizers. A Debug or ASan
  build is never compared.
- `src/tests/perf_benchmark/perf_benchmark.c` uses only the public API (`REQUIRED_VERSION 2.6.0`),
  so the same source is compiled against each version's `libplctag.h` and library:

  ```sh
  cc -O2 -Wall -I src -I src/tests/utils -I <version>/bin_dist \
      src/tests/perf_benchmark/perf_benchmark.c src/tests/utils/compat_utils.c src/tests/utils/stats.c \
      -L<version>/bin_dist -lplctag -Wl,-rpath,<version>/bin_dist -lm -lpthread -o <version>/perf_benchmark
  ```

- Servers (`ab_server`, `modbus_server`) always come from HEAD, and their commit is recorded.

### Server delay

- Every server answers after a 1 ms delay (`--delay-ms=1`), so the network round trip looks like a
  PLC's rather than a loopback's. Measured on the M1, 1 ms requested gives about 1.26 ms applied.
- The server measures each sleep and logs the mean on exit. `run_perf_compare.py` writes it into
  the CSV as a `# server delay` line.
- Each connection reads its own server array (`perfTag1`, `perfTag2`, ...), so ab_server's
  per-tag mutex cannot cause contention or unfairness between connections.
- Check server CPU in every run. `modbus_server` runs on one core and is the first server ceiling.

## Methodology

### One run

`perf_benchmark` runs one configuration and prints one CSV line.

1. Create all tags with timeout 0, then wait for them together. The time is `create_ms`.
2. Prime: one read of each tag, so every tag has its size. The time is `prime_ms`.
3. Run the load for `--duration` seconds (10 s by default).
   - `--mode=sync`: each thread calls `plc_tag_read` with a timeout, one tag after another.
   - `--mode=async`: each thread starts an operation on each of its tags and polls
     `plc_tag_status` every `--poll-ms` (1 ms by default) for the ones that finished.
   - `--op=read` or `--op=write`, one DINT per tag.
4. Destroy the tags and report.

Load shape:

- `--threads=T` application threads, each owning a separate slice of `--tags`.
- `--groups=C` connections (`connection_group_id`). Each connection has its own client I/O thread.
- `--group-by=tag` spreads tags round-robin over the connections, whatever thread owns them, so
  one thread can drive several connections. Monitoring software (HMI, SCADA) works this way,
  usually with 3-8 connections because PLCs have few connection resources.

### Comparing two versions

`src/tests/scripts/run_perf_compare.py --a=<A perf_benchmark> --b=<B perf_benchmark>`:

- Runs every configuration in **A B B A** order for `--rounds` rounds, so drift (thermal, other
  load) affects both sides equally.
- Starts a fresh server for each run and records server CPU.
- Per configuration, takes the **median** of each side and its min-max range.
- Verdict:
  - **same** if the medians differ by 5% or less, or the A and B ranges overlap.
  - Otherwise **better** or **WORSE**.
  - When the server uses more than 90% of a core, the run measures the server, so the verdict
    uses client CPU per operation instead of throughput.

### The matrix

`run_perf_compare.py --fairness-matrix --delay-ms=1` runs 252 configurations:

| Axis | Values |
|---|---|
| Protocol | ControlLogix (10000 tags, 10 s), Micro800 (1000 tags, 15 s), Modbus (1000 tags, 15 s) |
| Mode | sync, async |
| Operation | read, write |
| Threads T × connections C | 1, 2, 4, 8 threads × 1, 2, 3, 4, 8 connections, and 1 × 16 (21 cells) |

- The total tag count is fixed per protocol, and tags per thread is total / T.
- A cell runs T application threads plus C I/O threads. On 8 cores, cells where T + C > 8 also
  measure the OS scheduler.
- Micro800 and Modbus use 1000 tags: unpacked at 1 ms they do about 800 ops/s per connection, and
  10000 tags would need runs of minutes to hold enough fairness windows.
- At 3 rounds the full matrix takes about 8.5 h. `--only="<text>"` runs the configurations whose
  key contains the text, for example `--only="logix d1ms async"`.

Example (one side of the matrix, exact paths elided):

```sh
caffeinate -i src/tests/scripts/perf_env.sh out/ \
    python3 src/tests/scripts/run_perf_compare.py \
        --a=v2.7.2/perf_benchmark --b=head/perf_benchmark --server-dir=head/build/bin_dist \
        --fairness-matrix --delay-ms=1 --rounds=3 --out=out/compare.csv
```

### The release matrix

`run_perf_compare.py --release-matrix=logix` runs the configurations tracked for each release.
The server delay defaults to 0.3 ms, a fast PLC on a fast network.

| Axis | Values |
|---|---|
| Connections | 1, 2, 3, 4, 5 |
| Threads | 1, 2, 4, ... up to 4 × the CPU count (1-16 on 4 CPUs, 1-32 on 8) |
| Tags | 1, 50, 100, 150, 200, 250 |
| Mode | sync, async (read) |

- Configurations with more threads or connections than tags are skipped: 252 on 4 CPUs.
- One ControlLogix packet holds about 180 of the harness's tags (`perfTagN[0]`). Tags spread
  round-robin over the connections, so only 200 and 250 tags on one connection need a second
  packet.
- Tracked: ops per tag per second, client CPU % and client peak memory. Server CPU % and memory
  are tracked only to catch a server regression.
- At 3 rounds it takes about 5 h on 4 CPUs.

`run_perf_compare.py --auto-matrix=logix` measures auto-sync reads: tags 1000, 2500, 5000 and
10000 × `auto_sync_read_ms` 1, 2, 5, 10, 20, 50 and 100 × 1 and 5 connections, 56
configurations, about 1.2 h at 3 rounds. Compare the achieved period (`p50_us`, the interval
between completions on a tag) with the requested one, and client CPU against both. The point
where the achieved period falls behind the requested one, or CPU climbs steeply, sets the
practical lower limit on the period.

`--summary=<dir>/summary.csv` writes the medians of every configuration and side (A, B), and
one matrix CSV per client metric: `summary_ops_per_tag_s.csv`, `summary_cpu_load_pct.csv` and
`summary_peak_rss_kb.csv`. Each row is a configuration without its connection count. The columns
are A at each connection count, B at each, then B ÷ A. With colour scales in a spreadsheet, each
is a heatmap of two axes at once. These files are the synopsis kept in `docs/perf/<host>/`.

## Running the release gate

The Phase 9 runs, on the Linux machine, in this order. Item numbers are from
`docs/release_2_7_3_must_do.md`. Paths are relative to the repo root. `$OUT` is
`docs/perf/Precision-Tower-3420-i5-6500-32GB/2.7.3_release`, and every result records HEAD's short
hash.

### Rules for a run

- Release builds only, no sanitizers. A Debug or ASan build is never measured.
- Block deep idle states (see Machine). Start every measured run under
  `src/tests/scripts/perf_env.sh <out_dir> <command...>`; it refuses to start otherwise, sets
  `ulimit -n 1024` and records the host, the commit and the idle state in `<out_dir>/perf_env.txt`.
- One measured run at a time. Run no builds and nothing else heavy meanwhile: client and server
  share the 4 cores.
- Never rebuild a build directory while a run is using it. Never run `cmake --build <dir> --target
  clean`: it deletes the test executables and a plain rebuild does not bring them back. To start
  over, delete the build directory.
- Long runs take hours. Run them under `nohup` or `tmux`.
- If a run shows a bug, a script error or a regression, report it with file:line and do not fix it
  as part of the run.

### Builds

`$V272` is a separate checkout of tag `v2.7.2` (`7712ed7f`), for example
`git worktree add ../v2.7.2 v2.7.2`.

```sh
# HEAD, Release: servers, test_many_tags, test_fairness, perf_benchmark source
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j4
cmake --build build-release -j4 --target ab_server modbus_server test_many_tags test_fairness perf_benchmark

# HEAD, Release, dynamic test binaries, only for allocation counting (item 13).
# Release links the tests -static on Linux, and LD_PRELOAD does nothing on a static binary.
cmake -S . -B build-release-dyn -DCMAKE_BUILD_TYPE=Release -DUSE_VALGRIND=1
cmake --build build-release-dyn -j4 --target test_many_tags alloc_count ab_server modbus_server

# v2.7.2, Release
cmake -S $V272 -B $V272/build-release -DCMAKE_BUILD_TYPE=Release
cmake --build $V272/build-release -j4
```

Build one `perf_benchmark` per library from the **HEAD** source, both linked against the shared
library (`plctag_dyn`), so the library is the only difference between A and B:

```sh
mkdir -p perf/a perf/b
for side in "a:$V272/build-release/bin_dist" "b:build-release/bin_dist"; do
    out=${side%%:*}; lib=${side#*:}
    cc -O2 -Wall -I src -I src/tests/utils -I "$lib" \
        src/tests/perf_benchmark/perf_benchmark.c src/tests/utils/compat_utils.c src/tests/utils/stats.c \
        -L"$lib" -lplctag -Wl,-rpath,"$(realpath "$lib")" -lm -lpthread -o perf/$out/perf_benchmark
done
ldd perf/a/perf_benchmark | grep plctag   # must point at the v2.7.2 bin_dist
ldd perf/b/perf_benchmark | grep plctag   # must point at the HEAD bin_dist
```

The servers always come from HEAD: `--server-dir=build-release/bin_dist`. Check the scripts before
the long runs:

```sh
python3 src/tests/scripts/run_perf_compare.py --self-check
python3 src/tests/scripts/run_tag_ramp.py --self-check
python3 src/tests/scripts/run_max_load.py --self-check
```

### Tag ramps (items 7, 8, 13; part of 15)

About minutes each.

```sh
# CIP, 200 to 200000 tags, no server delay
src/tests/scripts/perf_env.sh $OUT/ramp_cip \
    python3 src/tests/scripts/run_tag_ramp.py --bin-dir=build-release/bin_dist --idle-s=10 \
    > $OUT/ramp_cip/ramp.log 2>&1

# Modbus, 50 to 50000 tags, with 1 and with 8 connections
for g in 1 8; do
  src/tests/scripts/perf_env.sh $OUT/ramp_modbus_g$g \
      python3 src/tests/scripts/run_tag_ramp.py --protocol=modbus --groups=$g \
      --bin-dir=build-release/bin_dist --idle-s=10 \
      > $OUT/ramp_modbus_g$g/ramp.log 2>&1
done

# Allocation counting, dynamic build
for p in cip modbus; do
  src/tests/scripts/perf_env.sh $OUT/alloc_$p \
      python3 src/tests/scripts/run_tag_ramp.py --protocol=$p --bin-dir=build-release-dyn/bin_dist \
      --alloc-count=build-release-dyn/bin_dist/liballoc_count.so \
      > $OUT/alloc_$p/ramp.log 2>&1
done
```

- Each run ends with a table; keep the tables in the result notes.
- The Modbus ramp stops when `modbus_server` reaches 95% of a core over a step's reads ("# server
  limit" line). Record whether it did, and at which step.
- The runner fails an allocation step that prints no counts ("alloc_count did not load"): the
  binary was static or sanitizer-built. Check which build directory was used. If
  `liballoc_count.so` is not in `bin_dist`, find it with
  `find build-release-dyn -name 'liballoc_count*'`.
- v2.7.2 allocation counts: build `test_many_tags` against v2.7.2's library the same way as
  `perf_benchmark`, add `-ldl`, put it in a directory with HEAD's `ab_server` and `modbus_server`,
  and pass that directory as `--bin-dir`.

### v2.7.2 vs HEAD matrices (items 10, 14, 15)

| Run | Covers | Approx. time (4 cores) |
|---|---|---|
| a. Modbus scale matrix | 10, 14 | 1.8 h |
| b. ControlLogix scale matrix | 10, 15 | 1.8 h |
| c. ControlLogix release matrix | 15 | 5 h |
| d. Fairness matrix, 5 rounds | 10, 14 | about 14 h |

```sh
CMP="python3 src/tests/scripts/run_perf_compare.py --a=perf/a/perf_benchmark --b=perf/b/perf_benchmark --server-dir=build-release/bin_dist"

# a.
src/tests/scripts/perf_env.sh $OUT/scale_modbus \
    $CMP --scale-matrix=modbus --delay-ms=1 --rounds=3 --duration=5 \
    --out=$OUT/scale_modbus/compare.csv --summary=$OUT/scale_modbus/summary.csv \
    > $OUT/scale_modbus/run.log 2>&1

# b.
src/tests/scripts/perf_env.sh $OUT/scale_logix \
    $CMP --scale-matrix=logix --delay-ms=1 --rounds=3 --duration=5 \
    --out=$OUT/scale_logix/compare.csv --summary=$OUT/scale_logix/summary.csv \
    > $OUT/scale_logix/run.log 2>&1

# c.
src/tests/scripts/perf_env.sh $OUT/release_logix \
    $CMP --release-matrix=logix --rounds=3 \
    --out=$OUT/release_logix/compare.csv --summary=$OUT/release_logix/summary.csv \
    > $OUT/release_logix/run.log 2>&1

# d.
src/tests/scripts/perf_env.sh $OUT/fairness \
    $CMP --fairness-matrix --delay-ms=1 --rounds=5 \
    --out=$OUT/fairness/compare.csv --summary=$OUT/fairness/summary.csv \
    > $OUT/fairness/run.log 2>&1
```

- A run can be re-judged without rerunning it:
  `run_perf_compare.py --from-csv=$OUT/<run>/compare.csv`.
- A cell is **WORSE** by the verdict rules in "Comparing two versions". List every WORSE cell with
  its key, both medians and both ranges.
- **Known effect, not a regression:** an async loss that comes with lower client CPU and a longer
  p95 is the 1 ms poll phase (±20% either way). Confirm such a cell with
  `--poll-ms=0 --only="<cell key>"` before calling it a regression.
- For fairness, report the worst `tag_cv`, `window_min_max` and `conn_window_min_max` of the HEAD
  side (B), for information. The gate is in Fairness.

### Maximum sustainable load

`run_max_load.py` finds the most auto-sync tags that all read on time at each period, for one
`perf_benchmark` (one per library version) against one server. Run it for A and for B with the
same `--delay-ms`, so the versions compare.

```sh
for proto in modbus cip; do
  for v in a b; do
    src/tests/scripts/perf_env.sh $OUT/max_load_${proto}_$v python3 src/tests/scripts/run_max_load.py \
      --bench=perf/$v/perf_benchmark --server-dir=build-release/bin_dist --protocol=$proto \
      --max-tags=200000 --delay-ms=0 > $OUT/max_load_${proto}_$v.txt 2>&1
  done
done
```

- A run is on time when all tags together make at least 90% of the reads a perfect tag would
  (`N * (duration / period - 1)`), the 99th percentile of the read intervals is at most twice the
  period, and there are no errors. N doubles from `--start` until a run is late, then the gap
  between the last good and the first late N halves until it is within 10%, so one step is about
  5 to 10%. Run-to-run spread can be 20%: repeat a cell before calling it a regression.
- `--delay-ms=1` (the default) measures the server delay: Modbus stops near 1000 reads/s.
  `--delay-ms=0` measures the client limit. Use 0 for the comparison.
- Periods default to 50, 100, 250 and 1000 ms (`--periods`). A cell that stops at `--max-tags` is
  a lower bound.

### Connection ramp on the L81 (item 6, optional)

Only if the machine can reach 10.206.1.40. It reads only, so it is safe on the shared PLC:

```sh
python3 src/tests/scripts/run_connection_ramp.py perf/b/perf_benchmark \
    --tag="protocol=ab-eip&gateway=10.206.1.40&path=1,4&plc=ControlLogix&name=TestBigArray[0]"
```

This is the tag string `run_hardware_tests.py` uses.

### Report

Write `$OUT/SUMMARY.md`: HEAD and v2.7.2 hashes, each run's `perf_env.txt` (`deep_idle_*` must say
blocked), pass, fail or not run per item with the numbers, every WORSE cell and failure, and
anything that looked wrong in the scripts. Then update the Status column in
`docs/release_2_7_3_must_do.md` and the Phase 9 table in `docs/release_2_7_3_plan.md`.

## Metrics

### Throughput and cost

| Column | Meaning |
|---|---|
| `ops_per_sec` | Finished operations per second, all threads. |
| `cpu_load_pct` | Client process CPU, 100 = one core. |
| `cpu_us_per_op` | Client CPU time per operation. This is the library's cost. |
| `p50_us` ... `max_us` | Operation latency, start to finish. |
| `create_ms`, `prime_ms` | Time to create all tags, and to read each once. |
| `rss_growth_kb` | Client memory growth during the run. |
| `peak_rss_kb` | Client peak memory at the end of the run. |
| `mutex_waits_per_op` | `pthread_mutex_lock()` calls per operation that had to block, measured window only. -1 without the shim. |
| `mutex_wait_us_per_op` | Total time blocked in those calls, all threads, per operation. -1 without the shim. |
| `server_cpu_pct` | Server CPU, from the harness. |
| `server_rss_kb` | Server memory after the run, from the harness. One server serves a whole protocol and delay, so this grows across runs. |

- With `--poll-ms=0` the async loop spins, and `cpu_us_per_op` measures the spin, not the library.
  All comparisons use `--poll-ms=1`.
- The summary prints client CPU (`cli%`), client and server memory (MB), and mutex wait (µs/op) for A and B
  next to the verdict. They do not change the verdict.
- Mutex wait needs `--mutex-shim=<build>/bin_dist/libmutex_wait_shim.so`. It works on Linux only, with
  perf_benchmark linked against `plctag_dyn`. The shim works with any library version, so v2.7.2 and HEAD
  are measured the same way. A lock that `trylock` gets at once is not counted. Spin locks, atomics and the
  relock inside `pthread_cond_wait()` are not seen.

### Fairness

Fairness has two parts.

1. **Tag fairness:** every tag on a connection gets the same number of finished operations.
   - `tag_cv` and `tag_std_dev`: the coefficient of variation (%) and standard deviation of
     whole-run finished operations across one connection's tags. The connection with the largest
     CV is reported.
   - With one thread, the rule is ±1 operation per tag, and `src/tests/test_fairness` enforces it
     in the simulator suite, and in CI (±2 under ASan and TSan). It counts from the start of the
     test, not from each tag's creation: tags are created one after another, and a tag created
     earlier would otherwise have more reads. Modbus tags with `auto_sync_read_ms` start at a
     random point in their period, so tags created together do not run in bunches.
   - With several threads, ±1 is not realistic. One connection's tags belong to threads moving at
     different speeds, and the absolute gap grows with the number of cycles. CV is relative, so it
     does not grow with throughput.
2. **Thread fairness:** threads doing the same work get about the same operations per unit of
   time.
   - Counted per 1 s bucket, per thread and per tag, so a thread that starves for a while and then
     catches up still shows.
   - `window_s`: the window length, 4 passes over a thread's tags rounded up to whole seconds, so a
     window does not end in the middle of a pass. The benchmark warns when a run holds fewer than
     two windows.
   - `window_min_max`: the worst window's min/max ratio of operations across threads (1.0 =
     equal). `window_cv`: its CV.
   - `conn_window_min_max`: the same across connections.

The gate is one thread, one connection: every tag within 1 operation of the median. `tag_cv`,
`window_min_max` and `conn_window_min_max` are reported only, because across threads they mostly
measure the OS scheduler.

## Results

Release results are in `docs/perf/<host>/2.7.3_release/SUMMARY.md`. Results taken before the
2026-11-12 rollback described a different tree and are removed.

`docs/perf/<host>/` keeps only high-level data: `host_info.txt`, each run's verdict summary and
its `--summary` CSVs. Raw CSVs (`--out`) and `perf_env.txt` files stay out of the repository.

### Spot check, 2026-12-01

v2.7.2 (A) against HEAD `8b3815d6` (B) on the Linux machine, deep idle blocked. Each version
ran twice, A and B alternating; the figures are the means. Both benchmarks are built from HEAD
source and linked to each library's shared build. The servers are HEAD's, with no server delay.
One connection, 100 DINT tags, 10 s per run:

- Idle: `--mode=auto --auto-ms=1000`.
- Busy: `--mode=async --threads=4 --poll-ms=1`.

| Case | v2.7.2 µs/op | HEAD µs/op | Change | v2.7.2 CPU | HEAD CPU | ops/s v2.7.2 → HEAD |
|---|---|---|---|---|---|---|
| Modbus busy | 43.8 | 19.1 | −56% | 148% | 79.5% | 33,700 → 41,540 (+23%) |
| Modbus idle | 42.3 | 28.8 | −32% | 0.38% | 0.26% | same |
| ControlLogix busy | 8.75 | 7.26 | −17% | 78.9% | 66.0% | 90,170 → 90,950 (+1%) |
| ControlLogix idle | 66.1 | 64.7 | noise | 0.66% | 0.65% | same |

Neither version had errors. Most of the ControlLogix gain came from `f7688774`, which reduces
wake-pipe system calls. Against its parent, `25d734f1`, ControlLogix busy dropped from 8.11 to
7.19 µs/op, and Modbus busy changed by about 1%, within noise. This spot check is not a release
gate run. It has no server CPU and only two rounds.

## Known limits

- Client and server share one machine. With enough connections, client plus server CPU passes the
  cores and scaling bends. A separate server host would show whether the library goes further.
- The fairness matrices are not run in CI: CI hardware is overcommitted and stalls. They run by
  hand before a release. `test_fairness` (±1 on one connection) does run in CI.
- Async throughput in the matrices depends on the phase between the 1 ms poll sleep and the
  server delay, ±20% in either direction. CPU per op and memory do not.
