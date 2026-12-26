# 2.7.4 performance against 2.7.3, 2026-12-25 to 26

**Result: no regression found.** Every case that was slower on 2.7.4 by the verdict rule came out the same when it
was repeated, except one Modbus CPU case that was not repeated. ControlLogix and Micro800 async operations use about
2% less CPU.

## Setup

| | |
|---|---|
| A | 2.7.3, commit `1db46c3f`, Release |
| B | 2.7.4, commit `e8a7d5b9`, Release |
| Benchmark source, simulators, scripts | `e8a7d5b9` for both sides |
| Host | Dell Precision Tower 3420, i5-6500, 4 cores, 32 GB, Debian, Linux 7.3.9, gcc 16.2.0 |

- Verdict rule: WORSE or better when the medians differ by more than 5% and the A and B ranges do not overlap.
- Runs alternate A B B A. Deep CPU idle was blocked before and after every step.
- 0 failed runs and 0 operation errors in every step.
- The 2.7.3 results in `../2.7.3_release` used an older kernel (7.1.3). Compare A with B here, not across directories.
- Commits after `e8a7d5b9` were not measured. The later length checks in CIP path encoding run only when a connection
  is created.

## Matrices

| Matrix | Simulator delay | Rounds | Cases | ops/s WORSE / better / same | CPU us/op WORSE / better / same | Memory |
|---|---|---|---|---|---|---|
| `scale_modbus` | 1 ms | 3 | 192 | 0 / 0 / 192 | 1 / 0 / 191 | same |
| `scale_logix` | 1 ms | 3 | 192 | 2 / 1 / 189 | 0 / 3 / 189 | same |
| `release_logix` | 0.3 ms | 3 | 252 | 1 / 0 / 251 | 0 / 3 / 249 | same |
| `fairness` (ControlLogix, Micro800, Modbus) | 1 ms | 3 | 252 | 1 / 0 / 251 | 0 / 6 / 246 | same |
| `auto_logix` | 0.3 ms | 3 | 56 | 0 / 2 / 54 | 0 / 3 / 53 | same |
| `scale_modbus_async_poll0` | 1 ms | 3 | 96 | 0 / 0 / 96 | not judged | same |
| `scale_logix_async_poll0` | 1 ms | 3 | 96 | 1 / 2 / 93 | not judged | same |

The `_poll0` matrices repeat the async cases without the benchmark's 1 ms wait between checks of the tags. They show
how fast the library can go. Judge them by ops/s only: without the wait, CPU per operation measures the benchmark's
own loop.

Medians for every case and side are in `<matrix>/summary*.csv`.

## Every WORSE case

| Case | First result | Repeat | Conclusion |
|---|---|---|---|
| ControlLogix async read, 100 tags, 1 thread, 1 connection | ops/s -17.8% (smoke run: -14.5%) | no poll wait: +0.2% | benchmark's poll wait |
| ControlLogix async write, 100 tags, 1 thread, 1 connection | ops/s -14.3% | no poll wait: 0.0% | benchmark's poll wait |
| ControlLogix async read, 250 tags, 1 thread, 1 connection, 0.3 ms delay | ops/s -28.3% | no poll wait: +0.3% | benchmark's poll wait |
| ControlLogix sync write, 200 tags, 8 threads, 8 connections | ops/s -5.0% | 10 rounds: -2.4% at 1 ms delay, +0.2% at 0 ms | same |
| ControlLogix async read, 1000 tags, 2 threads, 1 connection, no poll wait | ops/s -6.6% | 10 rounds: +2.7% | same |
| Modbus async read, 100 tags, 8 threads, 2 connections | CPU +5.3%, ops/s -0.1% | CPU not repeated | probably noise |

Poll wait: the benchmark starts every tag, checks them every 1 ms and starts the next pass when all are done. A pass
that ends just after a check waits for the next one, so a tiny timing change can cost up to 1 ms per pass. The same
effect is described in the 2.7.3 results.

## CPU per operation

Median change over all cases of a kind, 2.7.4 against 2.7.3, with the 1 ms poll wait:

| Protocol | Async | Sync |
|---|---|---|
| ControlLogix, `release_logix` | -1.8 to -2.3% | 0.0 to +0.3% |
| ControlLogix, `scale_logix` | -0.8 to -1.9% | 0.0 to +0.4% |
| ControlLogix, `fairness` | -1.8 to -2.4% | -0.2 to +0.3% |
| Micro800, `fairness` | -1.7 to -3.8% | -0.2 to +0.1% |
| Modbus, `scale_modbus` | -0.2 to +0.6% | +0.1 to +0.4% |
| Modbus, `fairness` | -0.3 to +0.6% | -0.5 to +0.9% |

- Each range is over the thread counts.
- The async gain is small but steady: 124 of the 126 async cases in `release_logix`, and all 84 in `fairness` for
  ControlLogix and Micro800, use less CPU or the same.
- Modbus varies most from run to run, mostly sync with 4 threads and async with 8. Single cases there moved from
  -13% to +16% with overlapping ranges, in both directions.

## Auto-sync reads

32 of the 56 cases keep the requested period on both versions. In the other 24 the client cannot keep up, and 2.7.4
is 0.8 to 7.5% faster in all of them (median 2.1%).

## Maximum load

Most auto-read tags that all read on time, no simulator delay, 10 s runs, one trial each. The search stops within 10%.

| Period ms | Modbus 2.7.3 | Modbus 2.7.4 | ControlLogix 2.7.3 | ControlLogix 2.7.4 |
|---|---|---|---|---|
| 50 | 2400 | 2400 | 30400 | 30400 |
| 100 | 4800 | 4800 | 60800 | 64000 |
| 250 | 11200 | 11200 | 96000 | 96000 |
| 1000 | 38400 | 38400 | 96000 | 96000 |

The ControlLogix difference at 100 ms is inside the search step.

## Allocations and tag ramp (2.7.4 only)

1 connection, 1 thread, no simulator delay. Both runs pass.

| Protocol | Tags | Median read pass ms | Allocs per create | Allocs per read |
|---|---|---|---|---|
| CIP | 200 | 0.35 | 29.1 | 0.0000 |
| CIP | 2000 | 3.13 | 29.0 | 0.0001 |
| CIP | 20000 | 38.7 | 29.0 | 0.0003 |
| CIP | 200000 | 376 | 29.0 | 0.0004 |
| Modbus | 50 | 2.18 | 19.5 | 0.0001 |
| Modbus | 500 | 12.1 | 19.1 | 0.0000 |
| Modbus | 5000 | 113 | 19.1 | 0.0000 |
| Modbus | 50000 | 1371 | 19.1 | 0.0000 |

Repeated reads allocate practically nothing, as in 2.7.3.

## Fairness

One thread, 200 tags: every tag must stay within 1 operation of the median of its connection (`tag_std_dev` at most
0.5). Both versions meet it on all three protocols.

| `fairness` matrix | ControlLogix A / B | Micro800 A / B | Modbus A / B |
|---|---|---|---|
| `tag_std_dev` max, 1 thread (ops) | 0.43 / 0.49 | 0.50 / 0.50 | 0.50 / 0.50 |
| `tag_cv` worst (%) | 1.01 / 1.01 | 1.03 / 0.94 | 2.14 / 2.07 |
| `conn_window_min_max` lowest | 0.898 / 0.898 | 0.898 / 0.898 | 0.900 / 0.900 |

## Not done

- No runs against real PLCs, on Windows or on macOS.
- Firefox and VS Code were open on the host during the runs. They load both sides alike, but add noise.
- The Modbus CPU case above was not repeated.
