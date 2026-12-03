#!/usr/bin/env python3
"""Run the CI matrix from .github/workflows/ci.yml on this host.

On Linux:
Tier 1 = the native Linux jobs, on this host's architecture: clang, musl, 32-bit (x86_64 only),
         ASan/UBSan, TSan, Valgrind.
Tier 2 = static cross builds run under qemu-user via binfmt: s390x, ppc, sparc64, ppc64le,
         riscv64, armv7hf, armv6. Needs qemu-user-binfmt plus each target's gcc and g++.
Targets whose toolchain is missing are reported as SKIP, not FAIL.

Every test step runs in its own user+network+PID namespace (no root needed), so
the default EtherNet/IP port 44818 and the runner's `pkill -f ab_server` sweep
stay private to one job and never hit another job or your own debugging session.

On macOS:
Tier 1 = the native macOS jobs: Apple clang plain, ASan/UBSan and TSan.  macOS has no
namespaces, so these run one at a time and share the default port with anything else on the
Mac: do not run the simulator suite yourself at the same time.  For the Linux jobs on a Mac,
use run_local_matrix_vm.sh, which runs this script in a Linux VM.

Build dirs are kept between runs for incremental builds; pass --fresh to reconfigure.

  run_local_matrix.py --list
  run_local_matrix.py                    # all tier-1 targets, one at a time
  run_local_matrix.py --only asan tsan   # name substrings
  run_local_matrix.py --jobs 2           # overlap non-exclusive targets
"""
import argparse
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SIM = REPO / "src/tests/scripts/run_simulator_tests_parallel.py"
CPUS = os.cpu_count() or 4
ARCH = platform.machine()
IS_MAC = sys.platform == "darwin"

# Same option strings as ci.yml; keep in sync.
ASAN_ENV = {
    "ASAN_OPTIONS": "halt_on_error=1:abort_on_error=1:detect_stack_use_after_return=1:detect_leaks=1:"
                    "strict_string_checks=1:detect_invalid_pointer_pairs=2:alloc_dealloc_mismatch=1",
    "LSAN_OPTIONS": "report_objects=1",
    "UBSAN_OPTIONS": "halt_on_error=1:abort_on_error=1:print_stacktrace=1",
}
TSAN_ENV = {"TSAN_OPTIONS": "halt_on_error=1:second_deadlock_stack=1:history_size=7"}
NO_SAN = ["-DUSE_MEM_SANITIZERS=0", "-DUSE_THREAD_SANITIZERS=0",
          "-DUSE_SERVER_MEM_SANITIZERS=0", "-DUSE_SERVER_THREAD_SANITIZERS=0"]
CLANG = ["-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++"]
M32_PROBE = ["sh", "-c", "echo 'int main(void){return 0;}' | gcc -m32 -x c -o /dev/null -"]


@dataclass
class Target:
    name: str
    tier: int
    cmake: list
    probe: list                      # command that must succeed for the toolchain to count as present
    env: dict = field(default_factory=dict)
    sim_args: list = field(default_factory=list)
    sim_timeout_min: int = 50
    exclusive: bool = False          # timing-sensitive: run alone, after everything else
    valgrind: bool = False


TARGETS = [
    Target(f"{ARCH}-clang", 1, ["-DCMAKE_BUILD_TYPE=MinSizeRel", *CLANG], ["clang", "--version"]),
    Target(f"{ARCH}-musl", 1, ["-DCMAKE_BUILD_TYPE=MinSizeRel", "-DCMAKE_C_COMPILER=musl-gcc",
                              "-DCMAKE_CXX_COMPILER=musl-gcc"], ["musl-gcc", "--version"],
           env={"CC": "musl-gcc", "CXX": "musl-gcc"}),
    Target("x86-gcc", 1, ["-DCMAKE_BUILD_TYPE=MinSizeRel", "-DBUILD_32_BIT=1", "-DCMAKE_SYSTEM_PROCESSOR=x86"],
           M32_PROBE),
    Target(f"{ARCH}-asan", 1, ["-DCMAKE_BUILD_TYPE=Debug", *CLANG, "-DUSE_MEM_SANITIZERS=1",
                              "-DUSE_THREAD_SANITIZERS=0", "-DUSE_SERVER_MEM_SANITIZERS=0",
                              "-DUSE_SERVER_THREAD_SANITIZERS=0"], ["clang", "--version"],
           env=ASAN_ENV, exclusive=True),
    Target(f"{ARCH}-tsan", 1, ["-DCMAKE_BUILD_TYPE=Debug", *CLANG, "-DUSE_MEM_SANITIZERS=0",
                              "-DUSE_THREAD_SANITIZERS=1", "-DUSE_SERVER_MEM_SANITIZERS=0",
                              "-DUSE_SERVER_THREAD_SANITIZERS=0"], ["clang", "--version"],
           env=TSAN_ENV, sim_timeout_min=80, exclusive=True),
    Target(f"{ARCH}-valgrind", 1, ["-DCMAKE_BUILD_TYPE=Debug", "-DUSE_VALGRIND=1", *NO_SAN],
           ["valgrind", "--version"],
           env={"LIBPLCTAG_TEST_OP_TIMEOUT_MS": "30000", "LIBPLCTAG_TEST_SHUTDOWN_WAIT_MS": "90000"},
           sim_args=["--skip-groups", "stress,timing", "--timeout-scale", "4", "--max-workers", "1"],
           sim_timeout_min=100, exclusive=True, valgrind=True),
]


def cross(name, triple, qemu, cmake):
    """Tier 2: static cross build, run through the host's qemu-user binfmt handler (as ci.yml's s390x job)."""
    return Target(name, 2,
                  ["-DCMAKE_BUILD_TYPE=MinSizeRel", "-DCMAKE_EXE_LINKER_FLAGS=-static", *cmake],
                  ["sh", "-c", f"command -v {triple}-gcc && command -v {triple}-g++ "
                               f"&& test -e /proc/sys/fs/binfmt_misc/qemu-{qemu}"],
                  # Emulated CPUs can't keep up with test_auto_read's 50/100 ms periods.
                  env={"LIBPLCTAG_TEST_PERIOD_SCALE": "4"},
                  sim_args=["--timeout-scale", "4"], sim_timeout_min=120)


def gnu(triple, proc):
    return ["-DCMAKE_SYSTEM_NAME=Linux", f"-DCMAKE_SYSTEM_PROCESSOR={proc}",
            f"-DCMAKE_C_COMPILER={triple}-gcc", f"-DCMAKE_CXX_COMPILER={triple}-g++"]


TOOLCHAINS = REPO / "cmake_toolchains"
TARGETS += [
    cross("s390x", "s390x-linux-gnu", "s390x", gnu("s390x-linux-gnu", "s390x")),          # 64-bit big-endian
    cross("ppc", "powerpc-linux-gnu", "ppc", gnu("powerpc-linux-gnu", "powerpc")),          # 32-bit big-endian
    cross("sparc64", "sparc64-linux-gnu", "sparc64", gnu("sparc64-linux-gnu", "sparc64")),  # BE, strict alignment
    cross("ppc64le", "powerpc64le-linux-gnu", "ppc64le", gnu("powerpc64le-linux-gnu", "ppc64le")),
    cross("riscv64", "riscv64-linux-gnu", "riscv64", gnu("riscv64-linux-gnu", "riscv64")),
    cross("armv7hf", "arm-linux-gnueabihf", "arm", [f"-DCMAKE_TOOLCHAIN_FILE={TOOLCHAINS}/armv7hf.cmake"]),
    cross("armv6", "arm-linux-gnueabi", "arm", [f"-DCMAKE_TOOLCHAIN_FILE={TOOLCHAINS}/armv6.cmake"]),
]


# ci.yml's macOS jobs: the default compiler there is Apple clang, and the macOS ASAN_OPTIONS
# leave out leak detection and pointer-pair checks.
APPLE_CLANG = ["-DCMAKE_C_COMPILER=/usr/bin/clang", "-DCMAKE_CXX_COMPILER=/usr/bin/clang++"]
MAC_ASAN_ENV = {
    "ASAN_OPTIONS": "halt_on_error=1:abort_on_error=1:detect_stack_use_after_return=1:strict_string_checks=1:"
                    "alloc_dealloc_mismatch=1",
    "UBSAN_OPTIONS": "halt_on_error=1:abort_on_error=1:print_stacktrace=1",
}
MAC_TARGETS = [
    Target(f"macos-{ARCH}", 1, ["-DCMAKE_BUILD_TYPE=MinSizeRel", f"-DCMAKE_OSX_ARCHITECTURES={ARCH}", *APPLE_CLANG],
           ["/usr/bin/clang", "--version"], exclusive=True),
    Target(f"macos-{ARCH}-asan", 1, ["-DCMAKE_BUILD_TYPE=Debug", *APPLE_CLANG, "-DUSE_MEM_SANITIZERS=1",
                                     "-DUSE_THREAD_SANITIZERS=0", "-DUSE_SERVER_MEM_SANITIZERS=0",
                                     "-DUSE_SERVER_THREAD_SANITIZERS=0"], ["/usr/bin/clang", "--version"],
           env=MAC_ASAN_ENV, exclusive=True),
    Target(f"macos-{ARCH}-tsan", 1, ["-DCMAKE_BUILD_TYPE=Debug", *APPLE_CLANG, "-DUSE_MEM_SANITIZERS=0",
                                     "-DUSE_THREAD_SANITIZERS=1", "-DUSE_SERVER_MEM_SANITIZERS=0",
                                     "-DUSE_SERVER_THREAD_SANITIZERS=0"], ["/usr/bin/clang", "--version"],
           env=TSAN_ENV, sim_timeout_min=80, exclusive=True),
]
if IS_MAC:
    TARGETS = MAC_TARGETS


def ns(cmd):
    """Private user+net+PID namespace with loopback up; --kill-child takes the whole tree down on timeout.
    macOS has none, so there the command runs as it is."""
    if IS_MAC:
        return list(cmd)
    return ["unshare", "-rn", "--pid", "--fork", "--mount-proc", "--kill-child", "--",
            "sh", "-c", 'ip link set lo up && exec "$@"', "sh", *map(str, cmd)]


def step(cmd, log, timeout_s, env):
    with open(log, "w") as f:
        f.write(f"$ {' '.join(map(str, cmd))}\n\n")
        f.flush()
        p = subprocess.Popen(list(map(str, cmd)), stdout=f, stderr=subprocess.STDOUT, cwd=REPO,
                             env=env, start_new_session=True)
        try:
            return p.wait(timeout=timeout_s) == 0
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
            f.write(f"\n*** TIMEOUT after {timeout_s}s ***\n")
            return False


def run_target(t, out, cpus, fresh):
    """Returns (status, failed_step, seconds)."""
    if not shutil.which(t.probe[0]) or subprocess.run(t.probe, capture_output=True).returncode != 0:
        return "SKIP", "toolchain missing: " + " ".join(t.probe), 0.0
    start = time.monotonic()
    d = out / t.name
    build, logs = d / "build", d / "logs"
    shutil.rmtree(logs, ignore_errors=True)
    logs.mkdir(parents=True)
    env = {**os.environ, **t.env}

    launcher = ["-DCMAKE_C_COMPILER_LAUNCHER=ccache", "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"] \
        if shutil.which("ccache") else []
    sim_args = list(t.sim_args)
    if t.valgrind:
        sim_args += ["--client-wrapper",
                     "valgrind --tool=memcheck --fair-sched=yes --leak-check=full "
                     "--show-leak-kinds=definite,indirect --errors-for-leak-kinds=none "
                     f"--child-silent-after-fork=yes --suppressions={REPO}/src/tests/valgrind.supp "
                     f"--log-file={logs}/valgrind-%p.log"]
    elif cpus < CPUS:
        sim_args += ["--max-workers", str(cpus), "--timing-workers", str(max(1, cpus // 2))]

    steps = [
        ("configure", ["cmake", *(["--fresh"] if fresh else []), "-S", REPO, "-B", build,
                       *launcher, *t.cmake], 600),
        ("build", ["cmake", "--build", build, "--parallel", cpus], 1800),
        ("unit", ns(["ctest", "--test-dir", build, "-R", "unit_test", "--output-on-failure"]), 1200),
        ("sim", ns([sys.executable, SIM, build / "bin_dist", logs, *sim_args]), t.sim_timeout_min * 60),
    ]
    failed = []
    for name, cmd, timeout_s in steps:
        if not step(cmd, d / f"{name}.log", timeout_s, env):
            failed.append(name)
            if name in ("configure", "build"):
                break  # nothing to test; unit and sim are independent, so both always run
    if failed:
        return "FAIL", ",".join(failed), time.monotonic() - start

    # Valgrind's findings never reach the exit code (see ci.yml); this scan is the gate.
    if t.valgrind:
        bad = [p.name for p in logs.glob("valgrind-*.log")
               if re.search(r"ERROR SUMMARY: [1-9]", p.read_text(errors="replace"))]
        if bad:
            (d / "valgrind-scan.log").write_text("\n".join(bad) + "\n")
            return "FAIL", "valgrind-scan", time.monotonic() - start
    return "PASS", "", time.monotonic() - start


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tier", type=int, default=1, help="run targets with tier <= this (default 1); ignored with --only")
    ap.add_argument("--only", nargs="+", default=[], help="target name substrings")
    ap.add_argument("--jobs", type=int, default=1,
                    help="non-exclusive targets to run at once; CPUs are split between them (default 1)")
    ap.add_argument("--out", type=Path, default=Path.home() / "tmp/matrix", help="build and log root")
    ap.add_argument("--fresh", action="store_true", help="reconfigure CMake from scratch")
    ap.add_argument("--list", action="store_true", help="list targets and exit")
    a = ap.parse_args()

    # --only names targets explicitly, so it searches every tier.
    targets = [t for t in TARGETS if any(s in t.name for s in a.only)] if a.only else \
        [t for t in TARGETS if t.tier <= a.tier]
    if not targets:
        print(f"no target matches {a.only}; see --list --tier 9", file=sys.stderr)
        return 1
    if a.list:
        for t in targets:
            print(f"{t.name:20} tier {t.tier}{'  exclusive' if t.exclusive else ''}")
        return 0

    results = {}

    def go(t, cpus):
        print(f"[start] {t.name}", flush=True)
        results[t.name] = r = run_target(t, a.out, cpus, a.fresh)
        print(f"[{r[0].lower():5}] {t.name} {r[1]} ({r[2] / 60:.1f} min)", flush=True)

    shared = [t for t in targets if not t.exclusive]
    with ThreadPoolExecutor(max(1, a.jobs)) as pool:
        list(pool.map(lambda t: go(t, max(1, CPUS // max(1, a.jobs))), shared))
    for t in targets:
        if t.exclusive:
            go(t, CPUS)

    print(f"\n{'target':20} {'result':6} {'min':>6}  detail / logs under {a.out}")
    for t in targets:
        status, detail, secs = results[t.name]
        where = " ".join(f"{t.name}/{s}.log" for s in detail.split(",")) if status == "FAIL" else detail
        print(f"{t.name:20} {status:6} {secs / 60:6.1f}  {where}")
    return 1 if any(r[0] == "FAIL" for r in results.values()) else 0


if __name__ == "__main__":
    sys.exit(main())
