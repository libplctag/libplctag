# Must do for the 2.7.3 release

Consolidated 2026-11-08. The Source column (DF, SP, PF, ST) names planning documents that are no
longer in the tree (git history). Items already fixed and tested are left out.

## Machines

| Machine | Use |
|---|---|
| MacBook Air M1 | **Functional checks only.** Is the test correct, does it finish, are the logs right. macOS cannot block deep idle and the machine has no fan, so its numbers are not release numbers. |
| Linux, Precision Tower 3420 (`docs/perf/Precision-Tower-3420-i5-6500-32GB`) | **All final measurements**, with deep idle blocked. |
| ControlLogix chassis (L81 at 10.206.1.40, `path=1,4`) | Hardware tests through `run_hardware_tests.py`. |

## Summary

| # | Item | Source | Decision | Status |
|---|---|---|---|---|
| 1 | MicroLogix `L19:0` test writes 4 values to a 1-element tag | DF | Write one value | Done |
| 2 | `test_auto_read` passes with zero reads | DF | Fail when reads fall short of the expected count | Done |
| 5 | Idle CPU phase in `test_many_tags` | SP 1.1 | Add it, off by default (`--idle-s`) | Done |
| 6 | Connection count ramp on the L81, 1-8 connections | SP 1.2 | Short hardware test | Linux 2026-11-29: pass, 1 to 8 connections, 24.0k to 25.3k ops/s, 0 errors. Forward Close warnings at teardown (see SUMMARY.md) |
| 7 | CIP tag ramp, 200 to 200000 tags, zero delay | SP 1.3/1.4 | `run_tag_ramp.py` + `test_many_tags --passes --read-s` | Linux 2026-11-29: pass, 426 ms median at 200000 tags, HEAD only; see SUMMARY.md |
| 8 | Modbus tag ramp, 50 to 50000 tags | SP 2.3 | New ramp test, stop at 100% server CPU | Linux 2026-11-29: pass at 1 and 8 connections, no failures at 50000 tags, stop rule not reached (server peak 92.1% at 8 connections); see SUMMARY.md |
| 9 | Machine-total and per-thread CPU monitoring | SP 3.4 | Added to `run_perf_compare.py`; macOS path untested | Done (Linux) |
| 10 | v2.7.2 vs HEAD: no regressions | SP 3.5 | Keep the pairwise comparison; no 2.7.0/2.7.1 table | Linux 2026-12-03 to 04 (SUMMARY.md, 2.7.3 release gate): sync CIP CPU per op +5 to +15% traced to extra syscalls per op, fixed by fixes 1-3 (`83266f4c`); with them, 42 release cells: ops/s 40 same 2 better, sync CPU same as v2.7.2, async CPU better. Async 200/250 tags at 1 connection (-37%) is the `--poll-ms` alignment in the simulator; the L81 shows no loss. 2026-12-05 rerun with the fixes: run 1 ops/s 10 WORSE of 192 (async 100 tags x 1 thread, -11 to -17%: the 1 ms poll; same as v2.7.2 at poll 0), CPU 21 WORSE (async 10 tags, +5 to +20%); run 3 Logix and a Micro800/Modbus spot check: no WORSE. Earlier: Linux 2026-11-29: Modbus 0 WORSE of 192 |
| 11 | Fairness gate thresholds | SP 3A | Functional on M1, final on Linux | Linux 2026-11-24: gate agreed: one thread, every tag within 1 op of the median per connection; in `stats.c`. 2026-11-29: Modbus tags start at a random point in the period, and `test_fairness` counts from test start, so the gate holds at 1 on CI (all platforms green) |
| 12 | Release regression gate | SP 4 | Covered by 5-11 | Follows from them |
| 13 | Allocation counting by interposing | SP 5 | macOS and Linux | Linux: no counts (2026-11-24, 2026-12-04). Cause: glibc's `RTLD_DEFAULT` is NULL, so `test_many_tags` never looked up `alloc_count_mark`; fixed. Linux 2026-12-05: CIP 29 allocs per create, 0 per read; Modbus 19 and 0 |
| 14 | Re-run Linux fairness and Modbus scale matrices, deep idle blocked | PF | User runs | Linux 2026-11-29 to 30: Modbus scale 0 WORSE of 192; fairness matrix (200 tags, 5 rounds): Modbus 84 of 84 better, Logix and Micro800 70 of 84 WORSE on CPU per op, tag cv under 2.2%. Linux 2026-11-24: Modbus fairness spot check run; CIP fairness at 200 tags run. 2026-11-29: ControlLogix and Omron fairness rerun against `ab_server`, Modbus fairness at 0 and 1.1 ms delay, all within 1 of the median |
| 15 | Final performance numbers | PF | Linux machine | Linux 2026-12-03 to 05: release gate runs and the rerun with fixes 1-3, see item 10 and SUMMARY.md |
| 17 | Small first packet of an async cycle | PF | Deferred: only a tight poll loop shows it | Deferred 2026-11-08 |
| 18 | Backoff unit tests on Windows and ARM in CI | DF | Not reviewed | CI green on all platforms 2026-11-29 (runs 46232717564, 46233197031) |

Items 3, 4 and 16 are not part of this release. Numbers are kept so other docs still match.

---

## 1. MicroLogix `L19:0` test writes 4 values to a 1-element tag

- **Where:** `src/tests/scripts/run_simulator_tests_parallel.py:1378`, the "L data file
  Micrologix tag read/write" case: `tag_rw2 --type=sint32 ... name=L19:0 --write=0,1,2,3`.
- **Problem:** the tag has no `elem_count`, so it holds one element. `update_values()` writes
  while `offset < len`, so only the first value goes out and three are dropped silently. The test
  claims more than it checks, and `tag_rw2 --check` would report it as an error, which is why
  this case never got `--check`.
- **Decision:** write one value. Then add `--check`, as the lgxpccc `L19:0` case at line 1480
  already does (`--write=7 --check`).

## 2. `test_auto_read` passes with zero reads

- **Where:** `src/tests/test_auto_read/test_auto_read.c`. The result is
  `stats_assess_fairness()` alone (about line 373, `return fair ? 0 : 1`).
- **Problem:** found 2026-10-08. A run with `reads=0` printed `Result: PASS`, because one tag that
  never reads is perfectly fair.
- **Decision:** the test knows its auto-sync period and its recording time, so the read count per
  tag is predictable: about recording time / `auto_sync_read_ms`. Fail if any tag has zero reads,
  and fail if a tag's count is far below the expected count. Set the floor loose (for example half
  the expected count) so CI stalls do not trip it; the point is to catch a tag that stopped, not
  to measure the rate.

## 5. Idle CPU phase in `test_many_tags`

- **Where:** `src/tests/test_many_tags/test_many_tags.c`. Phases today: create, write, read,
  destroy (`phase_t`, line 76).
- **Plan (SP 1.1 phase 4):** after the read phase and before destroy, leave every tag created
  with no operations for a fixed time (`--idle-s=S`, default 0 = off, so the simulator suite
  is not slowed; the ramps pass `--idle-s=10`) and measure the
  process CPU over that time with `getrusage(RUSAGE_SELF)` (macOS and Linux; Windows
  `GetProcessTimes`). Log CPU seconds and percent of one core.
- **Why:** it catches work that grows with the tag count instead of with activity, for example
  a scan over all tags on every I/O thread wake.
- **Check:** a limit option (`--max-idle-cpu-pct`) so the ramp tests can fail on it. Default off
  until there is data from the Linux machine.

## 6. Connection count ramp on the L81

- **Goal:** find where adding connections stops helping and starts hurting. Not exact numbers.
- **Hardware only.** Wired into `src/tests/scripts/run_hardware_tests.py`, not the simulator
  suite.
- **Target:** `gateway=10.206.1.40&path=1,4&plc=ControlLogix`, `TestBigArray` (at least 1000
  DINT elements on the L81).
- **Runs:** async read of 1000 one-element tags, `--groups` 1 through 8, a few seconds each
  (about 3 s run, short pause between), with `perf_benchmark` (it already takes `--groups`,
  `--group-by=tag`, `--mode=async`, `--duration`). Reads only, so it is safe on the shared PLC.
- **Output:** ops/s per connection count in the log, and the count after which throughput
  drops. The test fails only on errors or a run that does no reads; the curve is reported, not
  judged, because the PLC is shared.
- Background (SP 1.2): N is the smallest connection count within 5% of the peak. The simulator
  ramp to 128 groups is dropped; the PLC limit is the one that matters.
- **Built 2026-11-18:** `src/tests/scripts/run_connection_ramp.py`, run by
  `run_hardware_tests.py` as "connection count ramp, 1 to 8 connections" (stress group, holds
  the whole chassis).  Ends with the ops/s table, the peak, N, and "throughput drops after K"
  when it does.  Checked against `ab_server` (Debug, 1 to 3 connections).  Run from a Release
  `bin_dist` for numbers.
- **First hardware run 2026-11-18** (L81 at 10.206.1.40, Debug build with sanitizers, shared PLC):

  | Connections | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
  |---|---|---|---|---|---|---|---|---|
  | ops/s | 9465 | 11164 | 13266 | 13971 | 14342 | 14989 | 15050 | 14948 |

  Peak 15050 at 7; N = 5.  Past 6 the curve is flat (8 is 0.7% under 7, within noise).

## 7. CIP tag ramp, 200 to 200000 tags, zero delay

- **Goal:** the fastest time to read every tag once, at each tag count. This is the baseline for
  the shortest sustainable auto-sync period.
- **Server:** `ab_server` with no delay.
- **Ramp:** 200, 2000, 20000, 200000 tags.
- **Per step:**
  1. Create every tag async (timeout 0, then wait for all). **Not timed as part of the result.**
  2. Read every tag, async, and wait for all. Repeat for a fixed time or pass count.
  3. Destroy every tag. **Not timed as part of the result.**
- **Report per step**, in the log: fastest pass (ms to read all tags), median pass, maximum read
  rate (tags/s), client CPU and `ab_server` CPU during the read passes. Setup and teardown times
  are logged separately.
- **Server tags:** `ab_server` and libplctag allow at most 65536 elements per array, so 200000
  tags need several arrays: `perfTag1` .. `perfTagK`, `DINT[200000/K]`, K at least 4 (SP 1.1).
  One array per connection also keeps connections off each other's server mutex.
- **Expected limit:** the `data_mutex` per tag in `ab_server` (`cip.c`). At 2026-10-31 it was
  about 17% of busy server samples at 8 connections with no delay (SP 3B). With every tag on a
  few arrays it is the likely bottleneck. Record server CPU per thread so this shows directly.
- **Tool:** extend `test_many_tags` (it already creates async, times phases and spreads tags over
  groups) with a repeated read phase and a `--ramp` list, plus a runner script that starts
  `ab_server` with the arrays. The script also sets `ulimit -n 1024`.
- **Machines:** functional check on the M1 (does every step finish, are the logs right); the
  numbers come from the Linux machine.
- **Built 2026-11-08:** `src/tests/scripts/run_tag_ramp.py --bin-dir=<Release bin_dist>`.
  `test_many_tags` gained `--passes` and `--read-s` (repeat reads for at least R passes and S
  seconds), logs every pass, then fastest/median/slowest pass, rates, client CPU%, and peak RSS
  before create, after create (bytes per tag) and after reads. The runner samples `ab_server`
  CPU, busiest thread and RSS, and the machine total, over the read passes, and ends with a table.

## 8. Modbus tag ramp, 50 to 50000 tags

- Same shape as item 7 against `modbus_server`, holding registers `hr0` up to `hr49999` (one unit
  has 65536, so the unit-ID FIXME does not block this).
- **Ramp:** 50, 500, 5000, 50000 tags.
- **Stop rule:** `modbus_server` is single threaded. Sample its CPU during each step; when it
  reaches about 100% of one core, log that the server is the limit and stop the ramp. Steps
  beyond that measure the server, not the library.
- Known server cost: `log_is_enabled()` (`src/poc/utils/log.c:130`) loops over all 64 modules
  on every log call, about 8% of busy samples. Left alone (deferred).
- Server CPU at 2026-10-31: 78% of its one core at 8 connections, no delay. Expect the stop rule
  to trigger.
- **Built 2026-11-18:** `run_tag_ramp.py --protocol=modbus --bin-dir=<Release bin_dist>
  [--groups=8]`.  `test_many_tags --registers` names tag i `hr<i>`, one 16-bit register.  The
  server gets `--holding-registers` = the largest step.  The ramp stops when the server's CPU over
  a step's read passes reaches `--server-limit-pct` (default 95) of one core.
## 9. Machine-total and per-thread CPU monitoring

- **Today:** `run_perf_compare.py` samples client and server CPU with `ps -o time=` and RSS with
  `ps -o rss=`.
- **Add, only if small:**
  - Machine total: sum of `ps -A -o %cpu=` during the run. Same command on macOS and Linux.
  - Per-thread client CPU: Linux `ps -L -o tid=,pcpu= -p <pid>` (or `/proc/<pid>/task/*/stat`),
    macOS `ps -M -p <pid>`. Keeps application threads and I/O threads apart.
  - Record which ran out first: client, server or machine (machine near cores × 100%, or one
    process at its thread count × 100%).
- The ramp tests in items 7 and 8 use the same sampling for server CPU.
- **Done 2026-11-08:** `run_perf_compare.py` writes `machine_cpu_pct`, `client_max_thread_pct`,
  `server_max_thread_pct` and `limit` (machine, server, client or blank) as the last CSV
  columns, and prints them in the verdict table. Linux reads `/proc`: `ps -o time=` there has
  1 s resolution, so the old server CPU% moved in 10% steps on a 10 s run; it now has 10 ms.
  macOS uses `ps -M` and `ps -A`. Per-thread end samples are taken 0.5 s before the window
  ends, since client and server connection threads exit right after it. Machine total is
  not `ps -A -o %cpu`, which on Linux is a lifetime average.
- **Still to do:** functional check of the macOS path on the M1.

## 10. v2.7.2 vs HEAD: no regressions

- **Decision:** the release criterion is no regression from v2.7.2 to HEAD. The table of every
  release from 2.7.0 (SP 3.5) is dropped.
- "Better" needs higher ops/s, and lower or equal CPU per op and memory (see
  `docs/perf/performance.md`, Metrics). A cell is worse on throughput if B is more than 5% lower and
  the ranges do not overlap.
- Async throughput depends on the phase between the 1 ms poll sleep and the server delay, ±20%
  either way. An async loss that comes with lower CPU and a longer p95 is that effect until a
  `--poll-ms=0` run says otherwise.
- **State:** 2026-11-29, deep idle blocked: Modbus 0 WORSE of 192. ControlLogix scale 158 of 192
  WORSE, 88 of them sync, so not the poll effect (2026-11-07 conclusion no longer holds). Release
  matrix 212 of 252; fairness matrix Logix and Micro800 70 of 84 each. CPU per op +15 to +25%,
  growing with connections; ops/s within about 2%. Profile 2026-11-30 (SUMMARY.md): CIP async packs as well as v2.7.2 (about 12 reads per packet); the cost is one handler pass per queued request, from `socket_wake()` in `session_add_request()`. Sync: extra send/recv/poll and clock_gettime per op, cause not found. Open.
- **State 2026-12-05:** the sync CPU cost was extra syscalls per op (13 against v2.7.2's 5); fixes 1-3
  (`83266f4c`) bring it to 9 and sync CPU per op back to v2.7.2's. The async 200/250-tag loss at 1
  connection is the poll alignment above; the L81 shows none. Rerun 2026-12-05: see item 10.

## 11. Fairness gate thresholds

- **Rules (SP 3A):** tag fairness within one connection, ±1 for `test_fairness` and for one
  thread; tag CV for several threads. Thread fairness as the worst 1 s window min/max across
  threads.
- **Built:** `perf_benchmark` window columns (`window_min_max`, `window_cv`,
  `conn_window_min_max`, `tag_spread`, `window_s`), `--group-by=tag`, `test_fairness --groups=C`,
  `run_perf_compare.py --fairness-matrix`.
- **Known:** the 8 × 8 async ControlLogix tag spread (12 against 4 on v2.7.2) is the thread speed
  gap over more cycles: 1.3% relative on HEAD against 2.9% on v2.7.2.
- **To do:**
  1. Functional check on the M1: the matrix runs, the columns fill, the summary prints a
     verdict.
  2. Final on Linux with deep idle blocked: 5 HEAD runs, then write the thresholds for tag CV and
     thread min/max into `docs/perf/performance.md`.
- Not in CI: CI hardware is overcommitted and stalls.

## 12. Release regression gate

Covered by items 5-11: the ramps give create, read and idle CPU at large tag counts, item 10
gives throughput, CPU per op and memory, item 11 gives fairness. Nothing extra to build.

## 13. Allocation counting by interposing

- **Goal:** allocations per operation in steady-state reads (target 0) and per tag created, for
  v2.7.2 and HEAD alike, with no library change.
- **Feasible on both:**
  - Linux: `LD_PRELOAD` of a small shared library defining `malloc`, `calloc`, `realloc`, `free`,
    forwarding through `dlsym(RTLD_NEXT, ...)`. `dlsym` can call `calloc` itself, so the first
    calls need a small static bootstrap buffer.
  - macOS: `DYLD_INSERT_LIBRARIES` with `DYLD_INTERPOSE` entries in the `__DATA,__interpose`
    section. Works on our own test binaries; SIP strips the variable for system binaries such as
    `/usr/bin/python3`, so run the test executable directly, not through a system interpreter.
- libplctag allocates only through `mem_alloc`/`mem_realloc`/`mem_free`, which call `calloc`,
  `realloc` and `free` (`src/platform/platform_common.c:62-77`), so the interposer sees every
  allocation. It also sees libc's own (thread creation, stdio buffers); counting from a marker
  after setup keeps those out of the steady-state number.
- **Output:** counts and bytes, printed at exit and at a marker the test can trigger (a signal
  or an environment variable naming a phase).
- Relates to the no-runtime-allocation goal: this is the measurement that shows progress.
- **Built 2026-11-18:** `src/tests/alloc_count/` builds `liballoc_count` (not in sanitizer
  builds).  `alloc_count_mark(label)` prints counts since the last mark and totals to stderr, and
  again at exit; `test_many_tags` finds it with `dlsym` and marks create start/end and reads
  start/end.  `run_tag_ramp.py --alloc-count=<lib>` loads it and adds allocations per tag created
  and per tag read to the table.  Linux Release links the tests `-static`, where `LD_PRELOAD`
  does nothing: configure with `-DUSE_VALGRIND=1`.  The runner fails a step whose output has no
  counts.
- **First numbers 2026-11-18** (M1, Release, 1 connection, 3 passes):

  | Protocol, tags | Allocs per create | Allocs per read |
  |---|---|---|
  | CIP, 2000 | 29.0 | 2.0 (12005 allocs, 12000 frees over 6000 reads) |
  | Modbus, 50000 | 19.0 | 0 |

## 14. Re-run Linux fairness and Modbus scale matrices

- Linux machine, deep idle blocked. The user runs these.
- The ControlLogix scale matrix was done 2026-11-07. The Modbus run is still wanted for the
  release record.

## 15. Final performance numbers

- From the Linux machine, with the release code.
- The M1 is not a reliable platform for large-scale performance; it is for functional checks.

## 17. Small first packet of an async cycle

- **Background (PF, 2026-11-03):** an async cycle took three round trips: the first
  `plc_tag_read` wakes the idle I/O thread, which sends the 3-6 tags started so far, then a full
  packet, then the rest. Two round trips would save one server delay per cycle.
- **Code today:** `cip_conn_queue_tag()` (`modules/cip/conn.c:1716`) wakes the I/O thread
  unless `rebuild_pending` is set, so the first tag queued on an idle connection still wakes it.
  The settle wait that could have batched it was removed 2026-11-03.
- **May already be fixed** by later changes. Check: async read, 250 tags, 1 × 1, count tags per
  request packet with the `write()` shim used before. If the first packet still carries only a
  few tags, it is still open; decide then.
- **Checked 2026-11-08** (HEAD `ef836b68`, Release, Linux, deep idle not blocked; functional
  only): async read, 250 tags, 1 × 1, `ab_server` 1 ms and 0.3 ms, 3 s. An `LD_PRELOAD` shim
  counted the CIP services in each request packet; cycles are split at every 250 tags.

  | Delay | Poll | Cycles | 2 packets | 3 packets | First packet < 20 tags | First packet median |
  |---|---|---|---|---|---|---|
  | 1 ms | 1 ms | 752 | 735 | 17 | 0 | 86 |
  | 1 ms | 0 | 801 | 2 | 799 | 742 | 13 |
  | 0.3 ms | 1 ms | 1114 | 1059 | 55 | 2 | 87 |
  | 0.3 ms | 0 | 1906 | 10 | 1896 | 1729 | 14 |

  At most about 165 reads fit in one packet, so 2 packets is the minimum for 250 tags.
  With `--poll-ms=1` cycles already take 2. With `--poll-ms=0` (the application starts the next
  cycle the moment the last one ends) the woken I/O thread still sends the 1-20 tags queued so
  far, and the cycle takes 3 round trips. **Still open** for applications that queue reads in a
  tight loop.
- **Decision (2026-11-08):** defer. Only a caller that spins shows it, and it still gets more
  ops/s than with the 1 ms poll.

## 18. Backoff unit tests on Windows and ARM

Not covered in the 2026-11-08 review. The Debug gate is gone (`src/tests/CMakeLists.txt`) and
`ci.yml` runs `ctest -R unit_test` on Windows (lines 907-911) and under QEMU for the ARM cross
jobs (1089-1093). Whether those jobs pass has not been seen yet. Check the next CI run.

---

## Deferred or closed

| Item | Source | Decision |
|---|---|---|
| `ab_server` RMW rejection paths have no test | DF | Accepted gap; the library never sends a malformed RMW |
| Q1: second machine as the server | SP | Deferred |
| P core vs E core gap (`taskpolicy -b`) | SP 3.3 | Dropped; final runs are on Linux with deep idle blocked |
| Mutex wait timer in the servers | SP 3B | Deferred; `sample` already shows the waits |
| `modbus_server` `log_is_enabled()` loop | SP 3B | Deferred |
| User performance guide (wiki) | SP 3C | After solid data from the Linux machine |
| Several network modules to one CPU | SP 3D | Covered by the hardware tests |
| M1 ControlLogix async 5-15% loss, timing runs | PF | Answered by the Linux runs with deep idle blocked |
| Re-check M1 losses with `--poll-ms=0` | PF | Dropped; the M1 is functional only |
