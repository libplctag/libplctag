# libplctag MVP Requirements

Full requirements: [simplified_libplctag_requirements.md](backup/simplified_libplctag_requirements.md). Scope: [MVP.md](MVP.md). Design: [MVP_architecture.md](MVP_architecture.md). Tests: [MVP_tests.md](MVP_tests.md).

The MVP implements the subset below. Requirement IDs match the full requirements; `M` IDs exist only in the MVP. Anything not listed here is out of the MVP.

## Goals

- G1. Safety is the primary goal. Where safety conflicts with simplicity, code size, memory use or speed, safety wins. Safety here means R1 (no unsafe memory access), R3 (no deadlock) and M10 (no unchecked input).

## Library-wide

- R1. No API call, in any order, from any thread, at any time, makes the library access memory unsafely. Errors are OK, faults never. Memory the app passes in is the app's responsibility.
- R2. Every API function can be called from any thread, at any time (before the library starts, while it runs, during and after shutdown), in any order. A call that cannot be done returns an error.
- R3. No sequence of API calls, from any thread including callbacks, can deadlock or livelock the library.
- R4. Callbacks fire once per event, best effort, never coalesced. The library has one callback queue for all tags. When it is full, a tag's new event is dropped and the tag's next delivered event is preceded by `PLCTAG_EVENT_EVENTS_LOST` (new event type). `DESTROYED` is never dropped.
- R5. A tag's events are delivered in the order they were raised. There is no ordering between different tags' events.
- R6. `DESTROYED` is the last callback a tag gets.
- R7. Callbacks may call any API function, subject to R9.
- R8. Applications: callbacks must not block.
- R9. A call that can block (timeout > 0, `plc_tag_shutdown()`), made from a library thread, returns `PLCTAG_ERR_NOT_ALLOWED`.
- R10. A call with no timeout parameter has completed its effect on return. Exception: `plc_tag_destroy()` from inside a callback.
- R11. A call with a timeout parameter returns at once when the timeout is 0, otherwise on completion or timeout. An operation that times out is aborted.
- R12. Operations on a tag take effect in the order the app issued them. Exception: operations outstanding when `plc_tag_destroy()` returns have no effect in the library.
- R13. Tag IDs are always positive. IDs are handed out in sequence, not reused until all positive 32-bit values have been used, and never while still live. The sequence continues across shutdown and restart within one load of the library. Each load starts the sequence at a random value.
- R14. Tag data never tears. A completed read replaces the whole of the tag's data at once; a write sends the data as it was when `plc_tag_write()` was called. Each getter or setter call sees one state or the other, never a mix.
- R16. A destroyed tag's resources are reclaimed eventually.
- R17. Attribute names ignore case and `_`, in tag strings and in the attribute calls.

## Library State

- LS1. The library is always in exactly one of these states: `STOPPED`, `RUNNING`, `SHUTTING_DOWN`.
- LS2. Transitions: `STOPPED` -> `RUNNING` when a create starts the library; `RUNNING` -> `SHUTTING_DOWN` at the start of `plc_tag_shutdown()`; `SHUTTING_DOWN` -> `STOPPED` when shutdown has finished. A start-up that fails leaves the state `STOPPED`; if a library thread had already started, the state is `SHUTTING_DOWN` while that thread is stopped, then `STOPPED`.
- LS3. Each transition is made by exactly one call, atomically.
- LS5. What calls do in each state:

| Call | `STOPPED` | `RUNNING` | `SHUTTING_DOWN` |
| --- | --- | --- | --- |
| create | starts the library | creates | `PLCTAG_ERR_NOT_ALLOWED` |
| `plc_tag_shutdown()` | `PLCTAG_STATUS_OK`, does nothing | shuts down | `PLCTAG_ERR_BUSY` |
| calls with a tag ID | `PLCTAG_ERR_NOT_FOUND` | as specified | `PLCTAG_ERR_NOT_FOUND` |
| calls that need no tag | work | work | work |

## MVP limits

- M1. `protocol` is `ab_eip` or `ab-eip`. `plc` is required and must name ControlLogix or CompactLogix, spelled as today's library accepts. A missing `plc` returns `PLCTAG_ERR_BAD_PARAM`; any other PLC type returns `PLCTAG_ERR_UNSUPPORTED`, and so does any other `protocol`. The PLC must support the Large Forward Open (firmware v20 or later).
- M2. `gateway` is an IPv4 address with an optional `:port`, default 44818. Anything else returns `PLCTAG_ERR_BAD_GATEWAY`.
- M3. `path` is required: comma-separated numbers, each 0 to 255. Anything else returns `PLCTAG_ERR_BAD_PARAM`.
- M4. A tag's data must fit in one reply. A create whose read reply is partial fails with `PLCTAG_ERR_TOO_LARGE`. A write whose request does not fit in the connection fails with `PLCTAG_ERR_TOO_LARGE`.
- M5. At most `MVP_MAX_TAGS` (1024) tags exist at once, counting destroyed tags whose `DESTROYED` has not been delivered. A create past that returns `PLCTAG_ERR_NO_RESOURCES`.
- M6. Tags with the same gateway address, port and path share one connection. The first tag opens it; it closes when its last tag is destroyed. After any connection failure, including a Forward Open rejection, the library waits a fixed delay and reconnects; a connection failure never ends a create, read or write. One request is in flight per connection. Tags waiting on a connection are sent in the order their operations started.
- M7. Only the attribute names in the Attributes table are accepted. Any other name in a tag string returns `PLCTAG_ERR_UNSUPPORTED`. Names marked ignored are accepted for compatibility: each is logged at WARN and its value is not used.
- M8. Log messages go to stderr, one line each, filtered by the global log level (0 to 5). Each line has the time, thread name, tag ID, level, source file, function and line number.
- M9. Functions outside the MVP return `PLCTAG_ERR_NOT_IMPLEMENTED` and do nothing: `plc_tag_create_from_tag()`, `plc_tag_register_callback()`, `plc_tag_register_callback_ex()`, `plc_tag_unregister_callback()`, `plc_tag_register_logger()`, `plc_tag_unregister_logger()`, `plc_tag_set_debug_module_level()`, `plc_tag_get_debug_module_level()`, `plc_tag_lock()`, `plc_tag_unlock()`, `plc_tag_set_size()`, `plc_tag_get_bit()`, `plc_tag_set_bit()`, the string functions, `plc_tag_get_byte_array_attribute()`, `plc_tag_get_attribute_size()`.
- M10. Every value that comes from outside the library is checked before use: from the app, attribute strings, names and values, offsets, sizes, buffer pointers and timeouts; from the network, frame and item lengths, counts, statuses, sender contexts, connection IDs and sequence numbers. A bad value is an error (`PLCTAG_ERR_BAD_PARAM` or the call's documented error from the app, a dropped reply and `conn_fail()` from the network); it is never replaced by a default. An attribute value that does not parse, or is out of range, fails the create. An attribute string longer than 4096 bytes fails the create with `PLCTAG_ERR_TOO_LARGE`.

## API Functions

| Function | Guarantees | Requires |
| --- | --- | --- |
| `plc_tag_decode_error()` | Returns a static string for any value, never NULL. Works in any library state. | Do not free or change the string. |
| `plc_tag_check_lib_version()` | `PLCTAG_STATUS_OK` when the major version is equal, the minor version is not greater than the library's, and, if the minor versions are equal, the patch is not greater. Otherwise `PLCTAG_ERR_UNSUPPORTED`. Works in any library state. | |
| `plc_tag_set_debug_level()`, `plc_tag_get_debug_level()` | Set and get the global log level, 0 to 5. The same value as the library attribute `debug`. Work in any library state and never start the library. | |
| `plc_tag_create()`, `plc_tag_create_ex()` | `plc_tag_create(s, t)` is `plc_tag_create_ex(s, NULL, NULL, t)`.<br>The attribute string is `name=value` pairs joined by `&`. If a name appears twice, the last value wins.<br>Library errors (bad attribute string, M1 to M3, M5, M7, no memory) return at once as a negative value, before any IO. No ID is returned and the callback is never called.<br>Async create (timeout 0): the callback gets every event of the tag, `CREATED` included. Sync create (timeout > 0): the callback gets events only once the create succeeds, starting with `CREATED`.<br>A created tag has been read once: the buffer holds the PLC's values and the size is the size of that data.<br>Timeout > 0: returns the ID once the tag is created, or the PLC's error, or `PLCTAG_ERR_TIMEOUT`. A sync create that fails or times out returns no ID; its callback is never called at all.<br>Timeout 0: returns the ID at once. The status is `PLCTAG_STATUS_PENDING` until the create ends; reads and writes return `PLCTAG_ERR_BUSY` until then. `CREATED` carries the final status.<br>Connection problems are never a create's result (M6). The create read is resent after a reconnect.<br>These end a create: the PLC's error reply; M4; `plc_tag_abort()` or `plc_tag_shutdown()`, with `PLCTAG_ERR_ABORT`.<br>A failed create is final: the status, and every later read and write, return the same error until the tag is destroyed.<br>Library state: see LS5. | A non-negative timeout. From a library thread, timeout 0 (R9). `userdata` stays valid until `DESTROYED`, or until a failed sync create returns. |
| `plc_tag_destroy()` | `PLCTAG_STATUS_OK`, or `PLCTAG_ERR_NOT_FOUND` for an ID that is not a live tag.<br>On return: the ID is dead, and later calls with it return `PLCTAG_ERR_NOT_FOUND`; the callback is not running and is never called again; `DESTROYED` has been delivered, on the callback thread.<br>An operation in progress ends first with its completion event and `PLCTAG_ERR_ABORT`, then `DESTROYED`. A request already sent may still be in flight; its reply is ignored. A write already sent may still reach the PLC. Calls waiting on the tag return `PLCTAG_ERR_ABORT`.<br>Racing a destroy by shutdown: returns only after `DESTROYED` has been delivered; `PLCTAG_ERR_NOT_FOUND` if shutdown got there first.<br>Called from inside any callback: returns without waiting. The ID is dead on return; `DESTROYED` is delivered after the current callback returns. | Free `userdata` in the `DESTROYED` callback, or after the call returns on a thread other than the callback thread. After a call from inside a callback, `userdata` is still used by `DESTROYED`.<br>Do not call it while holding a lock that the callback takes: it waits for a running callback to return, so the two would deadlock. |
| `plc_tag_shutdown()` | Returns `int32_t`.<br>Only one shutdown runs. A call while one is in progress, or while a failed start-up is being undone, returns `PLCTAG_ERR_BUSY` at once. A call when the library is stopped returns `PLCTAG_STATUS_OK` at once. From a library thread, returns `PLCTAG_ERR_NOT_ALLOWED` and does nothing.<br>Destroys every tag: each callback gets `DESTROYED` as its last callback. Creates in progress fail with `PLCTAG_ERR_ABORT`. Calls waiting on a tag return `PLCTAG_ERR_ABORT`.<br>On return: all library threads stopped, all dynamically allocated resources freed.<br>A later create starts the library again. | Nothing. Tags need not be destroyed first. |
| `plc_tag_abort()` | Aborts the operation in flight when it is called, never one started after.<br>On return, the tag has no operation in flight. The aborted operation ends with `PLCTAG_ERR_ABORT`; a reply to it is ignored. There is no `ABORTED` event: the operation's own completion event (`CREATED`, `READ_COMPLETED` or `WRITE_COMPLETED`) is delivered after the tag's earlier events, with `PLCTAG_ERR_ABORT`.<br>A pending create fails with `PLCTAG_ERR_ABORT`, and that is final.<br>`PLCTAG_STATUS_OK` when nothing is in flight. | |
| `plc_tag_read()` | Returns `PLCTAG_STATUS_OK` on success, `PLCTAG_STATUS_PENDING` with timeout 0. On timeout the read is aborted and `PLCTAG_ERR_TIMEOUT` returned.<br>When the read completes, the whole buffer is replaced at once (R14). Setter changes not yet written are lost. A reply whose data size differs from the tag's size fails the read with `PLCTAG_ERR_BAD_REPLY` and leaves the buffer unchanged.<br>Raises `READ_STARTED` and `READ_COMPLETED`.<br>While the create is pending: `PLCTAG_ERR_BUSY`. After a failed create: that error.<br>Another operation in flight on the tag: `PLCTAG_ERR_BUSY`. Nothing is queued behind an operation. | From a library thread, timeout 0. |
| `plc_tag_write()` | Commits: sends the data as it was at the call (R14). Setter calls after it go to the next write.<br>Returns and times out as `plc_tag_read()`.<br>Raises `WRITE_STARTED` and `WRITE_COMPLETED`. `WRITE_STARTED` comes after the commit, so changes made in it go to the next write.<br>Pending create, failed create and operations in flight: as `plc_tag_read()`. | From a library thread, timeout 0. |
| `plc_tag_status()` | Never blocks. `PLCTAG_STATUS_PENDING` while an operation or the create is in flight. Otherwise the result of the last operation; after a failed create, that error. `PLCTAG_ERR_NOT_FOUND` for an ID that is not a live tag. | |
| `plc_tag_get_size()` | The size of the tag's data; 0 until the create succeeds. Never waits on IO. | |
| Getters and setters: `plc_tag_get/set_{u}int{8,16,32,64}()`, `plc_tag_get/set_float{32,64}()` | Byte offsets. Values are little-endian in the tag's data, as on ControlLogix.<br>Each call sees one consistent state of the data (R14). Never waits on IO.<br>Out of bounds: getters return the type's error value (`UINT*_MAX` unsigned, `INT*_MIN` signed), setters return `PLCTAG_ERR_OUT_OF_BOUNDS`. | |
| `plc_tag_get_raw_bytes()`, `plc_tag_set_raw_bytes()` | Copy bytes unchanged between the app's buffer and the tag's data. `PLCTAG_ERR_OUT_OF_BOUNDS` past the end, `PLCTAG_ERR_NULL_PTR` for a NULL buffer. One consistent state per call (R14). | The buffer holds at least `buffer_length` bytes and does not move during the call. |
| `plc_tag_get_int_attribute()`, `plc_tag_get_int64_attribute()` | ID 0 reads library attributes. Return the default when the attribute is not supported. Never wait on IO. | |
| `plc_tag_set_int_attribute()` | ID 0, `debug`: `PLCTAG_STATUS_OK`, or `PLCTAG_ERR_OUT_OF_BOUNDS` outside 0 to 5. Any other attribute: `PLCTAG_ERR_UNSUPPORTED`. A tag ID that is not live: `PLCTAG_ERR_NOT_FOUND`. | |

## Attributes

| Attribute | Set | Guarantees |
| --- | --- | --- |
| **Library (ID 0)** | | |
| `debug` | runtime | The global log level, 0 to 5. Same as `plc_tag_set_debug_level()`. |
| `version_major`, `version_minor`, `version_patch` | read-only | The library's version. |
| **Tag string** | | |
| `protocol`, `plc`, `gateway`, `path` | string | M1 to M3. |
| `name` | string | The Logix tag: symbolic names joined by `.`, array indices as `[i]`, `[i,j]` or `[i,j,k]`, each 0 to 4294967295, `Program:<name>.` prefix allowed. A symbolic name starts with a letter or `_`, then letters, digits, `_` and `:` (`Local:1:I`). Bit access (`tag.5`) is not supported. At most 255 characters. Required. |
| `elem_count` | string, read-only | Elements read and written, default 1. |
| `elem_size` | ignored in the string; read-only | Ignored in a tag string, with a WARN log line (M7). Reads as the tag's size divided by `elem_count`. |
| `size` | read-only | Same as `plc_tag_get_size()`. |
| `debug` | string | Sets the global log level, as the library attribute. |

## Events

`CREATED`, `READ_STARTED`, `READ_COMPLETED`, `WRITE_STARTED`, `WRITE_COMPLETED`, `DESTROYED`, and the new `EVENTS_LOST`. No connection events. `ABORTED` is never sent: an aborted operation ends with its completion event. Every `*_STARTED` is followed by exactly one matching `*_COMPLETED`.
