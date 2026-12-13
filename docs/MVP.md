# Simplified libplctag MVP

Requirements: [simplified_libplctag_requirements.md](backup/simplified_libplctag_requirements.md). MVP detail: [MVP_requirements.md](MVP_requirements.md), [MVP_architecture.md](MVP_architecture.md), [MVP_tests.md](MVP_tests.md).

The first build implements a minimal subset of the requirements. Every API function stays in `libplctag.h`. Anything left out returns `PLCTAG_ERR_UNSUPPORTED`, or `PLCTAG_ERR_NOT_IMPLEMENTED` for a function, so the API contract does not change.

## In

- Functions: `plc_tag_create()`, `plc_tag_create_ex()`, `plc_tag_destroy()`, `plc_tag_read()`, `plc_tag_write()`, `plc_tag_abort()`, `plc_tag_status()`, `plc_tag_shutdown()`.
- Data: the integer, float and raw byte getters and setters.
- Attributes: `plc_tag_get_int_attribute()` and `plc_tag_set_int_attribute()`.
- Callbacks: the one passed to `plc_tag_create_ex()`.
- Protocol: AB EIP to ControlLogix, connected messaging only.

## Out

| Area | Left out | Why |
| --- | --- | --- |
| Special tags | `@connection`, `@raw`, `@tags`, `@udt/N`, `@identity`; the old `system` protocol is dropped (the library attributes cover it) | `@connection` exposes the connection rather than fitting the tag model; the rest are special cases of protocol code |
| PLC families | Micro800, PLC5, SLC, MicroLogix, LGX_PCCC, Omron, Modbus | One protocol path |
| `plc` | Required, so no read of the Identity object | No connected or unconnected decision |
| Messaging | The `use_connected_msg` attribute (any value returns `PLCTAG_ERR_UNSUPPORTED`; messages are always connected), fallback to the original Forward Open; a Forward Open rejection is retried, never fails a create | One connection path |
| Requests | Packing (one tag per request), fragmented reads and writes (a tag's data must fit in one packet) | Most of the protocol code; reply matching becomes one tag per request |
| Gateway | Hostnames: an IP address only | No DNS in create; shutdown never waits on a lookup |
| Connection lifetime | Idle disconnect (a connection closes when its last tag is destroyed); backoff (a fixed retry delay) | Fewer connection states |
| Sharing key | `connection_group_id`, `share_session`: the key is `gateway` + `path` | |
| Connection settings | `connection_inactivity_timeout_ms`, `connection_retry_max_delay_ms`, `conn_only_use_old_forward_open`, `max_requests_in_flight` | No runtime changes to connections |
| Tag behavior | `find_or_create_tag`, `auto_sync_read_ms`, `auto_sync_write_ms`, `destroy_tag_after_idle_sec`, `read_cache_ms`, `allow_packing`, `allow_field_resize`, `data_format`, `io_events` | Each adds timers or state to the tag |
| Tag shape | Bit tags: `bit_num`, `plc_tag_get_bit()`, `plc_tag_set_bit()` | |
| Functions | `plc_tag_create_from_tag()`, `plc_tag_register_callback()`, `plc_tag_register_callback_ex()`, `plc_tag_unregister_callback()`, `plc_tag_lock()`, `plc_tag_unlock()`, `plc_tag_set_size()`, the string functions, `plc_tag_get_byte_array_attribute()` | The deprecated functions go at the API break anyway; strings need the `str_*` attributes |
| Logging | The logger callback, per-module log levels, rate limiting: log to stderr at the global level with file, function and line | The logger design is open |
| Attributes | Deprecated spellings, `library_state`, connection statistics; any attribute name not in the MVP returns `PLCTAG_ERR_UNSUPPORTED` | |
| Data encoding | `*_byte_order`, `str_*`, `write_pad_alignment_bytes`: data is little-endian, as on ControlLogix | |
| Events | Connection events, and `ABORTED` (an aborted operation ends with its own completion event). `EVENTS_LOST` stays: the app can start new operations faster than callbacks run, so no ring size bounds the events | |
