#!/usr/bin/env python3
"""Run one perf plan on several hosts through perf_agent.py, one host at a time, and collect the results.

  perf_coord.py info  --hosts=HOSTS.json [--only=mac,win] [--plc=IP]
  perf_coord.py run   PLAN.json --hosts=HOSTS.json --into=DIR [--only=mac,win]

HOSTS.json names each host, how to reach it, and where its repo is:

  {"linux": {"ssh": null,              "repo": "/home/kyle/Projects/libplctag", "python": "python3"},
   "mac":   {"ssh": "kyle@mac.local",  "repo": "/Users/kyle/Projects/libplctag", "python": "python3"},
   "win":   {"ssh": "kyle@win-laptop", "repo": "C:/Users/kyle/libplctag",        "python": "python"}}

"ssh": null runs the agent locally.  Hosts run in turn, because a hardware plan needs the PLC to
itself.  A host whose results are already in DIR/<host>/<job>/done is skipped, and one that fails
its check (on battery, Wi-Fi route, PLC unreachable, deep idle allowed) is skipped with the reason,
so after fixing it (docking the other laptop, say) the same command picks up what is left.
Results land in DIR/<host>/<job>/.
"""
import argparse
import io
import json
import subprocess
import sys
import tarfile
from pathlib import Path


def agent_cmd(h, *args):
    cmd = [h["python"], f"{h['repo']}/src/tests/scripts/perf_agent.py", *args]
    # ssh hands the remote shell one string; repo paths must not hold spaces.
    return ["ssh", "-o", "BatchMode=yes", h["ssh"], " ".join(cmd)] if h.get("ssh") else cmd


def safe_extract(data, into):
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as t:
        for m in t.getmembers():
            if m.name.startswith(("/", "\\")) or ".." in Path(m.name).parts or not (m.isfile() or m.isdir()):
                raise ValueError(f"unsafe path in results: {m.name}")
        t.extractall(into)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("cmd", choices=["info", "run"])
    p.add_argument("plan", nargs="?")
    p.add_argument("--hosts", required=True, type=Path)
    p.add_argument("--only", help="comma separated host names")
    p.add_argument("--plc")
    p.add_argument("--into", type=Path)
    args = p.parse_args()

    hosts = json.loads(args.hosts.read_text())
    names = args.only.split(",") if args.only else list(hosts)
    unknown = [n for n in names if n not in hosts]
    if unknown:
        p.error(f"unknown hosts: {unknown}")

    if args.cmd == "info":
        for n in names:
            r = subprocess.run(agent_cmd(hosts[n], "check", *([f"--plc={args.plc}"] if args.plc else [])),
                               capture_output=True, text=True)
            print(f"== {n} (rc={r.returncode})\n{r.stdout.strip() or r.stderr.strip()}")
        return 0

    if not args.plan or not args.into:
        p.error("run needs PLAN and --into")
    plan_text = Path(args.plan).read_text()
    plan = json.loads(plan_text)
    status = {}
    for n in names:
        h = hosts[n]
        dest = args.into / n
        if (dest / plan["job"] / "done").exists():
            status[n] = "already collected"
            continue
        check = subprocess.run(agent_cmd(h, "check", *([f"--plc={plan['plc']}"] if plan.get("plc") else [])),
                               capture_output=True, text=True)
        if check.returncode != 0:
            try:
                why = "; ".join(json.loads(check.stdout)["problems"])
            except (ValueError, KeyError):
                why = (check.stderr or check.stdout).strip()[-300:] or f"rc={check.returncode}"
            status[n] = f"skipped: {why}"
            print(f"== {n}: {status[n]}", flush=True)
            continue
        print(f"== {n}: running {plan['job']}", flush=True)
        rc = subprocess.run(agent_cmd(h, "run", "-"), input=plan_text, text=True).returncode
        # fetch even a failed or partial job: its logs say why, and a rerun resumes it.
        got = subprocess.run(agent_cmd(h, "results", plan["job"]), capture_output=True)
        if got.returncode == 0:
            dest.mkdir(parents=True, exist_ok=True)
            safe_extract(got.stdout, dest)
        status[n] = "done" if rc == 0 else f"failed rc={rc}" + ("" if got.returncode == 0 else ", results not fetched")
    print("\n".join(f"{n}: {s}" for n, s in status.items()))
    return 0 if all(s in ("done", "already collected") for s in status.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
