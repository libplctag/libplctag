# TODO

Work worth doing.  Each entry has the date it was added.  When a fix is in, its entry moves to
`ephemeral_docs/completed_fixes.md` with the date it was completed.

## Connect never tries a gateway's second address

**Added:** 2026-12-08

**Where:** `socket_connect_tcp_start()` in `platform/posix/platform.c:630` and
`platform/windows/platform.c:623`.  The lookup keeps up to `MAX_IPS` (8) IPv4 addresses, and the loop
ending at posix `:798` / windows `:782` moves to the next only when `connect()` fails at once.

**Why:** the socket is non-blocking, so the first `connect()` returns `EINPROGRESS` (Windows:
`WSAEWOULDBLOCK`) and the loop ends.  A later refusal or timeout fails the whole attempt; the retry
resolves again and starts from the first address.  A hostname whose first address is dead never
connects, even when another of its addresses would.

**Wanted:** keep the resolved addresses and the index on the connection.  A failed connect (refused,
timed out, dropped before the session opens) moves to the next address; the list wraps with the
reconnect backoff.  Needs a test: a hostname resolving to a dead address first and a live one second.

## `@identity` has no JSON format

**Added:** 2026-12-07

**Where:** `protocols/ab/ab_common.c` `set_data_format()`: only `@tags` and `@udt/N` take
`data_format`, so `@identity&data_format=json` fails the create with `PLCTAG_ERR_UNSUPPORTED`.
Wiki `Special-Tags.md` has no `@identity` section and its `data_format=json` section lists only
`@tags` and `@udt/nnn`.

**Wanted:** a JSON schema for `@identity` (`"format":"libplctag.identity"`, `"version":1`, with the
Identity object's fields: vendor ID, device type, product code, revision, status, serial number,
product name), `data_format=json` allowed on `@identity`, and an `@identity` section in the wiki
covering both the raw layout and the JSON.

## Fairness test counts reads too loosely

**Added:** 2026-12-06

**Where:** `src/tests/test_fairness/test_fairness.c` and `FAIRNESS_SLACK` in
`src/tests/utils/stats.c`.  The six fairness tests (ControlLogix, the two ControlLogix
tags larger than one packet, Omron, PLC/5, Modbus) are out of
`run_simulator_tests_parallel.py` until this is done.

**Why:** the test counts completed reads per tag in a 10 s window and fails a tag more than
1 (3 under sanitizers) from the median.  Anything outside the library moves those counts: a
process stall of 100-300 ms on a loaded CI runner makes some tags skip a period, and a read
that starts before the window and ends inside it is counted.  The failures look like an
unfair library but are not.

**Wanted:** a measure that external stalls do not bias by tag, e.g. per-tag gaps between
read starts compared with the period, or counts only of reads that both start and end
inside the window.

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

## Omron STRING layout on the wire is unchecked

**Added:** 2026-12-04

**Question:** how an Omron NJ/NX sends and takes a STRING, single and in an array, for reads
and writes.  There is no Omron in the lab, so this needs a user with an NJ/NX to run
`strings` from `src/examples` (with and without `--write`) and `tag_rw2 --type=string` with
`debug=5`, on one STRING and on a STRING array, and send the logs with the packet dumps.

**What we think:** a single STRING comes back whole: a 2-byte count, then every byte of the
variable's declared size, nul padded.  The declared size is per variable, not always 82.  The
2-byte count looks like the number of bytes in the segment, not the length of the string; the
string ends at the first nul.  Every element of a string array has the same declared size
(`ARRAY[0..9] OF STRING[20]`), so an array has a fixed stride.  How a whole array goes over
the wire in one request is still unknown; packed, nul-terminated strings are possible but
nothing supports that now.

**aphyt** (`~/Projects/aphytcomm`), which was written against real NJ/NX PLCs:

- Single string: it asks for the variable's size, reads that many bytes in Simple Data Segment
  pieces, strips a 2-byte count from each reply and cuts the value at the first nul
  (`n_series.py`, `cip_datatypes.py:311`).
- Array metadata: one Get Attribute All on the array variable gives the size of one element
  (first 4 bytes), the element type (`0xD0` for STRING), the number of dimensions and the
  element count of each.  aphyt makes one `CIPString` of that size and uses it for every
  element (`n_series.py:597`).
- Writing an element: it gets the size with Get Attribute All on `name[i]`, or from the array's
  shared `CIPString` if the PLC refuses that.  It pads the value with nuls to that size and
  writes it at offset 0 in Simple Data Segment chunks of at most 400 bytes.  Each chunk starts
  with a 2-byte count equal to the chunk's length, not the string's (`n_series.py:922`).
- It never reads or writes an array whole: it goes element by element (`n_series.py:787`,
  `:820`).

**The library:** `omron_tag_byte_order` (`protocols/ab/eip_cip.c:209`) treats every Omron
string as packed: a 2-byte count that is the string's length, the characters, a nul, no
padding, capacity 0.  If aphyt is right, three things are wrong: the count word is a byte
count, not the string length; every string has the declared size as its capacity, so an
array has a fixed stride; and a write must send the full declared size.  Reading a single
string probably still gets string 0 right, but the capacity comes back as the current
length.  The write is the risk: if the library sends only the new length and a nul and the
PLC expects the declared size, the write may fail or leave old bytes behind.

**The byte order attributes cannot describe this as the library does it now.**

- The 2-byte count in aphyt is framing, not part of the string: aphyt strips one from every
  Simple Data Segment reply chunk, even a chunk that starts in the middle of a string, and adds
  one, the chunk's length, to every chunk it writes.  It belongs to the segment service, like
  the type code.  With it stripped by the protocol code, each string is fixed size, nul
  terminated and uncounted, which the existing attributes do describe: `str_is_counted=0`,
  `str_is_zero_terminated=1`, `str_is_fixed_length=1`, `str_total_length=N`.  N is declared
  per variable, so it has no default; it has to come from the PLC (reply size / `elem_count`,
  or Get Attribute All as aphyt does).
- The library reads Omron strings with a plain Read Tag: `uses_segments()`
  (`protocols/ab/eip_cip.c:1244`) turns segments off for string types.  aphyt always uses
  segments for strings.  `omron_tag_byte_order` and ab_server's `VSTRING` assume a plain read
  returns packed strings, each a length and a nul.  If that is so and a write needs the full
  declared size, the tag buffer needs one layout after a read and another for a write.  The
  byte order attributes describe one layout for both, so that cannot be said.  A packed layout
  also cannot carry the capacity.

**Proposed direction:** read and write Omron strings through Simple Data Segments, as aphyt
does; that is the only path with evidence from real hardware.  Strip each segment's count in
the protocol code, and take N from the PLC.  Every Omron string array then has a fixed stride
and the existing attributes are enough, with no new ones.  This still needs the hardware
check: what a plain read of a string or string array returns, and whether a segment read of a
whole string array works.  The Omron half of the `eip_cip.c` dialect split (next entry) is
the place for it.

**ab_server:** `STRING` on Omron is a fixed 84-byte CIP STRING; `VSTRING` is the packed form.
Once the hardware answers, make the library's Omron string layout and ab_server's `STRING`
and `VSTRING` match it, and add `strings` for Omron to `src/examples/README.txt` and the
simulator examples tests.

## Split `eip_cip.c` into common tag read/write and AB and Omron dialects

**Added:** 2026-12-04

`protocols/ab/eip_cip.c` holds the CIP tag read and write logic for every PLC type and picks
the dialect at run time with branches on the PLC type: `ab_plc_type_get(tag->plc_type)->fragmented`
at lines 438, 644, 699, 706, 861 and 1170, and `uses_segments()` (line 1244) at 697 and 870.
Branching on the dialect in runtime code is against the coding guidelines.

**Wanted:** a set of common functions for what every CIP tag read and write shares (request
building, reply checks, packing, the type info), and the dialect-specific high-level logic
behind a function pointer or vtable entry: AB (Read and Write Tag Fragmented, 0x52/0x53) in
one file and Omron NJ/NX (plain Read and Write Tag with Simple Data Segments) in another.  The
tag gets its dialect's entry at create, the way `cip_plc_type_t.tag_create`
(`protocols/ab/ab_common.h`) already picks the PLC-specific half of creating a tag, so the
runtime code calls through it without testing the PLC type.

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

## API break

Changes that remove or alter documented behavior.  Hold them for version 3.x.y, the next release that
breaks the API guarantees.

### Remove deprecated attribute spellings

**Added:** 2026-12-08

**Where:** `backup/simplified_libplctag_requirements.md` Attributes table.  `cpu` (use `plc`), `debug_level` (use
`debug`), `share_session` (use `connection_group_id`), `raw_tag_type_bytes.length` (use
`plc_tag_get_attribute_size()`).

**Wanted:** remove each; the old spelling fails like any unknown attribute.  Update the wiki,
wrappers and examples that use them.

### `plc_tag_set_size()` on `@raw` only

**Added:** 2026-12-08

**Where:** `plc_tag_set_size()` in `lib/lib.c` and the `size` attribute in `lib/tag_attribs.c`.  Both work on
any tag today, so limiting them is a removal of existing behavior.

**Wanted:** at the next API break, only `@raw` tags take a direct size change; other tags return
`PLCTAG_ERR_UNSUPPORTED`.  Internal resizes (string setters with `allow_field_resize`) stay.

### Remove `plc_tag_lock()` and `plc_tag_unlock()`

**Added:** 2026-12-08

**Where:** `lib/libplctag.h`, `lib/lib.c`, the Pascal wrapper, `examples/shared_tag.c`,
`examples/multithread.c`, two tests (`test_lib_api_coverage`, `test_modbus_split_write`), and the
wiki `API.md`.

**Why:** the lock excludes only other callers of `plc_tag_lock()`.  The library never takes it, so
it does not protect the tag's data from the library.  Deprecated until the API break.

**Wanted:** at the next API break, remove both functions.

### Remove `plc_tag_register_callback()`, `plc_tag_register_callback_ex()` and `plc_tag_unregister_callback()`

**Added:** 2026-12-08

**Where:** `lib/libplctag.h`, `lib/lib.c`, the Pascal wrapper, `contrib/cli/cli.c`,
`external_docs/schema_aware_api.md`, seven tests (`test_lib_api_coverage`, `test_lib_safety`,
`test_callback`, `test_callback_ex`, `test_event`, `test_find_or_create_tag`, `perf_benchmark`), and
the wiki `API.md` and `Tag-String-Attributes.md`.

**Why:** a callback that can be changed or cleared while events are in flight needs the
unregister wait (`cb_running` plus wait-on-address) and the rules for unregister from inside a
callback.  Set once at create and never cleared, the callback and `userdata` need no lock to read.

**Wanted:** at the next API break, remove the three functions.  `plc_tag_create_ex()` and
`plc_tag_create_from_tag()` are the only way to set the callback and `userdata`; they never change
until `DESTROYED`, the last call.
