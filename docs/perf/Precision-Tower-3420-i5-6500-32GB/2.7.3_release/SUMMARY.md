# 2.7.3 release gate, 2026-12-03 to 04

Same host and build setup as Phase 9 below. A = v2.7.2, B = HEAD `d0ea2658` (Release, built 2026-12-03 15:39;
the later "-dirty" commit strings in `perf_env.txt` are the working tree, not the binaries). Every run: deep
idle blocked before and after. Verdict rule: medians differ by more than 5% and min-max ranges do not overlap.

## Runs

| Run | Cells | Failures | ops/s WORSE / better / same | CPU us/op WORSE / better / same | Memory WORSE |
|---|---|---|---|---|---|
| 1 scale_logix (1 ms delay, 3 rounds) | 192 | 0 | 16 / 27 / 149 | 66 / 78 / 48 | 20 |
| 2 release_logix (0.3 ms delay, 3 rounds; rerun 2026-12-04) | 252 | 0 | 5 / 13 / 234 | 44 / 125 / 83 | 19 |
| 3 fairness (Logix, Micro800, Modbus, 5 rounds) | 252 | 0 | 12 / 23 / 217 | 6 / 167 / 79 | 53 |
| 4 alloc_cip, alloc_modbus (rerun 2026-12-05, HEAD `35be4f17` + fix) | 8 steps | 0 | see Allocations | | |

- Run 2's first attempt (2026-12-03) lost 121 of 252 cells: a side experiment killed the chain's `ab_server` with `pkill -f`. Rerun in full.
- Run 4: "alloc_count did not load". Cause found 2026-12-05: glibc defines `RTLD_DEFAULT` as NULL, and `test_many_tags` skipped `dlsym` on a NULL handle, so the marks never printed (macOS's is not NULL). Fixed and rerun 2026-12-05, see Allocations.

## Findings

| Area | Result |
|---|---|
| Async CPU per read | Better in most cells: -26 to -40% us/op in run 2 |
| Sync CPU per read (CIP) | WORSE +5 to +15% at 50 to 250 tags (run 2: 43 cells); **fixed by fixes 1-3**, see below |
| Small async (run 1, 10 tags) | CPU +14 to +30%; with fixes 1-3 +5 to +20% (20 cells), still WORSE |
| Logix memory | Sync cells 49-62 MB to 82 MB at 10,000 tags (run 3, all 42 Logix sync cells); 3.6 to 3.8 MB at 100-250 tags. Each tag keeps its request buffer; in CHANGELOG, to trim later |
| Modbus | All better (run 3) |
| Micro800 | 5 cells CPU WORSE +5 to +13% (run 3); with fixes 1-3 all same or better |
| Logix async, 3+ connections | Far better: v2.7.2 collapses at 4-8 threads x 8 connections (run 3) |
| Logix async, 10,000 tags, 1-2 connections | ops/s -5 to -10% in 12 cells (run 3); with fixes 1-3 -4.9 to +3.4%, CPU 4-18% better |
| Logix async 100 tags, 1 thread (run 1) | ops/s -14 to -18%; with fixes 1-3 -11 to -17%. The 1 ms poll alignment below: at poll 0 all 8 cells same (+0.1 to +2.2%), CPU 2-7% better |

## Async 200 and 250 tags, 1 connection (run 2: ops/s -37%, -34%)

Not a library throughput loss. `perf_benchmark` starts every tag, checks them every `--poll-ms` (1 ms), and
starts the next pass only when all are done. A 4000-byte Forward Open holds 152 single-DINT reads, so 200 tags
take two requests; at 0.3 ms server delay HEAD's pass ends just after a 1 ms check and waits for the next one.

| Check (simulator, 1 connection, 3 s) | v2.7.2 ops/s | HEAD ops/s |
|---|---|---|
| 0.3 ms delay, 200 tags, poll 1 ms (4 runs) | 139k-148k | 91k-95k |
| 0.3 ms delay, 250 tags, poll 1 ms (4 runs) | 139k-164k | 179k |
| 0.3 ms delay, 150 / 200 / 250 tags, poll 0 | 114k / 144k / 173k | 160k / 156k / 188k |
| 1 ms delay, 150 / 200 / 250 tags, poll 1 ms | 45k / 53k / 63k | 64k / 58k / 72k |

L81 (v31.11, `TestBigArray[0]`, 1 connection, 5 s, 2 runs each, 0 errors): both versions 21.4k to 23.5k ops/s at
150, 200 and 250 tags, poll 1 ms and 0, within 3% of each other; the PLC sets the rate. HEAD's median
latency is 0.8 ms (11%) higher at 200 and 250 tags with poll 1 ms, at the same throughput.

## Fixes 1-3 (sync CIP syscalls, committed in `83266f4c`)

1. Send at once after building a batch instead of waiting for `poll(POLLOUT)` (`session.c` `requests_single_step`, `requests_packed_step`).
2. Read the reply body right after the header instead of after another `poll()` (`session.c` `recv_some`).
3. No `recv(MSG_PEEK)` after `POLLIN` when the caller asked to read (`platform.c` `socket_wait_event`).

Syscalls per sync op, 1 tag: 13 before, 9 after (v2.7.2: 5). Tests on the fixed build (debug, ASan and UBSan): 23 of
23 unit, 487 of 487 simulator.

Release matrix, 42 cells (sync and async at 50x2, 50x4, 50x8 g4t, 100x4, 150x2), 0.3 ms delay, 3 rounds:

| CPU us/op, sync | v2.7.2 | HEAD | Fixes 1-3 |
|---|---|---|---|
| 50x2, g1-g5 | 52.9-61.6 | 57.7-66.1 | 54.8-59.1 |
| 50x4, g1-g5 | 34.9-56.9 | 38.4-62.6 | 36.0-57.5 |
| 100x4, g1-g5 | 38.7-66.2 | 41.0-69.3 | 38.8-63.3 |
| 150x2, g1-g5 | 69.6-75.9 | 74.2-77.6 | 68.4-71.7 |

| Verdicts | ops/s | CPU sync | CPU async | Memory |
|---|---|---|---|---|
| Fixes vs v2.7.2 | 2 better, 40 same | 1 better, 20 same | 21 better | 2 WORSE (+0.2 MB) |
| Fixes vs HEAD | 42 same | 20 better, 1 same | 14 better, 7 same | 42 same |

Worst sync cell against v2.7.2: 50x2 g1t, +6.7% (inside the ranges, so "same").

## Allocations (run 4, 2026-12-05)

HEAD only (`run_tag_ramp.py --alloc-count`, Release, 1 connection, no delay, at least 10 read passes per step).

| Protocol | Tags | Allocs per create | Allocs per read |
|---|---|---|---|
| CIP | 200 / 2000 / 20000 / 200000 | 29.0-29.1 | 0.0000-0.0012 |
| Modbus | 50 / 500 / 5000 / 50000 | 19.1-19.5 | 0.0000-0.0001 |

Steady-state reads allocate nothing. The two allocations per CIP read seen on the M1 on 2026-11-18 are gone.

## Rerun with fixes 1-3, 2026-12-05

B = HEAD `7ca21859` (Release, fixes 1-3), A = v2.7.2, deep idle blocked, 1 ms server delay.

| Run | Cells | ops/s WORSE / better / same | CPU us/op WORSE / better / same | Memory WORSE |
|---|---|---|---|---|
| 1 scale_logix, 3 rounds (12-03 without fixes) | 192 | 16 / 27 / 149 | 66 / 78 / 48 | 20 |
| 1 scale_logix, 3 rounds, with fixes | 192 | 10 / 28 / 154 | 21 / 105 / 66 | 23 |

- Still WORSE: async 10 tags, CPU +5 to +20% (20 cells, was +15 to +30%); async 100 tags x 1 thread, ops/s
  -11 to -17% (7 cells, unchanged) and 100x4 -6 to -7% (3 cells); sync 100x2 g1t CPU +5.8% (was +12.9%).
- Memory: HEAD with fixes is the same as HEAD on 12-03 (median +0.0 MB, -0.1 to +0.2). Against v2.7.2 the sync
  cells are +0.1 to +0.3 MB at 100 tags and +0.5 to +1.2 MB at 1000 tags (the kept request buffer, about 1 KB
  per tag); the 20 to 23 change is cells crossing the 5% edge.
- Run 3 was stopped after 66 Logix cells (10,000 tags, 5 rounds each): sync ops/s and CPU within 2% of v2.7.2;
  the 12 async cells WORSE on 12-03 now -4.9 to +3.4% ops/s and 4 to 18% less CPU per op.
- Spot check instead of the rest of run 3 (13 cells, 3 rounds): Micro800's 5 CPU-WORSE cells are now -5.2 to
  -0.3% (same or better); Modbus 1 and 8 threads, sync and async: ops/s +0.2 to +3.2%, CPU 34 to 64% better,
  as on 12-03.
- Async 100 tags x 1 thread, 1-8 connections, 3 rounds: poll 1 ms ops/s -9.9 to -17.8% (8 WORSE), poll 0
  +0.1 to +2.2% (8 same), CPU per op better at both. The loss is the benchmark's poll wait, as at 200 tags.

## Not done

- Run 3 complete rerun (stopped after the Logix cells; Micro800 and Modbus spot checked).
- One-request limit (`--request-limit`): Logix simulator only. HEAD fills each request, so a pass needs 1 request up to 152 single-DINT reads and 2 from 153; with one request in flight the second costs one more server delay per pass (1 ms delay: 2.7 to 3.6 ms per pass). v2.7.2 shows no step because it sends several small requests at every tag count. Omron and the plain Forward Open size not run.
- Windows and macOS runs: harness (`perf_agent.py`, `perf_coord.py`) built, not yet used.

# Phase 9 Linux runs, 2026-11-23 to 24

Dell Precision Tower 3420, i5-6500, 4 cores, 32 GB, Debian, Linux 7.1.3. Release builds, no sanitizers.
HEAD `9cd4630f` (`v2.7.2-227-g9cd4630f`, branch `ready_next_release_v2_7_3`); v2.7.2 `7712ed7f`.
Every run: deep idle blocked before and after.

## Items

| Item | Result | Note |
|---|---|---|
| 6 L81 connection ramp | pass 2026-11-29 | 1 to 8 connections, 24.0k to 25.3k ops/s, 0 errors; Forward Close warnings at teardown (Open problems) |
| 7 CIP ramp | pass 2026-11-29 | HEAD only; 426 ms median at 200000 tags; table below |
| 8 Modbus ramp | pass 2026-11-29 | 1 and 8 connections, 50 to 50000 tags, no failures; stop rule not reached (server peak 92.1%). The 2026-11-24 failure at 50000 is fixed |
| 10 v2.7.2 vs HEAD | **WORSE cells** | Modbus 0 of 192 (2026-11-29, HEAD `25d734f1`); Logix scale 158 of 192 (2026-11-29); Logix release 212 of 252, fairness-matrix Logix 70 of 84 and Micro800 70 of 84 (all 2026-11-29 to 30); CIP CPU per op +15 to +25%, open |
| 11 Fairness thresholds | gate agreed 2026-11-24 | every tag within 1 op of the median; HEAD meets it in Modbus and CIP (200 tags) single-thread cells; see Fairness |
| 13 Allocation counts | **no numbers** | all steps `rc=1`, columns blank |
| 14 Fairness and Modbus scale | run | Modbus scale rerun 2026-11-29: 0 WORSE of 192; fairness matrix 2026-11-30 (Logix, Micro800, Modbus at 200 tags, 5 rounds); Modbus scale (old); Modbus fairness spot check (2 runs); CIP fairness at 200 tags; rerun after the stagger 2026-11-29 (below); Micro800 not run |
| 15 Final numbers | run | Logix scale 158 and release 212 WORSE (2026-11-29 to 30) |
| 18 Windows and ARM CI | done | CI green on all platforms 2026-11-29 (runs 46232717564, 46233197031) |

## Ramps (HEAD only), median read pass

| Tags | CIP ms | CIP client % | Modbus 1 conn ms | Modbus 8 conn ms |
|---|---|---|---|---|
| 50 / 200 | 0.39 | 187 | 2.18 | 1.17 |
| 500 / 2000 | 3.35 | 251 | 12.05 | 5.84 |
| 5000 / 20000 | 40.8 | 241 | 121.6 | 50.6 |
| 50000 / 200000 | 426 | 241 | 1457 | 509 |

- Columns: CIP 200, 2000, 20000, 200000 tags; Modbus 50, 500, 5000, 50000. Both run 2026-11-29 on HEAD `25d734f1` plus doc edits, deep idle blocked before and after.
- CIP, 1 connection, no server delay: 0 failures. Median tags/s 515k, 597k, 491k, 470k (200000 tags); server 22% of a core at 200000. Client peak RSS about 1 GB at 200000 tags (5.1 KB per tag). Near linear: 20000 to 200000 tags is 10.4 times the time. Same as 2026-11-24 (427 ms at 200000).
- Modbus 50000 tags, 1 connection: 2026-11-24 gave `PLCTAG_STATUS_PENDING` failures, a 4966 ms median and a 64.9 s slowest pass. On 2026-11-29 (after the Modbus fixes): 0 failures, 1457 ms median, 1485 ms slowest.
- Item 8 stop rule (`modbus_server` at 95% of a core): not reached. 2026-11-29 peaks: 57% at 1 connection, 92.1% at 8 connections (5000 and 50000 tags), so 8 connections is near the server's ceiling.
- Modbus 8 connections, median tags/s: 42.7k (50 tags), 85.6k, 98.7k, 98.3k (50000); client 214%, server 92% at 50000. 1 connection: 22.9k, 41.5k, 41.1k, 34.3k.
- No v2.7.2 baseline exists for the ramps.

## Matrices, v2.7.2 (A) vs HEAD (B)

| Run | Cells | WORSE | better | same | Median ops/s change in WORSE | Median us/op | Worst us/op |
|---|---|---|---|---|---|---|---|
| Modbus scale (2026-11-29) | 192 | 0 | 192 | 0 | n/a | -34% | -7.3% |
| Logix scale (2026-11-29) | 192 | 158 | 26 | 8 | -0.8% | +19.8% | +73.6% |
| Logix release (2026-11-29) | 252 | 212 | 34 | 6 | -2.0% | +24.6% | +107.3% |
| Fairness matrix, Logix (2026-11-30) | 84 | 70 | 10 | 4 | -1.1% (all 140 WORSE of 252) | +19% | +97.4% |
| Fairness matrix, Micro800 (2026-11-30) | 84 | 70 | 3 | 11 | | +16% | |
| Fairness matrix, Modbus (2026-11-30) | 84 | 0 | 84 | 0 | n/a | -32% | n/a |

- Modbus (2026-11-29, HEAD `25d734f1`, deep idle blocked before and after): all 192 cells better. ops/s within -3.8% to +4.1% of v2.7.2 (median +0.4%, "same" everywhere); us/op -7% to -63% (median -34%); memory same except 1 cell better. The 1 ms server delay caps throughput, so this matrix shows CPU cost, not capacity. The 2026-11-24 run (14 WORSE) predates the Modbus fixes.
- Logix scale (2026-11-29, HEAD `25d734f1`, deep idle blocked before and after): 158 WORSE (88 sync, 70 async), 26 better, 8 same; the 2026-11-24 run gave 154/28/10. 14 WORSE cells lose more than 5% ops/s, 3 more than 10%, mostly 1000-tag async on 8 connections. Worst: async write 1000x2, 8 connections, -15.0% ops/s, +51.2% us/op; async write 1000x1, 8 connections, -13.1%, +70.5%. Better cells: median -15.5% us/op. The 88 sync WORSE cells are not explained by the poll phase.
- Logix release (2026-11-29 to 30, `--release-matrix=logix`, 3 rounds, 0.3 ms delay): 212 WORSE (121 sync), 34 better, 6 same. 27 cells lose more than 5% ops/s, 1 more than 10%. Worst: async read 250x1, 5 connections, -10.7% ops/s, +75.9% us/op; worst CPU +107%.
- Fairness matrix (`--fairness-matrix`, 200 tags, 1 ms delay, 5 rounds, 2026-11-29 to 30; 252 cells = 84 per protocol): Modbus all 84 better (-32% us/op); Logix 70 of 84 WORSE, Micro800 70 of 84 WORSE. 6 cells lose more than 5% ops/s, none more than 10%; worst async read 200x1, 8 connections, -8.4%, +97.4% us/op. 0 errors on either side in all runs.
- **CIP CPU per op, all three matrices:** +15 to +25% (median), ops/s within about 2%. It grows with connections: c +8% at 1 connection, +12% at 2, +26% at 3, +30% at 4, +35% at 5; d (Logix) -1% at 1 and +35 to +39% at 3 to 8. Async worse than sync (b +27/+11, c +36/+17, d +46/+10). Sync cells are WORSE too (b 88, c 121, d 38), so it is not the poll phase. Not yet profiled at the time of writing.
- Fairness matrix, HEAD side, worst `tag_cv`: Logix 2.13%, Micro800 1.10%, Modbus 1.73% (v2.7.2 worst 10.6%); lowest `conn_window_min_max` 0.897, 0.897, 0.898. Counts per tag are in the hundreds to thousands, so the ±1 rule is judged by `test_fairness`, not here.
- Not separated: the async poll-phase effect. No cell was rerun with `--poll-ms=0`.
- Every WORSE cell, with medians and ranges: `WORSE_cells.md`. Medians per cell: `*/summary*.csv`.

## Fairness spot check, Modbus only

84 configurations, 3 rounds (2026-11-24, deep idle blocked before and after). HEAD vs v2.7.2: 50 better, 28 same, 6 WORSE.
The WORSE cells are async 1000x4 and a few more; ops/s within about 2%, client us/op +22%, as in the scale matrix.

| Measure | A (v2.7.2) | B (HEAD) |
|---|---|---|
| `tag_cv` worst, 1 thread (%) | 3.47 | 3.71 |
| `tag_cv` worst, several threads (%) | 3.20 | 3.71 |
| `window_min_max` lowest | 0.800 | 0.800 |
| `conn_window_min_max` lowest | 0.940 | 0.960 |

- Cells with `tag_cv` over 1%: 52 of 84 on A, 58 on B, so a 1% CV gate does not fit this grid.
- `window_min_max` is exactly 0.800 on both, at async read 1000x4, 1 connection: no margin. Probably quantisation at 4 threads; not verified.
- Micro800 fairness not run.

### Repeat of the spot check (2026-11-24 to 25)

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

### CIP (Logix) fairness at 200 tags (2026-11-26)

An earlier 10000-tag run is dropped: at 1 ms server delay most cells gave under 5 ops per tag, so the ±1 rule could not be judged. 84 configurations, 3 rounds, `--fairness-tags=200`, build `f0ba6b58` (merged HEAD plus the uncommitted test edits), deep idle blocked before and after.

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

Implemented in `stats_assess_fairness()` (`src/tests/utils/stats.c`): `test_fairness` and `test_auto_read` fail when a tag is more than 1 op from the median of its connection; CV and min/max are printed only. A strict max − min ≤ 1 failed healthy simulator runs (ControlLogix and Omron: 50, 51 and 52 reads per tag, because tags start at different points in the first period; and the test counted from each tag's creation, see 2026-11-29), so the rule is ±1 of the median. Simulator suite with the gate: 442 of 442 on 2026-11-28. With several connections `test_fairness` gates each connection, not the total.

## Open problems

| Where | Problem |
|---|---|
| `run_tag_ramp.py` alloc step | Prints `# alloc_count did not load: a -static test binary, or a sanitizer build` although `alloc_count exit: … allocs` totals print and `ldd test_many_tags` shows a dynamic libc. Every step returns 1. |
| (fixed 2026-11-30) `session_forward_close` on the L81 | At teardown the PLC answered the unconnected Forward Close with a connected-data packet (EIP 0x70 for 0x6f), a reply to a tag request still in flight: "Forward Close exchange failed PLCTAG_ERR_BAD_DATA", 24 per connection step. Fix: new exchange state `EX_DRAIN` in `exchange_step()` reads past 0x70 packets while an unconnected request waits. Rerun of #6 on the L81: no Forward Close warnings, 25.1k ops/s peak. No unit test: `ab_server` cannot send the stray packet. |
| `CMakeLists.txt:72` | `USE_MEM_SANITIZERS` defaults to 1. Release binaries have no ASan symbols (checked with `nm`), but the default is easy to trip over. |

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

### Zero server delay (client limit)

Same method, `--delay-ms=0`. One trial per cell, bisection stops within 10%. Modbus was rerun on the final
code on 2026-11-29 (HEAD `25d734f1` plus doc edits, deep idle blocked before and after); CIP is from the
earlier run on HEAD `743ffca9` plus uncommitted fixes (the Modbus fixes do not touch CIP).

| protocol | period ms | v2.7.2 tags | HEAD tags | client CPU % (v2.7.2 / HEAD) |
|---|---|---|---|---|
| Modbus | 50 | 2200 | 2200 | 174 / 73 |
| Modbus | 100 | 4000 | 4400 | 171 / 73 |
| Modbus | 250 | 9600 | 10400 | 176 / 75 |
| Modbus | 1000 | 27200 | 35200 | 163 / 80 |
| CIP | 50 | 14400 | 12000 | 218 / 182 |
| CIP | 100 | 25600 | 27200 | 216 / 183 |
| CIP | 250 | 60800 | 70400-89600 (3 repeats; first run 35200) | 216 / 180 |
| CIP | 1000 | 96000 | 96000 | 185 / 175 |

- Modbus: HEAD equal or better everywhere, about 2.3x less client CPU. v2.7.2's 250 and 1000 ms limits were set by timeouts (`rc -1`), the known v2.7.2 hang at high tag counts. HEAD at 1000 ms gave 38400 on 2026-11-28 and 35200 on 2026-11-29, so run-to-run spread is about 9% there.
- CIP 250 ms: the first run gave HEAD 35200. Three repeats on HEAD (start 25600) gave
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

## CPU per op, CIP, profile (2026-11-30)

Cell: Logix, async read, 200 tags, 8 connections (`--group-by=tag`), 1 ms server delay, 10 s, deep idle blocked before and after. `perf record` plus an `LD_PRELOAD` call counter, v2.7.2 (A) vs HEAD `25d734f1` plus the Forward Close drain (B).

| Per op | A | B |
|---|---|---|
| us/op | 7.5 to 9.2 | 16.2 to 16.3 |
| client CPU | 58 to 66% | 110% |
| `send` | 0.08 | 0.99 |
| `read` | 0.24 | 2.9 |
| `poll` | 0 | 1.15 |
| `recv` | 0 | 0.16 |
| `clock_gettime` | 2.0 | 22.9 |
| `pthread_mutex_lock` | 45 | 53 |

- First reading, wrong: the `send` count looked like one packet per read. It is not. Logging `take_batch()` (temporary, removed) shows HEAD packs correctly: batches alternate 1 tag, then 24 (7291 of size 1 and 7279 of size 24 in 3 s), about 12.5 reads per packet, the same as v2.7.2. All requests allow packing, 3984 bytes of space, no stop on size or reply budget.
- The extra `send`, `read` and `poll` calls are the wake channel. `session_add_request()` calls `socket_wake()` for every queued request. While an exchange is in flight the handler still polls the wake pipe, so each add ends the wait, drains the pipe (2 reads), clears `wake_pending`, runs a whole handler pass (mutex, purge, step, clock) and polls again. That is about one pass per tag read. `socket_wake()` already skips the write while a wake is unread, but the handler clears the flag every time.
- Not yet fixed. Waking only on the empty to non-empty transition needs a second change, because the handler relies on those wakes to start the next batch after an exchange completes: it waits when its step makes no state change.
- Sync read, 200 tags, 1 connection: 114 vs 101 us/op (+13%), same ops/s. B did 634 `clock_gettime` per op against 2: `tag_tickler_func` (`lib.c`) read the clock once per tag on every pass for the idle check, and every connection event wakes the tickler (about 2 passes per op), so each op cost 200 tags x 2 reads. Fix 2026-11-30: one `time_ms()` per pass. Calls per op 420 to 38 (sync), 23 to 7 (async). The matrix cell (`run_perf_compare.py`, 5 rounds) went from +8.5% WORSE to same: 96.5 vs 96.0 us/op. The async cell is unchanged (+73.5% us/op, -4.2% ops/s): packing is the cause there.
- Still open: B does 2 sends, 2 recvs and about 4 `poll` calls per sync op against A's 1 send and 1 `select`, and the tickler scans every tag about twice per op because every connection event wakes it. CIP has no random start offset (Modbus only, `modbus.c`); `perf_benchmark` async does not use auto-read.
