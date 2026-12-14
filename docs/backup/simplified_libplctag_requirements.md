# Simplified libplctag Requirements

Design: [simplified_libplctag_architecture.md](simplified_libplctag_architecture.md)

## Goals

- simplest thing that could possibly work
- maintain the current API contract

Each requirement keeps today's documented behavior unless marked **Change** or **Open**.

## Library-wide Requirements

- R1. No API call, in any order, from any thread, at any time, makes the library access memory unsafely. This includes calls that resize a tag's buffer. Errors are OK, faults never. Memory the app passes in is the app's responsibility.
- R2. Every API function can be called from any thread, at any time (before the library starts, while it starts, while it runs, during and after shutdown), in any order. A call that cannot be done returns an error.
- R3. No sequence of API calls, from any thread including callbacks, can deadlock or livelock the library.
- R4. Callbacks fire once per event, best effort, never coalesced. Why: apps depend on it. The library has one callback queue for all tags. When it is full, a tag's new event is dropped and the tag's next delivered event is preceded by an "events lost" event (new event type); apps must handle it. Why: no library thread blocks on a slow callback.
- R5. A tag's events are delivered in the order they were raised. There is no ordering between different tags' events.
- R6. `DESTROYED` is the last callback a tag gets.
- R7. Callbacks may call any API function, subject to R9.
- R8. Applications: callbacks must not block. Why: they run on library threads.
- R9. A call that can block (timeout > 0, `plc_tag_lock()`, `plc_tag_shutdown()`), made from a library thread, returns `PLCTAG_ERR_NOT_ALLOWED`. Why: lowers the risk of an app breaking R8.
- R10. A call with no timeout parameter has completed its effect on return. Exception: `plc_tag_destroy()` from inside a callback.
- R11. A call with a timeout parameter returns at once when the timeout is 0, otherwise on completion or timeout. An operation that times out is aborted.
- R12. Operations on a tag take effect in the order the app issued them. Exception: operations outstanding when `plc_tag_destroy()` returns have no effect in the library.
- R13. Tag IDs are always positive. Why: negative values are error codes. ID 0 means the library. IDs are handed out in sequence, not reused until all positive 32-bit values have been used, and never while still live. The sequence continues across shutdown and restart within one load of the library. **Change.** Each load starts the sequence at a random value, so an ID kept across an unload and reload (LabVIEW) rarely matches a new tag.
- R14. Tag data never tears. A completed read replaces the whole of the tag's data at once; a write sends the data as it was when the write was issued (`plc_tag_write()`, or when the auto-sync write delay expires). Each getter or setter call sees one state or the other, never a mix. Several getter calls in a row can straddle a read's completion. Why: apps read and write multi-field structures.
- R15. Changing a tag's size while an operation is in flight never corrupts that operation.
- R16. A destroyed tag's resources are reclaimed eventually.
- R17. Existing attributes are part of the API and keep their names and behavior. Attribute names ignore case and `_`, in tag strings and in the attribute calls.

### Library State

- LS1. The library is always in exactly one of these states: `STOPPED`, `STARTING`, `RUNNING`, `SHUTTING_DOWN`.
- LS2. Transitions:
  - `STOPPED` -> `STARTING`: the first call that needs the library running (a create).
  - `STARTING` -> `RUNNING` when start-up succeeds; `STARTING` -> `STOPPED` when it fails.
  - `RUNNING` -> `SHUTTING_DOWN`: the start of `plc_tag_shutdown()`.
  - `SHUTTING_DOWN` -> `STOPPED`: when shutdown has finished.
- LS3. Each transition is made by exactly one call, atomically.
- LS4. **Change.** Apps can read the state at any time with the library attribute `library_state`. It never blocks and never starts the library.
- LS5. What calls do in each state:

| Call | `STOPPED` | `STARTING` | `RUNNING` | `SHUTTING_DOWN` |
|---|---|---|---|---|
| create (all three) | starts the library | waits for start-up | creates | `PLCTAG_ERR_NOT_ALLOWED` |
| `plc_tag_shutdown()` | `PLCTAG_STATUS_OK`, does nothing | `PLCTAG_ERR_BUSY` | shuts down | `PLCTAG_ERR_BUSY` |
| calls with a tag ID | `PLCTAG_ERR_NOT_FOUND` | `PLCTAG_ERR_NOT_FOUND` | as specified | `PLCTAG_ERR_NOT_FOUND` |
| calls that need no tag (see the function table) | work | work | work | work |

## API Functions

"Requires" is what the app must do. Errors not listed follow `libplctag.h`.

| Function | Guarantees | Requires |
|---|---|---|
| `plc_tag_decode_error()` | Returns a static string for any value, never NULL. Works in any library state. | Do not free or change the string. |
| `plc_tag_check_lib_version()` | `PLCTAG_STATUS_OK` when the major version is equal, the minor version is not greater than the library's, and, if the minor versions are equal, the patch is not greater. Otherwise `PLCTAG_ERR_UNSUPPORTED`. Works in any library state. | |
| `plc_tag_set_debug_level()`, `plc_tag_get_debug_level()` | Set and get the global log level, 0 to 5. The same value as the library attribute `debug`. Work in any library state and never start the library. | |
| `plc_tag_set_debug_module_level()`, `plc_tag_get_debug_module_level()` | Set and get one module's log level. `PLCTAG_ERR_BAD_PARAM` for a module or level out of range. Work in any library state. | |
| `plc_tag_register_logger()`, `plc_tag_unregister_logger()` | One logger for the library. A second register returns `PLCTAG_ERR_DUPLICATE`; unregister with none returns `PLCTAG_ERR_NOT_FOUND`. Messages are filtered by the log level. The message string belongs to the library and is valid only during the call. After unregister returns, the logger is not running and is never called again (R10). Work in any library state. **Open:** which threads call it, whether calls overlap, which API functions it may call, whether shutdown unregisters it (today it does). | The logger is thread-safe and does not block. Copy the message to keep it. |
| `plc_tag_create()`, `plc_tag_create_ex()` | `plc_tag_create(s, t)` is `plc_tag_create_ex(s, NULL, NULL, t)`.<br>The attribute string is `name=value` pairs joined by `&`. If a name appears twice, the last value wins. Values are kept exactly as given.<br>Library errors (bad attribute string, unsupported protocol or PLC type, no memory, no free tag slot) return at once as a negative value, before any IO, in both modes. No ID is returned and the callback is never called.<br>The callback is registered before the tag's first event and gets every event, `CREATED` included.<br>After the API break, the create functions are the only way to set the callback and `userdata`. They are never changed or cleared; `DESTROYED` is the last call.<br>A created tag has been checked against the device: connected and read once, so the buffer holds the PLC's values. Exceptions are in the special tag table; Modbus tags do no read.<br>Timeout > 0: returns the ID once the tag is created, or the PLC's error, or `PLCTAG_ERR_TIMEOUT`. A sync create that fails or times out returns no ID; its callback is never called after the call returns and gets no `DESTROYED`.<br>Timeout 0: returns the ID at once. The status is `PLCTAG_STATUS_PENDING` until the create ends; reads and writes return `PLCTAG_ERR_BUSY` until then. `CREATED` carries the final status.<br>**Change.** A `gateway` given as a hostname that needs a new connection is resolved inside the call, and the call may block for the lookup, even with timeout 0 and past a timeout > 0. Apps use an IP address for async creates and for creates from callbacks (R8). A failed lookup fails the create with `PLCTAG_ERR_BAD_GATEWAY`, in both modes, with no ID; it is never retried.<br>Connection problems are never a create's result. Refused, dropped and timed-out connections and lost replies are retried, and the create read is resent after a reconnect.<br>These end a create: the PLC's error reply (tag not found, route not found, no privilege); a Forward Open rejection, which fails every tag waiting on that connection (a refusal for lack of connections or size is retried instead); `plc_tag_abort()` or `plc_tag_shutdown()`, with `PLCTAG_ERR_ABORT`.<br>A failed create is final: the status, and every later read and write, return the same error until the tag is destroyed.<br>Tags share a connection when they give the same `gateway`, `path` and `connection_group_id`, and on AB EIP and Omron the same `use_connected_msg` when `plc` is given. The first tag creates the connection. A tag that asks for a different `use_connected_msg` fails with `PLCTAG_ERR_BAD_PARAM`.<br>**Change.** Shared connection settings in the string apply only when this create makes the connection. Otherwise they are ignored with a warning in the log; `plc_tag_set_int_attribute()` changes them.<br>Data encoding attributes are set only at create. Nothing is inherited from other tags on the connection.<br>With `find_or_create_tag=1`, see that attribute.<br>Library state: see LS5. | A non-negative timeout. From a library thread, timeout 0 (R9). `userdata` stays valid until `DESTROYED`, or until a failed sync create returns. |
| `plc_tag_create_from_tag()` | The new tag uses the source tag's connection. It never looks up or opens a connection.<br>The source can be a data tag or an `@connection` tag, and so can the new tag. A source with no connection (system tags) returns `PLCTAG_ERR_NOT_ALLOWED`. A source ID that is not a live tag returns `PLCTAG_ERR_NOT_FOUND`.<br>**Change.** Connection attributes (`protocol`, `gateway`, `path`, `plc`, `connection_group_id`, `use_connected_msg`) take the connection's values. One given in the string that differs from the connection's value fails the create with `PLCTAG_ERR_BAD_PARAM`.<br>The new tag takes the source's data encoding attributes. Any of them in the string overrides the source's value.<br>`find_or_create_tag=1` returns `PLCTAG_ERR_NOT_ALLOWED`.<br>The source can be destroyed as soon as the call returns, even while the new tag's create is still pending. The new tag keeps the connection.<br>**Open.** A source whose own create is still pending: allowed, wait for it, or `PLCTAG_ERR_BUSY`.<br>Otherwise as `plc_tag_create_ex()`. | As `plc_tag_create_ex()`. |
| `plc_tag_destroy()` | `PLCTAG_STATUS_OK`, or `PLCTAG_ERR_NOT_FOUND` for an ID that is not a live tag.<br>On return: the ID is dead, and later calls with it return `PLCTAG_ERR_NOT_FOUND`; the callback is not running and is never called again; `DESTROYED` has been delivered, on the callback thread.<br>Operations outstanding have no effect in the library. A request already sent may still be in flight; its reply is ignored. A write already sent may still reach the PLC.<br>A tag shared through `find_or_create_tag` is destroyed for every holder.<br>Racing a destroy by the library (`destroy_tag_after_idle_sec`, shutdown): returns only after `DESTROYED` has been delivered; `PLCTAG_ERR_NOT_FOUND` if the library got there first.<br>Called from inside any callback: returns without waiting. The ID is dead on return; `DESTROYED` is delivered after the current callback returns. Exception to R10. | Free `userdata` only after the call returns. |
| `plc_tag_shutdown()` | **Change.** Returns `int32_t`.<br>Only one shutdown runs. A call while one is in progress, or while the library is starting, returns `PLCTAG_ERR_BUSY` at once. A call when the library is stopped returns `PLCTAG_STATUS_OK` at once. From a library thread, returns `PLCTAG_ERR_NOT_ALLOWED` and does nothing.<br>Destroys every open tag: each callback gets `DESTROYED` as its last callback, on the callback thread. Creates in progress fail with `PLCTAG_ERR_ABORT`. Calls waiting on a tag return `PLCTAG_ERR_ABORT`. Nothing reconnects.<br>On return: all threads stopped, all dynamically allocated resources freed. Why: LabVIEW unloads and reloads the library in-process.<br>During and after shutdown, creates return `PLCTAG_ERR_NOT_ALLOWED` and calls with a tag ID return `PLCTAG_ERR_NOT_FOUND`.<br>A later create starts the library again. | Nothing. Tags need not be destroyed first. |
| `plc_tag_register_callback()`, `plc_tag_register_callback_ex()` | Deprecated; removed at the next API break (`TODO.md`). Pass the callback to `plc_tag_create_ex()` or `plc_tag_create_from_tag()` instead.<br>One callback per tag. A second returns `PLCTAG_ERR_DUPLICATE`. The `_ex` form passes `userdata` to every call.<br>Events raised while no callback is registered are dropped, and never go to a callback registered later. | `userdata` stays valid until unregister or destroy returns. Managed memory is pinned. |
| `plc_tag_unregister_callback()` | Deprecated; removed at the next API break (`TODO.md`). Until then:<br>`PLCTAG_ERR_NOT_FOUND` when no callback is registered.<br>On return, the callback is not running and is never called again. From inside any callback, it returns without waiting; that tag's callback is not called again after the current callback returns. | Free `userdata` only after the call returns. |
| `plc_tag_lock()`, `plc_tag_unlock()` | Deprecated; removed at the next API break (`TODO.md`). The lock excludes only other callers of `plc_tag_lock()`. The library never takes it, so it does not stop the library changing the tag's data. `plc_tag_lock()` from a library thread returns `PLCTAG_ERR_NOT_ALLOWED`. | |
| `plc_tag_abort()` | **Change.** Aborts the operation in flight when it is called, never one started after.<br>On return, the tag has no operation in flight. The aborted operation ends with its own completion event and `PLCTAG_ERR_ABORT`; a reply to it is ignored. `ABORTED` is never sent.<br>A pending create fails with `PLCTAG_ERR_ABORT`, and that is final.<br>`PLCTAG_STATUS_OK` when nothing is in flight.<br>**Open.** Mechanism (clear the operation word and bump its generation), and which thread delivers `ABORTED`. | |
| `plc_tag_read()` | Returns `PLCTAG_STATUS_OK` on success, `PLCTAG_STATUS_PENDING` with timeout 0. On timeout the read is aborted and `PLCTAG_ERR_TIMEOUT` returned.<br>When the read completes, the whole buffer is replaced at once (R14). Setter changes not yet written are lost.<br>Raises `READ_STARTED` and `READ_COMPLETED`.<br>With `read_cache_ms`, a read inside the cache period returns `PLCTAG_STATUS_OK` with no IO and no refresh.<br>While the create is pending: `PLCTAG_ERR_BUSY`. After a failed create: that error. On `@connection`: `PLCTAG_ERR_NOT_IMPLEMENTED`.<br>While an auto-sync write is scheduled or in flight (see `auto_sync_write_ms`): `PLCTAG_ERR_BUSY`.<br>Another operation in flight on the tag, from the app or an auto read: `PLCTAG_ERR_BUSY`. Nothing is queued behind an operation. | From a library thread, timeout 0. |
| `plc_tag_write()` | Commits: sends the data as it was at the call (R14). Setter calls after it go to the next write.<br>Returns and times out as `plc_tag_read()`.<br>Raises `WRITE_STARTED` and `WRITE_COMPLETED`. **Change.** `WRITE_STARTED` comes after the commit, so changes made in it go to the next write.<br>Logix: when the tag's type is not yet known, a read of the type is done first. That read does not change the buffer.<br>Pending create, failed create, `@connection` and operations in flight: as `plc_tag_read()`. | From a library thread, timeout 0. Finish all changes before the call. |
| `plc_tag_status()` | Never blocks. `PLCTAG_STATUS_PENDING` while an operation or the create is in flight. Otherwise the result of the last operation or getter, whichever came last; after a failed create, that error. `PLCTAG_ERR_NOT_FOUND` for an ID that is not a live tag. | |
| `plc_tag_get_size()` | The size of the app's view of the data. Never waits on IO. | |
| `plc_tag_set_size()` | Any tag, as today. Limiting it to `@raw` waits for an API break (`TODO.md`).<br>Returns the previous size. `PLCTAG_ERR_BUSY` while an operation is in flight. `PLCTAG_ERR_BAD_PARAM` for a negative size. Added bytes have undefined contents. | |
| Getters and setters: `plc_tag_get/set_{u}int{8,16,32,64}()`, `plc_tag_get/set_float{32,64}()`, `plc_tag_get/set_bit()` | Byte offsets (bit offsets for the bit calls). Values convert between host order and the tag's byte order attributes.<br>Each call sees one consistent state of the data (R14). Never waits on IO.<br>Out of bounds: getters return the type's error value (`UINT*_MAX` unsigned, `INT*_MIN` signed) and set the status to `PLCTAG_ERR_OUT_OF_BOUNDS`, since a getter has no other way to report it. Every getter sets the status: `PLCTAG_STATUS_OK` when it succeeds. Not while an operation or the create is in flight, and not after a failed create. Setters return `PLCTAG_ERR_OUT_OF_BOUNDS`.<br>A setter on an auto-write tag marks it dirty (see `auto_sync_write_ms`).<br>Bit calls work on any integer tag. On a bit tag, a write changes only that bit. | |
| Integer calls with a status: `plc_tag_get/set_uint_ex()`, `plc_tag_get/set_int_ex()` | `size_bits` 8, 16, 32 or 64; `byte_order` a `plctag_byte_order_t`: TAG (the tag's byte order for that size), LITTLE or BIG. The getters return the status and the value through a pointer, written only on success; the signed getter sign-extends to 64 bits. A setter value that does not fit is `PLCTAG_ERR_TOO_LARGE`.<br>Never change the tag status. `PLCTAG_ERR_BUSY` while an operation or the create is in flight; a bad size or order `PLCTAG_ERR_BAD_PARAM`. | |
| `plc_tag_get_raw_bytes()`, `plc_tag_set_raw_bytes()` | Copy bytes unchanged between the app's buffer and the tag's data. `PLCTAG_ERR_OUT_OF_BOUNDS` past the end, `PLCTAG_ERR_NULL_PTR` for a NULL buffer, `PLCTAG_ERR_BAD_PARAM` for length 0, `PLCTAG_ERR_UNSUPPORTED` on bit tags. One consistent state per call (R14). | The buffer holds at least `buffer_length` bytes and does not move during the call. |
| `plc_tag_get_string()`, `plc_tag_set_string()`, `plc_tag_get_string_length()`, `plc_tag_get_string_capacity()`, `plc_tag_get_string_total_length()` | Use the tag's `str_*` attributes. `plc_tag_get_string()` copies a NUL-terminated C string, truncated to fit. `plc_tag_set_string()` returns `PLCTAG_ERR_TOO_LARGE` past the capacity; with `allow_field_resize`, it may resize the data inside the call, as one consistent change (R14).<br>`PLCTAG_ERR_UNSUPPORTED` for a tag with no string definition or a bit tag, `PLCTAG_ERR_NO_DATA`, `PLCTAG_ERR_OUT_OF_BOUNDS`, `PLCTAG_ERR_NULL_PTR`. | The buffer has room for the NUL and does not move during the call. |
| `plc_tag_get_int_attribute()`, `plc_tag_get_int64_attribute()`, `plc_tag_get_byte_array_attribute()`, `plc_tag_get_attribute_size()` | ID 0 reads library attributes. Return the default when the attribute is not supported; each integer getter returns the default for the other width. `plc_tag_get_byte_array_attribute()` returns the bytes copied, `PLCTAG_ERR_TOO_SMALL` or `PLCTAG_ERR_UNSUPPORTED`; a string includes its NUL. `plc_tag_get_attribute_size()` returns the byte size (4 or 8 for integers). Never wait on IO. | |
| `plc_tag_set_int_attribute()` | ID 0 sets library attributes. `PLCTAG_STATUS_OK`, `PLCTAG_ERR_UNSUPPORTED` (not supported or read-only), `PLCTAG_ERR_NOT_FOUND`, `PLCTAG_ERR_OUT_OF_BOUNDS` (illegal value). The effect is complete on return (R10). A connection setting set through any tag on the connection changes it for all of them. | |

## Attributes

"Set" is where a value can be given: **string** (the tag string, at create), **runtime** (`plc_tag_set_int_attribute()`), or **read-only**. Ranges, defaults and per-protocol details not listed here are as in the wiki (R17).

| Attribute | Set | Guarantees |
|---|---|---|
| **Library (ID 0)** | | |
| `debug` | runtime | The global log level, 0 to 5. Same as `plc_tag_set_debug_level()`. |
| `debug_level` | runtime | Deprecated spelling of `debug`. |
| `version_major`, `version_minor`, `version_patch` | read-only | The library's version. |
| `library_state` | read-only | **Change.** New. The library state (LS1), as a public enum `plctag_lib_state_t` in `libplctag.h`. |
| **Connection identity** | | |
| `protocol` | string | `ab_eip` / `ab-eip`, `modbus_tcp` / `modbus-tcp`, or `system`. |
| `gateway` | string | `host[:port]`. Part of the sharing key. |
| `gateway_port` | read-only | The TCP port the connection uses. AB EIP and Omron. |
| `path` | string | The route to the device. Part of the sharing key. |
| `plc` | string | The PLC type. Optional for CIP: without it the library reads the device's Identity object. `cpu` is a deprecated spelling. |
| `connection_group_id` | string | Part of the sharing key: tags with different groups never share a connection. |
| `share_session` | string | Deprecated; logs a warning. 0 is the same as a group of its own. |
| `use_connected_msg` | string | Belongs to the connection. Part of the sharing key when `plc` is given. A tag that asks for the other value fails with `PLCTAG_ERR_BAD_PARAM`. |
| **Connection settings (shared: set by the create that makes the connection, then by `plc_tag_set_int_attribute()` through any tag on it; the latest set wins)** | | |
| `connection_inactivity_timeout_ms` | string, runtime | Idle time before the connection closes. 100 to 30000, default 30000. Out of range is clamped with a warning; a runtime set also returns `PLCTAG_ERR_OUT_OF_BOUNDS`. Takes effect at once. |
| `connection_retry_max_delay_ms` | string, runtime | The ceiling of the growing wait between reconnect attempts. 100 to 300000, default 10000. Clamped as above. Applies from the next attempt. |
| `conn_only_use_old_forward_open` | string, runtime | AB EIP and Omron. 1 uses only the original Forward Open. Applies at the next reconnect from scratch. Not clamped: other values are ignored in a string, refused by a set. |
| `max_requests_in_flight` | string, runtime | Modbus TCP. 1 to 16, default 1. Raised: at once. Lowered: no new request until the count drops below it. |
| **Connection state and statistics** | | |
| `connection_status` | read-only | The connection's state, on any tag with a connection, at any time, without blocking. `DOWN` when no connection exists yet. System tags return the default. |
| Statistics (`connection_age_ms`, `requests_sent`, `response_time_avg_us` and the rest) | read-only | On `@connection` tags. Reading one never waits on IO. Each value is read on its own. Information only, no compatibility promise. |
| `forward_open_size`, `connection_id_ot`, `connection_id_to` | read-only | On AB EIP and Omron `@connection` tags. 0 while down or unconnected. Information only. |
| **Tag shape** | | |
| `name` | string | The tag, field, element or special tag (see the special tag table). |
| `elem_count` | string | Elements in the tag, default 1. |
| `elem_size` | string | Bytes per element. Required where the PLC type needs it. |
| `size` | runtime | Same as `plc_tag_get_size()` and `plc_tag_set_size()`. |
| `bit_num` | read-only | The bit number of a bit tag. |
| `raw_tag_type_bytes` | read-only | The raw type bytes, through `plc_tag_get_byte_array_attribute()`. `raw_tag_type_bytes.length` is a deprecated way to get its size. |
| `data_format` | string | `raw` (default) or `json`, on `@tags` and `@udt/N` only. Other values `PLCTAG_ERR_BAD_PARAM`; other tags `PLCTAG_ERR_UNSUPPORTED`. |
| **Data encoding (string only; copied by `plc_tag_create_from_tag()`)** | | |
| `int16_byte_order`, `int32_byte_order`, `int64_byte_order`, `float32_byte_order`, `float64_byte_order` | string | Byte order of each type in the device's data. Defaults per protocol. |
| `str_count_word_bytes`, `str_is_byte_swapped`, `str_is_counted`, `str_is_fixed_length`, `str_is_zero_terminated`, `str_max_capacity`, `str_pad_bytes`, `str_total_length` | string | The string layout used by the string functions. Defaults per PLC type. |
| `write_pad_alignment_bytes` | string | Pads a single-request write to a multiple of 1, 2 or 4 bytes. |
| **Tag behavior** | | |
| `allow_packing` | string, runtime | AB EIP and Omron. 0 sends this tag's requests alone. Applies from its next request. 1 on a PLC type that does not pack: `PLCTAG_ERR_NOT_ALLOWED`. |
| `allow_field_resize` | string, runtime | Lets the string setters resize the data. |
| `read_cache_ms` | string, runtime | A read inside this period after the last one returns `PLCTAG_STATUS_OK` with no IO and no refresh, so setter changes not yet written survive it. |
| `auto_sync_read_ms` | string, runtime | The library reads the tag about once per period, best effort. The first read starts at a random point in the first period. At most one auto read is in flight. A period that cannot start a read (operation in flight, tag dirty, connection down) is skipped, not queued; reads stay on the period grid. An auto read stops when a write is scheduled or in flight, and the next one starts at the next period. Auto reads raise the read events and refresh the data (R14). A runtime change applies from the next scheduled read; 0 turns it off; negative is refused. Refused with `destroy_tag_after_idle_sec`. |
| `auto_sync_write_ms` | string, runtime | A setter call marks the tag dirty; the first after the last commit starts the delay. When the delay ends and no operation is in flight, the library commits and writes; if an app read is in flight, the write starts when it finishes. Setter calls during the delay go into that write. A setter call aborts an auto read in flight; an app read in flight finishes. No read starts while the tag is dirty or its write is in flight. Auto writes raise the write events. A runtime change applies from the next dirty mark; 0 turns it off; negative is refused. Refused with `destroy_tag_after_idle_sec`. An app read while a write is scheduled or in flight returns `PLCTAG_ERR_BUSY`. An app read that finishes while the tag is dirty refreshes the buffer as any read does: the setter changes are discarded, the dirty mark is cleared and the scheduled write is dropped. Why: a read is how an app throws away a mistaken setter call. |
| `destroy_tag_after_idle_sec` | string, runtime | Destroys the tag after this many seconds with no read or write. 0 (default) is off, 1 to 9 `PLCTAG_ERR_OUT_OF_BOUNDS`, 10 the minimum. The end of each read or write restarts the count, and so does a runtime set; nothing else does. The destroy is as `plc_tag_destroy()`: `DESTROYED` with `PLCTAG_STATUS_OK`, on a library thread, after the tag's earlier events; later calls `PLCTAG_ERR_NOT_FOUND`. It does not reconnect an idle connection. Refused with auto-sync, and on system and `@connection` tags: `PLCTAG_ERR_BAD_PARAM` at create, `PLCTAG_ERR_NOT_ALLOWED` at runtime. |
| `find_or_create_tag` | string | `1` on, `0` or absent off, other values `PLCTAG_ERR_BAD_PARAM`. A create whose string matches a live tag also created with `1` returns that tag's ID. Strings match with the same attributes in the same order with the same values, byte for byte; names compared ignoring case, `_` and surrounding spaces. Matching and making a new tag are one atomic step, so racing creates get the same ID. A create that finds a tag still being created waits for it with its own timeout, and gets its error if it fails. A failed tag is never returned. All holders share the tag's data, attributes, callback and destroy. After any destroy, the ID never works again and the next match makes a new tag. **Change.** A create with a callback and `find_or_create_tag=1` returns `PLCTAG_ERR_BAD_PARAM`, so a tag's callback is set only by the create that makes it. With `plc_tag_create_from_tag()`: `PLCTAG_ERR_NOT_ALLOWED`. |
| `io_events` | string, runtime | `@connection` only. **Change.** 0 (default): state events only. 1: the tag gets `READ_STARTED`, `READ_COMPLETED`, `WRITE_STARTED` and `WRITE_COMPLETED` for every operation of every data tag on the connection, with that operation's status. Other values `PLCTAG_ERR_OUT_OF_BOUNDS`. |

## Special Tags

Named with `name=`.

| Tag | Create | Guarantees |
|---|---|---|
| `@connection` | Starts a connection when no matching connection exists. Waits for no IO; completes at once and works while the connection is down. | AB EIP, Omron and Modbus TCP; elsewhere `PLCTAG_ERR_UNSUPPORTED`. Created with the connection's attributes or from any tag on the connection, and can be the source for `plc_tag_create_from_tag()`. Gets an event of 100 + state each time its connection's state changes (edge-triggered); data tags never get connection events. The states and their order are API: connect `DOWN` -> `CONNECTING` -> `UP`; idle close `UP` -> `DISCONNECTING` -> `DOWN` -> `IDLE_WAIT` -> `CONNECTING` -> `UP`; failed connect `CONNECTING` -> `DOWN` -> `ERR_WAIT`. Reads and sets the shared connection settings. Reads and writes return `PLCTAG_ERR_NOT_IMPLEMENTED`. No event for the state the connection is in at create; the app reads `connection_status` after `CREATED`. |
| `@raw` | Waits only for the connection. | Writes send the buffer as a raw CIP request; the reply replaces the buffer. Its size can be set (`plc_tag_set_size()`). |
| `@tags`, `Program:<name>.@tags` | One probe request: the symbol table and program exist. The buffer is empty until the first read. | A read lists the tags in the documented layout, or JSON with `data_format=json`. |
| `@udt/N` | The full read; a bad ID fails the create. | The UDT definition, raw or JSON. |
| `@identity` | The full read. | The device's Identity object. |
| `@version`, `@debug` and other system tags | Nothing; local, usable at once. | No connection: `connection_status` returns the default, `plc_tag_create_from_tag()` from them returns `PLCTAG_ERR_NOT_ALLOWED`. |

## Performance

- P1. An operation's latency does not depend on other connections being slow, down, or unresolvable. Best effort until a test proves it.
- P2. Library-added latency per operation is at most TBD at full capacity (P3).
- P3. Capacity: at least 200k tags and 1000 connections open at the same time.
- P4. Goal, not required: an embedded build runs 16 small tags on 4 connections in 64 kB of memory.

## Constraints

- Platforms: Linux, macOS 14.4+, Windows 11+. *BSD best effort.
- Windows 10 is not guaranteed: a refused connection may not be detected, which may need a busy wait with delay. We will change this if there are requests.
