# libplctag: Agent Context

One document with the full context an LLM needs to work on libplctag: what the project is, its goals, how the code is
built and organized, the rules for changing it, how it is tested, and where it is going. It stands on its own; the
detailed documents it condenses are listed in the source index (section 18).

Development HEAD is the `simplified_implementation` branch. Its current code is the **MVP**: a deliberately minimal
rewrite of the library. Sections and items marked **MVP** describe that code as it is. Items marked **Target**
describe behavior beyond the MVP that later development steps add. IDs (`R`, `LS`, `M`, `A`, `U`, `S`, `W`, `X`) are
stable: new work adds new IDs and refers to existing ones.

## Contents

1. How to use this document
2. Project overview and history
3. Goals and priorities
4. Rules for agents
5. Repository map
6. MVP scope
7. MVP requirements
8. MVP architecture
9. Wire protocol
10. Coding guidelines
11. Platforms
12. Building
13. Testing
14. Test infrastructure and hardware
15. Documentation conventions
16. Status and roadmap
17. Extending the MVP
18. Glossary and source index

---

## 1. How to use this document

- Read sections 3, 4 and 10 before writing any code. Read them again after each context compaction.
- Where this document and a detailed document disagree, the detailed document wins, in this order:
  `docs/MVP_requirements.md`, `docs/MVP_architecture.md`, `docs/MVP_tests.md`, `docs/MVP_coding_guidelines.md`.
  Fix this document when you find a disagreement.
- When a feature is added, update the detailed documents first (requirements, then architecture, then tests), then
  this document's matching section, then the code (section 17).
- "Old code" means the library before the rewrite: it is in `backup/` on this branch and is the `release` branch
  (v2.7.x). It is a source of formats and ideas, not of code to copy.

## 2. Project overview and history

libplctag is a C library for reading and writing tags (named variables) in industrial PLCs over the network. Apps
use a small C API (`libplctag.h`): create a tag from an attribute string such as
`protocol=ab_eip&gateway=10.0.0.5&path=1,0&plc=ControlLogix&name=MyTag`, then read, write, get and set values. Many
language wrappers (C#, Python, Java, LabVIEW and others) sit on that API, so the API contract is the product.

### The old library (release branch, v2.7.x)

- Supports Allen-Bradley ControlLogix, CompactLogix, Micro800, PLC/5, SLC 500, MicroLogix, PCCC-mapped Logix, Omron
  NJ/NX and Modbus TCP, plus special tags (`@tags`, `@udt/N`, `@raw`, `@connection`, `@identity`, `@version`). The old `system` protocol (`protocol=system&name=version` or `name=debug`) duplicated
  the library attributes `version_*` and `debug`; it is dropped.
- Grew large: a platform layer (`platform.h`), per-family protocol code, a global tickler thread, request queues,
  packing and fragmentation, many attributes and timers.
- Work on it in late 2026 (the 2.7.3 release plan, a lock audit, a regression log) showed that its locking and
  lifetime rules had become too complex to make safe with confidence. Its source now lives in `backup/` on this
  branch; its design notes are in `ephemeral_docs/`.

### The rewrite (simplified_implementation branch)

- `docs/backup/simplified_libplctag_requirements.md` states the full requirements for a simplified library that
  keeps the API contract. `docs/backup/simplified_libplctag_architecture.md` sketches its design.
- The MVP is the first build of that design: the smallest subset that is useful and fully tested. ControlLogix only,
  one lock, about 1000 tags on about 10 connections. Everything left out returns an error, so the API does not
  change.
- Built in phases 0 to 9 (`docs/MVP_plan.md`), each ending with its tests passing; the user committed each phase.
  Phases 0 to 9 are done (section 16).

## 3. Goals and priorities

In priority order:

1. **Safety (G1).** No unsafe memory access (R1), no deadlock or livelock (R3), no unchecked input (M10). Safety wins
   over simplicity, code size, memory use and speed.
2. **The API is always memory-safe.** Every public call is safe at any time, from any thread: before the library
   starts, during and after shutdown, concurrently with any other call, with stale or garbage IDs. It may return an
   error; it never faults. "A rare window" is not acceptable.
3. **Simplicity.** The simplest thing that could work. Flat, explicit, linear code. Correct by construction rather
   than by checking (section 10).
4. **Keep the API contract.** Apps and wrappers depend on documented behavior, including attribute names.
5. **CPU over memory.** When the two trade off, spend CPU time: derive values again instead of storing copies.
6. **Long uptime.** Apps run for years. Fragmentation over unbounded uptime is a hard constraint; the long-term
   direction is no runtime allocation (static pools) (Target).
7. **Unload and reload.** A LabVIEW wrapper unloads the library (`dlclose`/`FreeLibrary`) and may load it again in
   the same process. Anything allocated for the life of a load needs a free path at unload; IDs start at a random
   value per load (R13).
8. **Performance is not an MVP goal.** Target capacity (full requirements): 200k tags and 1000 connections (P3); an
   embedded build with 16 small tags on 4 connections in 64 kB (P4, a goal); an operation's latency does not depend on
   other connections being slow or down (P1).
9. **YAGNI.** No code, cache, optimization or faster primitive until a test or measurement proves it is needed.
   Default to the plain choice (a mutex, one list, no special cases) and name the measurement that would justify more.
10. **Code is written and maintained by LLMs.** Deterministic, testable, predictable; any file can be regenerated on
    its own without breaking the rest.

## 4. Rules for agents

These come from the user and are not negotiable.

### Changing code

- Change as little as possible: only what the task requires. Do not touch nearby code because it looks wrong.
- A bug found outside the task is reported with its file and line ("found: X at file:line, not changed; fix?") and
  fixed only after the user agrees.
- Each piece of knowledge lives in one translation unit where possible; other files reach it only through that unit's
  header. CIP wire formats live only in `cip.c`; attribute definitions only in `attr_list.h` and `attr.c`. Put new
  code in the unit whose knowledge it uses, not in whatever unit happens to be shared. (`lib.c` calling CIP directly
  is the known exception, tracked in `docs/MVP_TODO.md`.)
- Never erase code: move it to `backup/`.
- Fix the tool, not around it: if a tool or rule is inadequate, propose changing it and say what the gap costs.
- Ask, don't assume; flag uncertainty. Pick a sensible default when one exists and say so.
- Write a failing regression test before fixing a non-trivial bug.

### Git and GitHub

- Never commit (or stage) unless asked. The user reviews and commits. If on the default branch (`release`), branch
  first.
- GitHub is read-only: reading issues, PRs and CI is fine; any write (comments, issues, labels, reviews, pushes) only
  when specifically instructed. Draft text for the user instead.
- Never commit files that may hold secrets.

### Privacy

- The user's name, email and project details never go to external services (requests, headers, payloads).

### Running things

- The sandbox may have no network. Tests against real PLCs are run by the user (section 14).
- Never build into a directory while a test suite runs from it: the suite would mix two builds.
- Never run `cmake --build <dir> --target clean`: test executables are not in `all`, so they vanish from `bin_dist`.
  Delete the directory and reconfigure instead.
- When filtering build output, always check the build's exit code: a failed build leaves stale binaries and tests pass
  against old code.
- Python on repo scripts: set `PYTHONPYCACHEPREFIX` to a scratch directory (or use `python3 -B`); `.pyc` files in the
  tree get caught by git.
- macOS has no `timeout` command: run in the background and kill by PID.
- No performance runs on battery power: check `pmset -g batt` first.
- The Mac may sleep during long runs and corrupt timing tests: run suites under `caffeinate -i` and compare wall-clock
  time (`date` before and after) with the runner's total.
- Use the scratchpad or `~/tmp` for builds and logs, not `build/` (which may be stale).

### Communication

- No sycophancy, no filler. Short answers. For errors: file, line and one-line description.
- Report outcomes faithfully: failing tests with their output, skipped steps as skipped.

## 5. Repository map

On `simplified_implementation`. Files without a directory below are in `src/libplctag/lib/`.

| Path | Contents |
| --- | --- |
| `src/libplctag/lib/libplctag.h` | The public API. Unchanged from the old library except `PLCTAG_EVENT_EVENTS_LOST` and `plc_tag_shutdown()` returning `int32_t` |
| `lib.c` | API functions, library state, tags, IDs, `op_start()`/`op_end()`, callback ring, callback thread, start, shutdown |
| `tag.h` | `tag_t`, `op_kind_t`, `tag_vtable_t`; the two `lib.c` functions the protocol code calls |
| `attr_list.h`, `attr.h`, `attr.c` | The attribute list (X-macro), `attr_id_t`, the attribute table and its pure functions |
| `mvp_limits.h` | `MVP_MAX_TAGS`, `MVP_RING_SIZE` |
| `version.h(.in)` | Version macros |
| `src/libplctag/protocols/cip/cip.h`, `cip.c` | Pure encoders and parsers: EIP, CPF, CIP, tag names, paths, gateway; CIP status table |
| `.../cip/cip_ops.h`, `cip_ops.c` | `cip_tag_ops`: the CIP create, read and write operations |
| `.../cip/io.h`, `io.c` | The IO pass and loop, connections, setup steps, reply matching |
| `.../cip/cip_limits.h` | Frame size, timeouts, retry delay, tick |
| `src/utils/native.h`, `native.c` | OS wrappers, `critical_block()`, the lock flag, allocation count, test hooks |
| `src/utils/byte_buf.h`, `byte_slice.h` | `byte_buf_t` (owned) and `byte_slice_t` (borrowed) |
| `src/utils/debug.h`, `debug.c` | Logging |
| `src/utils/backoff.c` | Old utility, used only by the old unit test `test_backoff` |
| `src/tests/unit/mvp_unit.c` | All U tests; `golden/` holds the U12 golden vectors |
| `src/tests/mvp/` | `mvp_system.c` (S), `mvp_white.c` (W), `mvp_stress.c` (X), `run_mvp_tests.py`, `README.md` (build and test commands) |
| `src/tests/*/` | Old test programs; some run against the MVP, the rest are off (section 13) |
| `src/tools/ab_server/` | The ControlLogix (and other PLC) simulator used by every S, W and X test |
| `src/tools/tag_rw2/` | Command-line read/write tool |
| `src/examples/` | Example programs; `simple` and `async` build against the MVP |
| `src/poc/` | Proofs of concept (`scan_eip_network`, a `modbus_server` POC) |
| `backup/src/` | The old library, platform layer, tests, tools and wrappers |
| `docs/` | MVP documents (section 18), `CHANGELOG.md`, `backup/` (full requirements and architecture) |
| `ephemeral_docs/` | Old-code design notes, TODO, regression log, known issues |
| `src/external_docs/` | Old coding guidelines, protocol notes, CIP specs (PDF), design studies |
| `.claude/AGENTS.md` | Short agent summary pointing at the coding guidelines |
| `.clang-tidy` | The brace lint rule |
| `.github/workflows/ci.yml` | CI configuration (written for the old library) |

The GitHub wiki (user-facing API and attribute docs) is cloned at `~/Projects/libplctag.wiki`.

## 6. MVP scope

Every API function stays in `libplctag.h`. Anything left out returns `PLCTAG_ERR_UNSUPPORTED` (attributes, PLC
types, protocols) or `PLCTAG_ERR_NOT_IMPLEMENTED` (functions), so the API contract does not change.

### In

- Functions: `plc_tag_create()`, `plc_tag_create_ex()`, `plc_tag_destroy()`, `plc_tag_read()`, `plc_tag_write()`,
  `plc_tag_abort()`, `plc_tag_status()`, `plc_tag_shutdown()`, `plc_tag_get_size()`, `plc_tag_decode_error()`,
  `plc_tag_check_lib_version()`, the debug level calls.
- Data: the integer, float and raw byte getters and setters.
- Attributes: `plc_tag_get_int_attribute()`, `plc_tag_get_int64_attribute()`, `plc_tag_set_int_attribute()`.
- Callbacks: the one passed to `plc_tag_create_ex()`.
- Protocol: EtherNet/IP to ControlLogix and CompactLogix, connected messaging only, Large Forward Open.

### Out, and why

| Area | Left out | Why |
| --- | --- | --- |
| Special tags | `@connection`, `@raw`, `@tags`, `@udt/N`, `@identity` | `@connection` exposes the connection rather than fitting the tag model; the rest are special cases of protocol code |
| PLC families | Micro800, PLC5, SLC, MicroLogix, LGX_PCCC, Omron, Modbus | One protocol path |
| `plc` | Required, so no read of the Identity object | No connected or unconnected decision |
| Messaging | `use_connected_msg` (any value is `PLCTAG_ERR_UNSUPPORTED`; always connected); fallback to the original Forward Open; a Forward Open rejection is retried, never fails a create | One connection path |
| Requests | Packing (one tag per request), fragmented reads and writes (a tag's data fits in one packet) | Most of the protocol code |
| Gateway | Hostnames: IPv4 address only | No DNS in create; shutdown never waits on a lookup |
| Connection lifetime | Idle disconnect (a connection closes when its last tag is destroyed); backoff (fixed retry delay) | Fewer connection states |
| Sharing key | `connection_group_id`: the key is `gateway` + `path` | |
| Connection settings | `connection_inactivity_timeout_ms`, `connection_retry_max_delay_ms`, `conn_only_use_old_forward_open`, `max_requests_in_flight` | No runtime changes to connections |
| Tag behavior | `find_or_create_tag`, `auto_sync_read_ms`, `auto_sync_write_ms`, `destroy_tag_after_idle_sec`, `read_cache_ms`, `allow_packing`, `allow_field_resize`, `data_format`, `io_events` | Each adds timers or state to the tag |
| Tag shape | Bit tags: `bit_num`, `plc_tag_get_bit()`, `plc_tag_set_bit()` | |
| Functions | `plc_tag_create_from_tag()`, the `register`/`unregister_callback` calls, `plc_tag_lock()`/`unlock()`, `plc_tag_set_size()`, the string functions, `plc_tag_get_byte_array_attribute()`, `plc_tag_get_attribute_size()`, the logger and module-level debug calls (M9) | Deprecated calls go at the API break; strings need the `str_*` attributes |
| Logging | Logger callback, per-module levels, rate limiting | The logger design is open |
| Attributes | Deprecated spellings (`cpu`, `debug_level`, ...), `library_state`, connection statistics | Any name not in the MVP is `PLCTAG_ERR_UNSUPPORTED` |
| Data encoding | `*_byte_order`, `str_*`, `write_pad_alignment_bytes`: data is little-endian, as on ControlLogix | |
| Events | Connection events; `ABORTED` (an aborted operation ends with its own completion event) | `EVENTS_LOST` is added |

## 7. MVP requirements

Requirement IDs match the full requirements (`docs/backup/simplified_libplctag_requirements.md`); `M` IDs exist only
in the MVP. R15 and LS4 exist only in the full requirements (Target, section 16).

### Library-wide

- R1. No API call, in any order, from any thread, at any time, makes the library access memory unsafely. Errors are
  OK, faults never. Memory the app passes in is the app's responsibility.
- R2. Every API function can be called from any thread, at any time (before start, while running, during and after
  shutdown), in any order. A call that cannot be done returns an error.
- R3. No sequence of API calls, from any thread including callbacks, can deadlock or livelock the library.
- R4. Callbacks fire once per event, best effort, never coalesced. One callback queue for all tags. When it is full, a
  tag's new event is dropped and the tag's next delivered event is preceded by `PLCTAG_EVENT_EVENTS_LOST`.
  `DESTROYED` is never dropped.
- R5. A tag's events are delivered in the order they were raised. No ordering between different tags' events.
- R6. `DESTROYED` is the last callback a tag gets.
- R7. Callbacks may call any API function, subject to R9.
- R8. Applications: callbacks must not block.
- R9. An API call that can block (timeout > 0, `plc_tag_shutdown()`), made from a library thread, returns
  `PLCTAG_ERR_NOT_ALLOWED`.
- R10. A call with no timeout parameter has completed its effect on return. Exception: `plc_tag_destroy()` from
  inside a callback.
- R11. A call with a timeout returns at once when the timeout is 0, otherwise on completion or timeout. An operation
  that times out is aborted.
- R12. Operations on a tag take effect in the order the app issued them. Exception: operations outstanding when
  `plc_tag_destroy()` returns have no effect in the library.
- R13. Tag IDs are always positive (negative values are error codes; ID 0 means the library). Handed out in sequence,
  not reused until all positive 32-bit values are used, never while live. The sequence continues across shutdown and
  restart within one load. Each load starts at a random value.
- R14. Tag data never tears. A completed read replaces the whole of the data at once; a write sends the data as it
  was at `plc_tag_write()`. Each getter or setter call sees one state or the other, never a mix.
- R16. A destroyed tag's resources are reclaimed eventually.
- R17. Attribute names ignore case and `_`, in tag strings and in the attribute calls.

### Library state

LS4 (Target): a read-only library attribute `library_state` (public enum `plctag_lib_state_t`) reports the state; it
never blocks and never starts the library. Not in the MVP.

- LS1. Always exactly one of `STOPPED`, `RUNNING`, `SHUTTING_DOWN`.
- LS2. `STOPPED` -> `RUNNING` when a create starts the library; `RUNNING` -> `SHUTTING_DOWN` at the start of
  `plc_tag_shutdown()`; `SHUTTING_DOWN` -> `STOPPED` when shutdown finishes. A failed start-up leaves `STOPPED`; if a
  library thread had started, the state is `SHUTTING_DOWN` while it is stopped, then `STOPPED`.
- LS3. Each transition is made by exactly one call, atomically.
- LS5. What calls do in each state:

| Call | `STOPPED` | `RUNNING` | `SHUTTING_DOWN` |
| --- | --- | --- | --- |
| create | starts the library | creates | `PLCTAG_ERR_NOT_ALLOWED` |
| `plc_tag_shutdown()` | `PLCTAG_STATUS_OK`, does nothing | shuts down | `PLCTAG_ERR_BUSY` |
| calls with a tag ID | `PLCTAG_ERR_NOT_FOUND` | as specified | `PLCTAG_ERR_NOT_FOUND` |
| calls that need no tag | work | work | work |

### MVP limits

- M1. `protocol` is `ab_eip` or `ab-eip`. `plc` is required and names ControlLogix or CompactLogix (accepted
  spellings: `controllogix`, `compactlogix`, `clgx`, `lgx`, `contrologix`, `logix`, any case). Missing `plc`:
  `PLCTAG_ERR_BAD_PARAM`; any other PLC type or protocol: `PLCTAG_ERR_UNSUPPORTED`. The PLC must support the Large
  Forward Open (firmware v20 or later).
- M2. `gateway` is an IPv4 address with optional `:port`, default 44818. Anything else: `PLCTAG_ERR_BAD_GATEWAY`.
  There is never a separate `port` attribute.
- M3. `path` is required: comma-separated numbers, each 0 to 255. Anything else: `PLCTAG_ERR_BAD_PARAM`.
- M4. A tag's data must fit in one reply. A create whose read reply is partial fails with `PLCTAG_ERR_TOO_LARGE`; so
  does a write whose request does not fit in the connection.
- M5. At most `MVP_MAX_TAGS` (1024) tags exist at once, counting destroyed tags whose `DESTROYED` is undelivered.
  Past that: `PLCTAG_ERR_NO_RESOURCES`.
- M6. Tags with the same gateway address, port and path share one connection. The first tag opens it; it closes when
  its last tag is destroyed. After any connection failure, including a Forward Open rejection, the library waits a
  fixed delay and reconnects; a connection failure never ends a create, read or write. One request in flight per
  connection. Tags are sent in the order their operations started.
- M7. Only attribute names in the attribute table are accepted; any other name in a tag string is
  `PLCTAG_ERR_UNSUPPORTED`. Names marked ignored are accepted, logged at WARN, and their value is not used.
- M8. Log messages go to stderr, one line each, filtered by the global level (0 to 5), with time, thread name, tag
  ID, level, source file, function and line.
- M9. Functions outside the MVP return `PLCTAG_ERR_NOT_IMPLEMENTED` and do nothing: `plc_tag_create_from_tag()`,
  `plc_tag_register_callback()`, `plc_tag_register_callback_ex()`, `plc_tag_unregister_callback()`,
  `plc_tag_register_logger()`, `plc_tag_unregister_logger()`, `plc_tag_set_debug_module_level()`,
  `plc_tag_get_debug_module_level()`, `plc_tag_lock()`, `plc_tag_unlock()`, `plc_tag_set_size()`,
  `plc_tag_get_bit()`, `plc_tag_set_bit()`, the string functions, `plc_tag_get_byte_array_attribute()`,
  `plc_tag_get_attribute_size()`.
- M10. Every value from outside the library is checked before use. From the app: attribute strings, names and values,
  offsets, sizes, buffer pointers, timeouts, tag IDs. From the network: frame and item lengths, counts, statuses,
  sender contexts, connection IDs, sequence numbers. A bad value is an error (`PLCTAG_ERR_BAD_PARAM` or the call's
  documented error from the app; a dropped reply and `conn_fail()` from the network); it is never replaced by a
  default. An attribute value that does not parse or is out of range fails the create. An attribute string longer
  than 4096 bytes fails the create with `PLCTAG_ERR_TOO_LARGE`.

### API functions

Every call that takes a tag ID checks it first: an ID of 0 or below returns at once with the call's error value
(`PLCTAG_ERR_NOT_FOUND`, or the getter's error value). The attribute calls accept ID 0 (the library) and reject only
IDs below 0.

| Function | Guarantees | Requires |
| --- | --- | --- |
| `plc_tag_decode_error()` | A static string for any value, never NULL. Any library state. | Do not free or change the string |
| `plc_tag_check_lib_version()` | OK when the major version is equal, the minor not greater, and, if the minors are equal, the patch not greater; else `PLCTAG_ERR_UNSUPPORTED`. Any state | |
| `plc_tag_set_debug_level()`, `plc_tag_get_debug_level()` | The global log level, 0 to 5; same value as the library attribute `debug`. Any state; never start the library | |
| `plc_tag_create()`, `plc_tag_create_ex()` | `plc_tag_create(s, t)` is `plc_tag_create_ex(s, NULL, NULL, t)`. The string is `name=value` pairs joined by `&`; the last of a repeated name wins.<br>Library errors (bad string, M1 to M3, M5, M7, no memory) return at once as a negative value, before any IO; no ID, no callback.<br>Async (timeout 0): returns the ID at once; status `PENDING` until the create ends; reads and writes `BUSY` until then; the callback gets every event, `CREATED` included, with the final status.<br>Sync (timeout > 0): returns the ID once created, or the PLC's error, or `PLCTAG_ERR_TIMEOUT`; a failed or timed-out sync create returns no ID and its callback is never called; on success the callback gets events from `CREATED` on.<br>A created tag has been read once: the buffer holds the PLC's values and the size is their size.<br>Connection problems are never a create's result (M6); the create read is resent after a reconnect. A create ends on the PLC's error reply, M4, or abort/shutdown (`PLCTAG_ERR_ABORT`). A failed create is final: status, reads and writes return the same error until destroy | Timeout >= 0. From a library thread, timeout 0 (R9). `userdata` valid until `DESTROYED`, or until a failed sync create returns |
| `plc_tag_destroy()` | OK, or `PLCTAG_ERR_NOT_FOUND`.<br>On return: the ID is dead; the callback is not running and never called again; `DESTROYED` has been delivered, on the callback thread. An operation in progress ends first with its completion event and `PLCTAG_ERR_ABORT`. A request already sent may still be in flight; its reply is ignored; a write already sent may still reach the PLC. Waiters on the tag return `PLCTAG_ERR_ABORT`.<br>Racing shutdown: returns after `DESTROYED`; `NOT_FOUND` if shutdown got there first.<br>From inside any callback: returns without waiting; `DESTROYED` follows after the current callback returns | Free `userdata` in `DESTROYED`, or after destroy returns on a thread other than the callback thread. Never call destroy while holding a lock the callback takes (deadlock) |
| `plc_tag_shutdown()` | Returns `int32_t`. One shutdown runs; a call during one, or while a failed start is undone, returns `BUSY`; when stopped, OK at once; from a library thread, `NOT_ALLOWED`.<br>Destroys every tag (`DESTROYED` last for each); creates in progress fail with `ABORT`; waiters return `ABORT`. On return: all library threads stopped, all dynamic memory freed. A later create starts the library again | Tags need not be destroyed first |
| `plc_tag_abort()` | Aborts the operation in flight at the call, never one started after. On return, no operation in flight. The operation ends with its own completion event (`CREATED`, `READ_COMPLETED`, `WRITE_COMPLETED`) carrying `PLCTAG_ERR_ABORT`; no `ABORTED` event; a reply is ignored. A pending create fails with `ABORT`, final. OK when nothing is in flight | |
| `plc_tag_read()` | OK on success; `PENDING` with timeout 0; on timeout the read is aborted and `PLCTAG_ERR_TIMEOUT` returned. A completed read replaces the whole buffer at once (R14); unwritten setter changes are lost. A reply whose data size differs from the tag's size: `PLCTAG_ERR_BAD_REPLY`, buffer unchanged. Raises `READ_STARTED`, `READ_COMPLETED`. Create pending: `BUSY`; failed create: its error; another operation in flight: `BUSY` (nothing is queued) | From a library thread, timeout 0 |
| `plc_tag_write()` | Commits: sends the data as it was at the call (R14); later setter calls go to the next write. `WRITE_STARTED` comes after the commit, so changes made in it go to the next write. Returns, times out and reports `BUSY` as read | As read |
| `plc_tag_status()` | Never blocks. `PENDING` while an operation or the create is in flight; else the last operation's result; after a failed create, that error | |
| `plc_tag_get_size()` | The data size; 0 until the create succeeds. Never waits on IO | |
| Getters and setters `plc_tag_get/set_{u}int{8,16,32,64}()`, `plc_tag_get/set_float{32,64}()` | Byte offsets, little-endian. One consistent state per call (R14). Out of bounds: getters return `UINT*_MAX` (unsigned) or `INT*_MIN` (signed); `DBL_MIN`/`FLT_MIN` for floats; setters return `PLCTAG_ERR_OUT_OF_BOUNDS` | |
| `plc_tag_get_raw_bytes()`, `plc_tag_set_raw_bytes()` | Copy bytes unchanged. `OUT_OF_BOUNDS` past the end, `NULL_PTR` for NULL. One consistent state per call | Buffer holds `buffer_length` bytes and does not move during the call |
| `plc_tag_get_int_attribute()`, `plc_tag_get_int64_attribute()` | ID 0 reads library attributes. The default when the attribute is not supported. Never wait on IO | |
| `plc_tag_set_int_attribute()` | ID 0, `debug`: OK, or `OUT_OF_BOUNDS` outside 0 to 5. Any other attribute: `UNSUPPORTED`. A dead tag ID: `NOT_FOUND` | |

### Attributes (MVP)

| Attribute | Set | Meaning |
| --- | --- | --- |
| **Library (ID 0)** | | |
| `debug` | runtime | Global log level 0 to 5; same as `plc_tag_set_debug_level()` |
| `version_major`, `version_minor`, `version_patch` | read-only | Library version |
| **Tag string** | | |
| `protocol`, `plc`, `gateway`, `path` | string | M1 to M3 |
| `name` | string, required | Logix tag: symbolic names joined by `.`, indices `[i]`, `[i,j]`, `[i,j,k]` (each 0 to 4294967295), `Program:<name>.` prefix allowed. A symbolic name starts with a letter or `_`, then letters, digits, `_`, `:` (`Local:1:I`). No bit access (`tag.5`). At most 255 characters |
| `elem_count` | string, read-only | Elements read and written, default 1, range 1 to 65535 |
| `elem_size` | ignored in the string; read-only | Logged at WARN in a string (M7). Reads as size / `elem_count` |
| `size` | read-only | Same as `plc_tag_get_size()` |
| `debug` | string | Sets the global log level |

### Events

`CREATED`, `READ_STARTED`, `READ_COMPLETED`, `WRITE_STARTED`, `WRITE_COMPLETED`, `DESTROYED`, and the new
`EVENTS_LOST`. No connection events. `ABORTED` stays defined but is never sent. Every `*_STARTED` is followed by
exactly one matching `*_COMPLETED`. Callback signature: `void fn(int32_t tag_id, int event, int status, void *userdata)`.

## 8. MVP architecture

Target: about 1000 tags on about 10 connections; performance is not a goal. Each choice is the one with the least
code that is easiest to write correctly and test: one lock, linked lists, linear scans, one request in flight per
connection, a fixed poll tick. Errors are prevented by construction: state is derived from fields that already exist,
no tag pointer is kept across an unlock (so no reference counts), each kind of change has one funnel function, and
what varies by kind sits behind a function pointer. Facets are numbered `A1` to `A34`; section 13 maps them to tests.

### Threads (A1)

- API calls run on the caller's thread ("app").
- IO thread ("io"): connections, sockets, requests, replies, timeouts.
- Callback thread ("cb"): runs callbacks with the lock released.

Each thread has a thread-local name; the library threads also set the thread-local `on_lib_thread`. Calls that can
block return `PLCTAG_ERR_NOT_ALLOWED` on a library thread (R9). `check_timeout()` is the one timeout check for create,
read and write: negative is `BAD_PARAM`; positive on a library thread is `NOT_ALLOWED`.

### The lock (A2, A3, A4, A27, A31, A33)

- A2. One mutex `lib.mu` and one condition variable `lib.cv` guard all library state: state, tag and connection
  lists, every tag and connection field, the ring, every counter. No other locks. The only atomics are the log level
  and the debug allocation count `mem_live_count`.
- A3. The lock is held only while touching memory; never across `poll()`, a callback, a thread join or a sleep; never
  taken twice. Starting a thread under it is allowed (the new thread does not run until the lock is free). Sockets
  are non-blocking, so `connect()`, `send()`, `recv()` run under it. Log lines are written under it (a ceiling).
  One lock, never nested, never held while waiting on another thread: no deadlock (R3).
- A4. Every change someone may wait for is followed by `cond_broadcast(lib.cv)`: an operation ends, a tag is
  destroyed, the callback thread pops an entry or returns from a callback, the state changes. Waiters re-check.
- A27. `lib.mu` is initialized at compile time (`MUTEX_INIT`). A thread-local `lib_lock_held` flag in `mutex_lock()`
  catches a second take on one thread: it returns `PLCTAG_ERR_MUTEX_LOCK` instead of deadlocking, in every build.
  `sock_poll()`, the callback call, joins and sleeps assert the flag is clear.
- A31. Locked code is written in `critical_block(&lib.mu) { ... } else { ... }`. The block runs with the lock held and
  unlocks on exit, including by `break` or `continue`; the `else` runs if the lock could not be taken. Never `return`
  or `goto` out of the block. Inside an unbraced `if`, brace the whole construct.

```c
#define critical_block(m)                                                                               \
    if(mutex_lock(m) == PLCTAG_STATUS_OK)                                                               \
        for(bool LINE_ID(cb_held_) = true; LINE_ID(cb_held_); LINE_ID(cb_held_) = false, mutex_unlock(m)) \
            for(bool LINE_ID(cb_body_) = true; LINE_ID(cb_body_); LINE_ID(cb_body_) = false)

extern int32_t plc_tag_abort(int32_t tag_id)        /* the shape of every API function */
{
    int32_t rc = PLCTAG_ERR_MUTEX_LOCK;

    if(tag_id <= 0) { return PLCTAG_ERR_NOT_FOUND; }

    critical_block(&lib.mu) {
        rc = abort_locked(tag_id);
    } else {
        pdebug(DEBUG_ERROR, tag_id, "Unable to take the library lock.");
    }

    return rc;
}
```

No timed lock: a timeout on `critical_block()` would turn a slow but healthy system into API errors without fixing a
real fault, and macOS (`pthread_mutex_timedlock`) and Windows (`SRWLOCK`) have no native timed acquire. Deadlock is
prevented by construction (A3, A27). If lock hold time needs watching, a debug-build check that logs at WARN when a
hold exceeds a limit finds the bug instead of hiding it.

- A33. `*_locked` functions run with the lock held and never take or release it, except `cond_wait` in the wait
  helpers. API functions never call API functions; shared code is a `_locked` function. The lock is not recursive.
  `find(id)` is the one way to get a tag; tags are linked only while `RUNNING`.

### Tags (A5 to A9)

```c
typedef struct tag_t {
    struct tag_t *next;          /* lib.tags */
    struct conn_t *conn;         /* set once by create */
    const tag_vtable_t *ops;        /* the protocol's operations (A32) */
    const op_kind_t *op;          /* the operation in progress; NULL when none */
    byte_buf_t *attrs;              /* the attribute string, as given (A28) */
    byte_buf_t *data;               /* the app's view; NULL until the create succeeds */
    byte_buf_t *write_buf;          /* the commit: data as it was at plc_tag_write() */
    byte_buf_t *type;               /* from the create read; sent back in writes */
    tag_callback_t fn;           /* NULL: no events */
    void *userdata;
    uint64_t op_id;              /* the current or last operation, unique */
    int32_t id;
    int32_t last_rc;             /* result of the last operation */
    bool events_lost;
} tag_t;
```


`tag_vtable_t` is a protocol's table of operation kinds; `op_kind_t` describes one kind of operation (its events,
`encode()` and `complete()`). `t->op` points at one `op_kind_t`; there is no queue of operations, since a tag has at
most one in progress.

- A7. State is derived: operation in progress `op != NULL`; create failed (final) `op == NULL && data == NULL`;
  ready `op == NULL && data != NULL`. `plc_tag_status()` is `op ? PENDING : last_rc`. `data`, `write_buf` and `type`
  are allocated together, so `data` stands for all three.
- A5. One singly linked list `lib.tags`; `find(id)` walks it; unlink walks with a `tag_t **`.
- A6. No tag pointer outlives an unlock. The three places that release the lock keep numbers only: the wait helper
  keeps the ID and `op_id` and calls `find()` after each wake; `poll()` and the callback call hold no tag. So destroy
  frees a tag at once and tags need no reference counts.
- A8. `lib.next_id` starts at a random positive value at the first start in a load and is never reset. A new ID is
  the next value, wrapping from `INT32_MAX` to 1, skipping live IDs.
- A9. The tag count is derived: tags on the list plus `DESTROYED` entries in the ring. At `MVP_MAX_TAGS` a create
  returns `NO_RESOURCES`.

### Operations (A32)

What varies by operation sits in tables of function pointers. `tag.h` declares them; the protocol defines them
(`cip_ops.c`), so `lib.c` reaches operations only through `t->ops`:

```c
typedef struct {
    int32_t started_event;       /* 0: none (create) */
    int32_t completed_event;     /* CREATED, READ_COMPLETED, WRITE_COMPLETED */
    byte_slice_t (*encode)(const tag_t *t, byte_slice_t out, uint32_t session, uint32_t conn_id_ot, uint16_t seq);
    plctag_error_code_t (*complete)(tag_t *t, const struct cip_reply_t *reply);
} op_kind_t;

typedef struct {
    const op_kind_t *create;      /* Read Tag; complete stores type, allocates data and write_buf, copies */
    const op_kind_t *read;        /* Read Tag; reply length must equal data->len */
    const op_kind_t *write;       /* Write Tag from write_buf */
} tag_vtable_t;
```

The only writers of `t->op` and `t->op_id`:

```text
op_start(t, op):  t->op = op; t->op_id = ++lib.next_op_id; push started_event (if any)
op_end(t, rc):    t->last_rc = rc; push completed_event with rc; t->op = NULL; broadcast
```

Every started operation ends exactly once with its completion event: success, PLC error, abort, timeout and destroy
all end through `op_end()`. `op_id` comes from a 64-bit counter that never repeats; it orders sending and matches
replies.

### Connections (A10 to A14)

```c
typedef struct conn_t {
    struct conn_t *next;         /* conns, in io.c */
    int64_t retry_at_ms;         /* no socket: when to connect again */
    int64_t deadline_ms;         /* 0: nothing outstanding */
    uint64_t out_op_id;          /* the operation whose request is out; 0: none */
    size_t step;                 /* setup steps done; CONN_STEP_COUNT: up */
    sock_t sock;                 /* SOCK_INVALID: no connection */
    uint32_t session, conn_id_ot, conn_id_to;
    uint16_t seq;
    byte_buf_t *tx, *rx;            /* MVP_FRAME_MAX bytes each, allocated by conn_new() */
    byte_slice_t tx_data, rx_data;  /* the bytes held: unsent, unhandled */
} conn_t;
```

`op_id` is internal and 64-bit. A protocol whose wire ID is shorter sends `(uint16_t)op_id` (Modbus transaction ID).
The short ID repeats every 65536 operations library-wide, but ties each request on the wire to its operation in the
logs. Replies are matched by the short ID among that connection's requests in flight, then the full `op_id` is checked
against the tag; a stale reply finds no match and is dropped (A14).

CIP does not use `op_id` on the wire. Its sequence number `c->seq` is a counter per connection, so two connections to
one PLC may send the same sequence numbers; the PLC tells them apart by connection ID. The PLC treats a repeated
sequence number on one connection as a resend, which a per-connection counter never produces. The connection ID we
choose (`conn_id_to`) must be unique on the PLC: it comes from one counter for the whole process with a random start
(`random_u64()`), so connections from this process never collide and other processes are unlikely to.

- A10. One list `conns` in `io.c`, guarded by `lib.mu`. A connection keeps no attribute string: its key (address and
  port from `gateway`, plus the encoded `path`) is derived from any of its tags (`conn_any_tag(c)`).
  `conn_matches(c, attrs)` derives both keys into stack buffers and compares them, so `10.0.0.1` and
  `10.0.0.1:44818` match. Create finds or adds one with `conn_get_locked()`.
- A11. A connection is in use while some tag points to it; nothing counts that. `t->conn` is set once. Only the IO
  thread frees a connection: each pass closes, unlinks and frees one with no tag (no Forward Close). A connection is
  linked in the same lock hold as its first tag.
- A12. Setup is a fixed list of steps, not a state enum; `c->step` counts the steps done:

```c
static const conn_step_t conn_steps[] = {
    { "connect",      tcp_connect_start,   tcp_connect_finish },   /* finish on the first POLLOUT */
    { "register",     register_start,      register_finish },      /* stores session */
    { "forward open", forward_open_start,  forward_open_finish },  /* stores the connection IDs */
};
```

  `conn_fail()` is the one failure path: close the socket, zero `tx` and `rx`, `step = 0`, `deadline_ms = 0`,
  `out_op_id = 0`, `retry_at_ms = now + MVP_RETRY_MS`. Causes: socket errors, a close, a deadline passed
  (`MVP_REQUEST_TIMEOUT_MS`), a Forward Open rejection, any malformed or unexpected frame (M10). An operation whose
  request was out stays in progress and is resent after the reconnect with no special code.
- A13. One request in flight per connection. When up and idle, `send_next_op()` picks the tag on this connection
  with an operation in progress and the smallest `op_id`, encodes into `tx`, sets `out_op_id`, the sequence number
  and the deadline. An encode error (write too large, M4) ends that operation and sends nothing.
- A14. Reply matching: the reply must carry `conn_id_to` and the expected sequence number, else `conn_fail()`. Then
  `out_op_id` is cleared and the tag whose operation has that `op_id` is found by a scan. No match (aborted, timed out,
  destroyed): the reply is dropped. A match maps the CIP status (partial 0x06 is `TOO_LARGE`), runs
  `t->op->complete()` on success, then `op_end()`.

### Callback ring (A15) and callback thread (A23)

- `lib.ring` is a fixed array of `MVP_RING_SIZE = 2 * MVP_MAX_TAGS + 1024` entries `{fn, userdata, id, event,
  status}`, with `head` and `count`. Entries copy `fn` and `userdata`, so `DESTROYED` can be delivered after the tag
  is freed.
- `push()`: nothing when `t->fn` is NULL. A normal event needs 1 slot, or 2 when `events_lost` is set (`EVENTS_LOST`
  goes first); it is stored only if it fits below `MVP_RING_SIZE - 2 * MVP_MAX_TAGS`, else it sets `events_lost` and
  is dropped (R4).
- `push_destroyed()` ignores the limit: the last `2 * MVP_MAX_TAGS` slots are its reserve (each tag needs at most 2).
- `ring_has(id)` walks the queue. Only the callback thread removes entries.
- A23. The callback thread pops an entry, sets `cb_running = id`, unlocks, calls `fn`, relocks, clears `cb_running`,
  broadcasts. It exits only when the ring is empty and the state is not `RUNNING`, so every `DESTROYED` is delivered.

### Attributes (A28)

- A tag keeps its attribute string exactly as given (a `byte_buf_t`). Nothing derived is stored: name, `elem_count`,
  address, port and path are derived again each time (each request, connect, Forward Open, match, attribute get).
  Only what the PLC reports (`type`, data size) is stored.
- `attr_list.h` is the only list of attributes, one `ATTR(id, name, type, choices, min, max, def, flags)` row each,
  expanded into the `attr_id_t` enum (`attr.h`) and the `attr_defs[]` table (`attr.c`). This X-macro is the one
  allowed generator. Code names attributes by `attr_id_t`. Every per-attribute limit lives in its row; the whole-string
  limit `ATTR_STRING_MAX` (4096) is in `attr.h`.
- Flags: `ATTR_IN_STRING`, `ATTR_REQUIRED`, `ATTR_READABLE`, `ATTR_RUNTIME`, `ATTR_LIBRARY` (ID 0), `ATTR_IGNORED`.
  Types: `INT`, `STR`, `CHOICE`.
- Pure functions in `attr.c`: `attr_find()` (canonicalizes: lowercase, `_` dropped); `attr_parse()` (the one value
  parser; INT is optional `-` plus digits with overflow checks then range; STR is a length range; CHOICE is one of the
  choices, else `UNSUPPORTED`; anything else `BAD_PARAM`); `attr_check()` (walks the string once at create: length,
  pair syntax, known name, ignored names logged, values parse, required names present); `attr_get_int()` and
  `attr_get_str()` (last pair wins; absent INT gets `def`).
- Values with their own syntax (gateway, path, tag name) are checked by `cip_attr_check()` in `cip.c`, right after
  `attr_check()`, using the same parsers that later use the values. `attr.c` holds nothing CIP-specific.

### Bytes (A29)

- Owned: `byte_buf_t { uint32_t len; uint8_t data[]; }` (`src/utils/byte_buf.h`). `byte_buf_alloc(len)` is one zeroed
  allocation plus a NUL; refuses only `len > INT32_MAX`. `byte_buf_check(b, offset, n)` is true only for an in-range
  access, computed in `int64_t`; every getter, setter and copy goes through it. The length lives only in the
  `byte_buf_t`.
- Borrowed: `byte_slice_t` (`src/utils/byte_slice.h`): bounds-checked readers and writers that carry their error to
  the end of a chain. Never stored in a struct, except a stream buffer's data slice.
- Stream buffers: a connection's `tx` and `rx` are `byte_buf_t` buffers, allocated once and never reallocated; the
  bytes held are the slices `tx_data` and `rx_data` in `conn_t`. `byte_buf_space()` is the free space after the data
  (for `recv()` and the encoders), `byte_buf_extend()` adds the bytes just written there, `byte_slice_skip()` cuts
  bytes off the front, `byte_slice_compress()` moves the rest down to offset 0, `byte_buf_clear()` zeroes the buffer.
  `cip_frame_split()` is the framing function: it returns a slice holding one whole frame, or pending.

Later: size `tx` and `rx` from the negotiated Forward Open instead of `MVP_FRAME_MAX`.

### Protocol code (A17)

`cip.c` holds pure functions with no lock and no state: encode RegisterSession, Large Forward Open, Read Tag (0x4C)
and Write Tag (0x4D) in SendUnitData; parse the gateway; encode a tag name as a symbolic path and a numeric route
path; `cip_attr_check()`; split frames from `rx`; parse replies. `cip_parse_reply()` returns a `cip_reply_t` with
only checked values. Every field is checked against the request: command, length, session, status, sender context,
item count, item types and lengths, `conn_id_to`, sequence number, reply service. Any mismatch is
`PLCTAG_ERR_BAD_REPLY`, which fails the connection. Section 9 has the formats.

### API calls (A18 to A22)

```text
A18 create:
    check_timeout(timeout)
    attr_check(attrs), cip_attr_check(attrs)               /* no lock */
    prepare: t = mem_alloc; t->attrs = byte_buf_from_str(attrs); c_new = mem_alloc   /* failure: NO_MEM */
    critical_block:
        STOPPED -> start (A24); SHUTTING_DOWN -> NOT_ALLOWED; count == MVP_MAX_TAGS -> NO_RESOURCES
        c = matching connection, or link c_new
        publish: id; t->conn = c; link t; op_start(t, &create_op)
        timeout 0 -> set fn, userdata; return id                 /* async: every event */
        rc = wait_op_locked(id, op_id, timeout)                   /* sync: fn still NULL, no events */
        tag gone -> ABORT; rc != OK -> destroy_locked; rc       /* failed sync create: callback never runs */
        set fn, userdata; push CREATED(OK); return id
    free t and c_new if not published

A19 read/write:
    check_timeout; find -> NOT_FOUND; op -> BUSY; !data -> last_rc (failed create)
    write: copy data to write_buf (the commit)
    op_start; timeout 0 -> PENDING; else wait_op_locked

wait_op_locked(id, my_op_id, timeout):                   /* numbers only (A6) */
    loop: t = find(id); NULL -> ABORT
          t->op == NULL or t->op_id != my_op_id -> t->last_rc
          deadline passed -> op_end(t, TIMEOUT); TIMEOUT
          cond_wait_ms(lib.cv, remaining)

A20 abort: t = find(id); if(t->op) op_end(t, ABORT)       /* connection untouched */

A21 destroy_locked(t): if op, op_end(t, ABORT); unlink; push_destroyed(t); free everything
    plc_tag_destroy(id): find; destroy_locked; unless on the callback thread,
                         wait while(ring_has(id) or cb_running == id)

A22 data: tag_read_bytes()/tag_write_bytes() are the only code that touches t->data (find, byte_buf_check, copy);
    typed getters and setters wrap them with byte_slice conversions.
```

Steps that can fail run before anything is linked; linking cannot fail, so there is no rollback ("prepare, then
publish").

### Start and shutdown (A24, A25)

- A24. Start runs inside a create, under the lock, when `STOPPED`: first time only, initialize `lib.cv` (Linux and
  BSD need `CLOCK_MONOTONIC` through a condattr) and the random `next_id`. Start the IO thread, then the callback
  thread; both block on the lock until the create releases it. Both started: `RUNNING`. IO thread failed: stay
  `STOPPED`, `PLCTAG_ERR_THREAD_CREATE`. Callback thread failed: `SHUTTING_DOWN`, unlock, join the IO thread, lock,
  `STOPPED`, `THREAD_CREATE`. No `STARTING` state and no stop flag: the threads check the state.
- A25. Shutdown: library thread -> `NOT_ALLOWED`; `STOPPED` -> OK; `SHUTTING_DOWN` -> `BUSY`; else
  `SHUTTING_DOWN`, destroy every tag, broadcast, unlock, join the IO thread (it frees every connection), join the
  callback thread (it drains the ring), lock, `STOPPED`, broadcast.

### IO thread (A16)

```text
critical_block(&lib.mu) {
    while(lib.state == RUNNING) {
        for each connection:
            no tag                          -> close, unlink, free
            deadline passed                 -> conn_fail()
            no socket and now < retry_at_ms -> skip
            something outstanding           -> skip
            step < CONN_STEP_COUNT          -> conn_steps[step].start(c)
            else                            -> send_next_op(c)
        build pollfds (POLLIN; POLLOUT while connecting or tx not empty)
        unlock; sock_poll(fds, n, MVP_TICK_MS); relock      /* the only unlock in the loop */
        for each ready fd: finish connect; send tx; recv into rx;
            for each whole frame: setup step finish(), or reply matching (A14)
    }
    close and free every connection
}
```

The loop is `io_run_locked(mu, running)` in `io.c`; `lib.c` passes `lib.mu` and a "still running" function, so
`io.c` never sees `lib`. No wake socket and no timer structure: a new operation waits at most `MVP_TICK_MS` (10 ms).
`WSAStartup()`/`WSACleanup()` run at the start and end of the loop on Windows.

### Logging (A30)

- `pdebug(level, tag_id, fmt, ...)` and `pdebug_dump_bytes(level, tag_id, slice)` from `src/utils/debug.h`. Levels
  `DEBUG_NONE` 0, `ERROR` 1, `WARN` 2, `INFO` 3, `DETAIL` 4, `SPEW` 5. `PLCTAG_COMPILE_DEBUG_LEVEL` (CMake
  `MAX_DEBUG_LEVEL`) removes calls above it at compile time.
- One line per call, built in a stack buffer, one `fputs()` to stderr:
  `2026-12-09 10:11:12.123456 io tag(5) DETAIL io.c:send_next_op:212 Sent read request.`
  The app's text is never part of a format string; an over-long line is cut and ends with `...`.
- The level is an atomic read on every thread; `plc_tag_set_debug_level()`, the `debug` attribute and `debug=` in a
  tag string all go through `debug_set_level()`.

### Native calls (A26)

No platform layer (the old `platform.h` is not used). Differences between Linux, BSD, macOS and Windows: an inline
`#ifdef _WIN32` for one or two places, else a small wrapper or `#define` in `src/utils/native.h`.

| Need | Wrapper | POSIX | Windows |
| --- | --- | --- | --- |
| Mutex | `mutex_t`, `MUTEX_INIT`, `mutex_lock()`, `mutex_unlock()` | `pthread_mutex_t` | `SRWLOCK` |
| Condition variable | `cond_t`, `cond_init()`, `cond_wait_ms()`, `cond_broadcast()` | `pthread_cond_t`; Linux/BSD `CLOCK_MONOTONIC` condattr; macOS `pthread_cond_timedwait_relative_np()` | `CONDITION_VARIABLE`, `SleepConditionVariableSRW()` |
| Thread | `thread_t`, `thread_start()`, `thread_join()`, `THREAD_FUNC(name)` (parameter `arg`), `THREAD_RETURN` | `pthread_create()`, `pthread_join()` | `CreateThread()`, `WaitForSingleObject()` |
| Thread-local | `THREAD_LOCAL` | `_Thread_local` | `__declspec(thread)` under MSVC; `_Thread_local` under MinGW (which ignores the `__declspec`) |
| Atomics | `atomic_i32_t`, `atomic_i32_load/store/add()` | C11 atomics | volatile `LONG` with `Interlocked*` (pass `(void *)&x` as a thread argument) |
| Memory | `mem_alloc()` (zeroed), `mem_free()`, `mem_live_count` | `calloc()`, `free()` | same |
| Time | `time_ms()`, `sleep_ms()` | `CLOCK_MONOTONIC` | `GetTickCount64()` |
| Random | `random_u64(upper_bound)` | `arc4random_buf()` (macOS, BSD), `getrandom()` (Linux) | `BCryptGenRandom()` |
| Macro line IDs | `LINE_ID(base)` | token paste with `__LINE__` | same |
| Sockets (`io.c` only) | `sock_t`, `SOCK_INVALID`, `sock_close`, `sock_poll`, `sock_errno`, `SOCK_LEN` | `int`, `close()`, `poll()`, `errno` | `SOCKET`, `closesocket()`, `WSAPoll()`, `WSAGetLastError()` |

Test hooks in the wrappers: `mem_live_count` (live allocations), `thread_start_fail_in` (counts down on every
`thread_start()`, including a test's own threads, and fails at 0), `thread_join_delay_ms` (holds a join).
`sock_poll()` sleeps when it has no sockets (`WSAPoll()` rejects an empty set).

### Brace lint (A34)

Every `if`, `else`, `for`, `while`, `do` body has braces. The `lint` target runs clang-tidy
`readability-braces-around-statements` (`.clang-tidy` at the root) over the library sources with warnings as errors.
`-Wall` adds `-Wparentheses`/`-Wdangling-else` for an outer `else` binding to `critical_block()`'s `if`.

### Limits

| Name | Value | Where | Why |
| --- | --- | --- | --- |
| `MVP_MAX_TAGS` | 1024 | `lib/mvp_limits.h` | M5 |
| `MVP_RING_SIZE` | `2 * MVP_MAX_TAGS + 1024` | `lib/mvp_limits.h` | A15 reserve |
| `CIP_CONN_SIZE` | 4000 | `cip/cip_limits.h` | Connection size asked in the Large Forward Open; bounds every tag's data (M4) |
| `MVP_FRAME_MAX` | `CIP_FRAME_OVERHEAD + CIP_CONN_SIZE` = 4046 | `cip/cip_limits.h` | `tx`/`rx` size: data plus 46 bytes of EIP header, CPF and sequence number |
| `MVP_REQUEST_TIMEOUT_MS` | 5000 | `cip/cip_limits.h` | A request or setup step with no reply fails the connection |
| `MVP_RETRY_MS` | 5000 | `cip/cip_limits.h` | Fixed reconnect delay |
| `MVP_TICK_MS` | 10 | `cip/cip_limits.h` | IO thread poll timeout |
| `ATTR_STRING_MAX` | 4096 | `lib/attr.h` | Longest attribute string |

### Ceilings (deliberate simplifications)

| Simplification | Ceiling | Upgrade (Target) |
| --- | --- | --- |
| One lock | Getter-heavy app threads compete with the IO thread | Tag data lock |
| Linear scans of tags and connections | O(tags) per call, IO pass and reply | Lookup table, due-time queue |
| One request in flight, no packing | One round trip per tag per connection | Packing, several requests in flight |
| 10 ms tick, no wake socket | Up to 10 ms added on an idle connection | Wake socket |
| Broadcast to all waiters | Every waiter wakes and rescans on every change | Per-tag wait buckets |
| Log lines written under the lock | A stderr reader that stops reading stops the library | Log queue written after unlock |
| No Forward Close | The PLC holds a closed connection until its own timeout | Forward Close at close |
| `lib.c` calls CIP directly | Only one protocol | Protocol lookup table (section 16) |

## 9. Wire protocol (MVP)

EtherNet/IP (EIP) over TCP port 44818, CIP inside it. All integers little-endian. Formats match the old code in
`backup/src/libplctag/protocols/ab/`; the CIP specification volumes are in `src/external_docs/` (`CIP Vol1_3.31.pdf`,
`CIP Vol2_1.29.pdf`).

### EIP encapsulation header (24 bytes)

| Offset | Size | Field | MVP value |
| --- | --- | --- | --- |
| 0 | 2 | Command | `0x65` RegisterSession, `0x6F` SendRRData, `0x70` SendUnitData |
| 2 | 2 | Length of what follows the header | |
| 4 | 4 | Session handle | 0 in RegisterSession; then the PLC's |
| 8 | 4 | Status | 0; a reply with another value is rejected |
| 12 | 8 | Sender context | 0 for RegisterSession and SendUnitData; `conn_id_to` for the Forward Open. Replies must echo it |
| 20 | 4 | Options | 0 |

### Sequence on a connection

1. TCP connect (non-blocking; done on the first `POLLOUT`).
2. RegisterSession: protocol version 1, options 0. The reply gives the session handle (must be non-zero).
3. Large Forward Open (service `0x5B`) in SendRRData to the Connection Manager (path `20 06 24 01`): CPF with a null
   address item and an unconnected data item (`0xB2`). The request carries O->T ID 0 (the PLC picks it), our T->O ID
   (`conn_id_to`, from the process-wide counter with a random start), connection serial, vendor `0xF33D`,
   originator serial, timeout multiplier 3, RPI 1 s both ways, connection parameters `0x42000000 | 4000` (point to
   point, low priority, variable size, 4000 bytes), transport class 3 (`0xA3`), then the route path (`path` as
   port/link pairs, padded to 16-bit words) and the Message Router path `20 02 24 01`. The reply (service `0xDB`) gives
   the O->T ID (`conn_id_ot`) and must echo our T->O ID.
4. Requests: SendUnitData, CPF with a connected address item (`0xA1`, the PLC's `conn_id_ot`) and a connected data
   item (`0xB1`) holding a 16-bit sequence number and the CIP request. One request at a time; replies carry our
   `conn_id_to` and the same sequence number.
5. Close: the socket is closed. No Forward Close, no UnRegisterSession.

### CIP requests

- Read Tag `0x4C`: request path = the tag name as symbolic segments (`0x91`, length, ASCII, pad to even) and element
  segments (8, 16 or 32-bit by value) for indices; data = element count (u16). Reply: type (2 bytes for an elementary
  type, 4 for a structure with its handle) then the data.
- Write Tag `0x4D`: the same path; data = the type bytes from the create read, element count, then the data.
- Reply header: service | `0x80`, reserved, general status, extended status size in words, extended status words.
- Status mapping: one table in `cip.c` (from the old `error_codes.c`): `0x04` NOT_FOUND, `0x05` BAD_PARAM, `0x06`
  (partial transfer) TOO_LARGE, and so on; an unknown status maps to a generic error. Forward Open rejection codes are
  not mapped: any rejection fails the connection and is retried; the parser logs the code.

### Golden vectors (U12)

`src/tests/unit/golden/` holds requests and replies captured from the `release` library (v2.7.3) talking to
`ab_server`, one packet per hex file: RegisterSession, Large Forward Open, Read Tag Fragmented (`0x52`; the release
library uses it), Write Tag, and Read Tag (`0x4C`, from an `omron-njnx` capture). The README there has the
regeneration steps. The captured Forward Open reply carries the release library's sender context, so the live unit
test that replays it rewrites the context to the MVP's.

## 10. Coding guidelines

These govern all code on this branch (`docs/MVP_coding_guidelines.md`, which wins over the old
`src/external_docs/coding_guidelines.md`). Read them again after each context compaction.

### Principles

- Code is written and maintained by LLMs: optimize for reasoning, regeneration and debugging. Any file can be
  rewritten from scratch without breaking the rest.
- Simple beats clever; flat beats nested; explicit beats implicit. A review blocks code that is not extremely simple
  to read.
- First try the simplest thing that could work. Add mechanism only when a test or measurement proves it is needed;
  name the problem it solves first.
- Simplicity over speed; between CPU time and memory, spend CPU time.
- Safety (G1) wins over simplicity, size and speed. Security is on equal footing with correctness.

### Correct by construction

- No enumeration: if correctness rests on a list (callers that must take part, states, cases a check must cover),
  remove the list. Make the illegal state unrepresentable; derive facts from existing fields instead of storing them;
  make one funnel function the only way to change a thing (`op_start()`/`op_end()`, `conn_fail()`).
- No `switch` on a kind in the main logic: straight-line code, with what varies behind a table of function pointers.
- Make misuse impossible to write: opaque types, `static` functions, module-private headers, `attr_id_t` instead of
  name strings.
- One source for every fact; no parallel copies. The `attr_list.h` X-macro is the only metaprogramming.
- Prepare, then publish: run every step that can fail before anything is linked or visible; no rollback.
- Defend once, at a trust boundary: API arguments, attribute strings, app buffers, all network data. Never replace a
  bad value with a default. Never re-check our own outputs or what a type guarantees.
- Encoding and decoding are pure (no sockets, clock, threads or globals). Parsers return only checked values.
- Never hand-roll byte packing (`p[i] = v & 0xff`): every wire read and write goes through `byte_slice_t`.

### Concurrency

- One mutex `lib.mu` and one condition variable `lib.cv`; no other locks; the only atomics are the log level and the
  allocation count.
- Never hold the lock across `poll()`, a callback, a join or a sleep; never take it twice. Holding it across a thread
  start is allowed.
- Every locked region is a `critical_block()`; never `return` or `goto` out of it.
- `*_locked` functions run with the lock held and never take or release it (except `cond_wait` in the wait helper).
- API functions never call API functions. A second take returns `PLCTAG_ERR_MUTEX_LOCK`.
- No tag pointer outlives an unlock: keep IDs and call `find()` again.
- Broadcast `lib.cv` after every change someone may wait for; waiters re-check after each wake.
- Do not copy or batch items off a shared list to shorten lock time: walk the one list with a cursor.

### Memory and data

- Owned byte arrays are `byte_buf_t`; borrowed views `byte_slice_t`, never stored in a struct except a connection's
  `tx_data`/`rx_data`.
- A buffer's length lives only in its `byte_buf_t`.
- Every access to tag data goes through `byte_buf_check()`.
- Allocate with `mem_alloc()` (zeroed), free with `mem_free()`; never `malloc`/`free` directly.
- Limits: `mvp_limits.h` (library), `cip_limits.h` (CIP), `attr_list.h` (per attribute), `attr.h` (whole string).

### Platform

- No platform layer; never the old `platform.h`. Call the OS directly: inline `#ifdef _WIN32` for one or two places,
  else a small `static inline` wrapper or `#define` in `native.h`.
- Random values come from `random_u64()` in `native.c` (the OS's 64-bit source); never `rand()` or similar.
- Compiles without change on Linux, macOS, BSD and Windows.

### Files

- `.h` order: `#pragma once` (first line; never include guards), copyright header, description, system includes,
  local includes, constants and enums, opaque forward declarations, non-struct typedefs, structs, exported data,
  `extern` function declarations, one blank line at the end. Exception: `attr_list.h` has no `#pragma once`.
- `.c` order: copyright header, description, system includes, local includes (own header first), constants and enums,
  forward type declarations, typedefs, structs, static data, forward declarations of every static function, public
  functions, static functions, one blank line at the end.
- Each file includes exactly what it uses (decide by the symbols its own text names, not by whether it compiles). A
  header includes only what its own declarations need. No transitive includes, no aggregator headers.
- Every `.h` and `.c` starts with the project's copyright header (MPL 2.0 / LGPL 2 dual license, as in any existing
  source file).
- Source and build files are ASCII only.

### Types

- Only explicitly sized integers (`uint8_t` to `int64_t`). Never `int`, `short`, `long` or `ssize_t`. `size_t` for
  indexes and sizes, `bool` for flags (never `uint8_t` or `int`), `char` only for strings, `uint8_t` for bytes.
  Exceptions: arguments to standard functions that require `int`; `sock_t`, `socklen_t`, `nfds_t` through `native.h`.
- `typedef` every enum and use the enum type for parameters and returns.
- Struct fields in decreasing size; a flexible array member last.
- `const` only for unchanged strings and fixed tables.

### Functions

- Status returns: `plctag_error_code_t` inside the library; `int32_t` in the public API and public callback types.
  Other outputs through pointer parameters. Always check return values.
- `static` everything possible. Exported functions are `extern` in both the declaration and the definition, declared
  in exactly one header. `static inline` only for very short functions in headers.
- No globals except `lib` in `lib.c`, the thread-locals (thread name, `on_lib_thread`, lock flag) and the log level.
- One job per function; split long functions into named steps.

### Control flow

- Plain `if` and early returns; no chained ternaries.
- Braces on every body (the `lint` target enforces it).
- One failure path: steps in `do { ... } while(0)`, break at the first failure, clean up once after. No `goto`.
- Read sequences through a cursor (`byte_slice_t`), never by scattered positional indexing.
- Lines at most 130 columns.

### Comments and names

- `/* */` only, never `//`; multi-line comments with `*` on each line.
- Comment only invariants, assumptions and external requirements, in one plain sentence saying why. Arguments for a
  decision belong in the design documents.
- No dates or campaign marks in code or comments.
- Names say what a value is; every limit and non-obvious formula has a name or a comment.
- A deliberate simplification with a known ceiling says so and names the upgrade.

### Logging

- `pdebug(level, tag_id, ...)`; `tag_id` 0 when there is no tag. No modules.
- `DEBUG_ERROR` (fatal for the app), `DEBUG_WARN` (serious, not fatal), `DEBUG_INFO` (high-level normal operation),
  `DEBUG_DETAIL` (low-level, not high frequency), `DEBUG_SPEW` (very high frequency).
- Log at entry and exit of high-level routines and at key boundaries (API calls, connection steps, frames). Errors
  say what failed and with which values.

### Tests

- Every requirement and design facet has at least one test. Write tests with the feature.
- A non-trivial bug gets a regression test that fails first.
- Run tests in proportion to the change: the affected ones while developing, the full suite before the user commits.
- A test that checks the library's own log lines registers a logger callback and filters live, matching the emitting
  function (Target: the logger callback is M9 in the MVP; S32 captures stderr instead).

### Old-code rules that still apply

- No `port=` attribute anywhere: the port is part of `gateway` (`host:port`).
- `lib.c` stays protocol-neutral: protocol-specific checks belong in the protocol's code (`cip_attr_check()`), not in
  `lib.c`. The MVP's direct CIP calls in `lib.c` are accepted only until a second protocol arrives (section 16).
- Data-encoding attributes (`*_byte_order`, `str_*`, `write_pad_alignment_bytes`) describe the device's encoding and
  are create-only, never runtime-settable (Target).
- Client-observable behavior that real hardware would also exercise gets a command-line tool in the `--tag=<string>`
  style (`tag_rw2`, `get_identity`), usable from both the simulator and hardware runners, not a self-contained
  in-process test.

## 11. Platforms

- Linux, macOS, BSD and Windows, from the same source. Full requirements: Linux, macOS 14.4+, Windows 11+; BSD best
  effort.
- Windows: Winsock is started and stopped by the IO thread. A TCP connect to a closed port takes about 2 s to fail
  (Winsock resends the SYN after the RST); tests that count reconnects against a dead port must allow about 2.3 s per
  cycle. The library is left as is (`SIO_TCP_INITIAL_RTO` was considered and declined).
- MinGW: gcc ignores `__declspec(thread)`, so `THREAD_LOCAL` is `_Thread_local` everywhere except MSVC.
- Linux/BSD condition variables need `CLOCK_MONOTONIC` through a condattr; macOS uses
  `pthread_cond_timedwait_relative_np()`.
- Old Windows 10 may not detect a refused connection (full requirements constraint).

## 12. Building

CMake. Build outside the source tree (`../mvpbuild`, the scratchpad or `~/tmp`); `build/` in the repo may be stale.
Binaries land in `<build>/bin_dist/`.

### macOS toolchain

Homebrew gcc (`gcc-16`) with the Command Line Tools SDK. Without the `SDKROOT` export, gcc's headers do not match the
SDK and the build fails.

```sh
export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
```

### Configurations

| Build | Command | Notes |
| --- | --- | --- |
| ASan + UBSan (default) | `cmake -S . -B ../mvpbuild -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-16 -DCMAKE_CXX_COMPILER=g++-16` then `cmake --build ../mvpbuild -j8` | `USE_MEM_SANITIZERS` is on by default |
| TSan + UBSan | `cmake -S . -B ../tsanbuild -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ -DUSE_MEM_SANITIZERS=0 -DUSE_THREAD_SANITIZERS=1` | gcc on macOS has no TSan runtime; Apple clang does. Do not export `SDKROOT` for this build (ld warns about a newer SDK). Cannot combine with ASan |
| Windows (cross) | `cmake -S . -B ../winbuild -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres` | Compiles only; tests run on a Windows host |
| Lint (A34) | `cmake --build ../mvpbuild --target lint` | Needs `clang-tidy` |

- Always check the build's exit code: a failed target leaves the old binary and tests pass against old code.
- `MAX_DEBUG_LEVEL` sets `PLCTAG_COMPILE_DEBUG_LEVEL`.
- `BUILD_EXAMPLES` adds the example programs and their `mvp_old_example_*` tests.
- CMake targets for old programs that need features outside the MVP are commented out with a reason
  (`# add_subdirectory("X")  # needs Y`) in `src/tests/CMakeLists.txt`, `src/tools/CMakeLists.txt`,
  `src/examples/CMakeLists.txt` and `src/tests/unit/CMakeLists.txt`. When a feature lands, turn its programs back on.

## 13. Testing

Every requirement and facet has at least one test (`docs/MVP_tests.md` has full steps and pass criteria and the
coverage table). Run from the build directory:

| Tests | Command |
| --- | --- |
| U (unit) | `ctest -R unit` |
| Everything except the 10-minute X4 | `ctest -R "unit\|mvp_" -LE long` |
| X4 alone | `ctest -R mvp_stress_X4 -V` |
| One test | `ctest -R mvp_system_S26 -V` |
| Old programs that run against the MVP | `ctest -R mvp_old_` |

Gate for a change: the affected tests while developing; before the user commits, `-LE long` passes under both ASan
and TSan (no `Sanitizer` or `runtime error` lines), `lint` is clean, the build has no warnings, and the MinGW build
succeeds. On Linux, the Lima VM runs a smoke set with `ASAN_OPTIONS=detect_stack_use_after_return=0` (that check
costs about 50 us per call in the VM and makes the unit tests take minutes); the full suite runs on a Linux host.

### Test kinds

| Kind | Where | How it runs |
| --- | --- | --- |
| U: unit | `src/tests/unit/mvp_unit.c` | One program; `#include`s the `.c` files under test, so it reaches static functions; no threads or sockets except where named |
| S: system | `src/tests/mvp/mvp_system.c` | Public API only, against `ab_server` |
| W: white-box | `src/tests/mvp/mvp_white.c` | Like S, but reads library internals (`lib.state`, `mem_live_count`, test hooks) |
| X: stress | `src/tests/mvp/mvp_stress.c` | Long runs with random calls; X4 is labelled `long` |
| Old programs | `mvp_old_*` ctest entries | Old test programs, tools and examples that need no out-of-scope feature |

### Unit tests (U)

U1 IDs; U2 tag state and `op_start()`/`op_end()`; U3 `wait_op_locked()` by ID; U4 tag list; U5 ring basics; U6 ring
full; U7 ring reserve; U8 `ring_has()`; U9 attribute parse (M1 to M3, M7, M10); U10 connection key; U11 name
encoding; U12 frames and golden vectors (including wrong session, connection ID or sender context giving
`BAD_REPLY`); U13 `complete()` functions; U14 reply matching; U15 send order; U16 `conn_fail()` and setup steps; U17
`abort_locked()`; U18 `destroy_locked()`; U19 getters, setters, raw bytes; U20 `decode_error`, `check_lib_version`;
U21 write too large; U22 `attr_get_int()`/`attr_get_str()`; U23 malformed network input (every golden reply truncated
at every byte, every length and count corrupted); U24 `byte_buf_t`; U25 attribute table; U26 logging; U27
`critical_block()` and the lock; U28 brace lint; U29 stream buffer.

### System tests (S), white-box (W), stress (X)

| ID | Test | `ab_server` flags |
| --- | --- | --- |
| S1 | Sync create, read | |
| S2 | All types round trip | |
| S3 | Async create | `--delay-ms=200` |
| S4 | Library errors | |
| S5 | PLC error | |
| S6 | Too large | |
| S7 | Tag limit | |
| S8 | Create timeout | `--delay-ms=1000` |
| S9 | BUSY | `--delay-ms=200` |
| S10 | Read timeout | `--delay-ms=1000` |
| S11 | Abort | `--delay-ms=500` |
| S12 | Event order | |
| S13 | Commit | |
| S14 | No tearing (30 s) | |
| S15 | Callbacks call the API | |
| S16 | Destroy | `--delay-ms=2000` |
| S17 | Destroy, write in flight | `--delay-ms=500` |
| S18 | Events lost | |
| S19 | Shutdown | `--delay-ms=2000` |
| S20 | Shutdown during creates | `--delay-ms=2000` |
| S21 | Before start | no server |
| S22 | Random start ID | |
| S23 | Attributes | |
| S24 | Not implemented (M9) | |
| S25 | Connect retry | none, then `--startup-close-ms=1000` |
| S26 | Lost reply | `--no_reply=1` |
| S27 | Dropped connections | `--close-every=3` |
| S28 | Forward Open rejections | `--link_offline=2`, `--out_of_connections=2` |
| S29 | Send order | |
| S30 | Server restart | |
| S31 | Two connections, one dead | two servers |
| S32 | Logging (stderr capture) | |
| W1 | Sharing, close | |
| W2 | Reclaim (`mem_live_count` back to 0) | |
| W3 | Start, stop | |
| W4 | Start failure (`thread_start_fail_in`) | |
| X1 | API storm, 8 threads, 60 s | `--delay-ms=5 --close-every=50` |
| X2 | Storm with callbacks | as X1 |
| X3 | Shutdown storm (`thread_join_delay_ms`) | as X1 |
| X4 | Capacity: 10 servers, 100 tags each, 10 min, memory flat | |
| X5 | `userdata` lifetime (ASan) | |

### The runner

`src/tests/mvp/run_mvp_tests.py` is the ctest driver. For each test it starts `ab_server` on a free port with the
test's flags (default `--plc=ControlLogix --path=1,0` plus the standard tags), runs the test program, and stops the
server. A test program can ask the runner to stop or start its server mid-test by printing `@stop` / `@start` (S25,
S30, S31). `--old` mode runs an old program with `{PORT}` replaced in its arguments, for the `mvp_old_*` entries.
Every `mvp_old_*` entry fails on `Sanitizer|runtime error` output and may require a pass regex.

### Old programs that run against the MVP

`tag_rw2` (round trip, slot 16, missing tag, index out of bounds, `elem_count=0`, startup close, small Forward Open,
delay timeout, and one case per `ab_server --corrupt=` kind: `conn_id`, `short_cpf`, `short_cip`, `eip_cmd`,
`session`, `context`), `test_cip_ops` (abort packed, destroy in flight, many tags), `test_write_before_read`,
`test_shutdown_restart`, `test_create_shutdown_race`, `thread_stress`, `test_parallel_write`, the C++ API test, tag
name bounds, Forward Open peer close, the two export checks, and the `simple` and `async` examples. Every other old
program is off; `docs/MVP_TODO.md` groups them by the feature each waits for.

## 14. Test infrastructure and hardware

### ab_server (`src/tools/ab_server/`)

The PLC simulator behind every S, W and X test. Emulates ControlLogix (and, for the old suites, Micro800, PLC/5,
SLC, MicroLogix, Omron). Options: `--plc=`, `--path=`, `--port=`, `--tag=Name:TYPE[dims]`, `--udt=`, `--debug`.
Fault flags used by the tests:

| Flag | Effect |
| --- | --- |
| `--delay-ms=N` | Delay every reply |
| `--no_reply=N` | Drop the Nth connected request's reply |
| `--close-every=N` | Close the connection every N requests |
| `--startup-close-ms=N` | Close new connections for N ms after start |
| `--link_offline=N`, `--out_of_connections=N` | Reject the first N Forward Opens with that status |
| `--no_large_fo` | Reject the Large Forward Open |
| `--supported_size=`, `--reject_size=` | Limit or reject Forward Open sizes |
| `--dup-conn-id-tries=N` | Answer with duplicate connection IDs |
| `--corrupt=KIND` | Corrupt replies: `conn_id`, `context`, `cpf_count`, `cpf_type`, `eip_cmd`, `item_len`, `session`, `short_cip`, `short_cpf` (`pccc_reply`, `pccc_tns` for PCCC) |
| `--empty_frag`, `--random-fill` | Empty fragment replies; fill tags with random data |

Partial (0x06) replies for reads that do not fit are always on.

### Old suites (old code, and later full builds)

- Simulator: `python3 src/tests/scripts/run_simulator_tests_parallel.py <build>/bin_dist/ <logdir> --max-stress=200`
  (about 190 tests, needs every old program built, so not against the MVP).
- Hardware: `python3 src/tests/scripts/run_hardware_tests.py <build>/bin_dist/ <logdir>`. The user runs it.
- The `.sh` runners are outdated; do not use them.
- `src/tests/scripts/run_local_matrix.py` (macOS: plain, ASan, TSan jobs) and `run_local_matrix_vm.sh` (Lima VM
  `libplctag-matrix`, Ubuntu 24.04 arm64) reproduce CI locally.

### Real PLCs (user-run)

| Gateway | Path | Device | Use |
| --- | --- | --- | --- |
| 10.206.1.40 | `1,4` | ControlLogix L81E (own 1 Gbps port) | Large Forward Open; the MVP's main hardware target |
| 10.206.1.39 | `1,0` (or `1,4` to the L81) | L61 ControlLogix behind an ENBT | |
| 10.206.1.37 | `1,5` (or `1,4` to the L81) | L55 ControlLogix behind an ENBT | No Large Forward Open: out of MVP scope (M1) |
| 10.206.1.36 | | MicroLogix 1100 | Out of MVP scope; runs no program, B3 is one word: one test at a time |
| 10.206.1.38 | | PLC/5 | Out of MVP scope |

Omron: `~/Projects/aphytcomm` is a Python client known to work on real NJ/NX; it is the oracle for `ab_server`'s Omron
mode (Target).

## 15. Documentation conventions

- `docs/MVP_*.md` are the source of truth for the MVP; this document condenses them.
- Open work goes in `docs/MVP_TODO.md`, each entry with the date added. Finished items move to
  `docs/completed_fixes.md` with the date done. The old code's lists are `ephemeral_docs/TODO.md` and
  `ephemeral_docs/completed_fixes.md`; `ephemeral_docs/regression_log.md` records bugs that came back and their guard
  tests.
- Markdown is checked with markdownlint: table separator rows are `| --- |` (MD060); every code fence names a
  language, `text` when none fits (MD040).
- Plain, short sentences. No dates or campaign marks in code.

## 16. Status and roadmap

### Status (MVP)

- Phases 0 to 9 of `docs/MVP_plan.md` are done; Phase 9 (old tests against the MVP, sender-context checks) is
  uncommitted at the time of writing.
- macOS: `ctest -LE long` 76/76 under ASan and under TSan; lint clean; MinGW cross-build clean; Lima VM smoke 10/10.
- Left before the MVP is complete: run the suite on Windows, and a full run on a Linux host.

### Open TODOs (`docs/MVP_TODO.md`)

- Split the CIP calls out of `lib.c` before Modbus: map `protocol` to a protocol table (create checks, tag ops, the
  IO loop), so `lib.c` names no protocol. The old code did this with `tag_type_map` and `find_tag_create_func()`.
- Old tests waiting for out-of-scope features (table by feature).
- `tag_rw2 --type=string` loops on an error length; stop on a negative length.

### Target: next development steps

From the full requirements and architecture (`docs/backup/simplified_libplctag_*.md`), in no fixed order. Each adds
requirement IDs, facets and tests:

- The rest of the API (M9 list) and the attributes left out (section 6), keeping old names and behavior (R17).
- R15 (resizing during an operation) and LS4 (`library_state` attribute); a `STARTING` state if start-up needs it.
- Special tags: `@connection` (connection state events, statistics as information only), `@raw`, `@tags`, `@udt/N`,
  `@identity`. Without `plc`, read the Identity object to pick the family.
- More families: Micro800, PLC/5, SLC, MicroLogix, PCCC-mapped Logix, Omron NJ/NX, Modbus TCP. Modbus tags are
  handled entirely by their own handler; no global "tickler" touches them.
- Packing, fragmentation, several requests in flight, the original Forward Open fallback, Forward Close, idle
  disconnect, retry backoff, hostnames (DNS at create).
- Tag behavior: `auto_sync_*`, `read_cache_ms`, `find_or_create_tag`, `destroy_tag_after_idle_sec`, string and bit
  calls, `create_from_tag` (inherits data-encoding attributes from the source; own values override).
- Design directions decided on the old code and carried forward:
  - The IO thread owns all tag operation and connection state; API threads post requests.
  - Queue tags, not requests: a connection holds a queue of tags with work, not per-operation request buffers.
  - Connection-first creation: each protocol family owns its own setup; no shared CIP row table.
  - Timed tag behavior is a new operation kind plus the existing sorted structures, never a new tag list.
  - No runtime allocation in the long run (static pools), for years of uptime without fragmentation.
  - Unload safety: everything allocated per load is freed at unload (LabVIEW).
- Performance targets P1 to P4 apply once features land; each ceiling in section 8 lifts only when a measurement shows
  it binds.

## 17. Extending the MVP

A feature is added in this order:

1. **Requirements.** Add or change IDs in `docs/MVP_requirements.md` (reuse the full requirement's ID when there is
   one; never renumber). Move the item out of the scope "Out" table.
2. **Architecture.** Add or change facets in `docs/MVP_architecture.md` (new `A` numbers). Prefer: a new `op_kind_t`
   for a new operation; a new row in `attr_list.h` for a new attribute; a new step in `conn_steps[]` for a setup
   step; a new `tag_vtable_t` table for a new family. No new locks, lists or state enums unless a measurement proves the
   need.
3. **Tests.** Add `U`/`S`/`W`/`X` entries to `docs/MVP_tests.md` and the coverage table; write them failing first.
   Turn on old programs that the feature unblocks and add `mvp_old_*` entries for them.
4. **Code**, following section 10. Update `cmake` lists, then this document.
5. **Gate** (section 13). Move finished `MVP_TODO.md` items to `completed_fixes.md`. The user commits.

## 18. Glossary and source index

### Glossary

| Term | Meaning |
| --- | --- |
| CIP | Common Industrial Protocol: the object/service layer inside EtherNet/IP |
| EIP | EtherNet/IP encapsulation over TCP 44818 |
| CPF | Common Packet Format: the item list in SendRRData and SendUnitData |
| Forward Open (Large) | CIP service `0x54` (`0x5B` large) that opens a class 3 connection; gives connection IDs |
| O->T, T->O | Originator to target (our requests, `conn_id_ot`) and target to originator (replies, `conn_id_to`) |
| Connected messaging | Requests sent in SendUnitData on a Forward Open connection, with a sequence number |
| Packing | Several CIP requests in one Multiple Service Packet (out of MVP scope) |
| Fragmentation | Read/Write Tag Fragmented (`0x52`/`0x53`) for data larger than a packet (out of MVP scope) |
| PCCC | The older Allen-Bradley protocol (PLC/5, SLC, MicroLogix), tunneled in CIP |
| Tickler | The old library's global periodic thread; gone in the MVP |
| Commit | The copy of `data` into `write_buf` at `plc_tag_write()` |
| Funnel function | The one function allowed to make a kind of change (`op_start`, `op_end`, `conn_fail`) |
| Golden vector | A captured release-library packet used as the expected bytes in U12 |
| Ceiling | A deliberate simplification's known limit, with its named upgrade |

### Sources condensed here

| Document | Contents |
| --- | --- |
| `docs/MVP.md` | MVP overview |
| `docs/MVP_requirements.md` | Scope, requirements, API, attributes (sections 6, 7) |
| `docs/MVP_architecture.md` | Facets A1 to A34, limits, ceilings (section 8) |
| `docs/MVP_tests.md` | U, S, W, X tests and the coverage table (section 13) |
| `docs/MVP_coding_guidelines.md` | Coding rules (section 10) |
| `docs/MVP_plan.md` | Build phases 0 to 9 |
| `docs/MVP_TODO.md`, `docs/completed_fixes.md` | Open and finished work |
| `docs/backup/simplified_libplctag_requirements.md`, `..._architecture.md` | Full requirements and design (Target) |
| `src/tests/mvp/README.md` | Build and test commands (section 12) |
| `src/tests/unit/golden/README.md` | Golden vector capture |
| `.claude/AGENTS.md` | Short agent summary |
| `src/external_docs/` | Old guidelines, protocol notes, CIP specs |
| `ephemeral_docs/` | Old-code plans, TODO, regression log |
| `~/Projects/libplctag.wiki` | User-facing API and attribute docs |
