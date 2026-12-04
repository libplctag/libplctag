# TODO

Work worth doing.  Each entry has the date it was added.  When a fix is in, its entry moves to
`ephemeral_docs/completed_fixes.md` with the date it was completed.

## CIP tags refuse `elem_count` above 65535

**Added:** 2026-12-01

**Where:** `protocols/ab/ab_common.c` `finish_tag_create()`, the `!sized` branch:
`elem_count > UINT16_MAX` fails the create with `PLCTAG_ERR_TOO_LARGE`.  The request
builders also put the count in 16 bits: `eip_cip.c:469` (read) and `eip_cip.c:757`
(write) cast `tag->elem_count` to `uint16_t`.

**Why it is wrong:** Logix arrays, multi-dimensional ones especially, can hold more than
65535 elements, and a tag can legitimately ask for all of them.  The CIP Read/Write Tag
service count field is a UINT, so a larger count has to be split across requests rather
than refused.

**Indexes:** `cip.c` encodes an index above 0xFFFF as a 32-bit segment (0x2A) and accepts
up to INT32_MAX, so the encoder looks right, but nothing tests an index above 65535 end to
end.  Check that when fixing the count.

**Also:** the check runs for every unsized AB tag, including generic `@identity`, from the
shared finisher; it belongs in the CIP path, not there.

## PCCC tag too large to read leaves every read `PLCTAG_ERR_BUSY`

**Added:** 2026-12-04

**Seen:** `strings` from `src/examples` against `ab_server --plc=PLC/5 --tag=ST18[4]` with
`plc=plc5&elem_count=4&name=ST18:0` (4 × 84 = 336 bytes; `elem_count=3` too).  The same on
`slc500`, `micrologix` and `lgx-pccc`.  `elem_count=2` works.  With `debug=4`:

    pccc_tag_read_start:1530 Tag size (336 bytes) exceeds available response data space (223 bytes). PCCC does not support fragmentation.
    pccc_tag_read_start:1663 Failed to generate new read request rc=PLCTAG_ERR_TOO_LARGE
    plc_tag_read:2184 An operation is already in flight!

The first two lines come from tag(0), during the create.  The create still returns a handle,
and every `plc_tag_read()` on it returns `PLCTAG_ERR_BUSY`.  `tag_rw2 --type=text` on the
same tag reports "Error creating tag Unknown error."

**Expected:** the create, or the first read, fails with `PLCTAG_ERR_TOO_LARGE`, and nothing
stays in flight.

**Where to look:** `protocols/ab/pccc.c` `pccc_tag_read_start()` clears
`tag->read_in_progress` on the failure (:1664), but the generic `tag->read_in_flight` that
`lib.c` `plc_tag_read()` checks (:2183) seems to stay set from the create's read.  Also why
`tag_rw2` gets a create error the library cannot decode.  The size check itself is right:
PCCC cannot split a reply.

## Modbus `connection_group_id` has no test

**Added:** 2026-12-01

Raised as "connection_group_id should work for Modbus".  Reading the code, it is honoured:
`modbus.c` `find_or_create_plc()` reads it (:671), matches on it (:689) and stores it on a
new PLC (:741).  But no test proves it: `test_connection_group` is ControlLogix-only and is
not in the simulator runner, and no Modbus entry in `run_simulator_tests_parallel.py`
passes `connection_group_id`.  Add a Modbus check that two groups open two connections and
one group shares one.

Related: `lib.c` `plc_tag_generic_init_tag()` range-checks `connection_group_id` (0-32767)
for every tag; system tags have no connection and ignore it.

## Modbus `request_timeouts` is always 0, and has no test

**Added:** 2026-12-01

`@connection` statistics must work on Modbus as on AB.  All of them are wired and tested
except `request_timeouts`:

- **Never counted:** `modbus.c` never calls `conn_stats_request_timeout()`; the only caller
  is AB `session.c:3066`.  Modbus has no per-request deadline -- an unanswered request
  keeps its transaction slot until the caller's timeout aborts the tag or the connection
  drops (`modbus.c:1040` frees every slot on close) -- so there is no place that knows a
  request timed out.  Decide what a Modbus request timeout is (its own deadline, or count
  the abort of an in-flight request) before wiring the counter.
- **No test:** the simulator suite runs `test_conn_stats` on Modbus in basic, in-flight,
  errors, idle and dead modes (`run_simulator_tests_parallel.py:2047-2060`) but not
  `--mode=timeout` (AB runs it at :945).  `modbus_server` has no fault that leaves a
  request unanswered (its faults are `--delay-ms`, `--close-every`, `--startup-close-ms`,
  `--close-after-bytes`, `--reorder`, `--max-in-flight`); it needs one like
  `ab_server --no_reply=<n>`.

## Checks above the layer that needs them

**Added:** 2026-12-01

Rule: a check belongs in the layer that needs it, not farther up.  `lib.c` holds no
protocol-specific code.

- `lib/lib.c:44-45` includes `protocols/ab/ab.h` and `protocols/mb/modbus.h` and uses
  nothing from either (only comments name `ab_init`/`mb_init`).  Remove them.
- `protocols/ab/ab_common.c` `set_data_format()` (called from `finish_tag_create()`)
  reads `data_format` by testing `elem_type` in the shared finisher.  Reading raw/json
  belongs in the four setup functions (`special_tags.c`, `special_udt.c`, both in
  `omron_listing.c`) through one `special_common.c` helper.  The finisher still has to
  refuse `data_format` on a tag that did not take it, since unknown attributes are
  otherwise ignored.
- `ab_common.c` `finish_tag_create()` :637: `|| tag->elem_type == AB_TYPE_TAG_UDT` decides
  the `@udt` create read in the shared finisher.  `special_udt.c` should own it through
  `first_read`, but `cip_plc_tag_create()` sets `first_read = 1` after the special setup,
  overwriting whatever it chose.
- `ab_common.c` `cip_tag_data_type()` :748-755: three Omron branches in the shared CIP
  path, including the refusal of an Omron program listing.  Pass the name to
  `omron_setup_listing_tag()` and let `omron_listing.c` refuse it.
- `ab_common.c` `check_tag_name()` :1504-1590 switches on PLC type to parse names.  PCCC
  addresses are parsed twice (`pccc_plc_tag_create()` for the size, then here to encode);
  the encoding belongs in `pccc_plc_tag_create()` and the CIP case in
  `cip_plc_tag_create()`.  The `AB_PLC_GENERIC` case is dead: generic takes only
  `@identity`, which is a special tag and never reaches this function.
- `ab_common.c` `cip_plc_tag_create()` :532-538: the byte-order switch on PLC type is
  family data; it could be a field in `cip_plc_type_t` like `needs_path`.  Low priority.

The `elem_count > UINT16_MAX` check in `finish_tag_create()` is covered by the
`elem_count` entry above.

## CIP fairness tests fail under stress-phase load

**Added:** 2026-12-02

Fairness tests 82 (ControlLogix) and 313 (Omron) fail in 2 of 3 full simulator runs.  Run
alone they pass, every tag 50/50.  The criterion is each tag within `FAIRNESS_SLACK` = 2 of
the median (`src/tests/utils/stats.c`).  Modbus passes: its tags do not use the tickler.

**Why:** the `lib.c` tickler (`tag_tickler_func`) walked the active tags in hashtable order
on every pass.  The AB session is stop-and-wait and takes a batch as soon as the first
request is queued (`session.c`).  Under CPU starvation (`test_fairness` sets
`PLCTAG_DEBUG_DETAIL`, about 310 MB of log in 10 s, alongside 16 concurrent stress tests) a
round trip spans several passes.  The tags walked first finish in fewer passes (4.71 vs
5.13) and get more reads.

**Tried, still in the tree:** the walk starts at a random index each pass
(`lib.c:747`, `random_u64(num_active_tags)`).  2 of 3 stress runs still failed, with the
bias now in blocks of tags rather than in hashtable order.

**Not done, by decision:** oldest-first ordering, i.e. tickle the due tags in
order of when their last read started.  Decide whether to try it or to take the random
start out.

**Reproduce:** `run_simulator_tests_parallel.py ... --max-stress=200
--skip-groups=functional,timing` runs the stress phase alone in about 16 s.

## Non-ASCII characters in source files

**Added:** 2026-12-03

Source and build files are ASCII-only.  These tracked files have non-ASCII characters, most likely typographic
dashes or quotes in comments:

- `src/libplctag/lib/init.c`
- `src/libplctag/lib/tag.h`
- `src/libplctag/protocols/ab/defs.h`
- `src/libplctag/protocols/mb/modbus.c`
- `src/poc/modbus_server/modbus_server.c`
- `src/tests/test_connection_stress/test_connection_stress.c`
- `src/tests/test_connection_tag_late_join/test_connection_tag_late_join.c`
- `src/tests/test_connection_tag/test_connection_tag.c`
- `src/tests/test_create_from_tag/test_create_from_tag.c`
- `src/tests/test_omron_destroy/test_omron_destroy.c`

Find them with `perl -ne 'print "$ARGV:$.: $_" if /[^\x00-\x7F]/; close ARGV if eof' <files>`.

## Converge the separate implementations of one fact

**Added:** 2026-12-03

Every decision, table and format has one implementation.  Some still have more than one: `ab_server` implements
CIP and PCCC on its own, and keeps its own copy of `random_u64()`.  Converge them.

## Internal status returns are not `plctag_error_code_t`

**Added:** 2026-12-03

Inside the library, a function that returns a status returns `plctag_error_code_t`.  Public API functions and publicly
visible definitions, such as callback function types, keep `int32_t`.  No function does this yet: about 726 function
definitions in `src/libplctag`, `src/utils` and `src/platform` return `int` or `int32_t`, and none return
`plctag_error_code_t`.  Not every one of them returns a status; some return a count, a size or a value, and those stay
as they are.  Convert the status returns module by module, each one with its declarations in the module's header.

## Bare `int`, `short`, `long` and `unsigned` still in internal code

**Added:** 2026-12-03

Use only explicitly sized integers, `size_t` for indexes, `bool` for flags and enum type names for enums.  About 1860
lines in `src/libplctag` (1466), `src/platform` (285) and `src/utils` (111) still use `int`, `short`, `long` or
`unsigned` (found with `grep -rE "\b(int|short|long|unsigned)\b"`, comments excluded).  Search for them and fix each
one.

Some uses cannot change:

- POSIX, Windows and C library APIs that take or return `int`: `socket()`, `close()`, `select()`, `poll()`,
  `setsockopt()`, `errno`, `snprintf()` and the like.  Keep `int` at the call, and convert to a sized type next to it.
- The public API in `src/libplctag/lib/libplctag.h`, whose `int` parameters and returns are part of the ABI.

Status returns are covered by "Internal status returns are not `plctag_error_code_t`" above; do the two together where
they touch the same function.
