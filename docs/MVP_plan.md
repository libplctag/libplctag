# MVP Implementation Plan

How to build the MVP described in [MVP_requirements.md](MVP_requirements.md) and [MVP_architecture.md](MVP_architecture.md), tested by [MVP_tests.md](MVP_tests.md), written to [MVP_coding_guidelines.md](MVP_coding_guidelines.md). Open items found along the way go to [MVP_TODO.md](MVP_TODO.md).

## Approach

- Bottom-up. Each phase adds files that depend only on earlier phases, and ends with its tests passing. Nothing is written ahead of the phase that tests it.
- Pure code first (no threads, no sockets), so most logic is proven by unit tests before any thread runs.
- One unit test program, `mvp_unit.c`, grows with each phase; it `#include`s the `.c` files under test.
- Each phase ends with a gate: its tests pass on macOS natively, the `lint` target is clean, the build has no warnings, and the ASan and UBSan build of the unit tests is clean. On Linux, the Lima VM runs a smoke test with `ASAN_OPTIONS=detect_stack_use_after_return=0`: that check costs about 50 µs per call there, which makes the unit tests take minutes. The full suite, with the check on, runs on a Linux host. The user commits at each gate.
- The old code in `backup/` and the `ab_server` encoders are sources of formats and ideas only. Nothing is copied in unless it already meets the guidelines; everything else is rewritten.

## Phase 0: Preparation

| Step | Work |
| --- | --- |
| 0.1 | Build the `release` branch library in a separate directory under `~/tmp`. Capture the RegisterSession, Large Forward Open, Read Tag and Write Tag requests and `ab_server`'s replies as golden vectors for U12 (MVP_TODO). |
| 0.2 | `libplctag.h`: add `PLCTAG_EVENT_EVENTS_LOST`. `PLCTAG_EVENT_ABORTED` stays defined but is never sent. |
| 0.3 | CMake: an MVP source list for `src/libplctag/lib/` (`lib.c`, `io.c`, `cip.c`, `attr.c`, `debug.c`), the `mvp_unit` test target, and an ASan/UBSan and a TSan configuration. Keep the existing guard that skips the library while `lib/` has no `.c` file. |
| 0.4 | Check `ab_server` against the S test flags: `--delay-ms`, `--no_reply`, `--close-every`, `--startup-close-ms`, `--link_offline`, `--out_of_connections`, `--no_large_fo`, and the 0x06 partial reply for a read that does not fit. Add any that are missing for CIP. |

Gate: configure and build pass with no library sources; `ab_server` runs every flag.

## Phase 1: Foundations

| File | Contents | Tests |
| --- | --- | --- |
| `mvp_limits.h`, `protocols/cip/cip_limits.h` | The `MVP_*` limits (Limits) | |
| `src/utils/native.h`, `native.c` | Mutex with the thread-local `lib_lock_held` flag, condition variable, thread, `THREAD_LOCAL`, `mem_alloc()`/`mem_free()` with the debug allocation count, `time_ms()`, socket names, `LINE_ID`, `critical_block()` (A26, A27, A31) | U27 |
| `src/utils/byte_buf.h` | `byte_buf_t` (A29) | U24 |
| `src/libplctag/protocols/cip/frame.h` | `frame_t` (A29); replaced by stream buffers in `src/utils/byte_buf.h`, file in `backup/` | U29 |
| `src/utils/debug.h`, `debug.c` | `pdebug()`, levels, one line per call (A30) | U26 |
| `.clang-tidy`, `lint` target | Already in place (A34) | U28 |

Gate: U24, U26, U27, U29 pass on both platforms; U28 (clang-tidy) passes on macOS.

## Phase 2: Attributes

| File | Contents | Tests |
| --- | --- | --- |
| `attr_list.h` | One row per attribute in the Attributes table, with every limit, the `plc` choices, and `elem_size` as `ATTR_IGNORED` | U25 |
| `attr.h`, `attr.c` | `ATTR_STRING_MAX`, `attr_find()`, `attr_parse()`, `attr_check()`, `attr_get_int()`, `attr_get_str()` (A28) | U9, U22, U25 |
| `src/libplctag/protocols/cip/cip.h`, `cip.c` | The gateway parser, the route path and tag name encoders, `cip_attr_check()` (A17, A28) | U9, U11 |

Gate: every U9 string gives its documented code; 1000 random strings pass U25. U22's encoding of a Read request comes in Phase 3.

## Phase 3: Protocol encoding

| File | Contents | Tests |
| --- | --- | --- |
| `src/libplctag/protocols/cip/cip.h`, `cip.c` | Encode RegisterSession, Large Forward Open, Read Tag, Write Tag in SendUnitData, using the Phase 2 name and path encoders; split frames; `cip_parse_reply()` into a checked `cip_reply_t`; the CIP status table from `backup/.../ab/error_codes.c` (A14, A17) | U12, U22 (encoding), U23 |

Source of ideas: `src/tools/ab_server/eip.c`, `cpf.c` and `cip.c` already encode and decode the EIP, CPF and CIP headers with `byte_slice_t`. Read them for structure and field layouts. Copy a piece only when it is already as simple as possible and fits the MVP: pure (no sockets, globals or server state), returning `plctag_error_code_t`, following [MVP_coding_guidelines.md](MVP_coding_guidelines.md), and logging only through `debug.h` (never `ab_server`'s `log.h`). Anything that does not meet that is rewritten.

Gate: encodings equal the golden vectors byte for byte; U23's 100000 malformed frames are all rejected with no sanitizer report. The fragmented read vectors (`03`, `04`, `06`) are not used: the MVP sends Read Tag (0x4C).

## Phase 4: Tag core, no threads

`lib.c`, first part: everything that runs under the lock and needs no IO thread.

| Piece | Facets | Tests |
| --- | --- | --- |
| `lib` state, tag list, `find()`, IDs | A5, A8, A33 | U1, U4 |
| `lib/tag.h`; derived tag state; `op_start()`, `op_end()`; the three operations in `protocols/cip/cip_ops.c`, `encode()` excepted | A7, A32 | U2 |
| Callback ring: `push()`, `push_destroyed()`, `ring_has()`, derived tag count | A9, A15 | U5, U6, U7, U8 |
| `wait_op_locked()` with a test hook for `cond_wait` | A6, A19 | U3 |
| `abort_locked()`, `destroy_locked()` | A20, A21 | U17, U18 (its connection check in Phase 5) |
| `tag_read_bytes()`, `tag_write_bytes()`, getters, setters, raw bytes | A22 | U19 |
| `plc_tag_decode_error()`, `plc_tag_check_lib_version()`, debug level calls | | U20 |
| `complete()` of each operation | A32 | U13 |

Gate: all listed U tests pass under ASan and UBSan.

The library target stayed off until Phase 6 completed the public API; the unit tests compile the sources directly.

## Phase 5: Connections and the IO loop, no threads

`src/libplctag/protocols/cip/io.c`, driven step by step by the unit tests. The tests use real sockets on loopback: the test plays the PLC, accepting the connection and answering with the golden replies. No fake socket layer is needed.

| Piece | Facets | Tests |
| --- | --- | --- |
| Connection list, `conn_any_tag()`, `conn_matches()`, freeing unused connections | A10, A11 | U10 |
| Setup steps, `conn_fail()` | A12 | U16 |
| `send_next_op()`, the operations' `encode()`, encode errors | A13, M4 | U15, U21 |
| Reply matching by `out_op_id` | A14 | U14 |
| One pass of the IO loop as a function the thread calls | A16 | U13, U14 to U16 through it |
| `conn_get_locked()` for create; U18's connection check | A10, A11 | U10, U18 |

U21 is part of U15: its encode error is the write too large. The IO pass releases the lock around `poll()` itself, so the tests call it inside `critical_block()`.

Gate: all U tests pass under ASan and UBSan.

## Phase 6: Threads and the public API

| Piece | Facets | Tests |
| --- | --- | --- |
| IO thread around the Phase 5 pass, with `sock_poll()` | A16 | S1 |
| Callback thread | A23 | S12, S15 |
| Start, shutdown, library state | A24, A25, LS1 to LS5 | W3, W4, S19, S20, S21 |
| `plc_tag_create()`, `plc_tag_create_ex()` | A18 | S1, S3 to S8, S22 |
| `plc_tag_read()`, `plc_tag_write()`, `plc_tag_status()`, `plc_tag_abort()` | A19, A20 | S2, S9, S10, S11, S13 |
| `plc_tag_destroy()` | A21 | S16, S17, S18 |
| Data access and attribute calls | A22, A28 | S14, S23, W1, W2 |
| M9 functions return `PLCTAG_ERR_NOT_IMPLEMENTED` | M9 | S24 |
| The library target on. The old tests, tools and examples stay off (`LIBPLCTAG_MVP_OLD_TARGETS` in the root `CMakeLists.txt`) until Phase 9 | | all S and W tests |
| `src/tests/mvp/`: `mvp_system.c` (S1 to S24), `mvp_white.c` (W1 to W4), and `run_mvp_tests.py`, which starts `ab_server` with each test's flags; one ctest entry per test | | all S and W tests |

Gate: S1 to S24 and W1 to W4 pass on macOS and Linux.

## Phase 7: Faults

No new library code is expected; failures here are fixed in Phases 4 to 6.

Done: S25 to S32 are in `mvp_system.c`; no library change was needed. `run_mvp_tests.py` gained a second server and mid-test start and stop.

Tests: S25 to S32 (reconnects, lost replies, dropped connections, Forward Open rejections, send order, server restart, two connections, logging).

Gate: all pass on macOS and Linux.

## Phase 8: Stress and platforms

| Work | Tests |
| --- | --- |
| Stress programs with a watchdog, run under ASan and UBSan, then TSan | X1, X2, X3, X5 |
| Capacity run: 10 servers, 1000 tags, 10 minutes | X4 |
| Windows build and the S, W and X tests on Windows | A26 |

Gate: the full suite passes on macOS, Linux and Windows; TSan reports nothing.

Done:

- `src/tests/mvp/mvp_stress.c` holds X1 to X5; X4 has the ctest label `long` (`ctest -LE long` leaves it out).
- The S and W programs use the `native.h` threads, mutex, atomics and time instead of POSIX threads, so all test programs build for Windows.
- X1 found `plc_tag_destroy(0)` waiting forever; fixed (completed_fixes.md).
- A MinGW cross-build found `THREAD_LOCAL` ignored under MinGW; fixed. Windows builds have been cross-compiled with MinGW only, not run; the Windows runs are open.

## Phase 9: Existing tests, tools and examples

| Work | Result |
| --- | --- |
| Triage the 71 kept test programs in `src/tests/`: each that uses only MVP functions and attributes runs against the MVP; each that needs something out of scope stays guarded in CMake, with a comment naming what it needs | A list in [MVP_TODO.md](MVP_TODO.md) of tests that wait for out-of-scope features |
| `tag_rw2`, `list_tags_cip` and the 7 examples: build the ones the MVP supports; guard the rest | Same |
| Document the build and test commands next to the CMake files | Closes the MVP_TODO item |
| Fix the Markdown lint warnings in the MVP documents | Closes the MVP_TODO item |

Gate: the MVP is complete when every test in [MVP_tests.md](MVP_tests.md) passes on all three platforms, and every requirement and facet in its coverage table has a passing test.

Done:

- Every old program builds against the MVP. With all of them on, the old simulator runner passed 116 of 533 cases; nearly every failure is a feature the MVP leaves out.
- On: test_cip_ops, test_create_shutdown_race, test_parallel_write, test_shutdown_restart, test_write_before_read, thread_stress, tag_rw2, the `simple` and `async` examples, and the unit tests test_cpp_api, test_tag_name_bounds, test_eip_forward_open_peer_close and the two export checks. Their ctest entries are `mvp_old_*` (`src/tests/mvp/CMakeLists.txt`), run through `run_mvp_tests.py --old`.
- Off: the rest, each with a comment naming what it needs; the list is in [MVP_TODO.md](MVP_TODO.md). `LIBPLCTAG_MVP_OLD_TARGETS` is gone.
- Build and test commands: `src/tests/mvp/README.md`. Markdown lint: MD040 and MD060 fixed.
- The sender context in reply headers is now checked (completed_fixes.md). `tag_rw2 --type=string` looping on an error length is in MVP_TODO.md.

## Order of risk

The riskiest parts are done early enough to change the design cheaply:

1. Phase 1: `critical_block()` and the lock flag, which every later phase uses.
2. Phase 3: wire formats; the golden vectors settle them before any IO code exists.
3. Phase 4: the wait helper and destroy, which carry the memory-safety design (A6, A21).
4. Phase 6: the callback thread and destroy waiting on it, which carry the `userdata` guarantee (X5 in Phase 8 confirms it under ASan).

A design change found in any phase is made in the MVP documents first, then in the code.
