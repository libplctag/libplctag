# MVP TODO

Open work for the MVP on `simplified_implementation`. Each entry has the date it was added. When an item is done, it moves to [completed_fixes.md](completed_fixes.md) with the date it was completed. The old code's list is `ephemeral_docs/TODO.md`.

## Markdown lint in the MVP documents

**Added:** 2026-12-09

`MVP_architecture.md`: several tables are flagged for pipe spacing (MD060). Cosmetic. The MD040 fences are fixed; MD060 needs markdownlint to see which tables, and it is not installed here.

## `.claude/AGENTS.md` points at the old guidelines

**Added:** 2026-12-09

`.claude/AGENTS.md` names `src/external_docs/coding_guidelines.md`. On this branch the rules are [MVP_coding_guidelines.md](MVP_coding_guidelines.md); decide whether AGENTS.md should point there.

## Split the CIP calls out of `lib.c` for Modbus

**Added:** 2026-12-09

`lib.c` calls CIP code directly: create calls `cip_attr_check()`, `cip_tag_ops` and the `conn_*` functions, and the IO thread runs `io_run_locked()`. That is fine while CIP is the only protocol. When Modbus is added, `lib.c` maps the `protocol` attribute to the protocol's entry function through a lookup table, as the old code does (`tag_type_map` and `find_tag_create_func()` in `backup/src/libplctag/lib/init.c`), so `lib.c` names no protocol except in that table.

## Old tests that wait for out-of-scope features

**Added:** 2026-12-10

Phase 9 triage. Each program below stays off in CMake (`src/tests/CMakeLists.txt`, `src/tools/CMakeLists.txt`, `src/examples/CMakeLists.txt`, `src/tests/unit/CMakeLists.txt`) with a comment naming what it needs. Many need only an attribute the MVP leaves out, such as `cpu` (the old spelling of `plc`) or `elem_type`; dropping it from their tag strings may bring them back.

| Needs | Programs |
|---|---|
| `@connection` | test_conn_stats, test_connection_tag, test_connection_tag_late_join, test_idle_peer_close, test_reconnect_cycles, test_request_churn |
| `@identity` | get_identity, identity_shared |
| `@raw` | test_raw_cip |
| `@tags`, `@udt` | list_tags_cip, test_tag_listing_reread, test_special |
| `auto_sync_read_ms`, `auto_sync_write_ms` | perf_benchmark, test_attr_auto_sync_read, test_attr_auto_sync_write, test_auto_read, test_auto_sync, test_create_fail_callback, test_fairness |
| `connection_group_id` | stress_rc_mem, test_conn_settings, test_connection_group, test_connection_stress, test_emulator_performance, test_idle_disconnect, test_many_tags, test_shutdown_drain |
| `cpu` | stress_api_lock, stress_test, test_array_notation, test_callback_ex_async, test_event, test_indexed_tags, test_simultaneous_rw_ab_server, test_tag_attributes, trigger_double_free |
| `elem_type`, byte orders | test_lib_api_coverage, test_reconnect_after_outage_async, test_reconnect_after_outage_sync, test_shutdown |
| `connection_retry_max_delay_ms` | test_retry_attr |
| `data_format` | test_data_format |
| `find_or_create_tag`, `destroy_tag_after_idle_sec` | shared_tag, test_auto_destroy, test_find_or_create_tag |
| Bit tags | bits, test_bit_write |
| M9 calls | multithread (`plc_tag_lock()`), strings and test_string (string calls), test_attr_core, test_callback and test_callback_ex (`plc_tag_register_logger()`), test_create_from_tag, test_set_size_fixed, test_tag_type_attribute |
| Modbus, Omron | test_modbus_multiple, test_modbus_ops, test_modbus_split_write, test_omron_destroy, test_omron_frag |
| Other | test_callback_destroy: expects `READ_STARTED` inside `plc_tag_read()`; the MVP delivers it on the callback thread. test_timeout_next: expects the `READ_COMPLETED` callback to have run when `plc_tag_read()` returns; under TSan the callback's next read lands after the test's status poll, and the test's next read gets `PLCTAG_ERR_BUSY`. test_reconnect: a hand-run server restart; S30 covers it. test_eip_response_validation: its fake Forward Open reply echoes request bytes 32 to 35 as the T->O ID, but the MVP request has it at 52 to 55 and the MVP checks it. |

The old runner `src/tests/scripts/run_simulator_tests_parallel.py` needs every old program, so it runs only against a build with all of them on.

## Fix `tag_rw2 --type=string` looping on an error length

**Added:** 2026-12-10

When `plc_tag_get_string_total_length()` returns an error (the MVP's `PLCTAG_ERR_NOT_IMPLEMENTED`), `tag_rw2` uses it as a length and loops about 10^8 times, printing a line each time; one run wrote 9.7 GB of log. Fix `tag_rw2` to stop on a negative length. Strings are out of the MVP, so no MVP test runs it today.
