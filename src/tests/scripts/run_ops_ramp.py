#!/usr/bin/env python3
"""ops/sec, CPU/op and memory ramp (ephemeral_docs/perf_plan.md).

One ab_server, ControlLogix, no delay, holding perfTag0..perfTag<max N - 1>, each a DINT[1].
For every tag count N and connection count C with N divisible by C (and C <= N),
perf_benchmark runs one async thread that busy waits (--poll-ms=-1), reads N tags,
tag i from server tag perfTag<i> (--tag-index), spread round-robin over C connection groups
(--group-by=tag), for --duration seconds.  Each cell runs --repeats times; the table shows
the mean of ops/s, CPU us/op, peak RSS and RSS growth.

Usage:
  run_ops_ramp.py --bin-dir=~/tmp/libplctag_builds/release/bin_dist [--tags=1,2,5,...] [--conns=1,2,5,10,20]
      [--duration=5] [--repeats=3] [--csv=out.csv]
"""

import argparse
import csv
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_perf_compare import int_list, stop_server, wait_port  # noqa: E402

PORT = 44870
TAGS = (1, 2, 5, 10, 100, 200, 500, 1000)
CONNS = (1, 2, 5, 10, 20)
FIELDS = ("ops_per_sec", "cpu_us_per_op", "peak_rss_kb", "rss_growth_kb")


def cells(tags, conns):
    return [(n, c) for n in tags for c in conns if c <= n and n % c == 0]


def run_one(args, n, c):
    base = f"protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&elem_count=1&name=perfTag"
    cmd = [str(args.bin_dir / "perf_benchmark"), "--mode=async", "--threads=1", f"--groups={c}", f"--tags={n}",
           "--group-by=tag", "--poll-ms=-1", "--tag-index", f"--duration={args.duration}", f"--tag={base}"]
    out = subprocess.run(cmd, capture_output=True, text=True, timeout=args.duration + 120)
    lines = [ln for ln in out.stdout.splitlines() if ln and not ln.startswith("#")]
    if out.returncode != 0 or not lines:
        print(f"  FAILED rc={out.returncode}: {out.stderr.strip()[-300:]}", flush=True)
        return None
    header = ("mode,connection_groups,threads,tags,tags_per_thread,duration_ms,total_ops,ops_per_sec,cpu_load_pct,"
              "fairness_cv,fairness_min_max_ratio,op,errors,p50_us,p95_us,p99_us,max_us,cpu_us_per_op,rss_growth_kb,"
              "create_ms,prime_ms,window_min_max,window_cv,conn_window_min_max,tag_cv,tag_std_dev,window_s,"
              "mutex_waits_per_op,mutex_wait_us_per_op,peak_rss_kb").split(",")
    row = dict(zip(header, lines[-1].split(",")))
    if int(row["errors"]) != 0:
        print(f"  {row['errors']} errors", flush=True)
    return {k: float(row[k]) for k in FIELDS}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--bin-dir", type=Path, required=True, help="holds perf_benchmark and ab_server")
    p.add_argument("--tags", type=int_list, default=TAGS)
    p.add_argument("--conns", type=int_list, default=CONNS)
    p.add_argument("--duration", type=int, default=5)
    p.add_argument("--repeats", type=int, default=3)
    p.add_argument("--csv", type=Path)
    p.add_argument("--server-settle-s", type=float, default=2.0, help="wait after the server listens")
    p.add_argument("--self-check", action="store_true")
    args = p.parse_args()

    if args.self_check:
        cs = cells(TAGS, CONNS)
        assert (5, 2) not in cs and (1, 2) not in cs and (1000, 20) in cs and (10, 10) in cs
        assert len(cs) == 29, len(cs)
        print("self-check ok")
        return 0

    cmd = [str(args.bin_dir / "ab_server"), "--plc=ControlLogix", f"--port={PORT}", "--path=1,0"]
    cmd += [f"--tag=perfTag{i}:DINT[1]" for i in range(max(args.tags))]
    log = tempfile.TemporaryFile()
    server = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=log)
    results = []
    try:
        wait_port(PORT, server)
        time.sleep(args.server_settle_s)  # ponytail: fixed settle time after the port opens
        todo = cells(args.tags, args.conns)
        for k, (n, c) in enumerate(todo, 1):
            runs = []
            for r in range(args.repeats):
                print(f"[{k}/{len(todo)}] tags={n} conns={c} run {r + 1}", flush=True)
                res = run_one(args, n, c)
                if res:
                    runs.append(res)
            mean = {f: sum(x[f] for x in runs) / len(runs) for f in FIELDS} if runs else {f: float("nan") for f in FIELDS}
            results.append({"tags": n, "conns": c, "runs_ok": len(runs), **mean})
    finally:
        stop_server(server, log)
        log.close()

    print(f"\n{'tags':>6} {'conns':>5} {'ok':>3} {'ops/s':>10} {'cpu us/op':>10} {'peak RSS KB':>12} {'RSS growth KB':>14}")
    for r in results:
        print(f"{r['tags']:>6} {r['conns']:>5} {r['runs_ok']:>3} {r['ops_per_sec']:>10.0f} {r['cpu_us_per_op']:>10.2f}"
              f" {r['peak_rss_kb']:>12.0f} {r['rss_growth_kb']:>14.0f}")
    if args.csv:
        with open(args.csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(results[0]))
            w.writeheader()
            w.writerows(results)
    return 0 if all(r["runs_ok"] == args.repeats for r in results) else 1


if __name__ == "__main__":
    sys.exit(main())
