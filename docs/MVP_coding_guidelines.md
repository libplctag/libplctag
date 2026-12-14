# libplctag MVP Coding Guidelines

These rules govern all MVP code on `simplified_implementation`. They condense [coding_guidelines.md](../src/external_docs/coding_guidelines.md); where the two differ, this file wins, because it follows the MVP's choices ([MVP_architecture.md](MVP_architecture.md), cited as `A<n>`). Read it again after each context compaction.

## Principles

- Code is written and maintained by LLMs. Optimize for reasoning, regeneration and debugging: deterministic, testable, predictable. Any file can be rewritten from scratch without breaking the rest.
- Simple beats clever; flat beats nested; explicit beats implicit. Readability is a requirement, and a review blocks code that is not extremely simple to read.
- First try the simplest thing that could work. Add mechanism only when a test or measurement proves it is needed; name the problem it solves first.
- Simplicity over speed. Between CPU time and memory, spend CPU time: derive values again instead of storing copies (A28).
- Safety is the primary goal (G1): no unsafe memory access, no deadlock, no unchecked input. It wins over simplicity, size and speed.
- Security is on equal footing with correctness.

## Correct by construction

- No enumeration. If correctness rests on a list (callers that must take part, states a value can take, cases a check must cover), remove the list:
  - make the illegal state unrepresentable;
  - derive the fact from fields that already exist instead of storing it beside them (A7, A9, A11);
  - make one funnel function the only way to change a thing (`op_start()`/`op_end()`, `conn_fail()`).
- No `switch` on a kind in the main logic. Write straight-line code; put what varies behind a table of function pointers (A12, A32).
- Make misuse impossible to write, not checked for: opaque types, `static` functions, module-private headers, `attr_id_t` instead of name strings.
- One source for every fact. No parallel copies that must change together. The one generator in the MVP is the `attr_list.h` X-macro (A28); it is the only exception to "no metaprogramming".
- Prepare, then publish: run every step that can fail (checks, allocations) before anything is linked or made visible; linking cannot fail, so there is no rollback (A18).
- Defend once, at a trust boundary: API arguments, attribute strings, app buffers, and all network data (M10). Never replace a bad value with a default. Never re-check our own outputs or what a type guarantees.
- Encoding and decoding are pure: no sockets, clock, threads or globals. `cip.c` and `attr.c` take input as arguments and return a result (A17, A28). Parsers return only checked values.

## Concurrency

- One mutex `lib.mu` and one condition variable `lib.cv` guard all library state (A2). No other locks; the only atomics are in logging (the level, the module levels, the logger state and its active count, A30) and the debug allocation count.
- The lock is never held across `poll()`, a callback, a thread join or a sleep, and is never taken twice (A3). Holding it across a thread start is allowed.
- Every locked region is a `critical_block(&lib.mu) { ... } else { ... }` (A31). Never `return` or `goto` out of the block.
- Functions named `*_locked` run with the lock held and never take or release it, except through `cond_wait` in the wait helper (A33).
- API functions never call API functions; shared code is a `_locked` function. The lock is not recursive; a second take returns `PLCTAG_ERR_MUTEX_LOCK` (A27).
- No tag pointer outlives an unlock. Code that releases the lock keeps IDs, not pointers, and calls `find()` again (A6).
- Broadcast `lib.cv` after every change someone may wait for; waiters re-check their condition after each wake (A4).

## Memory and data

- Owned byte arrays are `byte_buf_t`; borrowed views are `byte_slice_t` and are never stored in a struct (A29), except a connection's `tx_data`/`rx_data`, the view of the bytes held in its own `tx`/`rx` buffer.
- A buffer's length lives only in its `byte_buf_t`. No separate size field.
- Every access to tag data goes through `byte_buf_check()`; every wire read and write goes through `byte_slice_t`.
- Allocate with `mem_alloc()` (zeroed) and free with `mem_free()` (A26).
- The `MVP_*` limits are in `mvp_limits.h` (library) and `protocols/cip/cip_limits.h` (CIP); all attribute limits are in `attr_list.h`, and the whole-string limit in `attr.h`.

## Platform

- No platform layer; never use the old `platform.h`. Call the OS directly (A26).
- Where Linux, BSD, macOS and Windows differ: inline `#ifdef _WIN32` for one or two places, otherwise a small `static inline` wrapper or `#define` in `native.h`.
- Random values come from `random_u64()` in `native.c`, the OS's 64-bit source; never `rand()` or similar.
- All code compiles without change on Linux, macOS, BSD and Windows.

## Files

- `.h` order: `#pragma once` (first line, never include guards), copyright header, description, system includes, local includes, constants and enums, opaque forward declarations, non-struct typedefs, structs, exported data, `extern` function declarations, one blank line at the end.
  - Exception: `attr_list.h` has no `#pragma once`, because it is included once per expansion.
- `.c` order: copyright header, description, system includes, local includes (its own header first), constants and enums, forward type declarations, typedefs, structs, static data, forward declarations of every static function, public functions, static functions, one blank line at the end.
- Each file includes exactly what it uses. A header includes only what its own declarations need. Never rely on a transitive include; no aggregator headers.
- Every `.h` and `.c` file starts with this header (after `#pragma once` in a `.h`):

```c
/***************************************************************************
 *   Copyright (C) 2026 by Kyle Hayes                                      *
 *   Author Kyle Hayes  kyle.hayes@gmail.com                               *
 *                                                                         *
 * This software is available under either the Mozilla Public License      *
 * version 2.0 or the GNU LGPL version 2 (or later) license, whichever     *
 * you choose.                                                             *
 *                                                                         *
 * MPL 2.0:                                                                *
 *                                                                         *
 *   This Source Code Form is subject to the terms of the Mozilla Public   *
 *   License, v. 2.0. If a copy of the MPL was not distributed with this   *
 *   file, You can obtain one at http://mozilla.org/MPL/2.0/.              *
 *                                                                         *
 *                                                                         *
 * LGPL 2:                                                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU Library General Public License as       *
 *   published by the Free Software Foundation; either version 2 of the    *
 *   License, or (at your option) any later version.                       *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this program; if not, write to the                 *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************/
```

## Types

- Only explicitly sized integers: `uint8_t` to `int64_t`. Never `int`, `short` or `ssize_t`. `size_t` for indexes and sizes, `bool` for flags, `char` only for strings (assume nothing about its sign), `uint8_t` for bytes.
  - Exceptions: arguments to standard functions that require `int`; `sock_t`, `socklen_t`, `nfds_t` through `native.h`.
- `typedef` every enum and use the enum type for parameters and return values.
- Struct fields in decreasing size; a flexible array member stays last.
- `const` only for strings that are not changed and for fixed tables.

## Functions

- A function that returns a status returns `plctag_error_code_t` inside the library and `int32_t` in the public API and public callback types. Every other output goes through a pointer parameter.
- Always check return values.
- `static` everything possible. Exported functions are `extern` on both the declaration and the definition, declared in exactly one header. `static inline` only for very short functions in headers.
- No globals except the one `static` library state `lib` in `lib.c` (A2), the thread-local thread name (A1) and lock flag (A27), and the log level (A30). Pass everything else as parameters.
- One job per function; split a long function into named steps.

## Control flow

- Plain `if` statements and early returns. No chained ternaries or nested conditionals that compute a value.
- Every `if`, `else`, `for`, `while` and `do` body has braces; the `lint` target enforces it (A34).
- One failure path per function: a multi-step function runs its steps in `do { ... } while(0)`, breaks out at the first failure, and cleans up once after the block. No `goto`.
- Read a sequence through a cursor (`byte_slice_t`), or destructure it after one length check; never by scattered positional indexing.
- Lines at most 130 columns.

## Comments and names

- `/* */` only, never `//`. Multi-line comments put `*` at the start of each line.
- Comment only invariants, assumptions and external requirements; one plain sentence saying why. The argument for a decision belongs in the design doc.
- Names say what a value is; a constant is named for its concept; every limit and non-obvious formula has a name or a comment saying why.
- A deliberate simplification with a known ceiling says so and names the upgrade (Ceilings in [MVP_architecture.md](MVP_architecture.md)).

## Logging

- `pdebug(level, tag_id, ...)` from `debug.h` (A30). No modules.
- Levels: `DEBUG_ERROR` (fatal for the application), `DEBUG_WARN` (serious, not fatal), `DEBUG_INFO` (high-level normal operation), `DEBUG_DETAIL` (low-level, not high frequency), `DEBUG_SPEW` (very high frequency).
- Log at entry and exit of high-level routines, and with detail at key boundaries (API calls, connection steps, frames). Make errors explicit: say what failed and with which values.
- `tag_id` is the tag's ID, or 0 when there is none.

## Changing code

- Change as little as possible: only what the task requires.
- A bug or logic error found outside the task is reported with its file and line, and fixed only after discussion.
- Put new code in the module whose knowledge it uses.
- Fix the tool, not around it: when a tool or rule is inadequate, propose changing it and state what the gap costs.
- Ask, don't assume; flag uncertainty.

## Documents

- Specs describe the target design in the present tense and are edited in place when it changes.
- Mark what is unproven as provisional, with what would settle it and the default.
- Open work is in [MVP_TODO.md](MVP_TODO.md), each entry with the date added. A finished item moves to [completed_fixes.md](completed_fixes.md) with the date completed.
- No temporal or campaign marks in code or docs; the TODO and completed-fix dates are the exception.

## Code and tests

- Source and build files are ASCII only; Markdown prose is exempt.
- Every requirement and design facet has at least one test ([MVP_tests.md](MVP_tests.md)). Write tests with the feature.
- For a non-trivial bug, write a regression test first, see it fail, then fix and see it pass.
- Run tests in proportion to the change: the affected tests while developing, the full suite once before committing.
