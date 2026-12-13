# Completed Fixes

Fixes applied to the `simplified_implementation` codebase and its MVP documents, with the date each was completed. Open work is in [MVP_TODO.md](MVP_TODO.md).

## Replace `frame_t` with a `byte_buf_t` buffer and a data slice

**Completed:** 2026-12-11

**Where:** `src/utils/byte_buf.h` (was `bytes.h`), `src/utils/byte_slice.h`, `src/libplctag/protocols/cip/io.c`, `src/tests/unit/mvp_unit.c` (U29); `frame.h` moved to `backup/`.

`bytes_t` is renamed `byte_buf_t`, with its functions `byte_buf_*`. A connection's `tx` and `rx` are `byte_buf_t` buffers of `MVP_FRAME_MAX` bytes allocated by `conn_new()`; the bytes held are the slices `tx_data` and `rx_data` in `conn_t`. New helpers `byte_buf_space()`, `byte_buf_extend()` and `byte_buf_clear()`; `byte_slice_skip()` cuts the front and `byte_slice_compress()` moves the rest down. Sizing the buffers from the negotiated Forward Open is left for later.

## `.claude/AGENTS.md` pointed at the old guidelines

**Completed:** 2026-12-10

**Where:** `.claude/AGENTS.md`.

Both links now name [MVP_coding_guidelines.md](MVP_coding_guidelines.md) instead of `src/external_docs/coding_guidelines.md`.

## Sender context not checked

**Completed:** 2026-12-10

**Where:** `src/libplctag/protocols/cip/cip.c` `parse_eip_header()`, `cip_parse_forward_open_reply()`; `MVP_requirements.md` M10; tests U12, `mvp_old_tag_rw2_corrupt_context`.

Every reply header's sender context was skipped, so a reply echoing the wrong context was accepted (`ab_server --corrupt=context:100`). Each parser now requires the context its request sent: 0 for RegisterSession and SendUnitData, and the context given to the Forward Open (`conn_id_to`). A mismatch is `PLCTAG_ERR_BAD_REPLY`.

## Build and test commands

**Completed:** 2026-12-10

**Where:** `src/tests/mvp/README.md`.

The macOS toolchain, the ASan and UBSan build, the TSan build, the MinGW cross-build, the `lint` target and the ctest commands for the U, S, W and X tests.

## Untagged code fences in `MVP_architecture.md`

**Completed:** 2026-12-10

**Where:** `MVP_architecture.md`.

The eight pseudo-code fences are now `text` (MD040).

## Table pipe spacing in the MVP documents

**Completed:** 2026-12-10

**Where:** the `MVP_*.md` documents, `completed_fixes.md`, `src/tests/mvp/README.md`, `src/tests/unit/golden/README.md`.

MD060 wants each table in one spacing style. The content rows had one space around each pipe ("compact"), but the delimiter rows had none (`|---|`, "tight"), so every table was flagged. The 27 delimiter rows are now `| --- |`.

## `plc_tag_destroy(0)` waited forever

**Completed:** 2026-12-09

**Where:** `src/libplctag/lib/lib.c` `plc_tag_destroy()`; tests S21, X1.

Destroy waits while the ID has undelivered events or its callback is running (`lib.cb_running == id`). `cb_running` is 0 when no callback runs, so a destroy of ID 0 never returned, even before the library started. The X1 storm found it. Every public call that takes a tag ID now returns at once for an ID of 0 or below (the attribute calls, for which 0 is the library, for an ID below 0), so destroy never reaches the wait with 0.

## Thread-local variables shared under MinGW

**Completed:** 2026-12-09

**Where:** `src/utils/native.h` `THREAD_LOCAL`; `MVP_architecture.md` A26.

MinGW gcc ignores `__declspec(thread)` with a warning, so `lib_lock_held` and `on_lib_thread` would have been one variable for all threads. `THREAD_LOCAL` is now `__declspec(thread)` only under MSVC and `_Thread_local` everywhere else, MinGW included.

## `frame_t` too small for a full reply

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` Limits; `src/libplctag/protocols/cip/cip_limits.h`; test U12.

`MVP_FRAME_MAX` (4002) was both the Forward Open connection size and the size of `tx` and `rx`. A frame carries 46 bytes of EtherNet/IP header, CPF items and sequence number around the connected data, so a full-size reply would not have fit in `rx`. The connection size is now `CIP_CONN_SIZE` (4000, as the release library asks), and `MVP_FRAME_MAX` is `CIP_FRAME_OVERHEAD + CIP_CONN_SIZE` (4046).

## The lock held across a thread start

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` A3, A24.

A3 said the lock is never held across a thread start, while A24 starts both threads under it. Starting a thread does not wait for the new thread, so A24 was right; A3 now lists only join, poll, callbacks and sleep, and says why a start is safe.

## `conn_fail()` left bytes in `tx` and `rx`

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` A12; test U16.

After a reconnect, the rest of a half-sent request would have been sent on the new socket, and a half-received reply parsed as the start of the next frame. `conn_fail()` now clears both buffers: every byte zeroed, `len` 0.

## Error codes for unsupported attribute values

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` A28; `MVP_requirements.md` M1, M7, Attributes; `MVP.md`; test U9.

M1 promised `PLCTAG_ERR_UNSUPPORTED` for another PLC type, but the one value parser returned `PLCTAG_ERR_BAD_PARAM` for any rejected value. A CHOICE value not in its list is now `PLCTAG_ERR_UNSUPPORTED`. `use_connected_msg` is removed from the attribute list, so any use of it is `PLCTAG_ERR_UNSUPPORTED`. `elem_size` is in the list as ignored: accepted, logged at WARN, not used.

## Limits without values

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` Limits.

`MVP_FRAME_MAX`, `MVP_REQUEST_TIMEOUT_MS` and `MVP_RETRY_MS` were named but had no values. All `MVP_*` limits now have values, in one header, `mvp_limits.h`; attribute limits are in `attr_list.h`.

## CIP status mapping and golden vectors unspecified

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` A14; tests U12, U13.

The CIP status to error mapping is one table in `cip.c`, taken from the old `error_codes.c`. U12's golden vectors come from the `release` branch library, built in a separate directory under `~/tmp`.

## The lock initialized after its first use

**Completed:** 2026-12-09

**Where:** `MVP_architecture.md` A24, A26, A27.

A24 initialized `lib.mu` at the first start, but create takes `lib.mu` before it can start the library, and a POSIX error-checking mutex has no portable static initializer. `lib.mu` is now a plain mutex initialized at compile time (`PTHREAD_MUTEX_INITIALIZER`, `SRWLOCK_INIT`), and a thread-local flag in `mutex_lock()` catches a second take on the same thread. This replaces `PTHREAD_MUTEX_ERRORCHECK` and the Windows owner ID.

## Golden vectors for U12

**Completed:** 2026-12-09

**Where:** `src/tests/unit/golden/`.

Built the `release` branch library in `~/tmp/libplctag_release` and captured RegisterSession, Large Forward Open, Read Tag Fragmented and Write Tag requests and replies against `ab_server`, with packing off. The README there says how to regenerate them. The library reads ControlLogix with Read Tag Fragmented (0x52); the Read Tag (0x4C) pair was captured separately with `plc=omron-njnx`, which uses 0x4C.

## `lint` had no compile commands for the MVP sources

**Completed:** 2026-12-09

**Where:** `src/libplctag/CMakeLists.txt`, `.clang-tidy`.

The MVP `.c` files are compiled only by being included into `mvp_unit.c` until `lib.c` exists, so they had no compile commands for clang-tidy's `-p`. The `lint` target now passes the include path and `-std=c11` directly, and `.clang-tidy` checks headers under `src/` too.
