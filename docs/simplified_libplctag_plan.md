# Simplified libplctag Plan

How to take the MVP on `simplified_implementation` to the functions of the `prerelease` branch. The MVP plan is
[MVP_plan.md](MVP_plan.md) (Phases 0 to 9); this document continues it from Phase 10. Requirements:
[simplified_libplctag_requirements.md](backup/simplified_libplctag_requirements.md). What the MVP leaves out: [MVP.md](MVP.md).

## Approach

- Each phase ends with the MVP gate: build with no warnings, `lint` clean, unit, S, W and X tests pass under ASan and UBSan,
  the MinGW build is clean, and TSan runs where threads change.
- Each phase turns back on the old test programs it unblocks. The table in [MVP_TODO.md](MVP_TODO.md) of tests that wait
  for out-of-scope features measures how far along we are; a row leaves it when its programs run.
- The requirements' **Change** items are kept, not reverted to `prerelease` behavior.
- Open items found along the way go to [MVP_TODO.md](MVP_TODO.md).

## Phase 10: Remaining API calls

**Done.** Running against ab_server: test_callback, test_callback_ex, test_set_size_fixed, test_array_notation,
test_simultaneous_rw_ab_server, and the examples bits, strings and multithread. Still waiting: test_attr_core (Phases
11 to 13), test_tag_type_attribute and test_string (hardware), test_data_format (`data_format`). The rest are in
[MVP_TODO.md](MVP_TODO.md).

| Work | Turns back on |
| --- | --- |
| `plc_tag_register_logger()`, `plc_tag_unregister_logger()`; per-module log levels | test_callback, test_callback_ex |
| `plc_tag_get_int64_attribute()`, `plc_tag_get_byte_array_attribute()`, `plc_tag_get_attribute_size()`; the `library_state` and `debug_level` attributes | test_attr_core, test_tag_type_attribute |
| The old attribute spellings (`cpu`, `elem_type`) and `share_session` accepted | the `cpu` and `elem_type` rows |
| `plc_tag_lock()`, `plc_tag_unlock()`; `plc_tag_register_callback()`, `plc_tag_register_callback_ex()`, `plc_tag_unregister_callback()` | multithread |
| `plc_tag_set_size()`. `ABORTED` stays unsent: an aborted operation ends with its own completion event and `PLCTAG_ERR_ABORT` | test_set_size_fixed, test_callback_ex_async |
| `*_byte_order` attributes; `str_*` attributes and the string calls; `write_pad_alignment_bytes` | strings, test_string, test_data_format (part) |
| `plc_tag_get_bit()`, `plc_tag_set_bit()` on integer tags | bits (part) |
| The `system` protocol: `version` and `debug`; local, no connection | test_set_size_fixed |

## Phase 11: Connections

| Work | Turns back on |
| --- | --- |
| Hostnames, resolved inside create, which may block | |
| `connection_group_id` in the sharing key | the `connection_group_id` row |
| Idle disconnect with `connection_inactivity_timeout_ms`; a growing retry delay (`backoff.c`) with `connection_retry_max_delay_ms` | test_idle_disconnect, the `connection_retry_max_delay_ms` row |
| `tx` and `rx` sized from the negotiated Forward Open; fallback to the original Forward Open with `conn_only_use_old_forward_open` | |
| Unconnected messaging; `use_connected_msg` in the sharing key | |
| `connection_status`, connection statistics, runtime sets of the connection settings | test_conn_stats, test_conn_settings |
| `@connection`: connection events (100 + state), `io_events`; `plc_tag_create_from_tag()` | the `@connection` row, test_create_from_tag |

## Phase 12: CIP requests

| Work | Turns back on |
| --- | --- |
| Fragmented reads and writes (0x52, 0x53): a tag's data no longer has to fit in one packet; a read after `plc_tag_set_size()` to a different size works | test_indexed_tags |
| Logix: read the tag's type before its first write; `raw_tag_type_bytes` | |
| Bit tags: `bit_num` and the `name.N` form | the bit tag row |
| Request packing (Multiple Service Packet) with `allow_packing`; reply matching is no longer one tag per request. The largest change | |
| `plc` optional: read the Identity object; `@identity` | the `@identity` row |
| `@raw`, `@tags`, `Program:<name>.@tags`, `@udt/N`, `data_format=json` | the `@raw` and `@tags`, `@udt` rows, list_tags_cip |

## Phase 13: Tag timers

Timed behavior is a new op state on the existing sorted tag vector; no new tag vectors.

| Work | Turns back on |
| --- | --- |
| `read_cache_ms` | |
| `auto_sync_read_ms`, `auto_sync_write_ms` | the `auto_sync_read_ms`, `auto_sync_write_ms` row |
| `destroy_tag_after_idle_sec` | test_auto_destroy |
| `find_or_create_tag` | shared_tag, test_find_or_create_tag |

## Phase 14: Protocol split

The MVP_TODO item "Split the CIP calls out of `lib.c` for Modbus": `lib.c` maps `protocol` to the protocol's entry function
through one lookup table and names no protocol elsewhere. Each protocol has its own constructor and IO pass. Phases 15 and
16 depend on it.

## Phase 15: Other PLC families

| Work | Turns back on |
| --- | --- |
| Micro800: CIP with no path | |
| Omron NJ/NX: CIP with its quirks, its tag listing, fragmented reads and writes | test_omron_destroy, test_omron_frag |
| PCCC over EIP: LGX_PCCC, PLC5, SLC, MicroLogix, DH+ routing | hardware runs; the lab MicroLogix runs one test at a time |

## Phase 16: Modbus TCP

| Work | Turns back on |
| --- | --- |
| Its own IO path; `max_requests_in_flight` 1 to 16; create does no read | test_modbus_multiple, test_modbus_ops, test_modbus_split_write |
| The Modbus handler thread owns all periodic work for its tags; the global tickler never touches them | |

## Phase 17: Closing out

| Work | Result |
| --- | --- |
| The remaining old programs; the old simulator runner over all of them; the full hardware suite | The MVP_TODO table is empty |
| Windows runs, not only MinGW cross-builds | A26 on Windows |
| Capacity P3: 200k tags, 1000 connections; the TSan suite | |
| `tag_rw2 --type=string` looping on an error length | Closes the MVP_TODO item |

## Decisions

1. The `system` protocol (`version`, `debug`) comes back, in Phase 10.
2. The requirements' **Change** items are kept.
3. The phase order stays as above.
