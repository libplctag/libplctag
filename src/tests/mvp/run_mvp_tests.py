#!/usr/bin/env python3
#
# Runs one MVP system test (docs/MVP_tests.md, S and W): starts ab_server with the test's flags on a free port,
# runs "<program> <test> <port>", stops the server.  Exits with the test's exit code.
#
# Usage: run_mvp_tests.py <ab_server> <program> <test>

import socket
import subprocess
import sys
import time

DEFAULT_TAGS = [
    "--tag=TestSINT:SINT[1]", "--tag=TestINT:INT[1]", "--tag=TestDINT:DINT[1]", "--tag=TestLINT:LINT[1]",
    "--tag=TestREAL:REAL[1]", "--tag=TestLREAL:LREAL[1]", "--tag=TestArr:DINT[10]", "--tag=Big:DINT[2000]",
]

# extra server flags per test; None: no server
FLAGS = {
    "S3": ["--delay-ms=200"],
    "S8": ["--delay-ms=1000"],
    "S9": ["--delay-ms=200"],
    "S10": ["--delay-ms=1000"],
    "S11": ["--delay-ms=500"],
    "S16": ["--delay-ms=2000"],
    "S17": ["--delay-ms=500"],
    "S19": ["--delay-ms=2000"],
    "S20": ["--delay-ms=2000"],
    "S21": None,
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


def main():
    server, program, test = sys.argv[1], sys.argv[2], sys.argv[3]
    flags = FLAGS.get(test, [])
    port = PORTS.get(test) or free_port()
    proc = None

    if flags is not None:
        cmd = [server, "--plc=ControlLogix", "--path=1,0", "--port=%d" % port] + DEFAULT_TAGS + flags
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if not wait_listening(port, 10):
            proc.kill()
            print("ab_server did not start on port %d" % port, file=sys.stderr)
            return 1

    try:
        return subprocess.call([program, test, str(port)])
    finally:
        if proc:
            proc.terminate()
            try:
                proc.wait(5)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
