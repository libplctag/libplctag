#!/usr/bin/env python3
#
# Runs one MVP system test (docs/MVP_tests.md, S, W and X): starts each of the test's ab_servers on a free port,
# runs "<program> <test> <port> [<port>...]", stops the servers.  Exits with the test's exit code.
#
# A test controls its servers by printing "@start <n>" or "@stop <n>" on stdout; the runner does it and
# answers "ok" on the test's stdin.  "@stop" kills the server, as a crash would.  Other lines are echoed.
#
# Usage: run_mvp_tests.py <ab_server> <program> <test>
#
# Old programs (docs/MVP_plan.md, Phase 9) take their own arguments instead:
#   run_mvp_tests.py <ab_server> <program> --old "<server flags>" [<arg>...]
# starts one ab_server with only those flags (none if the string is empty) and runs "<program> <arg>...",
# with {PORT} in each argument replaced by the server's port.  A --port=<n> flag fixes the port, for a program that
# names its own gateway; such a test must run serially.

import re
import socket
import subprocess
import sys
import time

DEFAULT_TAGS = [
    "--tag=TestSINT:SINT[1]", "--tag=TestINT:INT[1]", "--tag=TestDINT:DINT[1]", "--tag=TestLINT:LINT[1]",
    "--tag=TestREAL:REAL[1]", "--tag=TestLREAL:LREAL[1]", "--tag=TestArr:DINT[10]", "--tag=Big:DINT[2000]",
]

# servers per test, one list of extra flags each; default one server, no extra flags.  LATE: not started at first.
LATE = "late"
SERVERS = {
    "S3": [["--delay-ms=200"]],
    "S8": [["--delay-ms=1000"]],
    "S9": [["--delay-ms=200"]],
    "S10": [["--delay-ms=1000"]],
    "S11": [["--delay-ms=500"]],
    "S16": [["--delay-ms=2000"]],
    "S17": [["--delay-ms=500"]],
    "S19": [["--delay-ms=2000"]],
    "S20": [["--delay-ms=2000"]],
    "S21": [],
    "S25": [[LATE, "--startup-close-ms=1000"]],
    "S26": [["--no_reply=1"]],
    "S27": [["--close-every=3"]],
    "S28": [["--link_offline=2"], ["--out_of_connections=2"]],
    "S31": [[], []],
    "S33": [],
    "S34": [["--tag=TestSTRING:STRING[2]"]],
    "X1": [["--delay-ms=5", "--close-every=50"]],
    "X2": [["--delay-ms=5", "--close-every=50"]],
    "X3": [["--delay-ms=5", "--close-every=50"]],
    "X4": [[] for _ in range(10)],
}

# tests that need a fixed port
PORTS = {"W1": 44818}


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_listening(port, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def start(server, port, flags):
    return start_flags(server, port, ["--plc=ControlLogix", "--path=1,0"] + DEFAULT_TAGS + flags)


def start_flags(server, port, flags):
    proc = subprocess.Popen([server, "--port=%d" % port] + flags, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not wait_listening(port, 10):
        proc.kill()
        raise RuntimeError("ab_server did not start on port %d" % port)
    return proc


def stop(proc):
    if proc and proc.poll() is None:
        proc.kill()
        proc.wait()


def run_old(server, program, flags, args):
    flags = flags.split()
    fixed = [f for f in flags if f.startswith("--port=")]
    port = int(fixed[0][len("--port="):]) if fixed else free_port()
    flags = [f for f in flags if not f.startswith("--port=")]
    proc = start_flags(server, port, flags) if flags else None
    try:
        return subprocess.call([program] + [a.replace("{PORT}", str(port)) for a in args])
    finally:
        stop(proc)


def main():
    server, program, test = sys.argv[1], sys.argv[2], sys.argv[3]
    if test == "--old":
        return run_old(server, program, sys.argv[4], sys.argv[5:])
    specs = SERVERS.get(test, [[]])
    ports = [PORTS.get(test) or free_port() for _ in specs] or [free_port()]
    procs = [None] * len(specs)

    try:
        for n, flags in enumerate(specs):
            if LATE not in flags:
                procs[n] = start(server, ports[n], flags)

        prog = subprocess.Popen([program, test] + [str(p) for p in ports], stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, text=True)
        for line in prog.stdout:
            m = re.match(r"@(start|stop) (\d+)$", line.strip())
            if not m:
                print(line, end="", flush=True)
                continue
            n = int(m.group(2))
            stop(procs[n])
            procs[n] = start(server, ports[n], [f for f in specs[n] if f != LATE]) if m.group(1) == "start" else None
            prog.stdin.write("ok\n")
            prog.stdin.flush()
        return prog.wait()
    finally:
        for proc in procs:
            stop(proc)


if __name__ == "__main__":
    sys.exit(main())
