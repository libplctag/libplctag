#!/usr/bin/env python3
"""Maximum sustainable load: the most auto-sync tags that all read on time at each period.

For each period, perf_benchmark --mode=auto runs --duration seconds with N tags reading every P ms.
A run is on time when all tags together make at least 90% of N * (duration / P - 1) reads (a tag's first read has no interval), the 99th percentile of the read
intervals does not exceed twice P, and there are no errors.  N doubles from --start until a run is late, then halves the gap between
the last good and the first late N until it is within 10%.  The answer is that last good N and
its read rate, N / P.  One server delay (default 1 ms) applies to every request, so compare
versions with the same --delay-ms; the absolute figures include it.

Usage:
  run_max_load.py --bench=perf/b/perf_benchmark --server-dir=build-release/bin_dist [--protocol=cip|modbus]
      [--periods=50,100,250,1000] [--duration=10] [--delay-ms=1] [--start=100] [--max-tags=200000]
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_perf_compare import int_list, stop_server, wait_port  # noqa: E402

PORT = 44870
MODBUS_PORT = 50210
ON_TIME_FRACTION = 0.9  # of the reads a perfect tag makes
MAX_GAP_PERIODS = 2     # p99 wait between two reads of a tag, in periods

# perf_benchmark CSV columns used (see its header comment)
TAGS, DURATION_MS, TOTAL_OPS, CPU_PCT, ERRORS, P99_US, MAX_US = 3, 5, 6, 8, 12, 15, 16


def parse_run(lines):
    """The CSV line of one perf_benchmark --mode=auto run, or {}."""
    for line in lines:
        f = line.split(",")
        if line.startswith("auto,") and len(f) > MAX_US:
            return dict(tags=int(f[TAGS]), duration_ms=int(f[DURATION_MS]), ops=int(f[TOTAL_OPS]),
                        cpu_pct=float(f[CPU_PCT]), errors=int(f[ERRORS]), p99_gap=float(f[P99_US]) / 1000, max_gap=float(f[MAX_US]) / 1000)
    return {}


def on_time(r, rc, period):
    """All tags together make >= 90% of the reads, 99th percentile interval at most 2 periods, no errors."""
    return (rc == 0 and "ops" in r and r["errors"] == 0
            and r["ops"] >= ON_TIME_FRACTION * r["tags"] * (r["duration_ms"] / period - 1)
            and r["p99_gap"] <= MAX_GAP_PERIODS * period)


def trial(args, tags, period):
    if args.protocol == "modbus":
        tag = f"protocol=modbus-tcp&gateway=127.0.0.1:{MODBUS_PORT}&path=1&name=hr10"
    else:
        tag = f"protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]"
    cmd = [str(args.bench), "--mode=auto", "--groups=1", "--threads=1", f"--tags={tags}", f"--duration={args.duration}",
           f"--auto-ms={period}", f"--tag={tag}"]
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, timeout=args.duration + 110)
        out, rc = p.stdout, p.returncode
    except subprocess.TimeoutExpired:  # a hung run is not on time
        out, rc = "", -1
    r = parse_run(out.splitlines())
    ok = on_time(r, rc, period)
    print(f"  period {period} ms, {tags} tags: {'on time' if ok else 'LATE'}"
          + (f" (reads {r['ops']} of {tags * (r['duration_ms'] // period - 1)}, p99 gap {r['p99_gap']:.0f} ms, worst {r['max_gap']:.0f} ms, "
             f"errors {r['errors']}, client {r['cpu_pct']:.0f}% CPU)"
             if "ops" in r else f" (no result, rc {rc})"), flush=True)
    return ok, r


def search(args, period):
    """(largest on-time tag count or 0, result of that run, smallest late count or None)."""
    good, good_r, bad, tags = 0, {}, None, args.start
    while bad is None and tags <= args.max_tags:
        ok, r = trial(args, tags, period)
        if ok:
            good, good_r, tags = tags, r, tags * 2
        else:
            bad = tags
    if bad is None:
        return good, good_r, None
    while bad - good > max(1, good // 10):
        mid = (good + bad) // 2 if good else bad // 2
        if mid <= good or mid >= bad:
            break
        ok, r = trial(args, mid, period)
        if ok:
            good, good_r = mid, r
        else:
            bad = mid
    return good, good_r, bad


def self_check():
    line = "auto,1,1,500,500.00,10000,49000,4900.0,12.50,0,0,read,0,1,2,3,150000,4.0,0,1,1,1,1,1,1,1,10,1,0,0,9000"
    r = parse_run(["# window start", line])
    assert r == dict(tags=500, duration_ms=10000, ops=49000, cpu_pct=12.5, errors=0, p99_gap=0.003, max_gap=150.0), r
    assert on_time(r, 0, 100) and not on_time(r, 1, 100)
    assert not on_time(dict(r, ops=44549), 0, 100) and on_time(dict(r, ops=44550), 0, 100)
    assert not on_time(dict(r, p99_gap=201), 0, 100) and on_time(dict(r, p99_gap=200), 0, 100)
    assert not on_time(dict(r, errors=1), 0, 100) and not on_time({}, 0, 100)
    print("self-check ok")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bench", type=Path, help="perf_benchmark to measure (one per library version)")
    p.add_argument("--server-dir", type=Path, help="holds ab_server and modbus_server")
    p.add_argument("--protocol", choices=("cip", "modbus"), default="cip")
    p.add_argument("--periods", type=int_list, default=(50, 100, 250, 1000), help="auto-sync periods in ms")
    p.add_argument("--duration", type=int, default=10, help="seconds per run")
    p.add_argument("--delay-ms", type=float, default=1.0)
    p.add_argument("--start", type=int, default=100, help="first tag count")
    p.add_argument("--max-tags", type=int, default=200000, help="stop doubling above this")
    p.add_argument("--self-check", action="store_true")
    args = p.parse_args()
    if args.self_check:
        return self_check()
    if not (args.bench and args.server_dir):
        p.error("--bench and --server-dir are required")

    if args.protocol == "modbus":
        port = MODBUS_PORT
        cmd = [str(args.server_dir / "modbus_server"), f"--listen=127.0.0.1:{port}", "--holding-registers=100", "--debug=WARN"]
    else:
        port = PORT
        cmd = [str(args.server_dir / "ab_server"), "--plc=ControlLogix", f"--port={port}", "--path=1,0",
               "--tag=TestBigArray:DINT[1000]"]
    cmd += [f"--delay-ms={args.delay_ms:g}"] if args.delay_ms else []
    print(f"server: {' '.join(cmd)}", flush=True)
    log = tempfile.TemporaryFile()
    server = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=log)
    rows = []
    try:
        wait_port(port, server)
        for period in args.periods:
            print(f"\n=== period {period} ms", flush=True)
            rows.append((period,) + search(args, period))
    finally:
        stop_server(server, log)
        log.close()

    print(f"\n{args.protocol}: maximum on-time tags, {args.duration} s runs, delay {args.delay_ms:g} ms\n")
    print(f"{'period ms':>9}  {'max tags':>9}  {'reads/s':>9}  {'client %':>8}  {'first late':>10}")
    for period, good, r, bad in rows:
        print(f"{period:>9}  {good:>9}  {good * 1000 // period:>9}  {r.get('cpu_pct', 0):>8.1f}  "
              f"{(str(bad) if bad else '> ' + str(args.max_tags)):>10}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
