# Phase 9 Linux runs, 2026-11-23 to 24

Dell Precision Tower 3420, i5-6500, 4 cores, 32 GB, Debian, Linux 7.1.3. Release builds, no sanitizers.
HEAD `9cd4630f` (`v2.7.2-227-g9cd4630f`, branch `ready_next_release_v2_7_3`); v2.7.2 `7712ed7f`.
Every run: `deep_idle_before=blocked` and `deep_idle_after=blocked` (each `perf_env.txt`).

## Items

| Item | Result | Note |
|---|---|---|
| 6 L81 connection ramp | not run | optional; 10.206.1.40 answers ping |
| 7 CIP ramp | run | HEAD only; table below |
| 8 Modbus ramp | **fail at 50000, 1 connection** | stop rule not reached |
| 10 v2.7.2 vs HEAD | **WORSE cells** | Modbus 14 of 192; Logix 368 of 444 |
| 11 Fairness thresholds | gate agreed 2026-11-24 | every tag within 1 op of the median; HEAD meets it in Modbus and CIP (200 tags) single-thread cells; see Fairness |
| 13 Allocation counts | **no numbers** | all steps `rc=1`, columns blank |
| 14 Fairness and Modbus scale | partial | Modbus scale; Modbus fairness spot check (2 runs); CIP fairness at 200 tags; rerun after the stagger 2026-11-29 (below); Micro800 not run |
| 15 Final numbers | run | Logix scale and release; many WORSE |
| 18 Windows and ARM CI | not verified | user: mostly passing, a few timing failures on slow CI machines; `gh` is not installed here |

## Ramps (HEAD only), median read pass

| Tags | CIP ms | CIP client % | Modbus 1 conn ms | Modbus 8 conn ms |
|---|---|---|---|---|
| 50 / 200 | 0.40 | 167 | 2.18 | 1.19 |
| 500 / 2000 | 3.46 | 245 | 16.8 | 6.2 |
| 5000 / 20000 | 41.6 | 240 | 144 | 68.6 |
| 50000 / 200000 | 427 | 225 | 4966, **1 failure** | 3489 |

- Columns: CIP 200, 2000, 20000, 200000 tags; Modbus 50, 500, 5000, 50000.
- Modbus 1 connection, 50000 tags: `FAIL tag …: read: PLCTAG_STATUS_PENDING` from `ramp_modbus_g1/ramp.log:1586`; slowest pass 64.9 s.
- Item 8 stop rule (`modbus_server` at 95% of a core): not reached; peak 75.6% (8 connections, 500 and 5000 tags).
- No v2.7.2 baseline exists for the ramps.

## Matrices, v2.7.2 (A) vs HEAD (B)

| Run | Cells | WORSE | better | same | Median ops/s change in WORSE | Median us/op | Worst us/op |
|---|---|---|---|---|---|---|---|
| Modbus scale | 192 | 14 | 67 | 111 | -1.6% | +7.8% | +24.5% |
| Logix scale | 192 | 154 | 28 | 10 | -0.6% | +19% | +75% |
| Logix release | 252 | 214 | 29 | 9 | -2.0% | +25% | +106% |

- Modbus: no WORSE cell loses more than 2.6% ops/s.
- Logix scale: 11 WORSE cells lose more than 5% ops/s, all async on 4 or 8 connections at 1000 tags. Worst: async write 1000x2, 8 connections, -14.7% ops/s, +45.6% us/op.
- Logix release: 31 cells lose more than 5% ops/s. Worst: async read 200x1, 5 connections, -17.3% ops/s, +105.5% us/op.
- Not separated: the async poll-phase effect (TODO §3). No cell was rerun with `--poll-ms=0`.
- Every WORSE cell, with medians and ranges: `WORSE_cells.md`. Raw: `*/compare.csv`, `*/summary.csv`, `*/run.log`.

## Fairness spot check, Modbus only

84 configurations, 3 rounds, `fairness_modbus/` (2026-11-24, deep idle blocked before and after). HEAD vs v2.7.2: 50 better, 28 same, 6 WORSE.
The WORSE cells are async 1000x4 and a few more; ops/s within about 2%, client us/op +22%, as in the scale matrix.

| Measure | A (v2.7.2) | B (HEAD) | Proposed |
|---|---|---|---|
| `tag_cv` worst, 1 thread (%) | 3.47 | 3.71 | ≤ 1 |
| `tag_cv` worst, several threads (%) | 3.20 | 3.71 | ≤ 1 |
| `window_min_max` lowest | 0.800 | 0.800 | ≥ 0.80 |
| `conn_window_min_max` lowest | 0.940 | 0.960 | none |

- Cells with `tag_cv` over 1%: 52 of 84 on A, 58 on B. The 1% gate does not fit this grid.
- `window_min_max` is exactly 0.800 on both, at async read 1000x4, 1 connection: no margin. Probably quantisation at 4 threads; not verified.
- Micro800 fairness not run.

### Repeat of the spot check (`fairness_modbus2/`, 2026-11-24 to 25)

Same 84 configurations and 3 rounds, run after the test gate changed (`perf_benchmark` does not use the gate). Deep idle blocked before and after.
HEAD vs v2.7.2: 49 better, 29 same, 6 WORSE (run 1: 50, 28, 6); 4 of the 6 WORSE cells are the same in both runs (async 1000x4 and 1000x8).

| Measure | A run 1 | A run 2 | B run 1 | B run 2 |
|---|---|---|---|---|
| `tag_std_dev` max, 1 thread (ops) | 0.50 | 0.50 | 0.50 | 0.50 |
| Ops per tag, min, 1 thread | 12.8 | 12.9 | 13.3 | 13.3 |
| `tag_cv` worst (%) | 3.47 | 3.44 | 3.71 | 3.71 |
| `window_min_max` lowest | 0.800 | 0.800 | 0.800 | 0.800 |
| `conn_window_min_max` lowest | 0.940 | 0.946 | 0.960 | 0.914 |

- Only `conn_window_min_max` on HEAD moved by more than a few hundredths (0.960 to 0.914); report-only, cell not examined.

### CIP (Logix) fairness spot check (`fairness_logix/`, 2026-11-25)

84 configurations, 3 rounds, 10000 tags per cell, deep idle blocked before and after. HEAD vs v2.7.2: 26 better, 1 same, 57 WORSE.

| WORSE on | Cells |
|---|---|
| peak RSS | 52 |
| ops/s | 12 |
| client us/op | 12 |

- Worst throughput losses: async at 10000x1 on 16 connections (ops/s -43.6%, us/op +94%) and on 8 connections (about -23%, about +40%). Async poll-phase effect not separated.
- Superseded by the 200-tag run below. Not a usable fairness result: with 10000 tags and a 1 ms server delay, 36 of 72 single-thread HEAD rows give under 5 ops per tag (minimum 0.47, median 55), so the ±1 op rule cannot be judged. `tag_std_dev` max is 0.50 on both versions; no errors.
- Report-only values are not meaningful here: worst `tag_cv` 107% (B) and 112% (A); lowest `window_min_max` 0.750 (B) and 0.000 (A).
- A CIP gate needs fewer tags per cell or longer runs, so each tag gets about 13 ops or more. The 200-tag `test_fairness` simulator test covers CIP under the new gate.

### CIP (Logix) fairness at 200 tags (`fairness_logix200/`, 2026-11-26)

Replaces the 10000-tag run above for fairness. 84 configurations, 3 rounds, `--fairness-tags=200`, build `f0ba6b58` (merged HEAD plus the uncommitted test edits), deep idle blocked before and after. A partial earlier attempt on `9cd4630f` was stopped for the merge and is kept in `fairness_logix200_partial_9cd4630f/`, not used.

| Measure, 72 single-thread rows | A (v2.7.2) | B (HEAD) |
|---|---|---|
| Ops per tag, min / median | 44.2 / 1337 | 43.9 / 1440 |
| `tag_std_dev` max (ops) | 0.50 | 0.50 |
| Rows with `tag_std_dev` over 0.5 | 0 | 0 |
| Errors | 0 | 0 |
| `tag_cv` worst (%) | 1.12 | 2.06 |
| `window_min_max` lowest | 0.950 | 0.917 |
| `conn_window_min_max` lowest | 0.897 | 0.897 |

- Gate: met by HEAD in every single-thread cell (at least 44 ops per tag, so the +-1 op rule can be judged).
- HEAD vs v2.7.2: 8 better, 2 same, 74 WORSE. WORSE on client us/op in 66 cells, peak RSS in 36, ops/s in 6.
- Worst: async read and write at 8 and 16 connections, us/op +80% to +100%, ops/s down to -11%. Async poll-phase effect not separated.

### Item 11 gate (agreed 2026-11-24)

Cross-thread ratios mostly measure the OS scheduler, so the gate uses one thread.

| Rule | Basis |
|---|---|
| One thread, many tags: every tag within 1 op of the median of its connection (`tag_std_dev` ≤ 0.5 as a check) | 72 single-thread rows per version: both A and B have `tag_std_dev` max 0.50, about 13 ops per tag (min 12.8 A, 13.3 B) |
| Not a gate: `tag_cv` as a percentage | at about 13 ops per tag, 1 op is about 7%; single-thread `tag_cv` median is 2.37% A, 3.54% B |
| Not a gate: `window_min_max` across threads (report only) | both versions are exactly 0.800 at async read 1000x4, 1 connection; likely scheduler quantisation, not verified |
| Mixed-tag auto-read, per-tag counts within one thread | `test_auto_read` with one period uses the same rule; mixed periods differ by design and are not gated |

Implemented in `stats_assess_fairness()` (`src/tests/utils/stats.c`): `test_fairness` and `test_auto_read` fail when a tag is more than 1 op from the median of its connection; CV and min/max are printed only. A strict max − min ≤ 1 failed healthy simulator runs (ControlLogix and Omron: 50, 51 and 52 reads per tag, because tags start at different points in the first period; and the test counted from each tag's creation, see 2026-11-29), so the rule is ±1 of the median, as TODO §3 words it. Simulator suite with the gate: 410 of 410 at the time; 442 of 442 on 2026-11-28. With several connections `test_fairness` gates each connection, not the total.

## Problems found, not fixed

| Where | Problem |
|---|---|
| `docs/TODO.md` §0 | `perf_benchmark` compile fails: `libplctag/lib/libplctag.h` not found. Needs `-I src`. Built with it. |
| `docs/TODO.md` | Names `ephemeral_docs/release_2_7_3_plan.md`; that file is `docs/release_2_7_3_plan.md`. Says the simulator suite is 410/410. |
| `run_tag_ramp.py` alloc step | Prints `# alloc_count did not load: a -static test binary, or a sanitizer build` (`alloc_cip/ramp.log:4526`) although `alloc_count exit: … allocs` totals print and `ldd test_many_tags` shows a dynamic libc. Every step returns 1. |
| `CMakeLists.txt:72` | `USE_MEM_SANITIZERS` defaults to 1. Release binaries have no ASan symbols (checked with `nm`), but the default is easy to trip over. |
| Host | `gh` is not installed, so item 18 could not be read. |

## Maximum sustainable load (`run_max_load.py`, HEAD vs v2.7.2)

Most auto-read tags that all read on time (10 s runs, server delay 1 ms, `perf_benchmark --mode=auto`).
Bisection stops within 10%, so one step is about 5-10%. CIP 250 and 1000 ms stopped at the 20000-tag cap
(last doubling 12800), so those are lower bounds. Modbus is limited by the server delay (about 1000 reads/s).

| protocol | period ms | v2.7.2 tags | HEAD tags |
|---|---|---|---|
| Modbus | 50 | 50 | 50 |
| Modbus | 100 | 93 | 100 |
| Modbus | 250 | 225 | 250 |
| Modbus | 1000 | 1000 | 900 |
| CIP | 50 | 5200 | 5600 |
| CIP | 100 | 10400 | 10400 |
| CIP | 250 | >= 12800 | >= 12800 |
| CIP | 1000 | >= 12800 | >= 12800 |

Result: no loss beyond search resolution. Modbus 1000 ms (900 vs 1000) sits at the server limit; first late
was 950 vs 1100, one trial each, not repeated.

### Zero server delay (client limit), HEAD `743ffca9` plus uncommitted fixes

Same method, `--delay-ms=0`. One trial per cell, bisection stops within 10%. Modbus was rerun on the final
code (2026-11-28); CIP is from the earlier run (the Modbus fixes do not touch CIP).

| protocol | period ms | v2.7.2 tags | HEAD tags | client CPU % (v2.7.2 / HEAD) |
|---|---|---|---|---|
| Modbus | 50 | 1900 | 1900 | 161 / 62 |
| Modbus | 100 | 2800 | 3200 | 123 / 57 |
| Modbus | 250 | 9600 | 9600 | 174 / 71 |
| Modbus | 1000 | 28800 | 38400 | 171 / 80 |
| CIP | 50 | 14400 | 12000 | 218 / 182 |
| CIP | 100 | 25600 | 27200 | 216 / 183 |
| CIP | 250 | 60800 | 70400-89600 (3 repeats; first run 35200) | 216 / 180 |
| CIP | 1000 | 96000 | 96000 | 185 / 175 |

- Modbus: HEAD equal or better everywhere, about 2.5x less client CPU.
- CIP 250 ms: the first run gave HEAD 35200. Three repeats on HEAD (`max_load0_after/cip250/`, start 25600) gave
  89600, 89600 and 70400, so the low value did not reproduce and no regression is claimed. v2.7.2 was not repeated
  (one trial, 60800). Run-to-run spread is up to 21%.
- CIP 50 ms: HEAD 12000 vs 14400 (-17%), one trial each, not repeated.

## Modbus regression and fix (2026-11-27 to 28)

| Item | Finding |
|---|---|
| Regression | At high tag counts HEAD Modbus was far slower than v2.7.2. Bisected to `dc5b2e7d`. |
| Cause | The request walk visited every due tag after the first unsent one, and idle-expiry freed one tag per pass. |
| Fix (`modbus.c`) | Transaction-ID slot table (ID assigned when the request is encoded), walk stops at the first due request tag, expiry sweep once a second, aborted tags orphan their slot. |
| Check | 12800 tags at 1000 ms: 100% reads, 0 unmatched, about 60% CPU. |

## High-tag-count hang (release blocker, fixed)

| Item | Finding |
|---|---|
| Symptom | HEAD at 38400 tags: tag creation took 350 s and the run timed out at 438 s. v2.7.2 hung over 6 minutes and ignored SIGTERM. |
| Cause | Each connection event woke the global tag tickler, which scans the whole tag table under the lookup mutex. Modbus tags do not use it. |
| Fix | Connection events are delivered inline; the tickler is woken only for state events, and not at all on tag destroy for Modbus tags (`modbus.c`, `lib.c`). |
| Result | HEAD at 38400 tags: create 1653 ms, total 15 s, 100% reads, 0 unmatched. |
| Not fixed | v2.7.2 still hangs there (baseline). The tickler still scans all tags every 100 ms. |

| tags | create / prime ms (HEAD) | reads |
|---|---|---|
| 6400 | 190 / 172 | 100% |
| 12800 | 415 / 380 | 100% |
| 25600 | 977 / 900 | 100% |
| 38400 | 1653 / 1609 | 100% |

## Sanitizer and simulator suites on the final code (2026-11-28)

| Build | Passed | Failed | Reports |
|---|---|---|---|
| Release | 442 | 0 | n/a |
| ASan + UBSan | 442 | 0 | 0 |
| TSan | 442 | 0 | 0 |

An earlier TSan run failed Omron fairness test 280 by one operation (5x timeout scale); it passed on rerun.
`modbus_server` leaked its listener contexts at shutdown (60 ASan logs, 608 bytes each, also in v2.7.2). Fixed
with `UTIL_ESHUTDOWN` and `coro_drain()` in `src/poc`; no leak reports remain.

## Fairness after the stagger and count-from-start (2026-11-29)

Two changes, one gate (±1 of the median, ±2 under ASan/TSan):
- Modbus `add_tag` starts each auto-read tag at a random point in its period (`8896938c`), so tags created together do not run in bunches.
- `test_fairness` counts reads from the test start, not from each tag's creation (`6b9b9ba2`). Earlier tags had more reads, a slope with creation order that was large under TSan.

Local, Release, 200 tags, `auto_sync_read_ms=200`, 10 s, against the simulators (spread is min to max reads per tag):

| Server | Delay | Runs | Spread |
|---|---|---|---|
| modbus_server | 0 ms | 1 | 49 to 51 |
| modbus_server | 1.1 ms | 1 | 31 to 33 |
| ab_server ControlLogix | none | 3 | within ±1 of the median (50) |
| ab_server Omron | none | 3 | within ±1 of the median (50) |

CI: runs `46232717564` (`6b9b9ba2`) and `46233197031` (`8d9112e1`, `fail-fast: false`) passed on every platform. That includes the macOS arm64 tests 280 and 391 and the macOS x86_64 TSan test 67, which failed on `8896938c`.

Not done: Micro800 and a clustered start for CIP (the CIP scheduler likely has the same skip-a-period cliff, hidden by the stagger); the local runs are not deep-idle-blocked measurements; no Modbus unit test for the stagger.
