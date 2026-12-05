#!/usr/bin/env python3
"""Per-host performance agent.  perf_coord.py drives it over SSH; it can also be run by hand.

  perf_agent.py info [--plc=IP]     JSON: OS, CPU, memory, load, power, deep idle, thermal, route to the PLC
  perf_agent.py check [--plc=IP]    the same, then exit 2 if the host is not fit for a perf run
  perf_agent.py run PLAN.json|-     check, build A and B, run the plan's steps; resumes a job
  perf_agent.py jobs                list finished and partial jobs
  perf_agent.py results JOB         the job directory as tar.gz on stdout
  perf_agent.py self-check

The plan is data, not code: git refs for A and B, an optional PLC address, and steps that each
pass arguments to the B tree's run_perf_compare.py.  The agent picks the binaries, servers and
output paths itself, so a plan cannot run anything else.

  {"job": "2.7.3-l81", "a": "v2.7.2", "b": "ready_next_release_v2_7_3", "plc": "10.206.1.40",
   "steps": [{"name": "l81", "args": ["--logix-attrs=protocol=ab-eip&gateway=10.206.1.40&path=1,4&plc=ControlLogix",
                                      "--release-matrix=logix", "--rounds=3", "--duration=5"]}]}

A and B are built once per commit under the agent home (default ~/perf_agent, or $PERF_AGENT_HOME):
a git worktree, a Release CMake build, and one perf_benchmark per library built from B's source.
B must be a commit the host can fetch: push it first.
"""
import ctypes
import json
import os
import platform
import re
import socket
import subprocess
import sys
import tarfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
HOME = Path(os.environ.get("PERF_AGENT_HOME", Path.home() / "perf_agent"))
SYSTEM = platform.system()
# run_perf_compare.py arguments the agent sets itself.
RESERVED = ("--a", "--b", "--out", "--summary", "--server-dir", "--mutex-shim", "--from-csv", "--self-check")
STEP_NAME = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")


def sh(cmd, **kw):
    """Output of a command, or "" if it is missing or fails."""
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=30, **kw).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return ""


# ---------------------------------------------------------------- host information

def cpu_model():
    if SYSTEM == "Linux":
        m = re.search(r"^model name\s*:\s*(.+)$", read("/proc/cpuinfo"), re.M)
        return m.group(1) if m else platform.processor()
    if SYSTEM == "Darwin":
        return sh(["sysctl", "-n", "machdep.cpu.brand_string"])
    return platform.processor()


def mem_gb():
    if SYSTEM == "Linux":
        m = re.search(r"^MemTotal:\s*(\d+)", read("/proc/meminfo"), re.M)
        return round(int(m.group(1)) / 2**20, 1) if m else None
    if SYSTEM == "Darwin":
        out = sh(["sysctl", "-n", "hw.memsize"])
        return round(int(out) / 2**30, 1) if out.isdigit() else None
    if SYSTEM == "Windows":
        class MS(ctypes.Structure):
            _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong), ("total", ctypes.c_ulonglong),
                        ("avail", ctypes.c_ulonglong), ("x", ctypes.c_ulonglong * 5)]
        ms = MS(len=ctypes.sizeof(MS))
        return round(ms.total / 2**30, 1) if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(ms)) else None
    return None


def on_ac():
    """True on mains, False on battery, None if unknown (a desktop with no power supply class)."""
    if SYSTEM == "Linux":
        supplies = list(Path("/sys/class/power_supply").glob("*"))
        mains = [s for s in supplies if read(s / "type") == "Mains"]
        return any(read(s / "online") == "1" for s in mains) if mains else None
    if SYSTEM == "Darwin":
        return "'AC Power'" in sh(["pmset", "-g", "batt"])
    if SYSTEM == "Windows":
        class PS(ctypes.Structure):
            _fields_ = [("ac", ctypes.c_byte), ("flag", ctypes.c_byte), ("pct", ctypes.c_byte), ("saver", ctypes.c_byte),
                        ("life", ctypes.c_ulong), ("full", ctypes.c_ulong)]
        ps = PS()
        if ctypes.windll.kernel32.GetSystemPowerStatus(ctypes.byref(ps)):
            return {0: False, 1: True}.get(ps.ac)
    return None


def deep_idle():
    """Linux only: "blocked", "allowed", or "none" (no cpuidle driver).  Same test as perf_env.sh."""
    if SYSTEM != "Linux":
        return None
    states = list(Path("/sys/devices/system/cpu").glob("cpu[0-9]*/cpuidle/state*"))
    if not states:
        return "none"
    count = lambda: sum(int(read(s / "usage") or 0) for s in states if int(read(s / "latency") or 0) > 10)
    before = count()
    time.sleep(1)
    return "blocked" if count() == before else "allowed"


def thermal():
    if SYSTEM != "Darwin":
        return None
    out = sh(["pmset", "-g", "therm"])
    ok = "No thermal warning level has been recorded" in out and "No performance warning level has been recorded" in out
    return "ok" if ok else out.replace("\n", " ")


def route(ip):
    """The interface traffic to ip leaves by, whether it is wireless, and its link speed."""
    r = dict(plc=ip, iface=None, wireless=None, speed_mbps=None)
    if SYSTEM == "Linux":
        m = re.search(r"\bdev (\S+)", sh(["ip", "route", "get", ip]))
        if m:
            r["iface"] = m.group(1)
            r["wireless"] = Path(f"/sys/class/net/{m.group(1)}/wireless").exists()
            speed = read(f"/sys/class/net/{m.group(1)}/speed")
            r["speed_mbps"] = int(speed) if speed.lstrip("-").isdigit() and int(speed) > 0 else None
    elif SYSTEM == "Darwin":
        m = re.search(r"interface:\s*(\S+)", sh(["route", "-n", "get", ip]))
        if m:
            r["iface"] = m.group(1)
            ports = sh(["networksetup", "-listallhardwareports"])
            wifi = re.findall(r"Hardware Port: (?:Wi-Fi|AirPort)\nDevice: (\S+)", ports)
            r["wireless"] = m.group(1) in wifi
            media = re.search(r"media:.*?\((\d+)(G?)base", sh(["ifconfig", m.group(1)]))
            if media:
                r["speed_mbps"] = int(media.group(1)) * (1000 if media.group(2) else 1)
    elif SYSTEM == "Windows":
        ps = ("$r = Find-NetRoute -RemoteIPAddress '%s' | Where-Object InterfaceAlias | Select-Object -First 1; "
              "$a = Get-NetAdapter -InterfaceIndex $r.InterfaceIndex; "
              "@{iface=$a.Name; media=[string]$a.PhysicalMediaType; bps=$a.ReceiveLinkSpeed} | ConvertTo-Json") % ip
        try:
            a = json.loads(sh(["powershell", "-NoProfile", "-Command", ps]) or "{}")
            r["iface"] = a.get("iface")
            r["wireless"] = "802.11" in (a.get("media") or "")
            r["speed_mbps"] = int(a["bps"]) // 1_000_000 if a.get("bps") else None
        except (ValueError, TypeError):
            pass
    try:
        with socket.create_connection((ip, 44818), timeout=2):
            r["reachable"] = True
    except OSError:
        r["reachable"] = False
    return r


def info(plc=None):
    load = os.getloadavg() if hasattr(os, "getloadavg") else None
    return dict(host=socket.gethostname(), system=SYSTEM, os=platform.platform(), arch=platform.machine(),
                cpu=cpu_model(), cores=os.cpu_count(), mem_gb=mem_gb(),
                load=[round(x, 2) for x in load] if load else None, on_ac=on_ac(), deep_idle=deep_idle(),
                thermal=thermal(), python=platform.python_version(),
                commit=sh(["git", "-C", str(REPO), "describe", "--always", "--dirty"]) or None,
                time=time.strftime("%Y-%m-%dT%H:%M:%S%z"), route=route(plc) if plc else None)


def problems(i):
    """Reasons this host is not fit for a perf run; empty if it is."""
    out = []
    if i["on_ac"] is False:
        out.append("on battery: connect mains power")
    if i["deep_idle"] == "allowed":
        out.append("deep CPU idle allowed: sudo sh -c 'exec 3>/dev/cpu_dma_latency; printf \"\\0\\0\\0\\0\" >&3; exec sleep 86400' &")
    if i["thermal"] not in (None, "ok"):
        out.append("thermal warning: " + i["thermal"])
    r = i.get("route")
    if r:
        if r["wireless"]:
            out.append(f"traffic to {r['plc']} leaves by wireless {r['iface']}: dock the host and turn Wi-Fi off")
        if not r["reachable"]:
            out.append(f"PLC {r['plc']} not reachable on port 44818")
    return out


# ---------------------------------------------------------------- plan

def validate(plan):
    """Raise ValueError unless the plan is well formed and passes nothing the agent sets itself."""
    for key in ("job", "a", "b", "steps"):
        if key not in plan:
            raise ValueError(f"plan has no {key!r}")
    if not STEP_NAME.match(plan["job"]):
        raise ValueError(f"bad job name {plan['job']!r}")
    names = set()
    for step in plan["steps"]:
        if not STEP_NAME.match(step.get("name", "")) or step["name"] in names:
            raise ValueError(f"bad or repeated step name {step.get('name')!r}")
        names.add(step["name"])
        for arg in step.get("args", []):
            if not isinstance(arg, str) or not arg.startswith("--") or arg.split("=", 1)[0] in RESERVED:
                raise ValueError(f"step {step['name']}: argument {arg!r} not allowed")
    return plan


# ---------------------------------------------------------------- build

def git(*args, cwd=REPO):
    return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True).stdout.strip()


def tree(ref):
    """A worktree of ref, built Release once per commit."""
    sha = git("rev-parse", f"{ref}^{{commit}}")
    path = HOME / "src" / sha[:12]
    if not path.exists():
        git("worktree", "add", "--detach", str(path), sha)
    lib = path / "build-release" / "bin_dist"
    if not (path / "build-release" / ".built").exists():
        subprocess.run(["cmake", "-S", str(path), "-B", str(path / "build-release"), "-DCMAKE_BUILD_TYPE=Release"], check=True)
        subprocess.run(["cmake", "--build", str(path / "build-release"), "-j", str(os.cpu_count() or 4)], check=True)
        (path / "build-release" / ".built").touch()
    return sha, path, lib


def bench(src, lib, out):
    """perf_benchmark from src's source, linked against the shared library in lib (performance.md, "Builds")."""
    exe = out / "perf_benchmark"
    if exe.exists():
        return exe
    if SYSTEM == "Windows":
        # shortcut: no MSVC recipe yet; build perf_benchmark by hand and put it with plctag.dll in this directory.
        sys.exit(f"perf_agent: Windows build not automated yet; place perf_benchmark.exe and plctag.dll in {out}")
    out.mkdir(parents=True, exist_ok=True)
    s = src / "src"
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-Wall", "-I", str(s), "-I", str(s / "tests/utils"), "-I", str(lib),
                    str(s / "tests/perf_benchmark/perf_benchmark.c"), str(s / "tests/utils/compat_utils.c"),
                    str(s / "tests/utils/stats.c"), f"-L{lib}", "-lplctag", f"-Wl,-rpath,{lib}", "-lm", "-lpthread",
                    "-o", str(exe)], check=True)
    return exe


# ---------------------------------------------------------------- run

def run(plan):
    validate(plan)
    host = info(plan.get("plc"))
    bad = problems(host)
    if bad:
        print("perf_agent: not fit for a perf run:\n  " + "\n  ".join(bad), file=sys.stderr)
        return 2
    job = HOME / "results" / plan["job"]
    job.mkdir(parents=True, exist_ok=True)
    (job / "plan.json").write_text(json.dumps(plan, indent=1))
    if SYSTEM == "Darwin":
        subprocess.Popen(["caffeinate", "-i", "-s", "-w", str(os.getpid())])
    if SYSTEM != "Windows":
        import resource
        resource.setrlimit(resource.RLIMIT_NOFILE, (1024, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))

    git("fetch", "--quiet", "--all", "--tags")
    a_sha, _, a_lib = tree(plan["a"])
    b_sha, b_src, b_lib = tree(plan["b"])
    a_exe = bench(b_src, a_lib, HOME / "bench" / f"{b_sha[:12]}-{a_sha[:12]}")
    b_exe = bench(b_src, b_lib, HOME / "bench" / f"{b_sha[:12]}-{b_sha[:12]}")
    (job / "build.json").write_text(json.dumps(dict(a=plan["a"], a_sha=a_sha, b=plan["b"], b_sha=b_sha), indent=1))

    for step in plan["steps"]:
        out = job / step["name"]
        if (out / "done").exists():
            print(f"perf_agent: {step['name']} already done", flush=True)
            continue
        out.mkdir(exist_ok=True)
        cmd = [sys.executable, str(b_src / "src/tests/scripts/run_perf_compare.py"), f"--a={a_exe}", f"--b={b_exe}",
               f"--out={out / 'compare.csv'}", *step.get("args", [])]
        if not any(a.startswith("--logix-attrs") for a in step.get("args", [])):
            cmd.append(f"--server-dir={b_lib}")
        if not any(a.startswith("--request-limit") for a in step.get("args", [])):
            cmd.append(f"--summary={out / 'summary.csv'}")
        (out / "env_before.json").write_text(json.dumps(info(plan.get("plc")), indent=1))
        print(f"perf_agent: {step['name']}: start {time.strftime('%H:%M:%S')}", flush=True)
        with open(out / "run.log", "w") as log:
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            for line in proc.stdout:
                log.write(line)
                print(line, end="", flush=True)
            rc = proc.wait()
        after = info(plan.get("plc"))
        (out / "env_after.json").write_text(json.dumps(after, indent=1))
        if rc != 0:
            print(f"perf_agent: {step['name']} failed rc={rc}", file=sys.stderr)
            return rc
        if problems(after):
            print(f"perf_agent: {step['name']}: conditions changed during the run, results suspect: {problems(after)}",
                  file=sys.stderr)
            return 3
        (out / "done").touch()
    (job / "done").touch()
    print(f"perf_agent: job {plan['job']} done", flush=True)
    return 0


def self_check():
    good = dict(job="j1", a="v2.7.2", b="HEAD", steps=[dict(name="s1", args=["--release-matrix=logix"])])
    assert validate(good)
    for bad in (dict(good, job="../x"), dict(good, steps=[dict(name="s", args=["--a=/bin/sh"])]),
                dict(good, steps=[dict(name="s", args=["--out=/etc/x"])]), dict(good, steps=[dict(name="s", args=["rm"])]),
                dict(good, steps=[dict(name="s"), dict(name="s")])):
        try:
            validate(bad)
            raise AssertionError(f"accepted {bad}")
        except ValueError:
            pass
    i = dict(on_ac=False, deep_idle="allowed", thermal=None,
             route=dict(plc="1.2.3.4", iface="wlan0", wireless=True, reachable=False))
    assert len(problems(i)) == 4
    assert problems(dict(on_ac=None, deep_idle="blocked", thermal=None, route=None)) == []
    print("self-check ok")


def main(argv):
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    cmd, rest = argv[0], argv[1:]
    plc = next((a.split("=", 1)[1] for a in rest if a.startswith("--plc=")), None)
    if cmd == "info":
        print(json.dumps(info(plc), indent=1))
        return 0
    if cmd == "check":
        i = info(plc)
        print(json.dumps(dict(i, problems=problems(i)), indent=1))
        return 2 if problems(i) else 0
    if cmd == "run" and rest:
        return run(json.load(sys.stdin if rest[0] == "-" else open(rest[0])))
    if cmd == "jobs":
        for j in sorted((HOME / "results").glob("*")):
            print(j.name, "done" if (j / "done").exists() else "partial")
        return 0
    if cmd == "results" and rest and STEP_NAME.match(rest[0]):
        job = HOME / "results" / rest[0]
        if not job.is_dir():
            print(f"perf_agent: no job {rest[0]}", file=sys.stderr)
            return 1
        with tarfile.open(fileobj=sys.stdout.buffer, mode="w|gz") as t:
            t.add(str(job), arcname=rest[0])
        return 0
    if cmd == "self-check":
        self_check()
        return 0
    print(__doc__, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
