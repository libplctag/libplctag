#!/usr/bin/env python3
"""Parallel-aware simulator test runner.

Each test is a fully self-contained unit: its own server instance (if it
needs one) plus its own client process, on its own dynamically-assigned
port(s). A pool of worker *processes* -- one per CPU by default -- pulls
tests off a flat list and runs each one's complete lifecycle (start server,
run client, stop server) before picking up the next. This replaces an
earlier design where one long-lived server was shared by every test in a
"section" via a thread pool; full per-test isolation costs an extra server
start per test but removes any chance of one test's server state leaking
into another's, and lets scheduling spread across all cores instead of a
handful of threads.

Tests are tagged with a Group: FUNCTIONAL (correctness, fast, order/timing
doesn't matter), STRESS (many threads/tags -- parallel-safe but CPU-heavy),
or TIMING (depends on hardcoded waits/timeouts, sensitive to CPU contention
from neighbors). FUNCTIONAL+STRESS run together in one phase; TIMING runs
alone in a second phase so stress tests can't stall its timers. STRESS tests
are additionally capped by a semaphore independent of worker-pool size,
since each one already opens up to 200 of its own threads/connections --
letting one run per CPU would starve everything else on modest-core
machines.

Usage matches the bash script: run_simulator_tests_parallel.py TEST_DIR [LOG_DIR]
"""

import argparse
import dataclasses
import enum
import json
import json
import os
import re
import shlex
import socket
import subprocess
import sys
import time
from concurrent.futures import ProcessPoolExecutor, as_completed
from multiprocessing import get_context
from pathlib import Path
from typing import Optional


def _now_ts() -> str:
    t = time.time()
    return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t)) + f".{int((t % 1) * 1000):03d}"


_builtin_print = print


def print(*args, **kwargs) -> None:
    """Prefix every printed line with a timestamp, so a stalled/killed CI job's
    output shows exactly when things stopped progressing (e.g. which test was
    running right before a 1-hour job timeout fired). Overrides the builtin for
    this module only; splits on embedded '\\n' so a single print() with a blank
    spacer line or multi-line message still gets one timestamp per real line."""
    sep = kwargs.pop("sep", " ")
    text = sep.join(str(a) for a in args)
    stamped = "\n".join(f"{_now_ts()} {line}" if line else _now_ts() for line in text.split("\n"))
    _builtin_print(stamped, **kwargs)


# ---------------------------------------------------------------------------
# Test model
# ---------------------------------------------------------------------------

class Group(enum.Enum):
    FUNCTIONAL = "functional"
    STRESS = "stress"
    TIMING = "timing"


# A starved STRESS test (too many threads for too few cores) doesn't hang --
# it retries and backs off forever, one client at a time, and silently eats
# the whole CI job's 1-hour timeout before anyone finds out which test did it
# (observed: 38 minutes on a 4-CPU runner for a test that should take well
# under a minute). Kill it and fail it explicitly instead so the log names
# the actual culprit.
STRESS_TEST_TIMEOUT_S = 180

# A genuinely deadlocked FUNCTIONAL/TIMING test has the same failure mode:
# no output, no error, the whole CI job silently eats its 1-hour timeout
# instead of naming the stuck test (observed: macOS TSan x64 run stopped
# dead after the timing-phase "auto sync" test, no log for whatever ran
# next). Every group gets a budget; TIMING's is generous since several of
# those tests deliberately sleep tens of seconds already.
DEFAULT_TEST_TIMEOUT_S = 300


# Which groups are allowed to run concurrently with each other. Phases run
# in order; a phase doesn't start until the previous one has fully drained.
# STRESS gets its own phase: each stress test already opens up to 100
# connections/threads, and running one alongside unrelated FUNCTIONAL tests
# in sibling workers was starving those tests' own server-startup and
# protocol-round-trip timeouts on constrained CI hardware. Running STRESS
# alone (no FUNCTIONAL test sharing the host's CPU) removes that contention.
PHASES: list[set[Group]] = [
    {Group.STRESS},
    {Group.FUNCTIONAL},
    {Group.TIMING},
]

_UNSET = object()


@dataclasses.dataclass(frozen=True)
class ServerSpec:
    """A server to start for a test. args_template entries may contain the
    literal placeholders "{PORT}" / "{PORT2}", filled in per-test at run
    time once that test's worker has allocated its own port(s)."""
    exe_path: str
    args_template: list[str]
    startup_wait_s: float = 1.0


@dataclasses.dataclass(frozen=True)
class CheckSpec:
    """A post-hoc log check, run inline in the main process instead of a
    worker (no subprocess involved -- just counts regex matches in a file
    another test already produced)."""
    log_file: str
    pattern: str
    expected: int
    # An exact count is the right assertion for "this happened once".  Some checks can only say
    # "at least once": when the client retries a failing operation the same warning is logged
    # once per attempt, and the number of attempts is timing-dependent.
    at_least: bool = False
    # An upper bound, with expected as the lower one: for "this happened, but not too often".
    at_most: Optional[int] = None
    # A line counts only if the text after the pattern's match parses as JSON.
    json: bool = False


@dataclasses.dataclass(frozen=True)
class Test:
    id: int
    name: str
    section: str
    group: Group
    cmd_template: Optional[list[str]]  # None for check-only tests
    log_file: str
    server: Optional[ServerSpec] = None
    server_log_file: Optional[str] = None
    ports_needed: int = 0
    expect_failure: bool = False
    # A handful of test binaries take no arguments and are hardcoded to
    # connect to the library's compiled-in default gateway (127.0.0.1 with
    # no port -> the default EtherNet/IP port, DEFAULT_LIB_PORT). Their
    # server must be pinned to that literal port instead of a dynamically
    # allocated one, and since that port can't be shared concurrently across
    # more than one such test, they're serialized via a dedicated semaphore.
    exclusive_default_port: bool = False
    # depends_on is metadata only: the one dependent test in this manifest is
    # a CheckSpec test, which always runs after its whole phase's pool has
    # drained, so the dependency is satisfied by construction.
    depends_on: Optional[int] = None
    check: Optional[CheckSpec] = None


@dataclasses.dataclass
class Result:
    test: Test
    ok: bool
    detail: str
    start: float
    end: float

    @property
    def elapsed(self) -> float:
        return self.end - self.start


class Manifest:
    """Assigns stable global ids to tests as they're declared."""

    def __init__(self):
        self._next_id = 1
        self.tests: list[Test] = []
        self.section_names: list[str] = []

    def section(self, name: str, server: Optional[ServerSpec] = None) -> "SectionBuilder":
        self.section_names.append(name)
        return SectionBuilder(self, name, server)


def _server_ports_needed(server: Optional[ServerSpec]) -> int:
    if server is None:
        return 0
    return 2 if any("{PORT2}" in a for a in server.args_template) else 1


class SectionBuilder:
    def __init__(self, manifest: Manifest, name: str, server: Optional[ServerSpec]):
        self.manifest = manifest
        self.name = name
        self.server = server

    def test(self, name: str, cmd_template: Optional[list[str]], group: Group, *,
              ports_needed: Optional[int] = None, server=_UNSET,
              expect_failure: bool = False, depends_on: Optional[int] = None,
              check: Optional[CheckSpec] = None, exclusive_default_port: bool = False) -> Test:
        tid = self.manifest._next_id
        self.manifest._next_id += 1
        slug = re.sub(r"[^a-zA-Z0-9]+", "_", name).strip("_").lower()
        log_file = str(LOG_DIR / f"{tid}_{slug}.log")

        srv = self.server if server is _UNSET else server
        if ports_needed is None:
            ports_needed = _server_ports_needed(srv)
        server_log_file = str(LOG_DIR / f"{tid}_{slug}_server.log") if srv else None

        t = Test(id=tid, name=name, section=self.name, group=group, cmd_template=cmd_template,
                  log_file=log_file, server=srv, server_log_file=server_log_file,
                  ports_needed=ports_needed, expect_failure=expect_failure,
                  exclusive_default_port=exclusive_default_port,
                  depends_on=depends_on, check=check)
        self.manifest.tests.append(t)
        return t


# ---------------------------------------------------------------------------
# Platform / process helpers (used both in the main process and in workers)
# ---------------------------------------------------------------------------

TEST_DIR: Path


def exe(name: str) -> str:
    for candidate in (TEST_DIR / name, TEST_DIR / f"{name}.exe"):
        if candidate.exists():
            return str(candidate)
    raise FileNotFoundError(f"{name} not found in {TEST_DIR}")


def raise_fd_limit(n: int = 1024) -> None:
    if os.name != "posix":
        return
    try:
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(n, hard), hard))
    except Exception:
        pass


CREATE_BREAKAWAY_FROM_JOB = 0x01000000


def spawn(cmd: list[str], log_path: Path) -> subprocess.Popen:
    # Long-lived servers must not share their launching process's session:
    # ab_server (and friends) install no SIGHUP handler, so if they inherit a
    # controlling terminal/session they can die silently the moment it goes
    # away. start_new_session (POSIX) / CREATE_NEW_PROCESS_GROUP (Windows)
    # detaches them so they survive independent of how they were launched.
    log = open(log_path, "w")
    if os.name == "posix":
        return subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)

    # On GitHub Actions' Windows runners, ab_server has been observed to vanish
    # mid-test with no shutdown log and no console-control-handler event fired --
    # the signature of the whole job object being torn down with
    # TerminateProcess, which bypasses SetConsoleCtrlHandler entirely.
    # CREATE_NEW_PROCESS_GROUP only protects against console Ctrl events, not
    # job-object membership, so also try to break the child out of the job
    # entirely. Some job objects don't permit breakaway, in which case
    # CreateProcess fails outright and we fall back to the old behavior.
    flags = subprocess.CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB
    try:
        return subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, creationflags=flags)
    except OSError:
        return subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT,
                                 creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)


def stop_process(proc: Optional[subprocess.Popen]) -> None:
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


# ab_server/modbus_server processes left running from an earlier, unrelated
# invocation (e.g. an interrupted prior run, or manual debugging) can squat
# on a port this run's allocator later hands to one of its own tests. That
# test's own server then fails to bind, but the client still connects --
# to the stale process instead -- and gets served against whatever tag
# config that old process happened to be started with. That produces a
# confusing, mis-attributed protocol-level test failure instead of an
# obvious "port already in use" one. Best-effort sweep before and after a
# run closes that hole; it's a no-op if nothing stale is running.
def kill_stray_servers() -> None:
    names = ["ab_server", "modbus_server"]
    if os.name == "posix":
        for name in names:
            subprocess.run(["pkill", "-f", name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    else:
        for name in names:
            subprocess.run(["taskkill", "/IM", f"{name}.exe", "/F"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# data_format=json.  Logix and Omron give one schema, so the same Point text must come from both.  A
# json check parses what follows the match, so the pattern matches "JSON: " and looks ahead at the rest.
POINT_UDT = (r'\{"format":"libplctag\.udt","version":1,"udt_id":1,"name":"Point","instance_size":12,"fields":\['
                  r'\{"name":"x","offset":0,"type":\{"kind":"atomic","code":196,"name":"DINT"\},"data_type":"INT32","is_system":false\},'
                  r'\{"name":"y","offset":4,"type":\{"kind":"atomic","code":202,"name":"REAL"\},"data_type":"FLOAT32","is_system":false\},'
                  r'\{"name":"z","offset":8,"type":\{"kind":"atomic","code":195,"name":"INT"\},"data_type":"INT16","is_system":false\}\]\}')
POINT_UDT_JSON = rf"^JSON: (?={POINT_UDT}$)"
# no tag uses Unused: @udts has every UDT in the PLC.
ALL_UDTS_JSON = (r'^JSON: (?=\{"format":"libplctag\.udts","version":1,"udts":\[\{"format":"libplctag\.udt",)'
                 rf'(?=.*[\[,]{POINT_UDT}[,\]])(?=.*"name":"Unused","instance_size":4,"fields":\[)')


def data_format_json_tests(sec, label: str, tag_base: str, tags_pattern: str, udt_pattern: str, udts_pattern: str, **kw) -> None:
    """@tags, @udt/1 and @udts as JSON.  Each JSON line must parse and match its pattern.  @udts has no other format."""
    sec.test(f"@udts refuses data_format=raw ({label})",
             [exe("test_data_format"), f"--tag={tag_base}&name=@udts&data_format=raw", "--expect=PLCTAG_ERR_UNSUPPORTED"],
             Group.FUNCTIONAL, **kw)
    for name, attrs, pattern in (("@tags", "&data_format=json", tags_pattern), ("@udt/1", "&data_format=json", udt_pattern),
                                 ("@udts", "", udts_pattern)):
        t = sec.test(f"{name} as JSON ({label})",
                     [exe("test_data_format"), f"--tag={tag_base}&name={name}{attrs}"], Group.FUNCTIONAL, **kw)
        sec.test(f"check: the {name} JSON parses and holds what the PLC has ({label})", None, Group.FUNCTIONAL, depends_on=t.id,
                 ports_needed=0, check=CheckSpec(log_file=t.log_file, pattern=pattern, expected=1, json=True))


def list_tags_cip_tests(sec, label: str, tag: str, content: str, **kw) -> None:
    """list_tags_cip prints one JSON line; it must parse and match content, a run of lookaheads."""
    t = sec.test(f"list tags and UDTs as JSON ({label})", [exe("list_tags_cip"), f"--tag={tag}"], Group.FUNCTIONAL, **kw)
    sec.test(f"check: the listing JSON parses and holds what the PLC has ({label})", None, Group.FUNCTIONAL, depends_on=t.id,
             ports_needed=0, check=CheckSpec(log_file=t.log_file, pattern=r'^(?=\{"format":"libplctag\.listing")' + content,
                                             expected=1, json=True))


def data_format_ignored(sec, label: str, tag: str, **kw) -> None:
    """A tag other than @tags, @udts or @udt/N is created as if data_format were not there."""
    sec.test(f"data_format ignored: {label}", [exe("test_data_format"), f"--tag={tag}", "--expect=PLCTAG_STATUS_OK"],
             Group.FUNCTIONAL, **kw)


REQUIRED_EXECUTABLES = [
    "ab_server", "modbus_server", "list_tags_cip", "test_tag_listing_reread", "scan_eip_network", "get_identity", "identity_shared", "test_create_shutdown_race", "test_callback_rules", "test_lock_destroy", "test_read_write_events",
    "strings", "simple", "bits", "async", "multithread", "shared_tag",
    "tag_rw2", "test_connection_stress", "test_create_from_tag", "test_data_format", "test_connection_tag",
    "test_callback_destroy", "test_timeout_next", "test_create_fail_callback", "test_cip_ops", "test_modbus_ops", "test_modbus_split_write",
    "test_connection_tag_late_join", "test_fairness", "test_auto_sync", "test_callback",
    "test_callback_ex", "test_callback_ex_async", "test_idle_disconnect", "test_retry_attr", "test_conn_settings",
    "test_modbus_multiple", "test_string_size_change", "test_omron_destroy", "test_omron_frag", "test_raw_cip", "test_reconnect_after_outage_async",
    "test_reconnect_after_outage_sync", "test_idle_peer_close", "test_shutdown", "test_shutdown_drain", "test_ab_server_framing", "test_modbus_server_framing",
    "test_set_size_fixed", "test_shutdown_restart", "test_special", "test_string", "test_tag_attributes",
    "test_tag_type_attribute", "thread_stress", "stress_rc_mem", "test_indexed_tags",
    "test_write_before_read", "test_lib_api_coverage", "test_attr_core", "test_attr_auto_sync_read", "test_attr_auto_sync_write",
    "test_bit_write", "test_auto_destroy", "test_reconnect_cycles", "test_find_or_create_tag", "test_many_tags", "test_request_churn",
    "test_conn_stats",
]


def check_executables_present() -> None:
    missing = [n for n in REQUIRED_EXECUTABLES if not (TEST_DIR / n).exists() and not (TEST_DIR / f"{n}.exe").exists()]
    if missing:
        print(f"Missing executables in {TEST_DIR}: {', '.join(missing)}")
        sys.exit(1)


def line_matches(pattern: re.Pattern, line: str, is_json: bool) -> bool:
    match = pattern.search(line)
    if not match or not is_json:
        return bool(match)
    try:
        json.loads(line[match.end():])
    except ValueError:
        return False
    return True


def run_check(check: CheckSpec) -> tuple[bool, str]:
    pattern = re.compile(check.pattern)
    count = 0
    try:
        with open(check.log_file, "r", errors="replace") as f:
            count = sum(1 for line in f if line_matches(pattern, line, check.json))
    except FileNotFoundError:
        return False, f"log file not found: {check.log_file}"
    if check.at_most is not None:
        if check.expected <= count <= check.at_most:
            return True, f"found {count} matches in {check.log_file}"
        return False, f"expected {check.expected} to {check.at_most} matches, found {count} in {check.log_file}"
    if (count >= check.expected) if check.at_least else (count == check.expected):
        return True, f"found {count} matches in {check.log_file}"
    return False, (f"expected {'at least ' if check.at_least else ''}{check.expected} matches, "
                   f"found {count} in {check.log_file}")


# ---------------------------------------------------------------------------
# Manifest: tests, flat (mirrors run_simulator_tests.sh 1:1)
# ---------------------------------------------------------------------------

# A few test binaries take no arguments and are hardcoded to connect to
# "gateway=127.0.0.1" with no port, which the library resolves to its
# compiled-in default EtherNet/IP port. Their server must be pinned to this
# literal port (see Test.exclusive_default_port), so the general-purpose
# dynamic port counter starts one above it to avoid ever handing this port
# out to an unrelated test.
DEFAULT_LIB_PORT = 44818

# Base for dynamically allocated server ports.
#
# Deliberately BELOW Linux's default ephemeral range (net.ipv4.ip_local_port_range
# is 32768-60999). Allocating server ports inside that range means a client
# connection's ephemeral source port can take the number in the window between
# _port_is_free() probing it and the server actually calling bind() -- which shows
# up as an intermittent "Address already in use" on a port the probe just reported
# as free. SO_REUSEADDR does not help against a live socket.
#
# Note DEFAULT_LIB_PORT itself is inside the ephemeral range and cannot move: it is
# the standard EtherNet/IP port and is compiled into the library. The handful of
# exclusive_default_port tests therefore keep that small exposure.
ALLOC_PORT_BASE = 20000


def build_manifest() -> Manifest:
    m = Manifest()
    F, S, T = Group.FUNCTIONAL, Group.STRESS, Group.TIMING

    # --- ControlLogix "fast" section ---------------------------------------
    fast_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--tag=Test_Array_1:DINT[1000]",
                        "--tag=Test_Array_2x3:DINT[2,3]", "--tag=Test_Array_2x3x4:DINT[2,3,4]",
                        "--tag=TestReal:REAL[1]", "--tag=TestLReal:LREAL[1]",
                        "--tag=TestLint:LINT[1]", "--tag=TestSint:SINT[1]",
                        "--tag=TestIntArray:INT[10]",
                        "--tag=TestString:STRING[4]"],
        startup_wait_s=3,
    )
    gw = "127.0.0.1:{PORT}"

    def list_identity(section, plc, vendor, device_type, product_code, product_name):
        """scan_eip_network's ListIdentity over UDP, and the one device line it must print."""
        scan = section.test(f"ListIdentity discovery over UDP ({plc})",
                  [exe("scan_eip_network"), "--network=127.0.0.1/32", "--delay-max-ms=500", "--port={PORT}"], F)
        section.test(f"check: ListIdentity discovery over UDP ({plc})", None, F, depends_on=scan.id, ports_needed=0,
                  check=CheckSpec(log_file=scan.log_file,
                                  pattern=rf'^127\.0\.0\.1\t\d+\t{vendor}\t{device_type}\t{product_code}\t.*\t'
                                          rf'{re.escape(product_name)}\t3$',
                                  expected=1))

    sec = m.section("controllogix_fast", server=fast_server)
    list_identity(sec, "ControlLogix", 1, 14, 164, "1756-L81E/B")

    # @identity: Get_Attributes_All on the Identity object, class 1 instance 1.  With a path
    # the request is routed inside an Unconnected Send, without one it goes out unrouted --
    # the two branches of cip/identity_tag.c:184.  Nothing in this suite reached either before.
    sec.test("identity, routed",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={gw}&path=1,0&plc=generic&name=@identity&debug=3"], F)
    sec.test("identity, unrouted",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={gw}&plc=generic&name=@identity&debug=3"], F)
    # @identity on the family's own PLC type rides the family's connection: connected by default.
    sec.test("identity, Logix, connected",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@identity&debug=3"], F)
    sec.test("identity, Logix, unconnected",
              [exe("get_identity"),
               f"--tag=protocol=ab_eip&gateway={gw}&path=1,0&plc=ControlLogix&use_connected_msg=0&name=@identity&debug=3"], F)
    # @identity in a process that already has a Logix tag open (issue 690).  A generic or no-plc
    # @identity shares whatever connection is there and messages its way; a named PLC type only
    # shares a connection that messages the way it asks; another connection group never shares.
    lgx_tag = f"protocol=ab_eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"
    lgx_id = f"protocol=ab_eip&gateway={gw}&path=1,0&name=@identity"
    for desc, first, ident, sessions, connected in (
            ("generic @identity shares a connected Logix connection", lgx_tag, "&plc=generic", 1, 1),
            ("no-plc @identity shares a connected Logix connection", lgx_tag, "", 1, 1),
            ("Logix @identity shares a connected Logix connection", lgx_tag, "&plc=ControlLogix", 1, 1),
            ("generic @identity shares an unconnected Logix connection", lgx_tag + "&use_connected_msg=0", "&plc=generic", 1, 0),
            ("connected Logix @identity does not share an unconnected connection",
             lgx_tag + "&use_connected_msg=0", "&plc=ControlLogix", 2, 1),
            ("unconnected Logix @identity does not share a connected connection",
             lgx_tag, "&plc=ControlLogix&use_connected_msg=0", 2, 0),
            ("generic @identity in another connection group opens its own", lgx_tag, "&plc=generic&connection_group_id=7", 2, 0)):
        sec.test(desc, [exe("identity_shared"), f"--tag={first}", f"--identity={lgx_id}{ident}",
                        f"--expect-sessions={sessions}", f"--expect-connected={connected}"], F)
    # "STRING" is a different type on each PLC family: a UDT sent as an abbreviated struct
    # (a0 02 ce 0f) on Logix, SHORT_STRING on Micro800, the plain CIP STRING on Omron.  The
    # element stride differs with it (88/83/84 bytes), so writing one element of an array and
    # reading its neighbours back is what actually pins the encoding down.
    # The CIP Read-Modify-Write, service 0x4e on a tag path, which is how the library sets or
    # clears one bit.  ab_server had no handler for it until 2026-10-07, so none of this was
    # reachable and the whole path was hardware-only.
    sec.test("INT bit read/write (CIP read-modify-write)",
              [exe("tag_rw2"), "--type=bit",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestIntArray[0].13",
               "--write=1", "--check=1", "--debug=4"], F)
    # Clearing exercises the AND mask, setting only the OR mask.  They fail separately.
    sec.test("INT bit clear (CIP read-modify-write)",
              [exe("tag_rw2"), "--type=bit",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestIntArray[0].13",
               "--write=0", "--check=0", "--debug=4"], F)
    sec.test("LINT bit read/write (CIP read-modify-write, 64 bit word)",
              [exe("tag_rw2"), "--type=bit",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestLint.43",
               "--write=1", "--check=1", "--debug=4"], F)
    sec.test("LINT bit clear (CIP read-modify-write, 64 bit word)",
              [exe("tag_rw2"), "--type=bit",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestLint.43",
               "--write=0", "--check=0", "--debug=4"], F)
    # --check on a bit tag re-reads only that bit, so the four tests above pass even if the
    # masks clobbered the neighbours.  These stamp a pattern on the whole word and require
    # exactly one bit to move.  The mask width is the thing being pinned: an INT is two bytes
    # and a LINT is eight, and ab_server now rejects any other width the way a controller does.
    sec.test("INT bit write changes only that bit (CIP read-modify-write)",
              [exe("test_bit_write"), "--bit=13", "--debug=4",
               f"--word-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestIntArray[0]",
               f"--bit-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestIntArray[0].13"], F)
    sec.test("LINT bit write changes only that bit (CIP read-modify-write, 64 bit word)",
              [exe("test_bit_write"), "--bit=43", "--debug=4",
               f"--word-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestLint",
               f"--bit-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestLint.43"], F)
    # A bit in an indexed element of an array: the RMW path has to resolve the index before it
    # masks, and masking element 0 instead would pass every test above.
    # Where the device applies the mask, the client's buffer cannot matter at all.
    sec.test("INT bit write survives a stale buffer (device applies the mask)",
              [exe("test_bit_write"), "--stale", "--bit=13", "--debug=4",
               f"--word-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestIntArray[0]",
               f"--bit-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestIntArray[0].13"], F)
    sec.test("INT array element 7 bit write changes only that bit",
              [exe("test_bit_write"), "--bit=2", "--debug=4",
               f"--word-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestIntArray[7]",
               f"--bit-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestIntArray[7].2"], F)

    sec.test("Logix STRING UDT read/write and element stride",
              [exe("tag_rw2"), "--type=string",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=4&name=TestString",
               "--debug=4", "--write=str_zero,str_one,HelloWorld,str_three"], F)
    sec.test("basic unconnected tag read/write",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=10&name=TestBigArray&use_connected_msg=0",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9"], F)
    sec.test("basic unconnected large tag read/write",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1000&name=TestBigArray&use_connected_msg=0",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9"], F)
    sec.test("basic connected tag read/write",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=10&name=TestBigArray",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9"], F)
    # No plc: the connection reads the Identity object and takes the Logix row from the reply,
    # then appends the Message Router to the path for the Forward Open.
    no_plc_lgx = sec.test("no plc: identified as Logix, connected read/write",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&elem_count=10&name=TestBigArray",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9", "--check"], F)
    sec.test("check: no plc identified the device as Logix", None, F, depends_on=no_plc_lgx.id, ports_needed=0,
              check=CheckSpec(log_file=no_plc_lgx.log_file, pattern=r"Identified a Logix, connected\.", expected=1))
    sec.test("basic connected large tag read/write",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1000&name=TestBigArray",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9"], F)
    # These two take no arguments and are hardcoded to the library's default
    # gateway/port (they're protocol-specific by nature, not consolidation
    # candidates -- see stress_rc_mem/test_indexed_tags in the manifest
    # design notes). Give each its own server pinned to that literal port,
    # serialized against each other and against the controllogix_slow default-
    # port test below via exclusive_default_port (see Test docstring).
    fast_default_port_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", f"--port={DEFAULT_LIB_PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--tag=Test_Array_1:DINT[1000]",
                        "--tag=Test_Array_2x3:DINT[2,3]", "--tag=Test_Array_2x3x4:DINT[2,3,4]"],
        startup_wait_s=3,
    )
    sec.test("stress RC memory code", [exe("stress_rc_mem")], S,
              server=fast_default_port_server, ports_needed=0, exclusive_default_port=True)
    sec.test("CIP thread stress",
              [exe("thread_stress"), "20", f"protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray"], S)
    # Random reads, writes, aborts and destroys with 0-4 ms timeouts: every way a CIP request is
    # released, and the reuse of each tag's spare request.  Each has its own server, no --debug.
    def churn_server(plc: str, path: Optional[str], tag: str, delay_ms: int) -> ServerSpec:
        return ServerSpec(exe_path=exe("ab_server"),
                          args_template=[f"--plc={plc}", "--port={PORT}", f"--tag={tag}", f"--delay-ms={delay_ms}"]
                                        + ([f"--path={path}"] if path else []),
                          startup_wait_s=1)
    for delay_ms in (0, 2):
        sec.test(f"request churn ControlLogix, server delay {delay_ms} ms",
                  [exe("test_request_churn"), f"protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix", "Churn",
                   "200", "8", "10"], S, server=churn_server("ControlLogix", "1,0", "Churn:DINT[200]", delay_ms))
    for server_plc, plc, path in (("PLC/5", "plc5", None), ("SLC500", "slc500", None),
                                  ("Micrologix", "micrologix", None), ("LgxPccc", "lgxpccc", "1,0")):
        sec.test(f"request churn {plc}, server delay 1 ms",
                  [exe("test_request_churn"), f"protocol=ab-eip&gateway={gw}&plc={plc}" + (f"&path={path}" if path else ""),
                   "N7:", "50", "4", "10"], S, server=churn_server(server_plc, path, "N7[50]", 1))
    for server_plc, client in (("Omron", "path=18,127.0.0.1&plc=omron-njnx"), ("Micro800", "plc=Micro800")):
        sec.test(f"request churn {server_plc}, server delay 1 ms",
                  [exe("test_request_churn"), f"protocol=ab-eip&gateway={gw}&{client}", "Churn", "200", "8", "10"], S,
                  server=churn_server(server_plc, None, "Churn:DINT[200]", 1))
    # Raw CIP tags are the one tag type whose request is the CIP message alone, so
    # they are what exercises the library's own EIP/CPF framing. Run both messaging
    # modes: the framing is the only thing that differs between them.
    # Split, pipelined and unknown-command requests over a raw socket: ab_server's own TCP framing.
    sec.test("ab_server EIP framing", [exe("test_ab_server_framing"), "{PORT}"], F)
    sec.test("raw CIP tag, connected messaging",
              [exe("test_raw_cip"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@raw",
               "--read=TestReal"], F)
    sec.test("raw CIP tag, unconnected messaging",
              [exe("test_raw_cip"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&use_connected_msg=0&name=@raw",
               "--read=TestReal"], F)
    # Rockwell tag and UDT listing.  Its own server: UDT, STRING and multi-dimension tags for the
    # listing to describe, 40 long names so an unconnected listing needs several 0x55 requests,
    # and a 32-member UDT whose definition needs several Read Template fragments unconnected.
    # Point is template 1 (members 2-4), so Big is template 5.
    big_members = ",".join(f"Member_With_A_Long_Name_Number_{i:02d}:DINT" for i in range(32))
    listing_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                       "--udt=Point:x:DINT,y:REAL,z:INT", f"--udt=Big:{big_members}", "--udt=Unused:u:DINT",
                       "--udt=Text10:LEN:DINT,DATA:SINT[10]", "--tag=Texts:Text10[4]",
                       "--tag=TestString:STRING[4]", "--tag=P:Point[1]", "--tag=Pts:Point[5]", "--tag=B:Big[1]",
                       "--tag=Grid:INT[2,3]", "--tag=Bits:BOOL[64]"]
                      + [f"--tag=Long_Tag_Name_For_Listing_{i:02d}:DINT[1]" for i in range(40)],
        startup_wait_s=1,
    )
    # no plc: Identity names it, and the tag strings carry it.
    list_tags_cip_tests(sec, "AB ControlLogix", "protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0",
                        r'(?=.*"name":"Point","instance_size")(?=.*"name":"Big","instance_size")(?=.*"name":"Unused","instance_size")'
                        r'(?=.*"name":"STRING","instance_size")(?=.*&path=1,0&plc=ControlLogix&elem_count=6&name=Grid")'
                        r'(?=.*"name":"Bits","instance_id":\d+,"type":\{"kind":"atomic","code":211,"name":"DWORD"\},"data_type":"BOOL_ARRAY","is_system":false,"elem_size":4,"dims":\[2\])',
                        server=listing_server)
    sec.test("list_tags_cip refuses a name in --tag",
              [exe("list_tags_cip"), "--tag=protocol=ab-eip&gateway=127.0.0.1&path=1,0&Name=@tags"], F,
              server=None, ports_needed=0, expect_failure=True)
    # tag_rw2 --type=text prints the JSON on one line as it is, and a string tag's strings one per line.
    text_json = sec.test("tag_rw2 --type=text prints @tags JSON (AB ControlLogix)",
              [exe("tag_rw2"), "--type=text",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&name=@tags&data_format=json"], F,
              server=listing_server)
    sec.test("check: the @tags text is one line of JSON", None, F, depends_on=text_json.id, ports_needed=0,
             check=CheckSpec(log_file=text_json.log_file, pattern=r'^(?=\{"format":"libplctag\.tags")', expected=1, json=True))
    text_str = sec.test("tag_rw2 --type=text prints a string tag's strings (AB ControlLogix)",
              [exe("tag_rw2"), "--type=text",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&elem_count=3&name=TestString"], F,
              server=ServerSpec(exe_path=exe("ab_server"),
                                args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                                               "--tag=TestString:STRING[3]"],
                                startup_wait_s=1))
    # the server's strings start empty, so that is three empty lines.
    sec.test("check: the string text is three empty lines", None, F, depends_on=text_str.id, ports_needed=0,
             check=CheckSpec(log_file=text_str.log_file, pattern=r"^$", expected=3))
    sec.test("tag listing read twice, connected (AB ControlLogix)",
              [exe("test_tag_listing_reread"),
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&name=@tags"], F,
              server=listing_server)
    lgx_list_uc = sec.test("tag listing read twice, unconnected (AB ControlLogix)",
              [exe("test_tag_listing_reread"),
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&use_connected_msg=0&name=@tags"], F,
              server=listing_server)
    sec.test("check: the unconnected listing took more than one request", None, F, depends_on=lgx_list_uc.id,
              ports_needed=0,
              check=CheckSpec(log_file=lgx_list_uc.server_log_file, pattern=r"Tag listing from instance \d+: \d+ tags, more 1",
                              expected=1, at_least=True))
    lgx_udt_uc = sec.test("UDT definition read in fragments, unconnected (AB ControlLogix)",
              [exe("tag_rw2"), "--type=uint8",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&use_connected_msg=0&name=@udt/5"], F,
              server=listing_server)
    sec.test("check: the UDT definition took more than one fragment", None, F, depends_on=lgx_udt_uc.id, ports_needed=0,
              check=CheckSpec(log_file=lgx_udt_uc.server_log_file, pattern=r"Template 5 read from [1-9]\d*:",
                              expected=1, at_least=True))

    # data_format: @tags and @udt/N as JSON or raw, and ignored on every other tag.
    lgx_base = "protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0"
    data_format_json_tests(sec, "AB ControlLogix", f"{lgx_base}&plc=ControlLogix",
                           r'^JSON: (?=.*\{"name":"Grid","instance_id":\d+,"type":\{"kind":"atomic","code":195,"name":"INT"\},"data_type":"INT16","is_system":false,"elem_size":2,"dims":\[2,3\],"dim_starts":\[0,0\],"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&path=1,0&plc=ControlLogix&elem_count=6&name=Grid"\})'
                           r'(?=.*\{"name":"P","instance_id":\d+,"type":\{"kind":"udt","udt_id":1\},"data_type":"UDT","udt_id":1,"is_system":false,"elem_size":12,"dims":\[\],"dim_starts":\[\],"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&path=1,0&plc=ControlLogix&elem_count=1&name=P"\})',
                           POINT_UDT_JSON, ALL_UDTS_JSON, server=listing_server)
    # Text10 is a string by its members, LEN and DATA.  Its str_* values make a tag string that writes and reads it.
    text10 = "str_max_capacity=10&str_pad_bytes=2&str_total_length=16"
    strings = sec.test("@tags as JSON finds the strings (AB ControlLogix)",
              [exe("test_data_format"), f"--tag={lgx_base}&plc=ControlLogix&name=@tags&data_format=json"], F, server=listing_server)
    sec.test("check: STRING and a LEN and DATA UDT are strings (AB ControlLogix)", None, F, depends_on=strings.id, ports_needed=0,
             check=CheckSpec(log_file=strings.log_file, expected=1, json=True, pattern=
                             r'^JSON: (?=.*"name":"Texts",[^[]*"data_type":"STRING","udt_id":\d+,"is_system":false,"string":\{"str_is_counted":1,'
                             r'"str_count_word_bytes":4,"str_is_fixed_length":1,"str_is_zero_terminated":0,"str_is_byte_swapped":0,'
                             r'"str_max_capacity":10,"str_pad_bytes":2,"str_total_length":16\},"elem_size":16,"dims":\[4\])'
                             rf'(?=.*&{text10}&elem_count=4&name=Texts")'
                             r'(?=.*"name":"TestString",[^[]*"data_type":"STRING","udt_id":4046,[^[]*"str_max_capacity":82,)'))
    # a Logix has 32 BOOLs in each element, so BOOL[64] is two.
    sec.test("BOOL[64] array writes and reads as two 32-bit words (AB ControlLogix)",
             [exe("tag_rw2"), "--type=uint32", f"--tag={lgx_base}&plc=ControlLogix&elem_count=2&name=Bits",
              "--write=1515870810,4294967295", "--check"], F, server=listing_server)
    sec.test("BOOL[64] array has no third 32-bit word (AB ControlLogix)",
             [exe("tag_rw2"), "--type=uint32", f"--tag={lgx_base}&plc=ControlLogix&elem_count=3&name=Bits"], F,
             server=listing_server, expect_failure=True)
    sec.test("BOOL 37 of a BOOL[64] array is bit 5 of word 1 (AB ControlLogix)",
             [exe("tag_rw2"), "--type=bit", f"--tag={lgx_base}&plc=ControlLogix&name=Bits[1].5", "--write=1", "--check=1"], F,
             server=listing_server)
    sec.test("a LEN and DATA string is written and read (AB ControlLogix)",
             [exe("tag_rw2"), "--type=string",
              f"--tag={lgx_base}&plc=ControlLogix&{text10}&elem_count=1&name=Texts[2]", "--write=abcdefghij"], F, server=listing_server)
    # No string fits in these.  tag_rw2 must say so and stop, not add the error to its offset and go on.
    for label, attrs, error in (("a bit", "name=Bits[1].5", "PLCTAG_ERR_UNSUPPORTED"),
                                ("4 bytes of data", "elem_count=1&name=Bits", "PLCTAG_ERR_OUT_OF_BOUNDS")):
        no_str = sec.test(f"tag_rw2 stops when {label} is read as a string (AB ControlLogix)",
                          [exe("tag_rw2"), "--type=string", f"--tag={lgx_base}&plc=ControlLogix&{attrs}"], F,
                          server=listing_server, expect_failure=True)
        sec.test(f"check: tag_rw2 gave the error for {label}", None, F, depends_on=no_str.id, ports_needed=0,
                 check=CheckSpec(log_file=no_str.log_file, expected=1,
                                 pattern=rf"^ERROR: error {error} getting the string at offset 0!$"))
    # @udts asks the PLC for its UDT IDs: 81 of them need two replies unconnected, then one definition each.
    many_udts = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0", "--tag=D:DINT[1]"]
                      + [f"--udt=Many{i:02d}:u:DINT" for i in range(80)],
        startup_wait_s=1,
    )
    for label, attrs in (("connected", ""), ("unconnected", "&use_connected_msg=0")):
        many = sec.test(f"@udts reads the PLC's list of 81 UDTs, {label} (AB ControlLogix)",
                        [exe("test_data_format"), f"--tag={lgx_base}&plc=ControlLogix{attrs}&name=@udts"], F, server=many_udts)
        sec.test(f"check: @udts has the first and the last of 81 UDTs, {label} (AB ControlLogix)", None, F, depends_on=many.id,
                 ports_needed=0, check=CheckSpec(log_file=many.log_file, expected=1, json=True,
                                                 pattern=r'^JSON: (?=.*"name":"Many00")(?=.*"name":"Many79")(?=.*"udt_id":4046,"name":"STRING")'))
        sec.test(f"check: @udts tried no ID that is not in the list, {label} (AB ControlLogix)", None, F, depends_on=many.id,
                 ports_needed=0, check=CheckSpec(log_file=many.server_log_file, expected=0, pattern=r"No template \d+!"))
    # many is now the unconnected one: its replies are small.
    sec.test("check: the unconnected list of UDTs took more than one reply (AB ControlLogix)", None, F, depends_on=many.id,
             ports_needed=0, check=CheckSpec(log_file=many.server_log_file, expected=1, at_least=True,
                                             pattern=r"Template listing from instance \d+: \d+ templates, more 1"))
    sec.test("@tags as JSON, PLC type from Identity, data_format in capitals (AB ControlLogix)",
              [exe("test_data_format"), f"--tag={lgx_base}&name=@tags&data_format=JSON"], F, server=listing_server)
    lgx_raw = sec.test("@tags with data_format=raw (AB ControlLogix)",
              [exe("test_data_format"), f"--tag={lgx_base}&plc=ControlLogix&name=@tags&data_format=raw"], F,
              server=listing_server)
    sec.test("check: data_format reads back as raw (AB ControlLogix)", None, F, depends_on=lgx_raw.id, ports_needed=0,
              check=CheckSpec(log_file=lgx_raw.log_file, pattern=r'^data_format is "raw"\.$', expected=1))
    sec.test("data_format refused: not raw or json (AB ControlLogix)",
              [exe("test_data_format"), f"--tag={lgx_base}&plc=ControlLogix&name=@tags&data_format=xml",
               "--expect=PLCTAG_ERR_BAD_PARAM"], F, server=listing_server)
    for label, attrs in (
            ("json on a data tag", "plc=ControlLogix&name=TestString&data_format=json"),
            ("raw on a data tag", "plc=ControlLogix&name=TestString&data_format=raw"),
            ("json on a data tag, PLC type from Identity", "name=TestString&data_format=json"),
            ("json on @identity", "plc=ControlLogix&name=@identity&data_format=json"),
            ("json on @raw", "plc=ControlLogix&name=@raw&data_format=json"),
            ("json on @connection", "plc=ControlLogix&name=@connection&data_format=json")):
        data_format_ignored(sec, f"{label} (AB ControlLogix)", f"{lgx_base}&{attrs}", server=listing_server)
    # Several raw tags at once so the connection bundles their CIP messages into one
    # Multiple Service Packet, which assembles and splits differently from a lone request.
    # Writing a tag the caller never read: the library has to fetch the type itself and
    # still land a correct element size.  The array matters -- an element size derived
    # from a fragmented reply rather than from one element comes out as zero.
    sec.test("write before read, scalar and array",
              [exe("test_write_before_read"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=Test_Array_1",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1000&name=Test_Array_1"], F)
    # Abort a read in flight and read again at once: the aborted read completes once with
    # ABORT, the next once with OK, never with PENDING (#687).
    sec.test("abort a read, then read again (connected and unconnected)",
              [exe("test_write_before_read"), "--abort-reread",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1000&name=Test_Array_1",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1000&name=Test_Array_1&use_connected_msg=0"], F)
    # A create read that ends in an abort or a PLC error fails the create for good: status,
    # read and write all keep reporting it.  Its own server, so nothing races the tests above.
    create_fail_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0", "--tag=Test_Array_1:DINT[1000]"],
        startup_wait_s=1,
    )
    sec.test("aborted create read fails the create for good",
              [exe("test_write_before_read"), "--abort-create-read",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=Test_Array_1",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1000&name=Test_Array_1"], F,
              server=create_fail_server)
    sec.test("async create of a missing tag fails for good",
              [exe("test_write_before_read"), "--missing-tag",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=No_Such_Tag"], F,
              server=create_fail_server)
    # the same with no plc, so the create waits on the probe before its read can fail.
    sec.test("no plc: async create of a missing tag fails for good",
              [exe("test_write_before_read"), "--missing-tag",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&elem_count=1&name=No_Such_Tag"], F,
              server=create_fail_server)
    # @udt reads its definition at create, so an id the server does not answer fails there.
    sec.test("async create of a @udt the server refuses fails for good",
              [exe("test_write_before_read"), "--missing-tag",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@udt/4000"], F,
              server=create_fail_server)
    # A Forward Open the PLC refuses for its route is the PLC's answer for every tag waiting on
    # that connection: async creates fail with it, and a sync create reports it, not TIMEOUT.
    # The same tag twice: the second create starts during the backoff after the refusal and must
    # get the same error, not wait for the retry.
    refused_route = f"--tag=protocol=ab-eip&gateway={gw}&path=1,5&plc=ControlLogix&elem_count=1&name=Test_Array_1"
    sec.test("async create through a refused route fails for good",
              [exe("test_write_before_read"), "--missing-tag", refused_route, refused_route], F,
              server=create_fail_server)
    # A link that is offline (0x0800) is a PLC that is down for maintenance, not a missing route:
    # the tag waits for the reconnect and succeeds once the link is back.
    link_offline_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[10]", "--link_offline=2"],
        startup_wait_s=1,
    )
    link_offline_test = sec.test("a network link offline at Forward Open is retried, not a failure",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=3"], F, server=link_offline_server)
    sec.test("check the link offline refusals were seen", None, F, depends_on=link_offline_test.id, ports_needed=0,
              check=CheckSpec(log_file=link_offline_test.log_file, pattern=r"\(0x01/0x0800\)", expected=2, at_least=True))
    # Out of connections (0x0113) clears when another connection closes: the tag waits too.
    out_of_conn_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[10]", "--out_of_connections=2"],
        startup_wait_s=1,
    )
    out_of_conn_test = sec.test("a PLC out of connections at Forward Open is retried, not a failure",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=3"], F, server=out_of_conn_server)
    sec.test("check the out of connections refusals were seen", None, F, depends_on=out_of_conn_test.id, ports_needed=0,
              check=CheckSpec(log_file=out_of_conn_test.log_file, pattern=r"\(0x01/0x0113\)", expected=2, at_least=True))
    refused_route_sync = sec.test("sync create through a refused route fails with the PLC's error",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,5&plc=ControlLogix&elem_count=1&name=Test_Array_1"], F,
              server=create_fail_server, expect_failure=True)
    sec.test("check the refused route was reported, not a timeout",
              None, F, depends_on=refused_route_sync.id, ports_needed=0,
              check=CheckSpec(log_file=refused_route_sync.log_file,
                               pattern=r"Error creating tag PLCTAG_ERR_BAD_PARAM", expected=1))
    sec.test("raw CIP tags bundled into one packet",
              [exe("test_raw_cip"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@raw",
               "--read=TestReal", "--count=4"], F)
    sec.test("auto sync",
              [exe("test_auto_sync"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[4]&auto_sync_read_ms=600&auto_sync_write_ms=20"], T)
    sec.test("indexed tags", [exe("test_indexed_tags")], F,
              server=fast_default_port_server, ports_needed=0, exclusive_default_port=True)
    sec.test("core attribute read/write permissions and round trips", [exe("test_attr_core")], F,
              server=fast_default_port_server, ports_needed=0, exclusive_default_port=True)
    sec.test("auto_sync_read_ms set at runtime changes the read rate", [exe("test_attr_auto_sync_read")], T,
              server=fast_default_port_server, ports_needed=0, exclusive_default_port=True)
    sec.test("auto_sync_write_ms set at runtime changes the write delay", [exe("test_attr_auto_sync_write")], T,
              server=fast_default_port_server, ports_needed=0, exclusive_default_port=True)
    sec.test("lib.c public API coverage (float32/64, int64, int8, raw_bytes, lock, byte_order)",
              [exe("test_lib_api_coverage"),
               f"--real-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_type=REAL&elem_count=1&name=TestReal",
               f"--lreal-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_type=LREAL&elem_count=1&name=TestLReal",
               f"--lint-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_type=LINT&elem_count=1&name=TestLint",
               f"--sint-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_type=SINT&elem_count=1&name=TestSint",
               f"--byteorder-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"], F)
    # Auto sync on tags larger than one packet: every read and write takes several requests.
    # 8000 bytes is 2-3 requests connected.
    big_auto_server = ServerSpec(exe_path=exe("ab_server"),
                                 args_template=["--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                                                "--tag=TestBigArray:DINT[2000]"],
                                 startup_wait_s=1)
    big_auto_tag = f"protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray&elem_count=2000"
    sec.test("auto-sync reads and writes of a tag larger than one packet (AB ControlLogix)",
              [exe("test_auto_sync"), f"--tag={big_auto_tag}&auto_sync_read_ms=600&auto_sync_write_ms=20"], T,
              server=big_auto_server)
    # Mixed periods re-arm tags into the middle of the handler's tag list, not at either end.
    sec.test("auto-sync reads at mixed periods (AB ControlLogix)",
              [exe("test_auto_read"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]",
               "--num-tags=700", "--duration=10", "--periods=50,100,250,500,1000,2000,5000"], T)
    sec.test("auto-destroy idle tags (AB ControlLogix)",
              [exe("test_auto_destroy"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray[0]"], T)
    # No plc attribute: the tags are created while the connection still identifies the device.
    sec.test("auto-destroy idle tags, PLC type probed (AB ControlLogix)",
              [exe("test_auto_destroy"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&name=TestBigArray[0]"], T)
    sec.test("find_or_create_tag finds or creates a shared tag (AB ControlLogix)",
              [exe("test_find_or_create_tag"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray[0]",
               f"--missing-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=No_Such_Tag"], T)
    # Create reads are packed with a guessed reply size.  At a 1 ms delay, 10000 create reads on
    # one connection take well under a second, but have taken 23 s under TSan on a slow CI machine.
    # Unpacked they take about 15 s, or 45 s under TSan, so the 60 s limit only catches creates that
    # get far slower, not ones that are no longer packed.  The LINT elements are bigger than the
    # guess, so their packed create reads come back partial.  The empty-fragment server answers the
    # first reads with no data at all, which must send those create reads again on their own rather
    # than guess forever.
    many_tags_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--plc=ControlLogix", "--port={PORT}", "--path=1,0", "--delay-ms=1",
                        "--tag=perfTag1:DINT[10000]", "--tag=perfLint1:LINT[2000]"],
        startup_wait_s=1,
    )
    many_tags_frag_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--plc=ControlLogix", "--port={PORT}", "--path=1,0", "--delay-ms=1",
                        "--tag=perfTag1:DINT[1000]", "--empty_frag=3"],
        startup_wait_s=1,
    )
    sec.test("10000 tags create packed, write and read back (AB ControlLogix)",
              [exe("test_many_tags"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix",
               "--name=perfTag", "--tags=10000", "--max-create-ms=60000"], T, server=many_tags_server)
    sec.test("2000 LINT tags: packed create reads larger than the guess (AB ControlLogix)",
              [exe("test_many_tags"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix",
               "--name=perfLint", "--tags=2000", "--threads=4"], T, server=many_tags_server)
    sec.test("packed create reads answered with empty fragments go again alone (AB ControlLogix)",
              [exe("test_many_tags"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix",
               "--name=perfTag", "--tags=1000"], T, server=many_tags_frag_server)
    sec.test("auto-destroy does not reconnect an idle connection (AB ControlLogix)",
              [exe("test_auto_destroy"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray[0]",
               f"--conn-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection"], T)
    sec.test("idle disconnect and reconnect with runtime timeout change (AB ControlLogix)",
              [exe("test_idle_disconnect"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray"], T)
    sec.test("reconnect 20 times in a row with a new connection ID each time (AB ControlLogix)",
              [exe("test_reconnect_cycles"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               f"--conn-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection"], T)
    sec.test("connection_retry_max_delay_ms read and clamped at create (AB ControlLogix)",
              [exe("test_retry_attr"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=TestBigArray"], F)
    # Connection settings: the connection takes the latest value, from a creating or joining tag string or a set
    # through any data or @connection tag.
    sec.test("connection settings set at create, on join and at runtime (AB ControlLogix)",
              [exe("test_conn_settings"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               f"--conn-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection"], F)
    sec.test("conn_max_buffer_size limits the connection, first tag's value counts (AB ControlLogix)",
              [exe("test_conn_settings"), "--mode=max-size",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               f"--conn-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection"], F)
    # without a Forward Open the PLC does not know the limit, and fills its replies to the normal size.
    sec.test("conn_max_buffer_size does not break unconnected reads (AB ControlLogix)",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&use_connected_msg=0&elem_count=1000"
               "&name=TestBigArray&conn_max_buffer_size=128"], F)
    sec.test("a joining tag's idle timeout disconnects the connection (AB ControlLogix)",
              [exe("test_conn_settings"), "--mode=idle-join",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"], T)
    sec.test("hard library shutdown",
              [exe("test_shutdown"),
               f"--tag=protocol=ab_eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_type=DINT&elem_count=1&name=TestBigArray[%d]&auto_sync_read_ms=200&auto_sync_write_ms=20"], F)
    sec.test("library shutdown and restart",
              [exe("test_shutdown_restart"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"], F)
    # Every reply, Forward Close included, is delayed 100 ms (under the 150 ms Forward Close
    # reply timeout).  60 connections closed one after another take about 6 s, past the 5 s
    # teardown timeout; closed in parallel by their handlers, about one delay.
    shutdown_drain_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--plc=ControlLogix", "--port={PORT}", "--path=1,0", "--delay-ms=100",
                        "--tag=TestDINT:DINT[1]"],
        startup_wait_s=1,
    )
    sec.test("shutdown drains 60 slow connections in parallel and leaves no threads",
              [exe("test_shutdown_drain"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestDINT",
               "--conns=60", "--max-ms=3000"], T, server=shutdown_drain_server)
    # Every read and write raises one STARTED and one COMPLETED with its result (a timeout, an
    # abort, a cache hit included); a refused call raises one STARTED with the error (#699).
    # Each reply is delayed 500 ms, so a 100 ms timeout always expires.
    slow_reply_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--plc=ControlLogix", "--port={PORT}", "--path=1,0", "--delay-ms=500",
                        "--tag=TestDINT:DINT[1]"],
        startup_wait_s=1,
    )
    sec.test("read and write events: one STARTED and one COMPLETED, refusals one STARTED",
              [exe("test_read_write_events"), f"--gateway={gw}"], T, server=slow_reply_server)
    sec.test("connection tag connection state transitions (ControlLogix)",
              [exe("test_connection_tag"), f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&connection_inactivity_timeout_ms=5000&name=@connection"], T)
    # The status must be the connection's own and not only what callbacks were told, so an app
    # with no callback that creates with a timeout of 0 can poll it through the sequence.  The
    # response delay holds CONNECTING across Register Session and the Forward Open.
    delayed_conn_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--delay-ms=300"],
        startup_wait_s=1,
    )
    sec.test("@connection status polled with no callback walks the states (ControlLogix)",
              [exe("test_connection_tag"), "--poll",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&connection_inactivity_timeout_ms=5000&name=@connection"],
              T, server=delayed_conn_server)
    sec.test("multiple simultaneous @connection tags on same session (ControlLogix)",
              [exe("test_connection_tag"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection",
               "--num-tags=3",
               f"--data-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]",
               "--idle-timeout-ms=5000"], F)
    sec.test("@connection tag late join -- session already UP before tag created (ControlLogix)",
              [exe("test_connection_tag_late_join"),
               f"--data-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]",
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection",
               "--timeout=5000"], F)
    sec.test("@connection tag 2-cycle reconnect (5 s idle timeout, ControlLogix)",
              [exe("test_connection_tag"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection",
               "--cycles=2",
               f"--data-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]",
               "--idle-timeout-ms=5000"], T)
    sec.test("destroy tag from inside its own callback (AB/EIP)",
              [exe("test_callback_destroy"),
               f"protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]"], F)
    sec.test("no callback after a failed plc_tag_create_ex() returns (AB/EIP)",
              [exe("test_create_fail_callback"),
               f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]&auto_sync_read_ms=50",
               # no plc and its own connection: it waits for identify, then fails on the bad name (#684).
               f"--failing-tag=protocol=ab-eip&gateway={gw}&path=1,0&connection_group_id=1&elem_count=1&name=1abc"], F)
    # An operation queued, packed or on the wire.  Each test gets its own simulator, because
    # each writes TestBigArray first and checks every element it reads back.  The delay holds
    # each exchange open long enough for the next reads to queue behind it and pack.
    def cip_ops_server(delay_ms: int) -> ServerSpec:
        return ServerSpec(exe_path=exe("ab_server"),
                          args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                                         "--tag=TestBigArray:DINT[2000]", f"--delay-ms={delay_ms}"],
                          startup_wait_s=1)
    cip_ops_base = f"--base=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix"
    abort_packed = sec.test("abort one of several packed reads; the rest complete",
              [exe("test_cip_ops"), "--mode=abort-packed", "--count=20", cip_ops_base], F, server=cip_ops_server(100))
    sec.test("check: the abort test's reads were packed", None, F, depends_on=abort_packed.id, ports_needed=0,
              check=CheckSpec(log_file=abort_packed.server_log_file, pattern=r"Multi-service request contains",
                              expected=1, at_least=True))
    # A Logix connection packs every request that allows it, connected or not, even a lone one.
    # allow_packing=0 is the escape: the request goes bare, so an application's own 0x0A sent
    # through @raw is never nested in another.  Each case gets its own simulator so the server
    # log holds only its requests.
    for conn_name, conn_attr in (("connected", ""), ("unconnected", "&use_connected_msg=0")):
        for pack_name, pack_attr, packed in (("packed", "", True), ("bare", "&allow_packing=0", False)):
            t = sec.test(f"{conn_name} Logix requests go {pack_name}",
                         [exe("tag_rw2"), "--type=sint32",
                          f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=10"
                          f"&name=TestBigArray{conn_attr}{pack_attr}",
                          "--write=1,2,3,4,5,6,7,8,9,10"], F, server=cip_ops_server(0))
            # the read before the write, the write, and the read after it.
            sec.test(f"check: {conn_name} {pack_name} requests", None, F, depends_on=t.id, ports_needed=0,
                     check=CheckSpec(log_file=t.server_log_file, pattern=r"Multi-service request contains",
                                     expected=(2 if packed else 0), at_least=packed))
    # allow_packing and conn_only_use_old_forward_open set at runtime.  The server counts what reaches it.
    lgx_rt = f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"
    packing_rt = sec.test("allow_packing set at runtime: 2 bare reads, 3 packed, 2 bare (AB ControlLogix)",
              [exe("test_conn_settings"), "--mode=packing", lgx_rt], F, server=cip_ops_server(0))
    sec.test("check: exactly the 3 reads with allow_packing=1 were packed", None, F, depends_on=packing_rt.id,
             ports_needed=0, check=CheckSpec(log_file=packing_rt.server_log_file,
                                             pattern=r"Multi-service request contains", expected=3))
    old_fo_rt = sec.test("conn_only_use_old_forward_open from a join and a set, used on reconnect (AB ControlLogix)",
              [exe("test_conn_settings"), "--mode=old-fo", lgx_rt], T, server=cip_ops_server(0))
    sec.test("check: the first connect used the Large Forward Open", None, T, depends_on=old_fo_rt.id,
             ports_needed=0, check=CheckSpec(log_file=old_fo_rt.server_log_file,
                                             pattern=r"Processing Large Forward Open request", expected=1))
    sec.test("check: the reconnect used the plain Forward Open", None, T, depends_on=old_fo_rt.id,
             ports_needed=0, check=CheckSpec(log_file=old_fo_rt.server_log_file,
                                             pattern=r"Processing Forward Open request", expected=1))
    sec.test("io_events set at runtime on an @connection tag (AB ControlLogix)",
              [exe("test_conn_settings"), "--mode=io-events", lgx_rt,
               f"--conn-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection"], F)
    sec.test("destroy tags while their reads are queued or on the wire",
              [exe("test_cip_ops"), "--mode=destroy-in-flight", "--count=10", cip_ops_base], F, server=cip_ops_server(50))
    sec.test("450 tags read at once, more than one packet holds",
              [exe("test_cip_ops"), "--mode=many-tags", "--count=450", cip_ops_base], F, server=cip_ops_server(0))
    sec.test("a reply arrives while the tag's callback holds its API mutex",
              [exe("test_cip_ops"), "--mode=callback-holds-mutex", cip_ops_base], F, server=cip_ops_server(0))
    sec.test("a timed-out wait does not abort the read its callback started",
              [exe("test_timeout_next"), f"protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[7]"],
              F, server=cip_ops_server(300))
    sec.test("plc_tag_set_size fails with BUSY while a read or write is in flight",
              [exe("test_cip_ops"), "--mode=set-size-busy", cip_ops_base], F, server=cip_ops_server(300))
    conn_stats_tag = f"--tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]"
    sec.test("connection statistics: traffic, times, tag count (AB ControlLogix)",
              [exe("test_conn_stats"), "--mode=basic", "--forward-open", conn_stats_tag], F, server=cip_ops_server(0))
    sec.test("connection statistics: requests in flight (AB ControlLogix)",
              [exe("test_conn_stats"), "--mode=in-flight", conn_stats_tag], F, server=cip_ops_server(300))
    sec.test("connection statistics: error responses (AB ControlLogix)",
              [exe("test_conn_stats"), "--mode=errors", conn_stats_tag, "--error-attrs=name=No_Such_Tag&elem_count=1"],
              F, server=cip_ops_server(0))
    sec.test("connection statistics: idle disconnect and reconnect (AB ControlLogix)",
              [exe("test_conn_stats"), "--mode=idle", "--forward-open", conn_stats_tag], T, server=cip_ops_server(0))
    sec.test("connection statistics: request timeout (AB ControlLogix)",
              [exe("test_conn_stats"), "--mode=timeout", conn_stats_tag], T,
              server=ServerSpec(exe_path=exe("ab_server"),
                                args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                                               "--tag=TestBigArray:DINT[2000]", "--no_reply=1"],
                                startup_wait_s=1))
    sec.test("connection statistics: failed connects and retry wait (AB ControlLogix)",
              [exe("test_conn_stats"), "--mode=dead",
               "--conn-tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&name=@connection"],
              T, server=None, ports_needed=1)
    sec.test("an async read fills the read cache and hits do not restart its window",
              [exe("test_cip_ops"), "--mode=read-cache", cip_ops_base], F, server=cip_ops_server(0))
    # The CIP twin of the Modbus late-set test: the held reply keeps the fragmented auto write
    # between its requests (400 ms) longer than the test waits before its late set (100 ms).
    sec.test("a set between the requests of a fragmented auto write reaches the PLC (AB ControlLogix)",
              [exe("test_cip_ops"), "--mode=late-set", cip_ops_base], F, server=cip_ops_server(400))
    sec.test("create-from-tag API (20 permutation tests with AB/EIP)",
              [exe("test_create_from_tag"),
               f"--src-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[0]",
               "--clone-attrib=name=TestBigArray[1]&elem_count=1",
               f"--connection-tag=protocol=ab-eip&gateway={gw}&path=1,0&plc=ControlLogix&name=@connection",
               "--logix", "--timeout=10000"], F)

    # --- ControlLogix slot-16 path encoding section -------------------------
    slot16_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,16",
                        "--tag=TestBigArray:DINT[2000]"],
        startup_wait_s=1,
    )
    gw16 = "127.0.0.1:{PORT}"

    sec = m.section("controllogix_slot16", server=slot16_server)
    sec.test("unconnected tag read/write through chassis slot 16 (path=1,16)",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw16}&path=1,16&plc=ControlLogix&elem_count=10&name=TestBigArray&use_connected_msg=0",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9"], F)
    sec.test("connected tag read/write through chassis slot 16 (path=1,16)",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={gw16}&path=1,16&plc=ControlLogix&elem_count=10&name=TestBigArray",
               "--debug=4", "--write=1,2,3,4,5,6,7,8,9"], F)

    # --- Error-path coverage section ----------------------------------------
    # Deliberately trigger client-side error branches that the rest of the
    # suite's happy-path tests never touch. The first three need nothing
    # special from ab_server -- a nonexistent tag name / out-of-bounds index /
    # oversized element count are naturally rejected by its own tag-path and
    # bounds validation. The rest use ab_server's two error-injection knobs
    # (--dup-conn-id-tries=N, --delay-ms=N) on their own dedicated server instances.
    error_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]"],
        startup_wait_s=3,
    )
    egw = "127.0.0.1:{PORT}"

    sec = m.section("error_injection", server=error_server)
    sec.test("read nonexistent tag",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=NoSuchTagAtAll",
               "--debug=4"], F, expect_failure=True)
    sec.test("read array index out of bounds",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray[9999]",
               "--debug=4"], F, expect_failure=True)
    sec.test("request more elements than the tag holds",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=99999&name=TestBigArray",
               "--debug=4"], F, expect_failure=True)

    # The rest of this section covers the attribute-string checks added by the untrusted-input
    # work.  Every one of them fires during tag creation or encoding, before anything reaches the
    # wire, so the server here is only along for the ride.  Each test asserts on the specific
    # warning as well as the failure, because "this tag failed" on its own would still pass if the
    # check were deleted and something later happened to reject the tag for an unrelated reason.
    def bad_attr(section, name, tag_attrs, pattern, elem_type="sint32"):
        t = section.test(name, [exe("tag_rw2"), f"--type={elem_type}", f"--tag={tag_attrs}", "--debug=4"],
                         F, expect_failure=True)
        section.test(f"check: {name}", None, F, depends_on=t.id, ports_needed=0,
                     check=CheckSpec(log_file=t.log_file, pattern=pattern, expected=1))

    ab_lgx = f"protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix"

    # P5: the name cannot say how wide the element is, so the first read checks the bit fits.
    bad_attr(sec, "AB bit past the element width", f"{ab_lgx}&name=TestBigArray[0].32",
             r"Bit 32 is past the end of a 4 byte element!", elem_type="bit")
    bad_attr(sec, "AB bit number past 255", f"{ab_lgx}&name=TestBigArray[0].256",
             r"Bit identifier must be between 0 and 255, inclusive, was 256!", elem_type="bit")
    bad_attr(sec, "AB zero element count", f"{ab_lgx}&elem_count=0&name=TestBigArray",
             r"Element count must be at least one, was 0!")
    bad_attr(sec, "AB negative element count", f"{ab_lgx}&elem_count=-1&name=TestBigArray",
             r"Element count must be at least one, was -1!")
    # MAX_CONN_PATH is 260, so 300 characters is over the limit with room to spare.
    bad_attr(sec, "AB over-long gateway",
             "protocol=ab-eip&gateway=" + ("a" * 300) + "&path=1,0&plc=ControlLogix&name=TestBigArray",
             r"Gateway string is missing or longer than the maximum of \d+ bytes!")
    bad_attr(sec, "AB over-long path", f"protocol=ab-eip&gateway={egw}&path=" + ("1," * 150) + "0&plc=ControlLogix&name=TestBigArray",
             r"Path string is longer than the maximum of \d+ bytes!")
    # Two separate limits on the encoded name, so two tests.  One segment cannot exceed 255
    # characters because its length is a single byte -- that counter used to wrap silently at 256
    # and hand the PLC a zero-length segment followed by the name as stray path bytes.
    bad_attr(sec, "AB over-long tag name segment", f"{ab_lgx}&name=" + ("A" * 300),
             r"is longer than the maximum of 255 characters!")
    # The whole encoded name has to fit MAX_TAG_NAME too.  Each "A." costs four encoded bytes
    # (segment type, length, character, pad), so 100 of them overruns the 260-byte buffer.
    bad_attr(sec, "AB over-long encoded tag name", f"{ab_lgx}&name=" + ".".join(["A"] * 100),
             r"Encoded tag name is too long")
    # A numeric segment is encoded in at most 32 bits, so this one cannot be represented.
    bad_attr(sec, "AB out-of-range numeric segment", f"{ab_lgx}&name=TestBigArray[4294967296]",
             r"Numeric segment must be less than or equal to")

    # ab_server's --dup-conn-id-tries=N used to have a bug (fixed): dup_conn_id_tries
    # lived in plc_s, which tcp_server.c copies fresh into every accepted TCP
    # connection, so the decrement never persisted across the client's
    # reconnect-per-retry behavior -- N>=1 rejected forever instead of N
    # times. Now fixed by sharing one atomic_int32_t (via pointer) across
    # every connection's copy, decremented with atomic_dec_int32. This test
    # confirms the counter genuinely persists: reject exactly once, then
    # succeed on the next attempt -- verified via log content (exit code
    # alone wouldn't catch a bug that skipped the rejection and "succeeded"
    # some other way, or one that rejected every time).
    #
    # The client takes the PLCTAG_ERR_DUPLICATE branch for this and retries inside the
    # session with a fresh connection serial number, which the next check asserts.  It used
    # to treat the rejection as PLCTAG_ERR_REMOTE_ERR and recover only via an outer
    # session-recreation retry, tearing down the socket to re-ask a question the PLC had
    # already told it how to fix.
    dup_conn_id_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--dup-conn-id-tries=1"],
        startup_wait_s=3,
    )
    dup_conn_id_test = sec.test("ForwardOpen rejection persists across reconnect, then succeeds",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=4"], T, server=dup_conn_id_server)
    sec.test("check ForwardOpen was rejected exactly once before succeeding",
              None, T, depends_on=dup_conn_id_test.id, ports_needed=0,
              check=CheckSpec(log_file=dup_conn_id_test.log_file,
                               pattern=r"Forward Open failed:", expected=1))
    # The recovery has to be the in-session retry and not the outer reconnect: one rejection
    # spends exactly one of the ten tries, and the socket is never dropped.
    sec.test("check the duplicate connection ID was retried in-session",
              None, T, depends_on=dup_conn_id_test.id, ports_needed=0,
              check=CheckSpec(log_file=dup_conn_id_test.log_file,
                               pattern=r"Duplicate connection ID, refusal 1 of 10", expected=1))

    # A PLC that refuses every connection ID is not going to be talked round, so the retries
    # are budgeted.  Without the budget this is an unbounded loop at full speed: each refusal
    # arrives immediately, the next request goes out immediately, and the handler thread spins
    # for as long as the PLC keeps saying no.
    #
    # --dup-conn-id-tries keeps rejecting once its count is exhausted, so a count past any plausible
    # number of attempts means every ForwardOpen in this test is refused.
    dup_forever_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--dup-conn-id-tries=1000"],
        startup_wait_s=1,
    )
    dup_forever_test = sec.test("ForwardOpen refused with a duplicate ID forever gives up",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=4"], F, server=dup_forever_server, expect_failure=True)
    # The whole budget is spent before giving up -- refusal 10 of 10 is the last one.
    # The session then backs off and starts over, so this can appear more than once.
    sec.test("check every duplicate ID retry in the budget was used",
              None, T, depends_on=dup_forever_test.id, ports_needed=0,
              check=CheckSpec(log_file=dup_forever_test.log_file,
                               pattern=r"Duplicate connection ID, refusal 10 of 10", expected=1, at_least=True))
    sec.test("check the duplicate ID retry budget was enforced",
              None, T, depends_on=dup_forever_test.id, ports_needed=0,
              check=CheckSpec(log_file=dup_forever_test.log_file,
                               pattern=r"refused 10 Forward Opens without a connection in between, giving up", expected=1, at_least=True))
    # Past the budget it must stop asking, not keep going.
    sec.test("check the duplicate ID retries stopped at the budget",
              None, T, depends_on=dup_forever_test.id, ports_needed=0,
              check=CheckSpec(log_file=dup_forever_test.log_file,
                               pattern=r"Duplicate connection ID, refusal 11 of 10", expected=0))
    # The backoff between give-ups has to grow.  It restarts only on reaching SESSION_IDLE, so a
    # session that registers and then fails its ForwardOpen every time still backs off; resetting
    # it any earlier pins the reconnect at the initial delay and spins the handler thread.
    sec.test("check the reconnect backoff grows while the ForwardOpen keeps failing",
              None, T, depends_on=dup_forever_test.id, ports_needed=0,
              check=CheckSpec(log_file=dup_forever_test.log_file,
                               pattern=r"waiting \d{4,}ms before reconnecting", expected=1, at_least=True))

    # connection_retry_max_delay_ms caps that growth.  Same server and same endless refusal as
    # above, so the only difference is the attribute: the test above reaches four-digit waits
    # and this one must not.
    capped_retry_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--dup-conn-id-tries=1000"],
        startup_wait_s=1,
    )
    capped_retry_test = sec.test("connection_retry_max_delay_ms caps the reconnect backoff",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"
               "&connection_retry_max_delay_ms=999",
               "--debug=4"], F, server=capped_retry_server, expect_failure=True)
    sec.test("check the capped backoff still retried",
              None, T, depends_on=capped_retry_test.id, ports_needed=0,
              check=CheckSpec(log_file=capped_retry_test.log_file,
                               pattern=r"waiting \d+ms before reconnecting", expected=1, at_least=True))
    # 999 and not a round number: the check is a regex over the log and cannot compare numbers,
    # so the cap is chosen to make "over the cap" exactly "four or more digits".
    sec.test("check the capped backoff never exceeded the attribute",
              None, T, depends_on=capped_retry_test.id, ports_needed=0,
              check=CheckSpec(log_file=capped_retry_test.log_file,
                               pattern=r"waiting \d{4,}ms before reconnecting", expected=0))

    # A partial-transfer status with no payload is legitimate -- packing several requests into
    # one packet leaves the later ones only a bare CIP header -- so a few in a row must be
    # tolerated, but an endless run of them makes no forward progress and used to spin the
    # client forever re-asking for the same fragment.
    empty_frag_transient_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--empty_frag=3"],
        startup_wait_s=1,
    )
    sec.test("transient empty fragment responses recover",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=2"], T, server=empty_frag_transient_server)

    empty_frag_stuck_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--empty_frag=1000"],
        startup_wait_s=1,
    )
    empty_frag_stuck_test = sec.test("endless empty fragment responses give up instead of looping",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=2"], F, server=empty_frag_stuck_server, expect_failure=True)
    sec.test("check the stuck transfer reported no forward progress",
              None, T, depends_on=empty_frag_stuck_test.id, ports_needed=0,
              check=CheckSpec(log_file=empty_frag_stuck_test.log_file,
                               pattern=r"not making progress", expected=1))

    # A ForwardOpen can be refused with extended status 0x0109, "connection size not
    # supported", offering a size to retry with.  A sane offer must be accepted; one below the
    # protocol's own per-request overhead must not, or the size arithmetic downstream underflows.
    reject_size_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--reject_size=2", "--supported_size=508"],
        startup_wait_s=1,
    )
    sec.test("ForwardOpen size rejection renegotiates down and succeeds",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=2"], T, server=reject_size_server)

    # --max-conn-size refuses every larger Forward Open, and the client takes the size it is offered, down to 128.
    def max_conn_size_server(size):
        return ServerSpec(
            exe_path=exe("ab_server"),
            args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                           "--tag=TestBigArray:DINT[2000]", f"--max-conn-size={size}"],
            startup_wait_s=1,
        )

    for size, attr, refusals in ((1000, "", 1), (256, "", 1), (128, "", 1), (256, "&conn_max_buffer_size=300", 1),
                                 (256, "&conn_max_buffer_size=256", 0)):
        conn_size_test = sec.test(f"a PLC that takes connections of up to {size} bytes{attr.replace('&', ', ')}",
                  [exe("tag_rw2"), "--type=sint32", "--debug=3",
                   f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=2000&name=TestBigArray{attr}"],
                  F, server=max_conn_size_server(size))
        sec.test(f"check: the last Forward Open was for {size} bytes", None, F, depends_on=conn_size_test.id, ports_needed=0,
                 check=CheckSpec(log_file=conn_size_test.log_file, pattern=rf"Forward Open for {size} bytes", expected=1))
        sec.test(f"check: {refusals} larger Forward Opens refused at {size} bytes", None, F, depends_on=conn_size_test.id,
                 ports_needed=0, check=CheckSpec(log_file=conn_size_test.server_log_file,
                                                 pattern=r"Refusing a connection of", expected=refusals))

    sec.test("an offer of less than 128 bytes is refused",
              [exe("tag_rw2"), "--type=sint32", "--debug=2",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"],
              T, server=max_conn_size_server(127), expect_failure=True)

    # The request is built while the connection opens, for the usual 504 bytes.
    big_raw_test = sec.test("a raw request too large for the connection fails at once",
              [exe("tag_rw2"), "--type=raw", "--debug=2",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&name=@raw",
               "--write=0x4c" + ",0" * 300], F, server=max_conn_size_server(128), expect_failure=True)
    sec.test("check: the raw request failed with PLCTAG_ERR_TOO_LARGE", None, F, depends_on=big_raw_test.id, ports_needed=0,
             check=CheckSpec(log_file=big_raw_test.log_file, pattern=r"write tag PLCTAG_ERR_TOO_LARGE", expected=1))

    # A PLC without the Large Forward Open refuses it with 0x08: the client drops to the plain
    # Forward Open at 504 bytes and connects.
    no_large_fo_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--no_large_fo"],
        startup_wait_s=1,
    )
    no_large_fo_test = sec.test("Large Forward Open refused with 0x08 falls back to the plain one",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=4"], T, server=no_large_fo_server)
    sec.test("check the plain Forward Open was used",
              None, T, depends_on=no_large_fo_test.id, ports_needed=0,
              check=CheckSpec(log_file=no_large_fo_test.log_file,
                               pattern=r"Forward Open for 504 bytes using the plain service", expected=1))

    # A PLC that is still starting up accepts connections and drops them.  The client backs off
    # instead of storming it, and connects once it is up: 3s of drops, read timeout 10s.
    startup_close_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--startup-close-ms=3000"],
        startup_wait_s=1,
    )
    startup_close_test = sec.test("a PLC that drops connections while it starts up is connected to once it is up",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--timeout=10000"], T, server=startup_close_server)
    sec.test("check: the starting-up PLC dropped connections, but was not stormed",
              None, T, depends_on=startup_close_test.id, ports_needed=0,
              check=CheckSpec(log_file=startup_close_test.server_log_file,
                               pattern=r"Fault: closing the connection at once", expected=1, at_most=20))

    # A PLC that accepts every connection and drops it at once, for longer than the read waits:
    # the client never gets past RegisterSession.  The TCP connect succeeded, so each drop counts as
    # a drop, as for Modbus: the first 5 in a second wait 100ms, then the waits double, so the 5s read
    # sees about 11 connections.  Treated as failed connects, with the waits doubling from the
    # first, it would be 6 or 7.
    reg_drop_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--startup-close-ms=60000"],
        startup_wait_s=1,
    )
    reg_drop_test = sec.test("a PLC that drops every connection before RegisterSession is not reconnected to in a storm",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--timeout=5000"], T, server=reg_drop_server, expect_failure=True)
    sec.test("check: the RegisterSession drop test's client backed off",
              None, T, depends_on=reg_drop_test.id, ports_needed=0,
              check=CheckSpec(log_file=reg_drop_test.server_log_file,
                               pattern=r"Fault: closing the connection at once", expected=8, at_most=20))

    # A PLC that sets up the session and connection, then drops it on the first request.  The
    # client must back off, not reconnect many times a second: the first 5 reconnects in a second
    # wait 100ms, then the waits double.  In the 5s the read waits that is about 11 connections.
    storm_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--close-every=1"],
        startup_wait_s=1,
    )
    storm_test = sec.test("a PLC that drops every connection is not reconnected to in a storm",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--timeout=5000"], T, server=storm_server, expect_failure=True)
    sec.test("check: the storm test's client backed off",
              None, T, depends_on=storm_test.id, ports_needed=0,
              check=CheckSpec(log_file=storm_test.server_log_file,
                               pattern=r"Fault: closing the connection unanswered", expected=5, at_most=20))
    unconnected_storm_test = sec.test("a PLC that drops every unconnected request's connection is not reconnected to in a storm",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray&use_connected_msg=0",
               "--timeout=5000"], T, server=storm_server, expect_failure=True)
    sec.test("check: the unconnected storm test's client backed off",
              None, T, depends_on=unconnected_storm_test.id, ports_needed=0,
              check=CheckSpec(log_file=unconnected_storm_test.server_log_file,
                               pattern=r"Fault: closing the connection unanswered", expected=5, at_most=20))

    tiny_size_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--reject_size=1", "--supported_size=16"],
        startup_wait_s=1,
    )
    tiny_size_test = sec.test("ForwardOpen offering an unusably small size is refused, then recovers",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=2"], F, server=tiny_size_server)
    sec.test("check the tiny connection size was rejected",
              None, T, depends_on=tiny_size_test.id, ports_needed=0,
              check=CheckSpec(log_file=tiny_size_test.log_file,
                               pattern=r"No connection size left to try", expected=1))

    # --corrupt=<kind>[:<count>] makes the server send deliberately malformed responses, which is
    # the only way to reach the library's response-validation checks: every other fault-injection
    # flag sends a well-formed response that merely says "no".  A plain DINT array is used
    # throughout because none of these failures has anything to do with the tag.
    #
    # The count is large enough to cover the retries the client makes, and each test asserts on
    # the specific warning rather than just the failure -- otherwise deleting a check would still
    # "pass" as long as something later rejected the tag.
    def corrupt_test(section, name, kind, gateway, tag_attrs, pattern, elem_type="sint32", plc_args=None,
                     tag_def="TestDINTArray:DINT[10]", count=100, expect_failure=True):
        server = ServerSpec(
            exe_path=exe("ab_server"),
            args_template=(plc_args or []) + ["--debug", "--port={PORT}", f"--tag={tag_def}",
                                              f"--corrupt={kind}:{count}"],
            startup_wait_s=1,
        )
        t = section.test(name, [exe("tag_rw2"), f"--type={elem_type}", f"--tag={tag_attrs}", "--debug=4"],
                         F, server=server, expect_failure=expect_failure)
        # at_least: the client retries, and each attempt logs the warning again.
        section.test(f"check: {name}", None, F, depends_on=t.id, ports_needed=0,
                     check=CheckSpec(log_file=t.log_file, pattern=pattern, expected=1, at_least=True))

    ab_corrupt_tag = f"protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestDINTArray"
    ab_corrupt_args = ["--plc=ControlLogix", "--path=1,0"]

    # Logix packs every request, so a bad frame is a bad packet: the requests go back on the queue,
    # the connection is rebuilt, and the read succeeds once the corruption stops.
    corrupt_test(sec, "AB CPF item count", "cpf_count", egw, ab_corrupt_tag,
                 r"Connected response has 3 CPF items, expected 2!", plc_args=ab_corrupt_args,
                 count=3, expect_failure=False)
    corrupt_test(sec, "AB CPF item type", "cpf_type", egw, ab_corrupt_tag,
                 r"Connected response CPF item types are 00ff/00b1, expected 00a1/00b1!", plc_args=ab_corrupt_args,
                 count=3, expect_failure=False)
    corrupt_test(sec, "AB connection ID mismatch", "conn_id", egw, ab_corrupt_tag,
                 r"Connected response is for connection [0-9a-f]+ but ours is [0-9a-f]+!", plc_args=ab_corrupt_args)
    corrupt_test(sec, "AB CPF data item length mismatch", "item_len", egw, ab_corrupt_tag,
                 r"Connected data item claims \d+ bytes but the response is \d+ bytes", plc_args=ab_corrupt_args,
                 count=3, expect_failure=False)
    # short_cpf lands on the ForwardOpen reply, which the client length-checks before the CIP
    # layer ever sees it; short_cip is connected-only, so it reaches the read response instead.
    corrupt_test(sec, "AB ForwardOpen reply too short", "short_cpf", egw, ab_corrupt_tag,
                 r"Forward Open response of \d+ bytes is too short", plc_args=ab_corrupt_args)
    # The CIP tags carry only the CIP message now, so this length check sits in the transport
    # (validate_response_cpf) rather than in ab_common.c / omron_common.c, neither of which sees
    # the framing any more.  The Omron copy of this test reads the same for the same reason.
    corrupt_test(sec, "AB connected response too short for a CIP reply", "short_cip", egw, ab_corrupt_tag,
                 r"Connected response of \d+ bytes is too short for a CIP response", plc_args=ab_corrupt_args)
    corrupt_test(sec, "AB wrong EIP command in reply", "eip_cmd", egw, ab_corrupt_tag,
                 r"Received EIP command [0-9a-f]+ in response to command [0-9a-f]+!", plc_args=ab_corrupt_args)
    corrupt_test(sec, "AB wrong EIP session handle", "session", egw, ab_corrupt_tag,
                 r"Received a response for session handle [0-9a-f]+ but this session is", plc_args=ab_corrupt_args)
    corrupt_test(sec, "AB wrong sender context echoed", "context", egw, ab_corrupt_tag,
                 r"Received a response with sender context [0-9a-f]+ but we sent", plc_args=ab_corrupt_args)

    # --delay-ms= applied to every response (including session register and
    # ForwardOpen, not just reads -- see ab_server's request_handler) paired
    # with a short client timeout deterministically hits PLCTAG_ERR_TIMEOUT,
    # instead of relying on incidental resource contention the way most
    # accidental timeout failures elsewhere in this suite have been.
    big_delay_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=ControlLogix", "--port={PORT}", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--delay-ms=5000"],
        startup_wait_s=3,
    )
    sec.test("deterministic timeout via injected response delay",
              [exe("tag_rw2"), "--type=sint32",
               f"--tag=protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray",
               "--debug=4", "--timeout=1000"], T, server=big_delay_server, expect_failure=True)

    # --- Stand-alone section: no shared server ------------------------------
    # ERR_WAIT needs a port nothing is listening on; async/sync manage their
    # own ab_server internally (they take the ab_server path + port as argv).
    sec = m.section("standalone")
    # Races plc_tag_create() against plc_tag_shutdown().  Needs no server: the creates are
    # meant to fail to connect, and what is counted is whether every tag created during the
    # shutdown got its DESTROYED event.
    sec.test("create racing shutdown leaves no tag behind",
              [exe("test_create_shutdown_race")], F, server=None, ports_needed=0)
    # From a tag callback (application and library thread) or the logger callback,
    # plc_tag_shutdown(), plc_tag_lock() and timed create/read/write are refused; a negative
    # timeout is BAD_PARAM; a logger callback that calls the library while another thread
    # unregisters the logger does not deadlock.  Needs no server.
    sec.test("callbacks: waiting calls refused, negative timeouts, logger unregister does not deadlock",
              [exe("test_callback_rules")], F, server=None, ports_needed=0)
    # A tag destroyed (plc_tag_destroy() or plc_tag_shutdown()) while one thread holds its
    # plc_tag_lock() and another waits: the waiter returns NOT_FOUND.  Needs no server.
    sec.test("plc_tag_lock() waiter returns when the locked tag is destroyed",
              [exe("test_lock_destroy")], F, server=None, ports_needed=0)
    # Offset 0xFFFFFFF0 plus the length wraps to a small number where size_t is 32 bits.  Status 3 is a refusal.
    past_end = "0xf0,0xff,0xff,0xff"
    logix_name = "0x05,0x91,0x08,0x54,0x65,0x73,0x74,0x44,0x49,0x4e,0x54"
    omron_name = f"0x08,0x91,0x05,0x74,0x44,0x69,0x6e,0x74,0x00,0x80,0x03,{past_end}"
    for what, server_plc, attrs, server_tag, request in (
            ("ControlLogix fragmented write", "ControlLogix", "path=1,0&plc=ControlLogix", "TestDINT:DINT[4]",
             f"0x53,{logix_name},0xc4,0x00,0x04,0x00,{past_end}" + ",0xaa" * 16),
            ("Omron segment read", "Omron", "path=18,127.0.0.1&plc=omron-njnx", "tDint:DINT[10]",
             f"0x4c,{omron_name},0x20,0x00,0x01,0x00"),
            ("Omron segment write", "Omron", "path=18,127.0.0.1&plc=omron-njnx", "tDint:DINT[10]",
             f"0x4d,{omron_name},0x20,0x00,0xc4,0x00,0x01,0x00" + ",0xaa" * 32)):
        wrap = sec.test(f"ab_server gets an offset that wraps: {what}",
                        [exe("tag_rw2"), "--type=raw", f"--tag=protocol=ab-eip&gateway=127.0.0.1:{{PORT}}&{attrs}&name=@raw",
                         f"--write={request}"], F,
                        server=ServerSpec(exe_path=exe("ab_server"),
                                          args_template=["--debug", f"--plc={server_plc}", "--port={PORT}", f"--tag={server_tag}",
                                                         *(["--path=1,0"] if server_plc == "ControlLogix" else [])],
                                          startup_wait_s=1))
        sec.test(f"check: ab_server refused it: {what}", None, F, depends_on=wrap.id, ports_needed=0,
                 check=CheckSpec(log_file=wrap.log_file, pattern=r"^data\[2\]=3 ", expected=1))
    # The system tags: version and debug, auto-destroy ignored and other names refused.
    sec.test("system tags, and their refusals",
              [exe("test_special")], F, server=None, ports_needed=0)
    data_format_ignored(sec, "json on a system tag", "protocol=system&name=version&data_format=json", server=None,
                        ports_needed=0)
    sec.test("plc_tag_set_size is refused on a system tag",
              [exe("test_set_size_fixed"), "--tag=protocol=system&name=version"], F, server=None, ports_needed=0)
    sec.test("@connection tag ERR_WAIT on unreachable host (no server running)",
              [exe("test_connection_tag"),
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&name=@connection",
               "--expect-err"], T, ports_needed=1)
    sec.test("@connection tag ERR_WAIT on unreachable host (Modbus, no server running)",
              [exe("test_connection_tag"),
               "--tag=protocol=modbus-tcp&gateway=127.0.0.1:{PORT}&path=0&name=@connection",
               "--expect-err"], T, ports_needed=1)
    sec.test("@connection tag ERR_WAIT on unreachable host (Omron, no server running)",
              [exe("test_connection_tag"),
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=18,127.0.0.1&plc=omron-njnx&name=@connection",
               "--expect-err"], T, ports_needed=1)
    sec.test("Test async reconnect after PLC outage",
              [exe("test_reconnect_after_outage_async"), exe("ab_server"), "{PORT}"], T, ports_needed=1)
    # Nothing listens on the port, so the connection keeps retrying; the cap is set after the retries start.
    sec.test("a retry cap set at runtime caps the reconnect waits (AB, no server running)",
              [exe("test_conn_settings"), "--mode=retry-runtime",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&elem_count=1&name=TestBigArray"],
              T, ports_needed=1)
    sec.test("a retry cap set at runtime caps the reconnect waits (Modbus, no server running)",
              [exe("test_conn_settings"), "--mode=retry-runtime",
               "--tag=protocol=modbus-tcp&gateway=127.0.0.1:{PORT}&path=0&elem_count=2&name=hr10"], T, ports_needed=1)
    sec.test("Test sync reconnect after PLC outage",
              [exe("test_reconnect_after_outage_sync"), exe("ab_server"), "{PORT}"], T, ports_needed=1)
    # Nothing is due and nothing is in flight, so only the handler watching the socket while it
    # waits can see the server go away.
    sec.test("a PLC closing an idle connection is noticed at once",
              [exe("test_idle_peer_close"), exe("ab_server"), "{PORT}"], T, ports_needed=1)

    # --- ControlLogix functional/slow (delay=100) section -------------------
    slow_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--port={PORT}", "--plc=ControlLogix", "--path=1,0",
                        "--tag=TestBigArray:DINT[2000]", "--tag=Test_Array_1:DINT[1000]",
                        "--tag=Test_Array_2x3:DINT[2,3]", "--tag=Test_Array_2x3x4:DINT[2,3,4]", "--delay-ms=100"],
        startup_wait_s=1,
    )
    sgw = "127.0.0.1:{PORT}"

    sec = m.section("controllogix_slow", server=slow_server)
    sec.test("emulator test callbacks",
              [exe("test_callback"), f"--tag=protocol=ab-eip&gateway={sgw}&path=1,0&cpu=LGX&elem_count=10&name=TestBigArray"], F)
    # Hardcoded to the library's default gateway/port like the four
    # controllogix_fast tests above -- reuses that same pinned-port server
    # config and serialization group (no need for --delay-ms=100 here; this
    # test doesn't exercise that timing).
    sec.test("emulator test extended callbacks sync", [exe("test_callback_ex")], F,
              server=fast_default_port_server, ports_needed=0, exclusive_default_port=True)
    sec.test("emulator test extended callbacks async",
              [exe("test_callback_ex_async"), f"--tag=protocol=ab-eip&gateway={sgw}&path=1,0&cpu=LGX&elem_count=10&name=TestBigArray"], F)

    # --- Micro800 section ----------------------------------------------------
    micro800_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=Micro800", "--port={PORT}", "--tag=TestDINTArray:DINT[10]",
                        "--tag=VarShort:VSHORTSTRING[4]",
                        "--udt=Point:x:DINT,y:REAL", "--udt=Unused:u:DINT", "--tag=P:Point[1]", "--tag=Flags:BOOL[16]", "--tag=Flag:BOOL[1]"],
        startup_wait_s=1,
    )

    sec = m.section("micro800", server=micro800_server)
    list_identity(sec, "Micro800", 1, 14, 200, "2080-LC50-24QWB")
    sec.test("identity, unrouted",
              [exe("get_identity"), "--tag=protocol=ab_eip&gateway=127.0.0.1:{PORT}&plc=generic&name=@identity&debug=3"], F)
    # A Micro800 lists its UDTs but leaves its BOOL arrays out of the listing.  No path, so none in the tag strings.
    list_tags_cip_tests(sec, "Micro800", "protocol=ab-eip&gateway=127.0.0.1:{PORT}",
                        r'(?=.*"name":"Point","instance_size")'
                        r'(?=.*&gateway=127\.0\.0\.1:\d+&plc=micro800&elem_count=10&name=TestDINTArray")'
                        r'(?=.*"name":"Flag",)(?!.*"name":"Flags",)')
    sec.test("tag listing read twice (Micro800)",
              [exe("test_tag_listing_reread"), "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800&name=@tags"], F)
    data_format_json_tests(sec, "Micro800", "protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800",
                           r'^JSON: (?=.*\{"name":"Flag","instance_id":\d+,"type":\{"kind":"atomic","code":193,"name":"BOOL"\},"data_type":"BOOL","is_system":false,"bit":0,"elem_size":1,"dims":\[\],"dim_starts":\[\],"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&plc=micro800&elem_count=1&name=Flag"\})'
                           r'(?=.*\{"name":"TestDINTArray","instance_id":\d+,"type":\{"kind":"atomic","code":196,"name":"DINT"\},"data_type":"INT32","is_system":false,"elem_size":4,"dims":\[10\],"dim_starts":\[0\],"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&plc=micro800&elem_count=10&name=TestDINTArray"\})',
                           r'^JSON: (?=\{"format":"libplctag\.udt","version":1,"udt_id":1,"name":"Point","instance_size":8,"fields":\['
                           r'\{"name":"x","offset":0,"type":\{"kind":"atomic","code":196,"name":"DINT"\},"data_type":"INT32","is_system":false\},'
                           r'\{"name":"y","offset":4,"type":\{"kind":"atomic","code":202,"name":"REAL"\},"data_type":"FLOAT32","is_system":false\}\]\}$)',
                           r'^JSON: (?=\{"format":"libplctag\.udts","version":1,)(?=.*"name":"Point",)(?=.*"name":"Unused",)')
    sec.test("identity, Micro800, connected",
              [exe("get_identity"), "--tag=protocol=ab_eip&gateway=127.0.0.1:{PORT}&plc=micro800&name=@identity&debug=3"], F)
    sec.test("basic Micro800 read/write",
              [exe("tag_rw2"), "--type=sint32", "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800&name=TestDINTArray",
               "--write=42", "--debug=4"], F)
    # No plc: identified from "2080-", connected, so the Message Router goes on the path.
    no_plc_m800 = sec.test("no plc: identified as Micro800, read/write",
              [exe("tag_rw2"), "--type=sint32", "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&name=TestDINTArray",
               "--write=43", "--check", "--debug=4"], F)
    sec.test("check: no plc identified the device as Micro800", None, F, depends_on=no_plc_m800.id, ports_needed=0,
              check=CheckSpec(log_file=no_plc_m800.log_file, pattern=r"Identified a Micro800, connected\.", expected=1))
    # A real Micro800 packs its strings: a one-byte count and exactly that many characters, no
    # terminator, no padding to a capacity, so an array of them has no element stride.
    # VSHORTSTRING is the simulator's version of that, and cip_short_string_byte_order is what lets
    # the library read it with no string attributes given at all -- the defaults used to be the
    # Logix STRING UDT's, whose four-byte count misreads even a single string.  Element i holds
    # i+1 copies of 'a'+i, so a client that assumes a stride reads the wrong bytes.
    var_short_test = sec.test("Micro800 packed SHORT_STRING array, default attributes",
              [exe("tag_rw2"), "--type=string",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800&elem_count=4&name=VarShort",
               "--debug=4"], F)
    sec.test("check: Micro800 packed SHORT_STRING array", None, F, depends_on=var_short_test.id, ports_needed=0,
              check=CheckSpec(log_file=var_short_test.log_file,
                              pattern=r'^data\[0\]="a"$|^data\[1\]="bb"$|^data\[2\]="ccc"$|^data\[3\]="dddd"$',
                              expected=4))
    # Writing strings of different lengths changes the packed extent, which is what
    # allow_field_resize permits and what the simulator has to reallocate for.
    sec.test("Micro800 packed SHORT_STRING round trip with changed lengths",
              [exe("tag_rw2"), "--type=string",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800&elem_count=4"
               "&allow_field_resize=1&name=VarShort",
               "--debug=4", "--write=w0,ww1,www2,wwww3"], F)
    # Four shorter strings leave no data where the fifth would go.  The capacity there is an error, not a length.
    extra_str = sec.test("tag_rw2 refuses one string more than a Micro800 packed array has",
              [exe("tag_rw2"), "--type=string",
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800&elem_count=4"
               "&allow_field_resize=1&name=VarShort",
               "--write=w,w,w,w,w"], F, expect_failure=True)
    sec.test("check: tag_rw2 gave the error for the string too many", None, F, depends_on=extra_str.id, ports_needed=0,
              check=CheckSpec(log_file=extra_str.log_file, expected=1,
                              pattern=r"^ERROR: error PLCTAG_ERR_OUT_OF_BOUNDS getting the capacity of string 4!$"))
    # One tag writes strings that grow, shrink and empty the packed array; a second tag reads it
    # back.  The reader's size must follow each change, and its strings and bytes must match.
    sec.test("Micro800 packed SHORT_STRING size change seen by a second tag",
              [exe("test_string_size_change"),
               "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&plc=micro800&elem_count=4&name=VarShort"], F)

    # --- Omron section ---------------------------------------------------------
    omron_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=Omron", "--port={PORT}", "--tag=TestDINTArray:DINT[10]",
                        "--tag=TestString:STRING[4]",
                        "--udt=Point:x:DINT,y:REAL,z:INT", "--udt=Unused:u:DINT", "--tag=P1:Point[1]", "--tag=_SysFlag:DINT[1]"],
        startup_wait_s=1,
    )
    ogw = "127.0.0.1:{PORT}"

    sec = m.section("omron", server=omron_server)
    # Omron packs too, connected or not; allow_packing=0 sends a request bare.  Each case gets its
    # own simulator so the server log holds only its requests.
    for conn_name, conn_attr in (("connected", ""), ("unconnected", "&use_connected_msg=0")):
        for pack_name, pack_attr, packed in (("packed", "", True), ("bare", "&allow_packing=0", False)):
            t = sec.test(f"{conn_name} Omron requests go {pack_name}",
                         [exe("tag_rw2"), "--type=sint32",
                          f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx"
                          f"&name=TestDINTArray{conn_attr}{pack_attr}",
                          "--write=1,2,3,4,5,6,7,8,9,10"], F,
                         server=ServerSpec(exe_path=exe("ab_server"),
                                           args_template=["--debug", "--plc=Omron", "--port={PORT}",
                                                          "--tag=TestDINTArray:DINT[10]"],
                                           startup_wait_s=1))
            sec.test(f"check: {conn_name} Omron {pack_name} requests", None, F, depends_on=t.id, ports_needed=0,
                     check=CheckSpec(log_file=t.server_log_file, pattern=r"Multi-service request contains",
                                     expected=(2 if packed else 0), at_least=packed))
    sec.test("identity, unrouted",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={ogw}&plc=generic&name=@identity&debug=3"], F)
    sec.test("identity, Omron, connected",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@identity&debug=3"], F)
    sec.test("basic Omron read/write",
              [exe("tag_rw2"), "--type=sint32", f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray",
               "--write=42", "--debug=4"], F)
    # An NJ/NX takes one string at a time, and sends its count and characters with no zero after them.
    # The string starts empty, so its capacity is 0 without str_max_capacity.
    cip_str = sec.test("Omron CIP STRING read/write",
              [exe("tag_rw2"), "--type=string",
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestString[2]&allow_field_resize=1"
               "&str_max_capacity=256",
               "--debug=4", "--write=CipStr", "--check"], F)
    sec.test("check: the Omron CIP STRING reads back", None, F, depends_on=cip_str.id, ports_needed=0,
              check=CheckSpec(log_file=cip_str.log_file, pattern=r'^data\[0\]="CipStr"$', expected=1))
    cut_str = sec.test("tag_rw2 --check refuses a string too long for the tag",
              [exe("tag_rw2"), "--type=string",
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestString[0]&allow_field_resize=1",
               "--write=CipStr", "--check"], F, expect_failure=True)
    sec.test("check: tag_rw2 --check wrote nothing of a string too long", None, F, depends_on=cut_str.id, ports_needed=0,
              check=CheckSpec(log_file=cut_str.log_file, expected=1,
                              pattern=r'^ERROR: string 0, "CipStr", is longer than the tag.s capacity of 0, nothing written!$'))
    sec.test("Omron CIP STRING size change seen by a second tag",
              [exe("test_string_size_change"),
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestString[1]"],
             F)

    # ab_server against what NJ and NX PLCs sent, and the library against that.  It starts its own servers.
    sec.test("Omron simulator sends what real PLCs sent",
             [sys.executable, str(Path(__file__).resolve().parent / "test_omron_captures.py"), exe("ab_server"),
              exe("list_tags_cip"), "{PORT}"], F, server=None, ports_needed=1)

    # tag_rw2 --write: 0x is hexadecimal and anything else is decimal, --type=raw included.
    hex_dec = sec.test("tag_rw2 writes hexadecimal and decimal numbers",
                       [exe("tag_rw2"), "--type=sint32",
                        f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=Nums",
                        "--write=0x1F,010,-5,-0x10", "--check"], F,
                       server=ServerSpec(exe_path=exe("ab_server"),
                                         args_template=["--debug", "--plc=Omron", "--port={PORT}", "--tag=Nums:DINT[4]"],
                                         startup_wait_s=1))
    sec.test("check: tag_rw2 hexadecimal and decimal numbers", None, F, depends_on=hex_dec.id, ports_needed=0,
             check=CheckSpec(log_file=hex_dec.log_file, expected=4,
                             pattern=r"^data\[0\]=31 |^data\[1\]=10 |^data\[2\]=-5 |^data\[3\]=-16 "))
    for write_type, bad in (("raw", "4c"), ("uint8", "12abc"), ("uint8", "256"), ("sint8", "-129"), ("sint32", "0x")):
        bad_num = sec.test(f"tag_rw2 refuses to write {bad} as {write_type}",
                           [exe("tag_rw2"), f"--type={write_type}", "--tag=protocol=ab-eip&name=Unused", f"--write=1,{bad}"], F,
                           server=None, ports_needed=0, expect_failure=True)
        sec.test(f"check: tag_rw2 refused {bad} as {write_type}", None, F, depends_on=bad_num.id, ports_needed=0,
                 check=CheckSpec(log_file=bad_num.log_file, pattern=rf'^ERROR: "{bad}" is not a whole number', expected=1))

    # discovery: ab_server answers ListIdentity with the interface that faces the scanner.
    list_identity(sec, "Omron", 47, 14, 142, "NX102-9000")

    # Omron @tags (Get Instance List 0x5F, then Get Attributes All per variable) and @udt/N
    # (the Variable Type Object, class 0x6C) fill the Logix layouts, so the JSON is the same
    # as Logix's.  _SysFlag is a system variable, from a second instance list walk, and carries
    # the system bit.
    list_tags_cip_tests(sec, "Omron", f"protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1",
                        r'(?=.*"name":"P1","instance_id":\d+,"type":\{"kind":"udt","udt_id":1\},"data_type":"UDT",)'
                        r'(?=.*"name":"_SysFlag","instance_id":\d+,"type":\{"kind":"system","code":196,"name":"DINT"\},"data_type":"INT32","is_system":true)'
                        r'(?=.*"name":"TestDINTArray","instance_id":\d+,"type":\{[^}]*\},"data_type":"INT32","is_system":false,"elem_size":4,"dims":\[10\],"dim_starts":\[0\],'
                        r'"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&path=18,127\.0\.0\.1&plc=omron-njnx&elem_count=1&name=TestDINTArray")'
                        r'(?=.*"name":"Point","instance_size":12,"fields":\[\{"name":"x","offset":0,.*"name":"z","offset":8,)')

    # An Omron packs a BOOL array and replies in whole 2-byte words: 17 BOOLs are 4 bytes.
    obool = sec.test("Omron BOOL[17] reads as 4 packed bytes",
                     [exe("tag_rw2"), "--type=uint8",
                      f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=B17"], F,
                     server=ServerSpec(exe_path=exe("ab_server"),
                                       args_template=["--debug", "--plc=Omron", "--port={PORT}", "--tag=B17:BOOL[17]"],
                                       startup_wait_s=1))
    for idx, n in ((3, 1), (4, 0)):
        sec.test(f"check: the Omron BOOL[17] read has {n} data[{idx}]", None, F, depends_on=obool.id, ports_needed=0,
                 check=CheckSpec(log_file=obool.log_file, pattern=rf"^data\[{idx}\]=", expected=n))
    # The whole array is written as the packed bytes it reads as.
    sec.test("Omron BOOL[17] writes as 4 packed bytes",
             [exe("tag_rw2"), "--type=uint8",
              f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=B17",
              "--write=165,3,1,0", "--check"], F,
             server=ServerSpec(exe_path=exe("ab_server"),
                               args_template=["--debug", "--plc=Omron", "--port={PORT}", "--tag=B17:BOOL[17]"],
                               startup_wait_s=1))
    # One element is two bytes, type BOOL, and only the first counts; --check reads that element back.
    sec.test("Omron BOOL[17] element 5 write",
             [exe("tag_rw2"), "--type=uint8",
              f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=B17[5]",
              "--write=1", "--check"], F,
             server=ServerSpec(exe_path=exe("ab_server"),
                               args_template=["--debug", "--plc=Omron", "--port={PORT}", "--tag=B17:BOOL[17]"],
                               startup_wait_s=1))
    # One element of it is a byte holding that bit and a zero byte, still type BOOL.  --random-fill=7 makes byte 0
    # 0xE7, so B17[2] is 1 and B17[3] is 0.
    for idx, val in ((2, 1), (3, 0)):
        one = sec.test(f"Omron BOOL[17] element {idx} reads as two bytes",
                       [exe("tag_rw2"), "--type=uint8",
                        f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=B17[{idx}]"], F,
                       server=ServerSpec(exe_path=exe("ab_server"),
                                         args_template=["--debug", "--plc=Omron", "--port={PORT}", "--tag=B17:BOOL[17]",
                                                        "--random-fill=7"],
                                         startup_wait_s=1))
        sec.test(f"check: Omron BOOL[17] element {idx} is {val}", None, F, depends_on=one.id, ports_needed=0,
                 check=CheckSpec(log_file=one.log_file, pattern=rf"^data\[0\]={val} |^data\[1\]=0 |^data\[2\]=", expected=2))

    # The second byte of a lone BOOL is its forced status, which a write sends as 0.  In an array of up to 16 it is data, and
    # the read reply looks the same, so the write must leave it alone.  --random-fill=7 makes that byte 7, and tag_rw2
    # prints it as read before and after the write.  A BOOL that the PLC does not describe could be either.
    for what, sevens, *args in (("a lone BOOL", 1, "--tag=Flag:BOOL[1]"), ("a whole BOOL[16]", 2, "--tag=Flag:BOOL[16]"),
                                ("a whole BOOL[1..1]", 2, "--tag=Flag:BOOL[1..1]"),
                                ("a BOOL not described", 2, "--tag=Flag:BOOL[1]", "--corrupt=no_attrs")):
        small = sec.test(f"Omron write of {what}",
                         [exe("tag_rw2"), "--type=uint8",
                          f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=Flag", "--write=1"], F,
                         server=ServerSpec(exe_path=exe("ab_server"),
                                           args_template=["--debug", "--plc=Omron", "--port={PORT}", *args,
                                                          "--random-fill=7"],
                                           startup_wait_s=1))
        sec.test(f"check: the second byte after an Omron write of {what}", None, F, depends_on=small.id, ports_needed=0,
                 check=CheckSpec(log_file=small.log_file, pattern=r"^data\[1\]=7 ", expected=sevens))

    # R1 and R2: two reads of one @tags handle agree, and elem_count is the number of entries.
    # ab_server has no Logix listing, so the Rockwell side of this runs on hardware.
    sec.test("Omron @tags reread, elem_count is the entry count",
              [exe("test_tag_listing_reread"), f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@tags"], F)
    data_format_json_tests(sec, "Omron", f"protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx",
                           r'^JSON: (?=.*\{"name":"P1","instance_id":\d+,"type":\{"kind":"udt","udt_id":1\},"data_type":"UDT","udt_id":1,"is_system":false,"elem_size":12,"dims":\[\],"dim_starts":\[\],"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&path=18,127\.0\.0\.1&plc=omron-njnx&elem_count=1&name=P1"\})'
                           r'(?=.*\{"name":"_SysFlag","instance_id":\d+,"type":\{"kind":"system","code":196,"name":"DINT"\},"data_type":"INT32","is_system":true,"elem_size":4,"dims":\[\],"dim_starts":\[\],"tag_string":"protocol=ab-eip&gateway=127\.0\.0\.1:\d+&path=18,127\.0\.0\.1&plc=omron-njnx&elem_count=1&name=_SysFlag"\})',
                           POINT_UDT_JSON, ALL_UDTS_JSON)
    data_format_ignored(sec, "json on a data tag (Omron)",
                        f"protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray&data_format=json")

    # The Omron module has its own copies of the attribute checks -- same wording, different
    # module tag in the log -- so they need their own tests rather than riding on the AB ones.
    # Note that omron_common.c only guards the element count; it has no elem_size or overall
    # tag-size check of the kind ab_common.c grew, because every Omron tag is Logix-class and
    # gets its size from the PLC.
    omron_njnx = f"protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx"

    bad_attr(sec, "Omron zero element count", f"{omron_njnx}&elem_count=0&name=TestDINTArray",
             r"Element count must be at least one, was 0!")
    bad_attr(sec, "Omron negative element count", f"{omron_njnx}&elem_count=-1&name=TestDINTArray",
             r"Element count must be at least one, was -1!")
    # The CIP element count field is two bytes wide and every builder casts to uint16_t
    # explicitly, so without this bound the count wraps silently and the PLC is asked for the
    # wrong number of elements.  65536 is the first value that wraps -- to zero.
    bad_attr(sec, "Omron element count past the 16-bit request field",
             f"{omron_njnx}&elem_count=65536&name=TestDINTArray",
             r"Element count must be no more than 65535, was 65536!")
    bad_attr(sec, "Omron over-long gateway",
             "protocol=ab-eip&gateway=" + ("a" * 300) + "&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray",
             r"Gateway string is missing or longer than the maximum of \d+ bytes!")
    bad_attr(sec, "Omron over-long path",
             f"protocol=ab-eip&gateway={ogw}&path=" + ("1," * 150) + "0&plc=omron-njnx&name=TestDINTArray",
             r"Path string is longer than the maximum of \d+ bytes!")
    bad_attr(sec, "Omron over-long tag name segment", f"{omron_njnx}&name=" + ("A" * 300),
             r"is longer than the maximum of 255 characters!")
    bad_attr(sec, "Omron over-long encoded tag name", f"{omron_njnx}&name=" + ".".join(["A"] * 100),
             r"Encoded tag name is too long")
    bad_attr(sec, "Omron out-of-range numeric segment", f"{omron_njnx}&name=TestDINTArray[4294967296]",
             r"Numeric segment must be less than or equal to")

    # The Omron module has its own copies of the response checks, so they need their own tests.
    omron_corrupt_tag = f"protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestDINTArray"
    omron_corrupt_args = ["--plc=Omron"]

    corrupt_test(sec, "Omron CPF item count", "cpf_count", ogw, omron_corrupt_tag,
                 r"Connected response has 3 CPF items, expected 2!", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron CPF item type", "cpf_type", ogw, omron_corrupt_tag,
                 r"Connected response CPF item types are 00ff/00b1, expected 00a1/00b1!", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron connection ID mismatch", "conn_id", ogw, omron_corrupt_tag,
                 r"Connected response is for connection [0-9a-f]+ but ours is [0-9a-f]+!", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron CPF data item length mismatch", "item_len", ogw, omron_corrupt_tag,
                 r"Connected data item claims \d+ bytes but the response is \d+ bytes", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron ForwardOpen reply too short", "short_cpf", ogw, omron_corrupt_tag,
                 r"Forward Open response of \d+ bytes is too short", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron connected response too short for a CIP reply", "short_cip", ogw, omron_corrupt_tag,
                 r"Connected response of \d+ bytes is too short for a CIP response", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron wrong EIP command in reply", "eip_cmd", ogw, omron_corrupt_tag,
                 r"Received EIP command [0-9a-f]+ in response to command [0-9a-f]+!", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron wrong EIP session handle", "session", ogw, omron_corrupt_tag,
                 r"Received a response for session handle [0-9a-f]+ but this session is", plc_args=omron_corrupt_args)
    corrupt_test(sec, "Omron wrong sender context echoed", "context", ogw, omron_corrupt_tag,
                 r"Received a response with sender context [0-9a-f]+ but we sent", plc_args=omron_corrupt_args)

    sec.test("Omron thread stress",
              [exe("thread_stress"), "10", f"protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray"], S)
    sec.test("idle disconnect and reconnect with runtime timeout change (Omron)",
              [exe("test_idle_disconnect"), f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray"], T)
    sec.test("connection_retry_max_delay_ms read and clamped at create (Omron)",
              [exe("test_retry_attr"), f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray"], F)
    sec.test("connection settings set at create, on join and at runtime (Omron)",
              [exe("test_conn_settings"),
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray",
               f"--conn-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@connection"], F)
    sec.test("conn_max_buffer_size limits the connection, first tag's value counts (Omron)",
              [exe("test_conn_settings"), "--mode=max-size",
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestDINTArray",
               f"--conn-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@connection"], F)
    sec.test("@connection tag connection state transitions (Omron)",
              [exe("test_connection_tag"), f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&connection_inactivity_timeout_ms=5000&name=@connection"], T)
    sec.test("multiple simultaneous @connection tags on same session (Omron)",
              [exe("test_connection_tag"),
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@connection",
               "--num-tags=3",
               f"--data-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestDINTArray[0]",
               "--idle-timeout-ms=5000"], F)
    sec.test("@connection tag 2-cycle reconnect (5 s idle timeout, Omron)",
              [exe("test_connection_tag"),
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@connection",
               "--cycles=2",
               f"--data-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestDINTArray[0]",
               "--idle-timeout-ms=5000"], T)
    # Omron refuses any CIP status but zero, so the AB fragment-progress cases above have no
    # Omron counterpart -- both shapes of partial status are an error here.  test_omron_frag,
    # registered below, is where that is covered; it needs its own servers because --empty_frag
    # and --corrupt count down across the whole process.

    sec.test("@connection tag late join (Omron)",
              [exe("test_connection_tag_late_join"),
               f"--data-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestDINTArray[0]",
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@connection",
               "--timeout=5000"], F)
    sec.test("connection stress (multiple connections) Omron",
              [exe("test_connection_stress"), "--num-threads=200",
               f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=TestDINTArray"], S)
    sec.test("emulator test extended callbacks async (Omron)",
              [exe("test_callback_ex_async"), f"--tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=10&name=TestDINTArray[0]"], F)
    sec.test("create-from-tag API (20 permutation tests with Omron)",
              [exe("test_create_from_tag"),
               f"--src-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&elem_count=1&name=TestDINTArray[0]",
               "--clone-attrib=name=TestDINTArray[1]&elem_count=1",
               f"--connection-tag=protocol=ab-eip&gateway={ogw}&path=18,127.0.0.1&plc=omron-njnx&name=@connection",
               "--timeout=10000"], F)
    # Starts and stops its own ab_server internally, so there is no section server
    # for the harness to manage -- but it still takes an allocated port so its
    # private server cannot collide with anyone else's.
    sec.test("plc_tag_destroy does not hang after Omron connection loss (issue #625)",
              [exe("test_omron_destroy"), exe("ab_server"), "{PORT}"], F, server=None, ports_needed=1)

    # The AB partial-transfer cases above, replayed against Omron, where every one of them is
    # refused.  Runs its own ab_server per case on the one allocated port.
    sec.test("Omron refuses every partial transfer (AB partial cases, Omron)",
              [exe("test_omron_frag"), exe("ab_server"), "{PORT}"], F, server=None, ports_needed=1)

    # --- Micrologix section ----------------------------------------------------
    micrologix_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=Micrologix", "--port={PORT}",
                        "--tag=B3[10]", "--tag=N7[10]", "--tag=L19[10]", "--tag=ST18[4]"],
        startup_wait_s=1,
    )
    mgw = "127.0.0.1:{PORT}"

    sec = m.section("micrologix", server=micrologix_server)
    list_identity(sec, "MicroLogix", 1, 12, 185, "1763-L16BWA B/12.00")
    sec.test("allow_packing=1 refused, conn_only_use_old_forward_open always 1 (MicroLogix)",
              [exe("test_conn_settings"), "--mode=no-packing",
               f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=N7:0"], F)
    sec.test("abort a PCCC read, then read again",
              [exe("test_write_before_read"), "--abort-reread",
               f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=N7:0"], F)
    missing = sec.test("async create of a missing data file fails for good",
              [exe("test_write_before_read"), "--missing-tag",
               f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=N250:0"], F)
    sec.test("check: missing data file is NOT_FOUND", None, F, depends_on=missing.id, ports_needed=0,
              check=CheckSpec(log_file=missing.log_file, pattern=r"^Create failed with PLCTAG_ERR_NOT_FOUND\.$", expected=1))
    # A MicroLogix reached through a ControlLogix chassis: the PCCC request must go in an
    # Unconnected Send along the path, padded after an odd-length PCCC message as a router
    # requires.  ab_server rejects a bad layout, but it answers an unrouted request too, so
    # the check on its log is what proves the routing.
    mlgx_bridged_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=Micrologix", "--port={PORT}", "--path=1,4,18,10.206.1.36", "--tag=N7[10]"],
        startup_wait_s=1,
    )
    mlgx_bridged = sec.test("CIP bridged MicroLogix tag read/write",
              [exe("tag_rw2"), "--type=sint16",
               f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&path=1,4,18,10.206.1.36&name=N7:0",
               "--write=42", "--check", "--debug=4"], F, server=mlgx_bridged_server)
    sec.test("check the bridged PCCC request went in an Unconnected Send",
              None, F, depends_on=mlgx_bridged.id, ports_needed=0,
              check=CheckSpec(log_file=mlgx_bridged.server_log_file, pattern=r"52 02 20 06", expected=2, at_least=True))
    # The MicroLogix and the PLC/5 answer the Identity object while their data plane is PCCC,
    # which is the case the bench proves and nothing here did.
    sec.test("identity, unrouted",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={mgw}&plc=generic&name=@identity&debug=3"], F)
    sec.test("B data file Micrologix tag read/write",
              [exe("tag_rw2"), "--type=uint16", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=B3:0", "--write=0", "--check", "--debug=4"], F)
    sec.test("B bit data file Micrologix tag read/write",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=B3:0/6", "--write=1", "--check=1", "--debug=4"], F)
    sec.test("N data file Micrologix tag read/write",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=N7:0", "--write=42", "--check", "--debug=4"], F)
    # No plc: identified from "1763-L16BWA", unconnected, so no Message Router on the path.
    no_plc_mlgx = sec.test("no plc: identified as MicroLogix, N read/write",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=ab-eip&gateway={mgw}&name=N7:1", "--write=43", "--check", "--debug=4"], F)
    sec.test("check: no plc identified the device as MicroLogix", None, F, depends_on=no_plc_mlgx.id, ports_needed=0,
              check=CheckSpec(log_file=no_plc_mlgx.log_file, pattern=r"Identified a MicroLogix, unconnected\.", expected=1))
    sec.test("N bit data file Micrologix tag read/write",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=N7:0/10", "--write=1", "--check=1", "--debug=4"], F)
    # Clearing matters as much as setting: a mask that turns on too much still passes a
    # write-1 check.  The SLC masked write carries a mask word then a data word, and getting
    # that layout wrong was accepted here while a real MicroLogix rejected it.
    sec.test("B bit data file Micrologix tag clear",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=B3:0/6", "--write=0", "--check=0", "--debug=4"], F)
    sec.test("N bit data file Micrologix tag clear",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=N7:0/10", "--write=0", "--check=0", "--debug=4"], F)
    # --check on a bit tag re-reads only that bit, so a mask that also clobbered its
    # neighbours passes every test above.  test_bit_write stamps a known alternating pattern
    # on the whole word, flips the one bit, and reads the word back, so collateral damage in
    # the read-modify-write is visible.  Both polarities, because an AND mask and an OR mask
    # fail differently.
    sec.test("Micrologix bit write changes only that bit (B3, SLC masked write)",
              [exe("test_bit_write"), "--bit=6",
               f"--word-tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=B3:0",
               f"--bit-tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=B3:0/6", "--debug=4"], F)
    sec.test("Micrologix bit write changes only that bit (N7, SLC masked write)",
              [exe("test_bit_write"), "--bit=10",
               f"--word-tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=N7:0",
               f"--bit-tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=N7:0/10", "--debug=4"], F)
    sec.test("L data file Micrologix tag read/write",
              [exe("tag_rw2"), "--type=sint32", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=L19:0", "--write=7", "--check", "--debug=4"], F)
    # A bit in an L file reads like any other, but cannot be written: PCCC has no
    # read-modify-write for 32-bit words.
    sec.test("L bit data file Micrologix tag read",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=L19:0/23", "--debug=4"],
              F)
    sec.test("L bit data file Micrologix tag write",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&name=L19:0/23", "--write=1", "--debug=4"],
              F, expect_failure=True)  # this write should NOT succeed

    # The PCCC/DF1 string is a separate type from the CIP one -- 0x8d, 2-byte count, 82
    # characters, 84 bytes total.  Written one element at a time on purpose: four of them is
    # 336 bytes, which overflows the 244-byte PCCC packet and fails PLCTAG_ERR_TOO_LARGE.
    st_test = sec.test("ST string data file Micrologix tag read/write",
              [exe("tag_rw2"), "--type=string",
               f"--tag=protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=ST18:1",
               "--write=ABCDEFGH", "--debug=4"], F)
    sec.test("check the ST string round-trips through the 84-byte PCCC element",
              None, T, depends_on=st_test.id, ports_needed=0,
              check=CheckSpec(log_file=st_test.log_file, pattern=r'data\[0\]="ABCDEFGH"', expected=1))
    # A round trip cannot see byte swapping -- the library swaps on the way out and unswaps on
    # the way back, so the string returns intact either way.  Assert the actual bytes instead:
    # "ABCDEFGH" with a 2-byte count becomes 08 00 42 41 44 43 46 45 48 47, i.e. BADCFEHG.
    #
    # This pins current behaviour, it does not vouch for it.  slc_tag_byte_order (used by
    # SLC500, Micrologix and LGX_PCCC) and plc5_tag_byte_order both set str_is_byte_swapped=1,
    # and it is not settled that anything other than PLC/5 should.  If hardware testing says
    # Micrologix does not swap, this check fails and points straight at the decision.
    #
    # Matched in the outgoing wire dump rather than in plc_tag_set_string()'s buffer dump: the
    # latter is DEBUG_DETAIL, which the release builds CI uses compile out entirely
    # (PLCTAG_COMPILE_DEBUG_LEVEL=3).  at_least because the number of dumps varies with build.
    sec.test("check the Micrologix ST string byte order (pins current behaviour, needs hardware)",
              None, T, depends_on=st_test.id, ports_needed=0,
              check=CheckSpec(log_file=st_test.log_file,
                               pattern=r"42 41 44 43 46 45 48 47", expected=1, at_least=True))

    # ab_common.c only reaches its elem_size and overall-size checks on the PCCC PLC types --
    # Logix-class tags get their size from the PLC and skip that branch entirely -- so the size
    # overflow check has to be tested here rather than in the ControlLogix section.  N7 elements
    # are two bytes, so anything past AB_MAX_TAG_DATA_SIZE/2 == 4194304 elements is rejected
    # before the multiply that would otherwise overflow a signed int.
    #
    # There is no companion test for "element size must be at least one byte" because that one
    # is not reachable from the attribute string: get_tag_data_type() sets elem_size from the
    # data file type long before the check runs, and every PCCC file type has a non-zero size.
    # It is a guard against a future file type, not against user input.
    # PCCC PLCs talk over unconnected messaging, so these reach the *unconnected* CPF checks --
    # the connected ones above never see this path.  The two PCCC-layer checks live here too.
    mlgx_corrupt_tag = f"protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=1&name=N7:0"
    mlgx_corrupt_args = ["--plc=Micrologix"]

    corrupt_test(sec, "Micrologix unconnected CPF item count", "cpf_count", mgw, mlgx_corrupt_tag,
                 r"Unconnected response has 3 CPF items, expected 2!", elem_type="sint16",
                 plc_args=mlgx_corrupt_args, tag_def="N7[10]")
    corrupt_test(sec, "Micrologix unconnected CPF item type", "cpf_type", mgw, mlgx_corrupt_tag,
                 r"Unconnected response CPF item types are", elem_type="sint16", plc_args=mlgx_corrupt_args,
                 tag_def="N7[10]")
    corrupt_test(sec, "Micrologix unexpected PCCC reply code", "pccc_reply", mgw, mlgx_corrupt_tag,
                 r"Unexpected PCCC reply code [0-9a-f]+, expected [0-9a-f]+!", elem_type="sint16",
                 plc_args=mlgx_corrupt_args, tag_def="N7[10]")
    corrupt_test(sec, "Micrologix PCCC transaction number mismatch", "pccc_tns", mgw, mlgx_corrupt_tag,
                 r"Response has TNS [0-9a-f]+ but we sent [0-9a-f]+!", elem_type="sint16",
                 plc_args=mlgx_corrupt_args, tag_def="N7[10]")

    bad_attr(sec, "Micrologix tag size overflow",
             f"protocol=ab-eip&gateway={mgw}&plc=micrologix&elem_count=5000000&name=N7:0",
             r"larger than the maximum tag size of \d+ bytes!", elem_type="sint16")

    # --- PCCC-mapped ControlLogix section --------------------------------------
    # A ControlLogix reached through its PCCC mapping: CIP framing with a routing path to the
    # CPU, but PCCC data files and the PCCC typed read/write pair (0x68/0x67) on top.  Unlike
    # the other PCCC PLCs the request is wrapped in an Unconnected_Send, so it lands in
    # ab_server's inner CIP dispatcher rather than the unconnected one.
    #
    # The library forces unconnected messaging for this PLC type (ab_common.c sets
    # use_connected_msg = 0 and eip_lgx_pccc.c only ever builds AB_EIP_UNCONNECTED_SEND), so
    # these are unconnected tests.  ab_server itself will serve PCCC over a connected CPF item
    # if a client ever asks for it.
    lgx_pccc_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=LgxPccc", "--port={PORT}", "--path=1,0",
                        "--tag=B3[10]", "--tag=N7[10]", "--tag=L19[10]", "--tag=F8[4]", "--tag=ST18[4]"],
        startup_wait_s=1,
    )
    lgw = "127.0.0.1:{PORT}"
    lgx_pccc_tag = f"protocol=ab-eip&gateway={lgw}&plc=lgxpccc&path=1,0&elem_count=1"

    sec = m.section("lgx_pccc", server=lgx_pccc_server)
    list_identity(sec, "PCCC-mapped Logix", 1, 14, 164, "1756-L81E/B")
    missing = sec.test("async create of a missing data file fails for good",
              [exe("test_write_before_read"), "--missing-tag", f"--tag={lgx_pccc_tag}&name=N250:0"], F)
    sec.test("check: missing data file is NOT_FOUND", None, F, depends_on=missing.id, ports_needed=0,
              check=CheckSpec(log_file=missing.log_file, pattern=r"^Create failed with PLCTAG_ERR_NOT_FOUND\.$", expected=1))
    sec.test("identity, routed",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={lgw}&path=1,0&plc=generic&name=@identity&debug=3"], F)
    sec.test("B data file PCCC-mapped Logix tag read/write",
              [exe("tag_rw2"), "--type=uint16", f"--tag={lgx_pccc_tag}&name=B3:0", "--write=0", "--check", "--debug=4"], F)
    sec.test("B bit data file PCCC-mapped Logix tag read/write",
              [exe("tag_rw2"), "--type=bit", f"--tag={lgx_pccc_tag}&name=B3:0/6", "--write=1", "--check=1", "--debug=4"], F)
    sec.test("N data file PCCC-mapped Logix tag read/write",
              [exe("tag_rw2"), "--type=sint16", f"--tag={lgx_pccc_tag}&name=N7:0", "--write=42", "--check", "--debug=4"], F)
    sec.test("L data file PCCC-mapped Logix tag read/write",
              [exe("tag_rw2"), "--type=sint32", f"--tag={lgx_pccc_tag}&name=L19:0", "--write=7", "--check", "--debug=4"], F)
    sec.test("F data file PCCC-mapped Logix tag read/write",
              [exe("tag_rw2"), "--type=real32", f"--tag={lgx_pccc_tag}&name=F8:0", "--write=3.5", "--check", "--debug=4"], F)
    # lgx-pccc is only chosen by hand; a tag without plc gets Identify's ControlLogix, so the two
    # never share a connection, whichever is created first.
    lgx_pccc_no_plc_conn = f"--conn-tag=protocol=ab-eip&gateway={lgw}&path=1,0&name=@connection"
    for first in ([], ["--other-first"]):
        sec.test("lgx-pccc and no-plc tags get separate connections" + (", @connection first" if first else ""),
                  [exe("test_conn_stats"), "--mode=separate", f"--tag={lgx_pccc_tag}&name=N7:0", lgx_pccc_no_plc_conn] + first, F)

    # PCCC-mapped Logix has no masked write of its own: eip_lgx_pccc.c never looks at
    # tag->is_bit, so a bit write is a whole-word typed write of the buffer the tag last read.
    # The app has to read first, as test_bit_write does without --stale; these check that a
    # refreshed word survives the write.
    sec.test("PCCC-mapped Logix bit write changes only that bit (B3)",
              [exe("test_bit_write"), "--bit=6",
               f"--word-tag={lgx_pccc_tag}&name=B3:0", f"--bit-tag={lgx_pccc_tag}&name=B3:0/6", "--debug=4"], F)
    sec.test("PCCC-mapped Logix bit write changes only that bit (N7)",
              [exe("test_bit_write"), "--bit=10",
               f"--word-tag={lgx_pccc_tag}&name=N7:0", f"--bit-tag={lgx_pccc_tag}&name=N7:0/10", "--debug=4"], F)

    # A multi-element read exercises the array type prefix in the typed-read reply; a single
    # element would still get one, but this is where a wrong total-size byte would show up.
    multi = sec.test("N data file PCCC-mapped Logix array read/write",
              [exe("tag_rw2"), "--type=sint16",
               f"--tag=protocol=ab-eip&gateway={lgw}&plc=lgxpccc&path=1,0&elem_count=10&name=N7:0",
               "--write=1,2,3,4,5,6,7,8,9,10", "--debug=4"], F)
    sec.test("check the PCCC-mapped Logix array round-trips all ten elements",
              None, F, depends_on=multi.id, ports_needed=0,
              check=CheckSpec(log_file=multi.log_file, pattern=r"data\[9\]=10 ", expected=1))

    st = sec.test("ST string data file PCCC-mapped Logix tag read/write",
              [exe("tag_rw2"), "--type=string", f"--tag={lgx_pccc_tag}&name=ST18:1", "--write=ABCDEFGH", "--debug=4"], F)
    sec.test("check the PCCC-mapped Logix ST string round-trips",
              None, F, depends_on=st.id, ports_needed=0,
              check=CheckSpec(log_file=st.log_file, pattern=r'data\[0\]="ABCDEFGH"', expected=1))

    # Same four checks as the Micrologix set: the CPF ones because this path is unconnected too,
    # and the PCCC-layer ones because they sit at dispatch_pccc_request's exit regardless of
    # which PCCC command got there.
    lgx_pccc_corrupt_tag = f"{lgx_pccc_tag}&name=N7:0"
    lgx_pccc_corrupt_args = ["--plc=LgxPccc", "--path=1,0"]

    corrupt_test(sec, "PCCC-mapped Logix unconnected CPF item count", "cpf_count", lgw, lgx_pccc_corrupt_tag,
                 r"Unconnected response has 3 CPF items, expected 2!", elem_type="sint16",
                 plc_args=lgx_pccc_corrupt_args, tag_def="N7[10]")
    corrupt_test(sec, "PCCC-mapped Logix unconnected CPF item type", "cpf_type", lgw, lgx_pccc_corrupt_tag,
                 r"Unconnected response CPF item types are", elem_type="sint16",
                 plc_args=lgx_pccc_corrupt_args, tag_def="N7[10]")
    corrupt_test(sec, "PCCC-mapped Logix unexpected PCCC reply code", "pccc_reply", lgw, lgx_pccc_corrupt_tag,
                 r"Unexpected PCCC reply code [0-9a-f]+, expected [0-9a-f]+!", elem_type="sint16",
                 plc_args=lgx_pccc_corrupt_args, tag_def="N7[10]")
    corrupt_test(sec, "PCCC-mapped Logix PCCC transaction number mismatch", "pccc_tns", lgw, lgx_pccc_corrupt_tag,
                 r"Response has TNS [0-9a-f]+ but we sent [0-9a-f]+!", elem_type="sint16",
                 plc_args=lgx_pccc_corrupt_args, tag_def="N7[10]")

    # --- PLC5 section ------------------------------------------------------
    plc5_server = ServerSpec(
        exe_path=exe("ab_server"),
        args_template=["--debug", "--plc=PLC/5", "--port={PORT}", "--tag=B3[10]", "--tag=N7[10]",
                        "--tag=ST18[4]", "--tag=F8[4]"],
        startup_wait_s=1,
    )
    pgw = "127.0.0.1:{PORT}"

    sec = m.section("plc5", server=plc5_server)
    list_identity(sec, "PLC/5", 1, 14, 18, "PLC-5/30 C/K - 1785-ENET 2.17 ")
    data_format_ignored(sec, "json on a data file (PLC-5)",
                        f"protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=N7:0&data_format=json")
    missing = sec.test("async create of a missing data file fails for good",
              [exe("test_write_before_read"), "--missing-tag",
               f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=N250:0"], F)
    sec.test("check: missing data file is NOT_FOUND", None, F, depends_on=missing.id, ports_needed=0,
              check=CheckSpec(log_file=missing.log_file, pattern=r"^Create failed with PLCTAG_ERR_NOT_FOUND\.$", expected=1))
    sec.test("identity, unrouted",
              [exe("get_identity"), f"--tag=protocol=ab_eip&gateway={pgw}&plc=generic&name=@identity&debug=3"], F)
    sec.test("B data file PLC5 tag read/write",
              [exe("tag_rw2"), "--type=uint16", f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=B3:0", "--debug=4", "--write=0", "--check"], F)
    sec.test("B bit data file PLC5 tag read/write",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=B3:0/10", "--debug=4", "--write=1", "--check=1"], F)
    # The PLC/5 read-modify-write: an AND mask and an OR mask, one element each.
    sec.test("B bit data file PLC5 tag clear",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=B3:0/10", "--debug=4", "--write=0", "--check=0"], F)
    sec.test("N data file PLC5 tag read/write",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=N7:0", "--debug=4", "--write=0", "--check"], F)
    no_plc_plc5 = sec.test("no plc: identified as PLC/5, N read/write",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=ab-eip&gateway={pgw}&elem_count=1&name=N7:1", "--debug=4", "--write=44", "--check"], F)
    sec.test("check: no plc identified the device as PLC/5", None, F, depends_on=no_plc_plc5.id, ports_needed=0,
              check=CheckSpec(log_file=no_plc_plc5.log_file, pattern=r"Identified a PLC/5, unconnected\.", expected=1))
    sec.test("N bit data file PLC5 tag read/write",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=N7:0/10", "--debug=4", "--write=1", "--check=1"], F)
    # --check on a bit tag re-reads only that bit, so a mask that also clobbered its
    # neighbours passes every test above.  test_bit_write stamps a known alternating pattern
    # on the whole word, flips the one bit, and reads the word back, so collateral damage in
    # the read-modify-write is visible.  Both polarities, because an AND mask and an OR mask
    # fail differently.
    sec.test("PLC5 bit write changes only that bit (B3, AND/OR mask pair)",
              [exe("test_bit_write"), "--bit=10",
               f"--word-tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=B3:0",
               f"--bit-tag=protocol=ab-eip&gateway={pgw}&plc=plc5&name=B3:0/10", "--debug=4"], F)
    sec.test("PLC5 bit write changes only that bit (N7, AND/OR mask pair)",
              [exe("test_bit_write"), "--bit=10",
               f"--word-tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=N7:0",
               f"--bit-tag=protocol=ab-eip&gateway={pgw}&plc=plc5&name=N7:0/10", "--debug=4"], F)

    # These two are the reason the PLC/5 word-count fix matters: both files are wider than the
    # two bytes that B3 and N7 use, so both used to be rejected outright by the simulator.
    plc5_st_test = sec.test("ST string data file PLC5 tag read/write",
              [exe("tag_rw2"), "--type=string",
               f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=ST18:1",
               "--write=ABCDEFGH", "--debug=4"], F)
    # PLC/5 shares the swapped string layout, so the same byte pattern as the Micrologix check.
    sec.test("check the PLC5 ST string byte order (pins current behaviour, needs hardware)",
              None, T, depends_on=plc5_st_test.id, ports_needed=0,
              check=CheckSpec(log_file=plc5_st_test.log_file,
                               pattern=r"42 41 44 43 46 45 48 47", expected=1, at_least=True))
    # PLC/5 is the only byte order that swaps the two halves of a 32-bit float
    # (plc5_tag_byte_order.float32_order = {2,3,0,1}, confirmed correct against hardware), so a
    # float has to survive the round trip.
    sec.test("F float data file PLC5 tag read/write (word-swapped float32)",
              [exe("tag_rw2"), "--type=real32",
               f"--tag=protocol=ab-eip&gateway={pgw}&plc=plc5&elem_count=1&name=F8:1",
               "--write=1.5", "--debug=4"], F)

    # --- PCCC high element section -------------------------------------------
    # An address field over 254 goes on the wire as 0xFF and a u16 LE.  N7:300 reads as
    # element 255 if the server takes the field as one byte, and every field after it shifts.
    # Each flavour carries the address its own way, so each gets a word and a bit write.
    def pccc_high_server(plc, extra=()):
        return ServerSpec(exe_path=exe("ab_server"),
                          args_template=["--debug", f"--plc={plc}", "--port={PORT}", *extra, "--tag=N7[400]"],
                          startup_wait_s=1)

    hgw = "127.0.0.1:{PORT}"
    sec = m.section("pccc_high_element", server=None)
    for label, plc, extra, tag in [
            ("Micrologix", "Micrologix", (), f"protocol=ab-eip&gateway={hgw}&plc=micrologix&elem_count=1"),
            ("PLC/5", "PLC/5", (), f"protocol=ab-eip&gateway={hgw}&plc=plc5&elem_count=1"),
            ("PCCC-mapped Logix", "LgxPccc", ("--path=1,0",), f"protocol=ab-eip&gateway={hgw}&plc=lgxpccc&path=1,0&elem_count=1")]:
        sec.test(f"{label} N7:300 read/write",
                  [exe("tag_rw2"), "--type=sint16", f"--tag={tag}&name=N7:300", "--write=300", "--check", "--debug=4"], F,
                  server=pccc_high_server(plc, extra))
        sec.test(f"{label} N7:300/3 bit write",
                  [exe("tag_rw2"), "--type=bit", f"--tag={tag}&name=N7:300/3", "--write=1", "--check=1", "--debug=4"], F,
                  server=pccc_high_server(plc, extra))
    # 200 bytes in one reply, as the lab PLC/5 sends.  ab_server used to cut it short.
    for label, plc in [("Micrologix", "micrologix"), ("PLC/5", "plc5")]:
        sec.test(f"{label} 100-word read in one request",
                  [exe("tag_rw2"), "--type=sint16",
                   f"--tag=protocol=ab-eip&gateway={hgw}&plc={plc}&elem_count=100&name=N7:0", "--debug=4"], F,
                  server=pccc_high_server(label))
    # 800 bytes take four requests each way.  Every value differs, so a chunk at the wrong offset fails --check.
    split_vals = ",".join(str(i * 7 - 1400) for i in range(400))
    for label, server_plc, plc in [("Micrologix", "Micrologix", "micrologix"), ("SLC 500", "SLC500", "slc500"),
                                   ("PLC/5", "PLC/5", "plc5")]:
        sec.test(f"{label} 400-word write and read split over several requests",
                  [exe("tag_rw2"), "--type=sint16",
                   f"--tag=protocol=ab-eip&gateway={hgw}&plc={plc}&elem_count=400&name=N7:0",
                   f"--write={split_vals}", "--check", "--debug=4"], F,
                  server=pccc_high_server(server_plc))
    # Auto sync on a PCCC tag larger than one request: every read and write takes four.
    plc5_big_tag = f"protocol=ab-eip&gateway={hgw}&plc=plc5&name=N7:0&elem_count=400"
    sec.test("auto-sync reads and writes of a PLC/5 tag larger than one request",
              [exe("test_auto_sync"), f"--tag={plc5_big_tag}&auto_sync_read_ms=600&auto_sync_write_ms=20"], T,
              server=pccc_high_server("PLC/5"))

    # --- Modbus section ------------------------------------------------------
    modbus_server = ServerSpec(
        exe_path=exe("modbus_server"),
        args_template=["--listen=127.0.0.1:{PORT}", "--listen=127.0.0.1:{PORT2}", "--debug=DETAIL"],
        startup_wait_s=3,
    )
    mbgw = "127.0.0.1:{PORT}"
    mbgw2 = "127.0.0.1:{PORT2}"

    sec = m.section("modbus", server=modbus_server)
    sec.test("connection tag connection state transitions (Modbus)",
              [exe("test_connection_tag"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&connection_inactivity_timeout_ms=5000&name=@connection"], T)
    sec.test("multiple simultaneous @connection tags on same session (Modbus)",
              [exe("test_connection_tag"),
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection",
               "--num-tags=3",
               f"--data-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               "--idle-timeout-ms=5000"], F)
    sec.test("@connection tag 2-cycle reconnect (5 s idle timeout, Modbus)",
              [exe("test_connection_tag"),
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection",
               "--cycles=2",
               f"--data-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               "--idle-timeout-ms=5000"], T)
    data_format_ignored(sec, "json on a register (Modbus)", f"protocol=modbus-tcp&gateway={mbgw}&path=0&name=hr10&data_format=json")
    data_format_ignored(sec, "json on @connection (Modbus)",
                        f"protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection&data_format=json")
    # New data during a read ends it with READ_COMPLETED(BUSY), then the automatic write runs.
    sec.test("read and write events: new data ends a read with BUSY (Modbus)",
              [exe("test_read_write_events"), f"--modbus-gateway={mbgw}"], T,
              server=ServerSpec(exe_path=exe("modbus_server"),
                                args_template=["--listen=127.0.0.1:{PORT}", "--delay-ms=500"],
                                startup_wait_s=1))
    sec.test("plc_tag_set_size is refused on a Modbus tag",
              [exe("test_set_size_fixed"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], F)
    sec.test("auto-destroy idle tags (Modbus)",
              [exe("test_auto_destroy"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], T)
    sec.test("find_or_create_tag finds or creates a shared tag (Modbus)",
              [exe("test_find_or_create_tag"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], T)
    mb_conn_stats_tag = f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"
    sec.test("connection statistics: traffic, times, tag count (Modbus)",
              [exe("test_conn_stats"), "--mode=basic", mb_conn_stats_tag], F)
    sec.test("connection statistics: requests in flight (Modbus)",
              [exe("test_conn_stats"), "--mode=in-flight", mb_conn_stats_tag], F,
              server=ServerSpec(exe_path=exe("modbus_server"),
                                args_template=["--listen=127.0.0.1:{PORT}", "--listen=127.0.0.1:{PORT2}", "--delay-ms=300"],
                                startup_wait_s=3))
    sec.test("connection statistics: error responses (Modbus)",
              [exe("test_conn_stats"), "--mode=errors", mb_conn_stats_tag, "--error-attrs=name=hr65530&elem_count=20"], F)
    sec.test("connection statistics: idle disconnect and reconnect (Modbus)",
              [exe("test_conn_stats"), "--mode=idle", mb_conn_stats_tag], T)
    sec.test("connection statistics: failed connects and retry wait (Modbus)",
              [exe("test_conn_stats"), "--mode=dead",
               "--conn-tag=protocol=modbus-tcp&gateway=127.0.0.1:{PORT}&path=0&name=@connection"],
              T, server=None, ports_needed=1)
    sec.test("auto-destroy does not reconnect an idle connection (Modbus)",
              [exe("test_auto_destroy"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               f"--conn-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection"], T)
    sec.test("test idle disconnect with Modbus",
              [exe("test_idle_disconnect"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], T)
    sec.test("connection_retry_max_delay_ms read and clamped at create (Modbus)",
              [exe("test_retry_attr"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], F)
    sec.test("connection settings set at create, on join and at runtime (Modbus)",
              [exe("test_conn_settings"), "--max-requests",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               f"--conn-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection"], F)
    sec.test("io_events set at runtime on an @connection tag (Modbus)",
              [exe("test_conn_settings"), "--mode=io-events",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               f"--conn-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection"], F)
    sec.test("a joining tag's idle timeout disconnects the connection (Modbus)",
              [exe("test_conn_settings"), "--mode=idle-join",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], T)
    sec.test("thread stress Modbus",
              [exe("thread_stress"), "10", f"protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], S)
    sec.test("connection stress (multiple connections) Modbus",
              [exe("test_connection_stress"), "--num-threads=200",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], S)
    sec.test("callback events Modbus",
              [exe("test_callback_ex_async"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=10&name=hr1"], F)
    sec.test("destroy tag from inside its own callback (Modbus)",
              [exe("test_callback_destroy"), f"protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10"], F)
    sec.test("@connection tag late join (Modbus)",
              [exe("test_connection_tag_late_join"),
               f"--data-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection",
               "--timeout=5000"], F)
    sec.test("create-from-tag API (20 permutation tests with Modbus)",
              [exe("test_create_from_tag"),
               f"--src-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
               "--clone-attrib=name=hr20&elem_count=2",
               f"--connection-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection",
               "--timeout=10000"], F)
    sec.test("hard library shutdown (Modbus)",
              [exe("test_shutdown"),
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=hr5&auto_sync_read_ms=200&auto_sync_write_ms=20"], F)
    # Modbus operations under pipelining, reordered replies, aborts, dropped connections and
    # auto-sync.  Each fault server is the test's own, so the fault cannot reach other tests.
    def mb_fault_server(*fault_args: str) -> ServerSpec:
        return ServerSpec(exe_path=exe("modbus_server"),
                          args_template=["--listen=127.0.0.1:{PORT}", "--debug=INFO", *fault_args],
                          startup_wait_s=1)
    mb_ops_base = f"--base=protocol=modbus-tcp&gateway={mbgw}&path=0"
    mb_inflight8 = f"{mb_ops_base}&max_requests_in_flight=8"
    # An abort while the create read is queued fails the create for good, as on CIP.  The abort
    # puts the tag back on its PLC's list due now; the create read must not go out after it.
    # The delay keeps a one-register reply from beating the abort on a slow runner (TSan, Intel).
    sec.test("aborted create read fails the create for good (Modbus)",
              [exe("test_write_before_read"), "--abort-create-read",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=hr10&elem_count=1",
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=hr20&elem_count=100"], F,
              server=mb_fault_server("--delay-ms=100"))
    mb_redial = "&connection_retry_max_delay_ms=200"
    sec.test("pipelined writes and reads, one request in flight (Modbus)",
              [exe("test_modbus_ops"), "--mode=pipelined", "--count=20", mb_ops_base], F, server=mb_fault_server())
    sec.test("pipelined writes and reads, eight requests in flight (Modbus)",
              [exe("test_modbus_ops"), "--mode=pipelined", "--count=20", mb_inflight8], F, server=mb_fault_server())
    reordered = sec.test("pipelined writes and reads with replies out of order (Modbus)",
              [exe("test_modbus_ops"), "--mode=pipelined", "--count=20", mb_inflight8], F,
              server=mb_fault_server("--reorder=true"))
    sec.test("check: the reorder test's replies were reordered", None, F, depends_on=reordered.id, ports_needed=0,
              check=CheckSpec(log_file=reordered.server_log_file, pattern=r"Fault: holding the reply",
                              expected=1, at_least=True))
    sec.test("abort storm, one request in flight (Modbus)",
              [exe("test_modbus_ops"), "--mode=abort-storm", "--count=10", mb_ops_base], F, server=mb_fault_server())
    sec.test("abort storm, eight requests in flight (Modbus)",
              [exe("test_modbus_ops"), "--mode=abort-storm", "--count=10", mb_inflight8], F, server=mb_fault_server())
    sec.test("abort storm with replies out of order (Modbus)",
              [exe("test_modbus_ops"), "--mode=abort-storm", "--count=10", mb_inflight8], F,
              server=mb_fault_server("--reorder=true"))
    # An abort must not free the request's slot: its reply still comes back, so the next request
    # would put two on the wire with one allowed (known issue 16).  The server counts.
    limited = sec.test("abort storm keeps to one request in flight (Modbus)",
              [exe("test_modbus_ops"), "--mode=abort-storm", "--count=4", mb_ops_base], F,
              server=mb_fault_server("--delay-ms=10", "--max-in-flight=1"))
    sec.test("check: the abort storm's server counted requests in flight", None, F, depends_on=limited.id,
              ports_needed=0, check=CheckSpec(log_file=limited.server_log_file,
                                              pattern=r"Requests in flight: new high of 1\.", expected=1))
    sec.test("check: the abort storm never had more than one request in flight", None, F, depends_on=limited.id,
              ports_needed=0, check=CheckSpec(log_file=limited.server_log_file, pattern=r"Over the limit", expected=0))
    # max_requests_in_flight changed at runtime through an @connection tag.  The handler applies it between passes;
    # the server counts what reaches it.
    mb_settings = [f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr10",
                   f"--conn-tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=@connection"]
    raised = sec.test("max_requests_in_flight raised from 1 to 4 at runtime (Modbus)",
              [exe("test_conn_settings"), "--mode=raise-limit", *mb_settings], F,
              server=mb_fault_server("--delay-ms=10", "--max-in-flight=4"))
    sec.test("check: the raised limit put 4 requests in flight", None, F, depends_on=raised.id,
              ports_needed=0, check=CheckSpec(log_file=raised.server_log_file,
                                              pattern=r"Requests in flight: new high of 4\.", expected=1))
    sec.test("check: the raised limit never went over 4", None, F, depends_on=raised.id,
              ports_needed=0, check=CheckSpec(log_file=raised.server_log_file, pattern=r"Over the limit", expected=0))
    lowered = sec.test("max_requests_in_flight lowered from 8 to 2 at runtime (Modbus)",
              [exe("test_conn_settings"), "--mode=lower-limit", *mb_settings], F,
              server=mb_fault_server("--delay-ms=10", "--max-in-flight=2"))
    sec.test("check: the lowered limit put 2 requests in flight", None, F, depends_on=lowered.id,
              ports_needed=0, check=CheckSpec(log_file=lowered.server_log_file,
                                              pattern=r"Requests in flight: new high of 2\.", expected=1))
    sec.test("check: the lowered limit never went over 2", None, F, depends_on=lowered.id,
              ports_needed=0, check=CheckSpec(log_file=lowered.server_log_file, pattern=r"Over the limit", expected=0))
    # Known issues 7, 8 and 14, each against old code in test_modbus_ops.c's mode notes.
    sec.test("failed write build leaves nothing queued, so the idle connection stays down (Modbus)",
              [exe("test_modbus_ops"), "--mode=write-readonly", mb_ops_base], T, server=mb_fault_server())
    sec.test("split read's partial reply with every request slot full (Modbus)",
              [exe("test_modbus_ops"), "--mode=split-pipelined", "--count=30", mb_inflight8], F,
              server=mb_fault_server("--holding-registers=200"))
    sec.test("auto-destroy expires on time while a slow read holds the only request slot (Modbus)",
              [exe("test_modbus_ops"), "--mode=expire-busy", "--count=3", mb_ops_base], T,
              server=mb_fault_server("--delay-ms=2000"))
    dropped = sec.test("write and read back while the server drops every 7th request's connection (Modbus)",
              [exe("test_modbus_ops"), "--mode=write-read", mb_ops_base + mb_redial], F,
              server=mb_fault_server("--close-every=7"))
    sec.test("check: the dropped-connection test's server dropped connections", None, F, depends_on=dropped.id,
              ports_needed=0, check=CheckSpec(log_file=dropped.server_log_file, pattern=r"Fault: closing the connection",
                                              expected=1, at_least=True))
    dropped_pipelined = sec.test("pipelined operations resent after dropped connections (Modbus)",
              [exe("test_modbus_ops"), "--mode=pipelined", "--count=20", mb_inflight8 + mb_redial], F,
              server=mb_fault_server("--close-every=7"))
    sec.test("check: the pipelined dropped-connection test's server dropped connections", None, F,
              depends_on=dropped_pipelined.id, ports_needed=0,
              check=CheckSpec(log_file=dropped_pipelined.server_log_file, pattern=r"Fault: closing the connection",
                              expected=1, at_least=True))
    # The server sends 40 bytes on each connection and closes: 12-byte write and 11-byte read replies
    # never fill that exactly, so every close cuts a reply short.  The client must drop the partial
    # reply and resend.  One request in flight leaves nothing unread at the server, so the partial
    # reply always arrives; eight in flight also reads every whole reply in front of it.
    for inflight_name, inflight_base in (("one request", mb_ops_base), ("eight requests", mb_inflight8)):
        cut = sec.test(f"operations resent after a reply is cut short, {inflight_name} in flight (Modbus)",
                  [exe("test_modbus_ops"), "--mode=pipelined", "--count=20", inflight_base + mb_redial], F,
                  server=mb_fault_server("--close-after-bytes=40"))
        sec.test(f"check: the cut-reply test's server cut replies short, {inflight_name} in flight", None, F,
                  depends_on=cut.id, ports_needed=0,
                  check=CheckSpec(log_file=cut.server_log_file, pattern=r"Fault: closing the connection after",
                                  expected=1, at_least=True))
    # A device that accepts every connection and drops it on the first request.  The client must
    # back off, not reconnect hundreds of times a second: the first 5 reconnects in a second wait
    # 100ms, then the waits double.  In the 5s the read waits that is about 11 connections.
    storm = sec.test("a device that drops every connection is not reconnected to in a storm (Modbus)",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=hr0",
               "--timeout=5000"], F, server=mb_fault_server("--close-every=1"), expect_failure=True)
    sec.test("check: the storm test's client backed off", None, F, depends_on=storm.id, ports_needed=0,
              check=CheckSpec(log_file=storm.server_log_file, pattern=r"Fault: closing the connection unanswered",
                              expected=5, at_most=20))
    # A device that is still starting up accepts connections and drops them: the client backs off
    # and connects once it is up.  3s of drops, read timeout 10s.
    startup = sec.test("a device that drops connections while it starts up is connected to once it is up (Modbus)",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&name=hr0",
               "--timeout=10000"], F, server=mb_fault_server("--startup-close-ms=3000"))
    sec.test("check: the starting-up device dropped connections, but was not stormed (Modbus)", None, F,
              depends_on=startup.id, ports_needed=0,
              check=CheckSpec(log_file=startup.server_log_file, pattern=r"Fault: closing the connection at once",
                              expected=1, at_most=20))
    # A request that arrives in pieces waits in the server's buffer until it is whole.
    sec.test("modbus_server request framing: requests split across reads",
              [exe("test_modbus_server_framing"), "{PORT}"], F, server=mb_fault_server())
    sec.test("transaction ID wraps past 65535 (Modbus)",
              [exe("test_modbus_ops"), "--mode=tid-wrap", "--count=16", f"{mb_ops_base}&max_requests_in_flight=16"], S,
              server=mb_fault_server("--reorder=true"))
    sec.test("writes split over two requests reach every holding register, 120-130 of 140 (Modbus, #686)",
              [exe("test_modbus_split_write"), "--type=hr", "--total=140", "--first=120", "--last=130", mb_ops_base], F,
              server=mb_fault_server("--holding-registers=140"))
    sec.test("writes split over two requests reach every coil, 1963-1973 of 2000 (Modbus, #686)",
              [exe("test_modbus_split_write"), "--type=co", "--total=2000", "--first=1963", "--last=1973", mb_ops_base], F,
              server=mb_fault_server("--coils=2000"))
    sec.test("auto-sync writes and reads split over two requests, 120-130 of 140 holding registers (Modbus)",
              [exe("test_modbus_split_write"), "--auto", "--type=hr", "--total=140", "--first=120", "--last=130", mb_ops_base], F,
              server=mb_fault_server("--holding-registers=140"))
    sec.test("auto-sync writes and reads split over two requests, 1963-1973 of 2000 coils (Modbus)",
              [exe("test_modbus_split_write"), "--auto", "--type=co", "--total=2000", "--first=1963", "--last=1973", mb_ops_base], F,
              server=mb_fault_server("--coils=2000"))
    # The held response lets a set land between the two requests of the split auto write; a later
    # request used to clear the dirty flag, so that set was never written.
    sec.test("a set between the requests of a split auto write reaches the server, 130 holding registers (Modbus)",
              [exe("test_modbus_split_write"), "--late-set", "--type=hr", "--total=140", "--last=130", mb_ops_base], F,
              server=mb_fault_server("--holding-registers=140", "--delay-ms=200"))
    sec.test("a set between the requests of a split auto write reaches the server, 1973 coils (Modbus)",
              [exe("test_modbus_split_write"), "--late-set", "--type=co", "--total=2000", "--last=1973", mb_ops_base], F,
              server=mb_fault_server("--coils=2000", "--delay-ms=200"))
    sec.test("data written during auto-sync reads reaches the server (Modbus)",
              [exe("test_modbus_ops"), "--mode=auto-dirty", mb_ops_base], F, server=mb_fault_server())
    sec.test("auto-sync read and write on one tag (Modbus)",
              [exe("test_auto_sync"),
               f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=hr40&auto_sync_read_ms=600&auto_sync_write_ms=20",
               "--run-ms=10000"], T)
    sec.test("restart the library after shutdown (Modbus)",
              [exe("test_shutdown_restart"), f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=hr2"], F)
    sec.test("holding register int16 array write and read back (Modbus)",
              [exe("tag_rw2"), "--type=sint16", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=4&name=hr100",
               "--write=1,-2,300,-4000", "--check"], F)
    sec.test("holding register uint16 extremes write and read back (Modbus)",
              [exe("tag_rw2"), "--type=uint16", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=2&name=hr110",
               "--write=65535,7", "--check"], F)
    sec.test("coil set and read back (Modbus)",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=co10",
               "--write=1", "--check"], F)
    sec.test("coil clear and read back (Modbus)",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=co11",
               "--write=0", "--check"], F)
    sec.test("input register read (Modbus)",
              [exe("tag_rw2"), "--type=uint16", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=4&name=ir5"], F)
    sec.test("discrete input read (Modbus)",
              [exe("tag_rw2"), "--type=bit", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=di5"], F)
    ir_write = sec.test("input register write is refused (Modbus)",
              [exe("tag_rw2"), "--type=uint16", f"--tag=protocol=modbus-tcp&gateway={mbgw}&path=0&elem_count=1&name=ir5",
               "--write=1"], F, expect_failure=True)
    sec.test("check: the input register write was refused as unsupported", None, F, depends_on=ir_write.id,
              ports_needed=0, check=CheckSpec(log_file=ir_write.log_file, pattern=r"PLCTAG_ERR_UNSUPPORTED",
                                              expected=1, at_least=True))
    reconnect_test = sec.test("for Modbus reconnect bug",
              [exe("test_modbus_multiple"), f"--gateway1={mbgw}", f"--gateway2={mbgw2}"], T)
    # Depends on the reconnect test's own log; a CheckSpec test always runs
    # after its whole phase's worker pool has drained, so this is guaranteed
    # to see the finished log without needing any cross-process signaling.
    sec.test("check for exactly 2 PLC creation entries in Modbus reconnect test log",
              None, T, depends_on=reconnect_test.id, ports_needed=0,
              check=CheckSpec(log_file=reconnect_test.log_file,
                               pattern=r"Creating new PLC connection\.", expected=2))

    # --- examples sections ---------------------------------------------------
    # The programs in src/examples, run as src/examples/README.txt shows them, so a change that
    # breaks one is caught.  get_identity is covered by the identity tests above.  data_dumper
    # runs until it is stopped, so it is not here.
    def example_server(*args: str) -> ServerSpec:
        return ServerSpec(exe_path=exe("ab_server"), args_template=["--debug", "--port={PORT}", *args], startup_wait_s=1)

    egw = "127.0.0.1:{PORT}"

    lgx = f"protocol=ab-eip&gateway={egw}&path=1,0&plc=ControlLogix"
    sec = m.section("examples_controllogix",
                    server=example_server("--plc=ControlLogix", "--path=1,0", "--tag=TestBigArray:DINT[10]",
                                          "--tag=TestBOOL:BOOL[1]", "--tag=TestBOOLArray:BOOL[64]",
                                          "--tag=TestSTRINGArray:STRING[4]"))
    sec.test("example simple, ControlLogix", [exe("simple"), f"--tag={lgx}&elem_count=10&name=TestBigArray"], F)
    sec.test("example bits, ControlLogix bit tag", [exe("bits"), f"--tag={lgx}&name=TestBigArray[3].17"], F)
    sec.test("example bits, ControlLogix BOOL", [exe("bits"), f"--tag={lgx}&name=TestBOOL"], F)
    sec.test("example bits, ControlLogix BOOL in an array", [exe("bits"), f"--tag={lgx}&name=TestBOOLArray[1].5"], F)
    sec.test("example strings, ControlLogix", [exe("strings"), f"--tag={lgx}&elem_count=4&name=TestSTRINGArray", "--write"], F)
    sec.test("example async, ControlLogix", [exe("async"), f"--tag={lgx}&name=TestBigArray[%d]"], F)
    sec.test("example multithread, ControlLogix",
             [exe("multithread"), f"--tag={lgx}&name=TestBigArray[0]", "--seconds=2"], F)
    sec.test("example shared_tag, ControlLogix", [exe("shared_tag"), f"--tag={lgx}&name=TestBigArray[0]"], T)

    for label, plc, path in [("Micro800", "Micro800", ""), ("Omron", "omron-njnx", "&path=18,127.0.0.1")]:
        tag = f"protocol=ab-eip&gateway={egw}{path}&plc={plc}"
        sec = m.section(f"examples_{label.lower()}",
                        server=example_server(f"--plc={label}", "--tag=TestBigArray:DINT[10]", "--tag=TestSTRINGArray:STRING[4]"))
        sec.test(f"example simple, {label}", [exe("simple"), f"--tag={tag}&elem_count=10&name=TestBigArray[0]"], F)
        sec.test(f"example bits, {label}", [exe("bits"), f"--tag={tag}&name=TestBigArray[3].17"], F)
        strings = "elem_count=4&name=TestSTRINGArray" if label == "Micro800" else "name=TestSTRINGArray[1]"
        sec.test(f"example strings, {label}",
                 [exe("strings"), f"--tag={tag}&allow_field_resize=1&{strings}", "--write"], F)
        sec.test(f"example async, {label}", [exe("async"), f"--tag={tag}&name=TestBigArray[%d]"], F)

    for label, plc in [("PLC/5", "plc5"), ("SLC500", "slc500"), ("Micrologix", "micrologix")]:
        tag = f"protocol=ab-eip&gateway={egw}&plc={plc}"
        sec = m.section(f"examples_{plc}",
                        server=example_server(f"--plc={label}", "--tag=N7[10]", "--tag=B3[10]", "--tag=ST18[300]"))
        sec.test(f"example simple, {label}", [exe("simple"), f"--tag={tag}&elem_count=10&name=N7:0"], F)
        sec.test(f"example bits, {label}", [exe("bits"), f"--tag={tag}&name=B3:0/4"], F)
        # Six strings are 504 bytes, more than one PCCC reply holds, so the library reads and
        # writes them in several requests, each at the element where the last one stopped.
        sec.test(f"example strings, {label}", [exe("strings"), f"--tag={tag}&elem_count=6&name=ST18:0", "--write"], F)
        # The same across element 255, where the element number in the address grows from one
        # byte to three.
        sec.test(f"example strings past element 254, {label}",
                 [exe("strings"), f"--tag={tag}&elem_count=6&name=ST18:252", "--write"], F)
        sec.test(f"example async, {label}", [exe("async"), f"--tag={tag}&name=N7:%d"], F)
        sec.test(f"example multithread, {label}", [exe("multithread"), f"--tag={tag}&name=N7:1", "--seconds=2"], F)

    tag = f"protocol=ab-eip&gateway={egw}&path=1,0&plc=lgx-pccc"
    sec = m.section("examples_lgx_pccc", server=example_server("--plc=LgxPccc", "--path=1,0", "--tag=N7[10]", "--tag=B3[10]",
                                                                 "--tag=ST18[6]"))
    sec.test("example simple, PCCC-mapped Logix", [exe("simple"), f"--tag={tag}&elem_count=10&name=N7:0"], F)
    sec.test("example bits, PCCC-mapped Logix", [exe("bits"), f"--tag={tag}&name=B3:0/4"], F)
    # PCCC-mapped Logix does not split a tag across requests yet, so a tag too large for one
    # fails the create with TOO_LARGE.  It used to create and then report every read BUSY.
    too_large = sec.test("PCCC-mapped Logix tag too large for one request fails the create",
                         [exe("tag_rw2"), "--type=string", f"--tag={tag}&elem_count=6&name=ST18:0"], F, expect_failure=True)
    sec.test("check: PCCC-mapped Logix too-large create reports TOO_LARGE", None, F, depends_on=too_large.id, ports_needed=0,
             check=CheckSpec(log_file=too_large.log_file, pattern=r"PLCTAG_ERR_TOO_LARGE", expected=1, at_least=True))

    tag = f"protocol=modbus-tcp&gateway={egw}&path=1"
    sec = m.section("examples_modbus",
                    server=ServerSpec(exe_path=exe("modbus_server"), args_template=["--listen=127.0.0.1:{PORT}"],
                                      startup_wait_s=1))
    sec.test("example simple, Modbus", [exe("simple"), f"--tag={tag}&elem_count=10&name=hr0"], F)
    sec.test("example bits, Modbus coil", [exe("bits"), f"--tag={tag}&name=co5"], F)
    sec.test("example async, Modbus", [exe("async"), f"--tag={tag}&name=hr%d"], F)
    sec.test("example multithread, Modbus", [exe("multithread"), f"--tag={tag}&name=hr1", "--seconds=2"], F)

    return m


# ---------------------------------------------------------------------------
# Execution
# ---------------------------------------------------------------------------

# Set via ProcessPoolExecutor's initializer in each worker process.
_port_counter = None
_port_lock = None
_stress_sema = None
_default_port_sema = None
# Prefixed to every client command line (see --client-wrapper). Servers are
# deliberately left unwrapped: they are spawned separately below, and under a
# tool like Valgrind an instrumented server would slow the whole suite down a
# second time for no extra coverage of the library under test.
_client_wrapper: list[str] = []
# Multiplies the per-test kill budgets (see --timeout-scale).
_timeout_scale = 1.0
# Seed passed to every ab_server and modbus_server (see --random-fill); 0 is off.
_random_fill = 0


def _worker_init(port_counter, port_lock, stress_sema, default_port_sema,
                 client_wrapper, timeout_scale, random_fill) -> None:
    global _port_counter, _port_lock, _stress_sema, _default_port_sema
    global _client_wrapper, _timeout_scale, _random_fill
    _port_counter = port_counter
    _port_lock = port_lock
    _stress_sema = stress_sema
    _default_port_sema = default_port_sema
    _client_wrapper = client_wrapper
    _timeout_scale = timeout_scale
    _random_fill = random_fill
    raise_fd_limit(1024)


def _port_is_free(port: int) -> bool:
    # Best-effort only: something else can still grab the port between this
    # check and the server's own bind() moments later. It closes the much
    # more common hole where the counter hands out a port some unrelated,
    # already-running process on the host happens to occupy (see: a stray
    # dev binary from a different project squatting on a low port number).
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind(("127.0.0.1", port))
            return True
        except OSError:
            return False


def _wait_for_server_ready(port: int, proc: subprocess.Popen, timeout_s: float) -> bool:
    """Poll until something is actually listening on `port`, instead of a
    fixed sleep. A fixed sleep only reflects the *typical* time a server
    takes to bind and listen; on a slow/contended CI runner (e.g. observed on
    Windows ARM64 under 4-way parallel load) that can take longer than the
    sleep, and the client then fails with a spurious connect/read timeout
    even though the server would have come up fine given a bit more time.
    Returns False if the server process exits first or the timeout expires."""
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return False
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.settimeout(0.2)
            try:
                s.connect(("127.0.0.1", port))
                return True
            except OSError:
                pass
        time.sleep(0.1)
    return False


def _alloc_ports(n: int) -> list[int]:
    if n == 0:
        return []
    ports = []
    # Hold the lock for the whole probe-and-claim sequence so two workers
    # can't both pick the same still-free-looking port at once.
    with _port_lock:
        while len(ports) < n:
            candidate = _port_counter.value
            _port_counter.value += 1
            if _port_is_free(candidate):
                ports.append(candidate)
    return ports


def _fill(template: list[str], ports: list[int]) -> list[str]:
    out = []
    for arg in template:
        if ports:
            arg = arg.replace("{PORT}", str(ports[0]))
            if len(ports) > 1:
                arg = arg.replace("{PORT2}", str(ports[1]))
        out.append(arg)
    return out


def run_test_in_worker(test: Test) -> Result:
    """Runs entirely inside a worker process: allocate this test's own
    port(s), bring its server up if it needs one, run the client, tear the
    server back down. One test occupies this worker until all of that is
    done."""
    start = time.monotonic()
    stress_held = False
    default_port_held = False
    server_proc = None
    try:
        ports = _alloc_ports(test.ports_needed)

        if test.exclusive_default_port:
            _default_port_sema.acquire()
            default_port_held = True

        if test.group == Group.STRESS:
            _stress_sema.acquire()
            stress_held = True

        # A server that vanishes mid-test with no shutdown log and no signal
        # handler firing (observed on Windows -- see test 36 investigation)
        # looks identical to a real client-side protocol failure. One retry
        # with a freshly spawned server tells the two apart cheaply, since a
        # real bug reproduces and an external one-off process kill doesn't.
        for attempt in range(2):
            if test.server is not None:
                server_cmd = [test.server.exe_path] + _fill(test.server.args_template, ports)
                if _random_fill and Path(test.server.exe_path).stem in ("ab_server", "modbus_server"):
                    server_cmd.append(f"--random-fill={_random_fill}")
                server_proc = spawn(server_cmd, Path(test.server_log_file))
                ready_port = ports[0] if ports else DEFAULT_LIB_PORT
                # Generous upper bound (not just startup_wait_s) so a slow/contended CI
                # runner gets real headroom instead of a spurious timeout; a healthy
                # server still returns almost immediately once it's actually listening.
                ready_timeout = max(test.server.startup_wait_s * 10, 15.0)
                if not _wait_for_server_ready(ready_port, server_proc, ready_timeout):
                    detail = "server exited during startup" if server_proc.poll() is not None else "server did not start listening in time"
                    stop_process(server_proc)
                    server_proc = None
                    if attempt == 1:
                        end = time.monotonic()
                        return Result(test=test, ok=False, detail=detail + " (retried once)", start=start, end=end)
                    # An exclusive_default_port server binds a literal port inside Linux's
                    # ephemeral range, so an unrelated client's source port can be sitting on
                    # it (see ALLOC_PORT_BASE). That clears in seconds -- wait and retry.
                    time.sleep(2.0)
                    continue

            cmd = _client_wrapper + _fill(test.cmd_template, ports)
            base_timeout = STRESS_TEST_TIMEOUT_S if test.group == Group.STRESS else DEFAULT_TEST_TIMEOUT_S
            timeout_s = base_timeout * _timeout_scale
            try:
                # in its log directory: a test that starts its own server leaves the logs there.
                with open(test.log_file, "w") as log:
                    proc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=timeout_s,
                                          cwd=Path(test.log_file).parent)
                ok = (proc.returncode == 0) != test.expect_failure
                detail = ""
            except subprocess.TimeoutExpired:
                ok = False
                detail = f"client exceeded {timeout_s}s budget, killed"

            server_vanished = test.server is not None and server_proc.poll() is not None
            stop_process(server_proc)
            server_proc = None
            if ok or not server_vanished or attempt == 1:
                if not ok and server_vanished:
                    detail = "server vanished mid-test (retried once, still failed)"
                break
    except Exception as e:
        # A crash here (e.g. a transient spawn failure under heavy load) must
        # not take down every other in-flight/pending test -- record it as
        # this one test's failure and let the rest of the run continue.
        ok = False
        detail = f"{type(e).__name__}: {e}"
    finally:
        stop_process(server_proc)
        if stress_held:
            _stress_sema.release()
        if default_port_held:
            _default_port_sema.release()
    end = time.monotonic()
    return Result(test=test, ok=ok, detail=detail, start=start, end=end)


def _print_result(r: Result) -> None:
    status = "OK" if r.ok else "FAILURE"
    suffix = f" ({r.detail})" if r.detail else ""
    print(f"  [{r.test.section}] test {r.test.id} ({r.test.group.value}): {r.test.name}... "
          f"{status} ({r.elapsed:.0f}s){suffix}")


def run_phase(pool: ProcessPoolExecutor, tests: list[Test]) -> tuple[list[Result], float]:
    if not tests:
        return [], 0.0
    phase_start = time.monotonic()
    results: list[Result] = []

    pool_tests = [t for t in tests if t.cmd_template is not None]
    check_tests = [t for t in tests if t.cmd_template is None]

    futs = {pool.submit(run_test_in_worker, t): t for t in pool_tests}
    for fut in as_completed(futs):
        r = fut.result()
        _print_result(r)
        results.append(r)

    # Check-only tests need no worker/subprocess: just grep a log file that's
    # now guaranteed complete, since every pool test in this phase has
    # finished above.
    for t in check_tests:
        cstart = time.monotonic()
        ok, detail = run_check(t.check)
        cend = time.monotonic()
        r = Result(test=t, ok=ok, detail=detail, start=cstart, end=cend)
        _print_result(r)
        results.append(r)

    phase_end = time.monotonic()
    return results, phase_end - phase_start


def main() -> int:
    global TEST_DIR, LOG_DIR

    # CI captures stdout through a pipe, not a TTY, so Python block-buffers
    # by default -- output can sit unflushed for a long time, making a script
    # that's actually running fine look hung in the CI log viewer. Force line
    # buffering so every print() below is visible immediately.
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except AttributeError:
        pass

    parser = argparse.ArgumentParser()
    parser.add_argument("test_dir")
    parser.add_argument("log_dir", nargs="?", default=".")
    parser.add_argument("--max-workers", type=int, default=os.cpu_count() or 4,
                         help="worker processes for the functional+stress phase (one per CPU by default)")
    parser.add_argument("--timing-workers", type=int, default=max(2, (os.cpu_count() or 4) // 2),
                         help="worker processes for the timing phase")
    parser.add_argument("--max-stress", type=int, default=1,
                         help="max STRESS-group tests allowed to run at once, regardless of worker count "
                              "(each one already opens up to 200 of its own connections/threads)")
    parser.add_argument("--client-wrapper", default="",
                         help="command prefixed to every client invocation, e.g. "
                              "\"valgrind --tool=memcheck --error-exitcode=1\". Servers are not wrapped.")
    parser.add_argument("--timeout-scale", type=float, default=1.0,
                         help="multiplier for the per-test kill budgets; raise it when --client-wrapper "
                              "slows the client down (Valgrind costs roughly 20-50x)")
    parser.add_argument("--random-fill", type=int, default=0,
                         help="start every ab_server and modbus_server with its tags and registers filled "
                              "from this seed instead of zeros, to find tests that expect zeros.  Tests that "
                              "start their own server are not covered.")
    parser.add_argument("--skip-groups", default="",
                         help="comma-separated groups to skip entirely (functional, stress, timing). "
                              "TIMING tests assert on wall-clock behaviour and STRESS tests spawn hundreds "
                              "of threads, so both give false failures under a heavy --client-wrapper.")
    args = parser.parse_args()

    client_wrapper = shlex.split(args.client_wrapper)

    try:
        skip_groups = {Group(g.strip()) for g in args.skip_groups.split(",") if g.strip()}
    except ValueError as e:
        print(f"--skip-groups: {e}")
        return 1

    # absolute, because each test client runs in its log directory.
    TEST_DIR = Path(args.test_dir).resolve()
    LOG_DIR = Path(args.log_dir)
    LOG_DIR.mkdir(parents=True, exist_ok=True)

    if not TEST_DIR.is_dir():
        print(f"{TEST_DIR} is not a valid path for test executables!")
        return 1

    print("Settings:")
    print(f"  CPUs detected: {os.cpu_count()}")
    print(f"  test_dir: {TEST_DIR}")
    print(f"  log_dir: {LOG_DIR}")
    print(f"  max-workers (functional+stress phase): {args.max_workers}")
    print(f"  timing-workers (timing phase): {args.timing_workers}")
    print(f"  max-stress (concurrent STRESS-group tests): {args.max_stress}")
    if client_wrapper:
        print(f"  client-wrapper: {' '.join(client_wrapper)}")
    if args.timeout_scale != 1.0:
        print(f"  timeout-scale: {args.timeout_scale}")
    if skip_groups:
        print(f"  skip-groups: {', '.join(sorted(g.value for g in skip_groups))}")
    print()

    print("Checking for required executables...")
    check_executables_present()
    print("Raising file descriptor limit...")
    raise_fd_limit(1024)
    print("Killing any stray ab_server/modbus_server processes from a previous run...")
    kill_stray_servers()
    print("Done with startup checks.")

    script_start = time.monotonic()
    manifest = build_manifest()
    all_tests = manifest.tests
    print(f"Built manifest: {len(all_tests)} tests.")

    ctx = get_context("spawn")
    # ALLOC_PORT_BASE sits below the ephemeral range and below DEFAULT_LIB_PORT,
    # so the allocator can never hand out that reserved port either.
    port_counter = ctx.Value("i", ALLOC_PORT_BASE)
    port_lock = ctx.Lock()
    stress_sema = ctx.BoundedSemaphore(args.max_stress)
    default_port_sema = ctx.BoundedSemaphore(1)

    all_results: list[Result] = []
    phase_times: list[tuple[str, float]] = []

    for phase_groups in PHASES:
        phase_groups = phase_groups - skip_groups
        if not phase_groups:
            continue
        phase_tests = [t for t in all_tests if t.group in phase_groups]
        if phase_groups == {Group.TIMING}:
            workers = args.timing_workers
        elif phase_groups == {Group.STRESS}:
            workers = args.max_stress
        else:
            workers = args.max_workers
        names = "+".join(g.value for g in phase_groups)
        print(f"Starting phase '{names}': {len(phase_tests)} tests, {workers} workers...")
        with ProcessPoolExecutor(max_workers=workers, mp_context=ctx, initializer=_worker_init,
                                  initargs=(port_counter, port_lock, stress_sema, default_port_sema,
                                            client_wrapper, args.timeout_scale, args.random_fill)) as pool:
            results, elapsed = run_phase(pool, phase_tests)
        all_results.extend(results)
        # Record the name alongside the time: with --skip-groups, phases can be
        # dropped, so zipping the timings back against PHASES would mislabel them.
        phase_times.append((names, elapsed))
        print(f"Phase '{names}' done in {elapsed:.0f}s.")

    kill_stray_servers()

    total = time.monotonic() - script_start

    all_results.sort(key=lambda r: r.test.id)
    failures = sum(1 for r in all_results if not r.ok)

    print("\nSection timing (span from first test start to last test end in that section):")
    for name in manifest.section_names:
        section_results = [r for r in all_results if r.test.section == name]
        if not section_results:
            continue
        span = max(r.end for r in section_results) - min(r.start for r in section_results)
        print(f"  {name}: {span:.0f}s")

    print("\nPhase timing:")
    for names, elapsed in phase_times:
        print(f"  {names}: {elapsed:.0f}s")

    print("\nResults:")
    print(f" - {len(all_results)} tests.")
    print(f" - {len(all_results) - failures} successes.")
    print(f" - {failures} failures.")
    print(f" - Total time: {total:.0f}s")

    if failures:
        print("\nFailed tests:")
        for r in all_results:
            if not r.ok:
                print(f"  test {r.test.id}: {r.test.name} (log: {r.test.log_file})")

    return failures


if __name__ == "__main__":
    sys.exit(main())
