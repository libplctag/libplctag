#!/usr/bin/env python3
"""Run the library's tests on this host, on every kind of build and processor it can handle.

GitHub CI (.github/workflows/ci.yml) builds the release files, but tests only on macOS Intel and
Windows.  Everything else is tested only here: Linux on every processor, macOS arm64, the
sanitizers and Valgrind.

On Linux:
Tier 1 = native builds for this host's architecture: clang, musl, Alpine, 32-bit (x86_64 only),
         ASan/UBSan, TSan, Valgrind.
Tier 2 = other processors, run under qemu-user via binfmt: static cross builds, see cross() below
         for the list, and Alpine on aarch64.
The Alpine targets build and test in a container of the latest Alpine, downloaded on every run.
Targets whose toolchain is missing are reported as SKIP, not FAIL.  To get them all on Debian
(run "apt update" first; bash expands the braces):
  sudo apt install build-essential cmake ccache clang musl-tools g++-$(gcc -dumpversion)-multilib
  sudo apt install valgrind qemu-user-binfmt iproute2 rsync curl mmdebstrap bubblewrap
  sudo apt install {gcc,g++}-{s390x,powerpc,powerpc64,powerpc64le,sparc64,riscv64,aarch64}-linux-gnu
  sudo apt install {gcc,g++}-{loongarch64,hppa,m68k,sh4,alpha}-linux-gnu {gcc,g++}-arm-linux-gnueabi{,hf}
  sudo src/tests/scripts/setup_mips_compilers.sh

Every test step runs in its own user+network+PID namespace (no root needed), so
the default EtherNet/IP port 44818 and the runner's `pkill -f ab_server` sweep
stay private to one job and never hit another job or your own debugging session.

On macOS:
Tier 1 = native builds with Apple clang: plain, ASan/UBSan and TSan, and on Apple silicon a plain
x86_64 build under Rosetta 2 (softwareupdate --install-rosetta).  macOS has no namespaces,
so these run one at a time and share the default port with anything else on the Mac: do not run
the simulator suite yourself at the same time.  For the Linux targets from a Mac, use
run_remote_matrix.sh (a Linux machine) or run_local_matrix_vm.sh (a Linux VM).

Every target is built from scratch (ccache makes that quick), one at a time because a build
writes generated files into the source tree.  The tests of several targets then overlap.
The result table also goes to report.txt in the output directory.

  run_local_matrix.py --list
  run_local_matrix.py                    # everything
  run_local_matrix.py --tier 1           # native targets only
  run_local_matrix.py --only asan tsan   # name substrings
"""
import argparse
import fcntl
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

# detect_stack_use_after_return and strict_string_checks are off by default, and turn "happens to
# still read the right bytes" into a reported error.  detect_invalid_pointer_pairs needs the
# instrumentation that clang_or_gcc.cmake enables where the runtime supports it (Linux only).
ASAN_ENV = {
    "ASAN_OPTIONS": "halt_on_error=1:abort_on_error=1:detect_stack_use_after_return=1:detect_leaks=1:"
                    "strict_string_checks=1:detect_invalid_pointer_pairs=2:alloc_dealloc_mismatch=1",
    "LSAN_OPTIONS": "report_objects=1",
    "UBSAN_OPTIONS": "halt_on_error=1:abort_on_error=1:print_stacktrace=1",
}
# second_deadlock_stack shows both lock sites; history_size=7 (the maximum) keeps the stack of the
# previous access in a race report.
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
    alpine: str = ""                 # Alpine's name for the processor: build and test in an Alpine container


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
    # Valgrind finds reads of uninitialized memory, which ASan and TSan both miss.  It runs a client's
    # threads on one core, 20-50 times slower: timing tests would fail on that alone, stress tests would
    # take hours, and two thread-heavy tests at once starve each other, hence one worker.
    # USE_VALGRIND=1 links dynamically; Memcheck cannot track a static libc.
    # The two variables lengthen test_shutdown_restart's own timeouts.
    Target(f"{ARCH}-valgrind", 1, ["-DCMAKE_BUILD_TYPE=Debug", "-DUSE_VALGRIND=1", *NO_SAN],
           ["valgrind", "--version"],
           env={"LIBPLCTAG_TEST_OP_TIMEOUT_MS": "30000", "LIBPLCTAG_TEST_SHUTDOWN_WAIT_MS": "90000"},
           sim_args=["--skip-groups", "stress,timing", "--timeout-scale", "4", "--max-workers", "1"],
           sim_timeout_min=100, exclusive=True, valgrind=True),
]


def cross(name, triple, qemu, cmake):
    """Tier 2: static cross build, run through the host's qemu-user binfmt handler."""
    return Target(name, 2,
                  ["-DCMAKE_BUILD_TYPE=MinSizeRel", "-DCMAKE_EXE_LINKER_FLAGS=-static", *cmake],
                  ["sh", "-c", f"command -v {triple}-gcc && command -v {triple}-g++ "
                               f"&& test -e /proc/sys/fs/binfmt_misc/qemu-{qemu}"],
                  # Emulated CPUs can't keep up with test_auto_read's 50/100 ms periods.
                  env={"LIBPLCTAG_TEST_PERIOD_SCALE": "4"},
                  sim_args=["--timeout-scale", "4"], sim_timeout_min=120)


def alpine(arch):
    emulated = arch != ARCH
    return Target(f"{arch}-alpine", 2 if emulated else 1, ["-DCMAKE_BUILD_TYPE=MinSizeRel", "-DBUILD_ALPINE_MUSL=On"],
                  ["sh", "-c", "command -v bwrap && command -v curl"
                               + (f" && test -e /proc/sys/fs/binfmt_misc/qemu-{arch}" if emulated else "")],
                  env={"LIBPLCTAG_TEST_PERIOD_SCALE": "4"} if emulated else {},
                  sim_args=["--timeout-scale", "4"] if emulated else [], sim_timeout_min=120, alpine=arch)


def gnu(triple, proc):
    return ["-DCMAKE_SYSTEM_NAME=Linux", f"-DCMAKE_SYSTEM_PROCESSOR={proc}",
            f"-DCMAKE_C_COMPILER={triple}-gcc", f"-DCMAKE_CXX_COMPILER={triple}-g++"]


TOOLCHAINS = REPO / "cmake_toolchains"
TARGETS += [
    *[alpine(arch) for arch in ("x86_64", "aarch64") if arch in (ARCH, "aarch64")],
    cross("s390x", "s390x-linux-gnu", "s390x", gnu("s390x-linux-gnu", "s390x")),          # 64-bit big-endian
    cross("ppc", "powerpc-linux-gnu", "ppc", gnu("powerpc-linux-gnu", "powerpc")),          # 32-bit big-endian
    cross("sparc64", "sparc64-linux-gnu", "sparc64", gnu("sparc64-linux-gnu", "sparc64")),  # BE, strict alignment
    cross("ppc64le", "powerpc64le-linux-gnu", "ppc64le", gnu("powerpc64le-linux-gnu", "ppc64le")),
    cross("ppc64", "powerpc64-linux-gnu", "ppc64", gnu("powerpc64-linux-gnu", "ppc64")),    # 64-bit big-endian
    cross("aarch64", "aarch64-linux-gnu", "aarch64", gnu("aarch64-linux-gnu", "aarch64")),
    cross("loongarch64", "loongarch64-linux-gnu", "loongarch64", gnu("loongarch64-linux-gnu", "loongarch64")),
    cross("mips", "mips-linux-gnu", "mips", gnu("mips-linux-gnu", "mips")),                 # 32-bit big-endian
    cross("mipsel", "mipsel-linux-gnu", "mipsel", gnu("mipsel-linux-gnu", "mipsel")),
    cross("mips64el", "mips64el-linux-gnuabi64", "mips64el", gnu("mips64el-linux-gnuabi64", "mips64el")),
    cross("hppa", "hppa-linux-gnu", "hppa", gnu("hppa-linux-gnu", "hppa")),                 # 32-bit big-endian
    cross("m68k", "m68k-linux-gnu", "m68k", gnu("m68k-linux-gnu", "m68k")),                 # BE, 2-byte alignment
    cross("sh4", "sh4-linux-gnu", "sh4", gnu("sh4-linux-gnu", "sh4")),
    cross("alpha", "alpha-linux-gnu", "alpha", gnu("alpha-linux-gnu", "alpha")),            # weakest memory ordering
    cross("riscv64", "riscv64-linux-gnu", "riscv64", gnu("riscv64-linux-gnu", "riscv64")),
    cross("armv7hf", "arm-linux-gnueabihf", "arm", [f"-DCMAKE_TOOLCHAIN_FILE={TOOLCHAINS}/armv7hf.cmake"]),
    cross("armv6", "arm-linux-gnueabi", "arm", [f"-DCMAKE_TOOLCHAIN_FILE={TOOLCHAINS}/armv6.cmake"]),
]


# Apple's ASan runtime has no leak detection and no pointer-pair checks.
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
if ARCH == "arm64":
    # Intel code under Rosetta 2, which macOS 27 is the last to support in full.
    MAC_TARGETS.append(
        Target("macos-x86_64", 1, ["-DCMAKE_BUILD_TYPE=MinSizeRel", "-DCMAKE_OSX_ARCHITECTURES=x86_64", *APPLE_CLANG],
               ["arch", "-x86_64", "/usr/bin/true"], exclusive=True))
if IS_MAC:
    TARGETS = MAC_TARGETS


def ns(cmd):
    """Private user+net+PID namespace with loopback up; --kill-child takes the whole tree down on timeout,
    and setpriv does so when this script is killed.  macOS has none, so there the command runs as it is."""
    if IS_MAC:
        return list(cmd)
    return ["setpriv", "--pdeathsig", "KILL", "unshare", "-rn", "--pid", "--fork", "--mount-proc", "--kill-child", "--",
            "sh", "-c", 'ip link set lo up && exec "$@"', "sh", *map(str, cmd)]


# $1 is the processor, $2 the directory to unpack into.
ALPINE_DOWNLOAD = """set -e
mkdir "$2"
cd "$2/.."
url=https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/$1
file=$(curl -fsS "$url/latest-releases.yaml" | sed -n 's/^ *file: \\(alpine-minirootfs-.*[.]tar[.]gz\\)$/\\1/p')
curl -fsSO "$url/$file"
curl -fsS "$url/$file.sha256" | sha256sum -c -
tar -xzf "$file" -C "$2"
"""


def inside(t, d, cmd):
    """The command as it is, or in the target's Alpine container, which sees only the sources and d."""
    if not t.alpine:
        return cmd
    return ["bwrap", "--unshare-user", "--uid", "0", "--gid", "0", "--bind", d / "root", "/", "--dev", "/dev",
            "--proc", "/proc", "--tmpfs", "/tmp", "--ro-bind", "/etc/resolv.conf", "/etc/resolv.conf",
            "--bind", REPO, REPO, "--bind", d, d, "--chdir", REPO, "--setenv", "PATH", "/usr/sbin:/usr/bin:/sbin:/bin",
            "--", *cmd]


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


def build_target(t, out):
    """Returns None if the target is ready to test, or its (status, detail)."""
    if not shutil.which(t.probe[0]) or subprocess.run(t.probe, capture_output=True).returncode != 0:
        return "SKIP", "toolchain missing: " + " ".join(t.probe)
    d = out / t.name
    build = d / "build"
    shutil.rmtree(d, ignore_errors=True)
    (d / "logs").mkdir(parents=True)
    env = {**os.environ, **t.env}
    launcher = ["-DCMAKE_C_COMPILER_LAUNCHER=ccache", "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"] \
        if shutil.which("ccache") and not t.alpine else []
    if t.alpine:
        packages = ["build-base", "cmake", "linux-headers", "python3"]
        if not step(["sh", "-c", ALPINE_DOWNLOAD, "sh", t.alpine, d / "root"], d / "download.log", 300, env):
            return "FAIL", "download"
        if not step(inside(t, d, ["apk", "add", "--no-cache", *packages]), d / "packages.log", 600, env):
            return "FAIL", "packages"
    if not step(inside(t, d, ["cmake", "-S", REPO, "-B", build, *launcher, *t.cmake]), d / "configure.log", 600, env):
        return "FAIL", "configure"
    if not step(inside(t, d, ["cmake", "--build", build, "--parallel", CPUS]), d / "build.log", 1800, env):
        return "FAIL", "build"
    return None


def test_target(t, out):
    """Returns (status, failed steps)."""
    d = out / t.name
    build, logs = d / "build", d / "logs"
    env = {**os.environ, **t.env}
    sim_args = list(t.sim_args)
    if t.valgrind:
        sim_args += ["--client-wrapper",
                     "valgrind --tool=memcheck --fair-sched=yes --leak-check=full "
                     "--show-leak-kinds=definite,indirect --errors-for-leak-kinds=none "
                     f"--child-silent-after-fork=yes --suppressions={REPO}/src/tests/valgrind.supp "
                     f"--log-file={logs}/valgrind-%p.log"]

    # unit and sim are independent, so both always run.
    steps = [
        ("unit", ["ctest", "--test-dir", build, "-R", "unit_test", "--output-on-failure"], 1200),
        ("sim", ["python3", SIM, build / "bin_dist", logs, *sim_args], t.sim_timeout_min * 60),
    ]
    failed = [name for name, cmd, timeout_s in steps if not step(ns(inside(t, d, cmd)), d / f"{name}.log", timeout_s, env)]

    # Valgrind's exit code would hide the test's own, so it is not asked for one; this scan is the gate.
    if t.valgrind:
        bad = [p.name for p in logs.glob("valgrind-*.log")
               if re.search(r"ERROR SUMMARY: [1-9]", p.read_text(errors="replace"))]
        if bad:
            (d / "valgrind-scan.log").write_text("\n".join(bad) + "\n")
            failed.append("valgrind-scan")
    if failed:
        return "FAIL", ",".join(failed)
    shutil.rmtree(logs)  # hundreds of MB, and only a failure needs them
    return "PASS", ""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tier", type=int, default=2, help="run targets with tier <= this (default 2); ignored with --only")
    ap.add_argument("--only", nargs="+", default=[], help="target name substrings")
    ap.add_argument("--jobs", type=int, default=CPUS,
                    help="non-exclusive targets to test at once (default: one per CPU)")
    ap.add_argument("--out", type=Path, default=Path.home() / "tmp/matrix", help="build and log root")
    ap.add_argument("--list", action="store_true", help="list targets and exit")
    a = ap.parse_args()

    # --only names targets explicitly, so it searches every tier.
    targets = [t for t in TARGETS if any(s in t.name for s in a.only)] if a.only else \
        [t for t in TARGETS if t.tier <= a.tier]
    if not targets:
        print(f"no target matches {a.only}; see --list", file=sys.stderr)
        return 1
    if a.list:
        for t in targets:
            print(f"{t.name:20} tier {t.tier}{'  exclusive' if t.exclusive else ''}")
        return 0

    a.out.mkdir(parents=True, exist_ok=True)
    lock = open(a.out / "lock", "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        print(f"another run is using {a.out}", file=sys.stderr)
        return 1

    commit = os.environ.get("LIBPLCTAG_COMMIT") or subprocess.run(
        ["git", "-C", REPO, "describe", "--always", "--dirty", "--exclude=*", "--abbrev=40"],
        capture_output=True, text=True).stdout.strip() or "unknown"
    began = time.strftime("%Y-%m-%d %H:%M")
    results = {}

    def test(t):
        print(f"[start] {t.name}", flush=True)
        start = time.monotonic()
        results[t.name] = r = (*test_target(t, a.out), time.monotonic() - start)
        print(f"[{r[0].lower():5}] {t.name} {r[1]} ({r[2] / 60:.1f} min)", flush=True)

    for t in targets:
        print(f"[build] {t.name}", flush=True)
        bad = build_target(t, a.out)
        if bad:
            results[t.name] = (*bad, 0.0)
            print(f"[{bad[0].lower():5}] {t.name} {bad[1]}", flush=True)
    ready = [t for t in targets if t.name not in results]
    with ThreadPoolExecutor(max(1, a.jobs)) as pool:
        list(pool.map(test, [t for t in ready if not t.exclusive]))
    for t in ready:
        if t.exclusive:
            test(t)

    lines = [f"commit {commit}, started {began}, ended {time.strftime('%H:%M')}",
             f"{'target':20} {'result':6} {'min':>6}  detail / logs under {a.out}"]
    for t in targets:
        status, detail, secs = results[t.name]
        where = " ".join(f"{t.name}/{s}.log" for s in detail.split(",")) if status == "FAIL" else detail
        lines.append(f"{t.name:20} {status:6} {secs / 60:6.1f}  {where}".rstrip())
    report = "\n".join(lines) + "\n"
    (a.out / "report.txt").write_text(report)
    print("\n" + report, end="")
    return 1 if any(r[0] == "FAIL" for r in results.values()) else 0


if __name__ == "__main__":
    sys.exit(main())
