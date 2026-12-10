message("Building test utilities.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

# message("CMAKE_C_FLAGS = ${CMAKE_C_FLAGS}")

# Unit tests build in every configuration, so the release-only CI jobs (Windows, 32-bit,
# ARM) run them too.  No platform gate: the mocks are wired up with plain -D compile
# definitions rather than GNU ld's --wrap, so this builds on every compiler/linker the
# project supports.
add_subdirectory("unit")
add_subdirectory("alloc_count")
add_subdirectory("test_ab_server_framing")
add_subdirectory("test_modbus_server_framing")

# the MVP system tests link the MVP library
if(TARGET plctag_static)
    add_subdirectory("mvp")
endif()

# Old programs that run against the MVP; their ctest entries are in mvp/CMakeLists.txt.
if(TARGET plctag_static)
    add_subdirectory("test_cip_ops")
    add_subdirectory("test_create_shutdown_race")
    add_subdirectory("test_parallel_write")
    add_subdirectory("test_shutdown_restart")
    add_subdirectory("test_write_before_read")
    add_subdirectory("thread_stress")
endif()

# Old programs that need what the MVP leaves out (docs/MVP.md); each comment names it.  The list is also in
# docs/MVP_TODO.md.
# add_subdirectory("identity_shared")                    # @identity, use_connected_msg
# add_subdirectory("perf_benchmark")                     # auto_sync_read_ms, connection_group_id, register_callback
# add_subdirectory("stress_api_lock")                    # cpu, elem_size
# add_subdirectory("stress_rc_mem")                      # connection_group_id
# add_subdirectory("stress_test")                        # cpu, elem_size
# add_subdirectory("test_array_notation")                # cpu, elem_type
# add_subdirectory("test_attr_auto_sync_read")           # auto_sync_read_ms
# add_subdirectory("test_attr_auto_sync_write")          # auto_sync_write_ms
# add_subdirectory("test_attr_core")                     # attributes and calls out of the MVP (M9)
# add_subdirectory("test_auto_destroy")                  # destroy_tag_after_idle_sec
# add_subdirectory("test_auto_read")                     # auto_sync_read_ms
# add_subdirectory("test_auto_sync")                     # auto_sync_read_ms
# add_subdirectory("test_bit_write")                     # bit tags
# add_subdirectory("test_callback")                      # plc_tag_register_logger (M9)
# add_subdirectory("test_callback_destroy")              # STARTED events delivered inside plc_tag_read()/write()
# add_subdirectory("test_callback_ex")                   # plc_tag_register_logger (M9)
# add_subdirectory("test_callback_ex_async")             # cpu
# add_subdirectory("test_conn_settings")                 # connection_group_id
# add_subdirectory("test_conn_stats")                    # @connection
# add_subdirectory("test_connection_group")              # connection_group_id, cpu, elem_size
# add_subdirectory("test_connection_stress")             # connection_group_id
# add_subdirectory("test_connection_tag")                # @connection, destroy_tag_after_idle_sec
# add_subdirectory("test_connection_tag_late_join")      # @connection
# add_subdirectory("test_create_fail_callback")          # auto_sync_read_ms
# add_subdirectory("test_create_from_tag")               # plc_tag_create_from_tag (M9)
# add_subdirectory("test_data_format")                   # data_format
# add_subdirectory("test_emulator_performance")          # connection_group_id
# add_subdirectory("test_event")                         # cpu, plc_tag_register_callback (M9)
# add_subdirectory("test_fairness")                      # auto_sync_read_ms, connection_group_id
# add_subdirectory("test_find_or_create_tag")            # find_or_create_tag
# add_subdirectory("test_idle_disconnect")               # connection_group_id, idle disconnect
# add_subdirectory("test_idle_peer_close")               # @connection, connection_inactivity_timeout_ms
# add_subdirectory("test_indexed_tags")                  # cpu
# add_subdirectory("test_lib_api_coverage")              # elem_type, int32_byte_order
# add_subdirectory("test_many_tags")                     # connection_group_id
# add_subdirectory("test_modbus_multiple")               # Modbus
# add_subdirectory("test_modbus_ops")                    # Modbus
# add_subdirectory("test_modbus_split_write")            # Modbus
# add_subdirectory("test_omron_destroy")                 # Omron
# add_subdirectory("test_omron_frag")                    # Omron
# add_subdirectory("test_raw_cip")                       # @raw
# add_subdirectory("test_reconnect")                     # a hand-run server restart; S30 covers it
# add_subdirectory("test_reconnect_after_outage_async")  # elem_type
# add_subdirectory("test_reconnect_after_outage_sync")   # elem_type
# add_subdirectory("test_reconnect_cycles")              # @connection
# add_subdirectory("test_request_churn")                 # @connection
# add_subdirectory("test_retry_attr")                    # connection_retry_max_delay_ms
# add_subdirectory("test_set_size_fixed")                # plc_tag_set_size (M9)
# add_subdirectory("test_shutdown")                      # elem_type
# add_subdirectory("test_shutdown_drain")                # connection_group_id
# add_subdirectory("test_simultaneous_rw_ab_server")     # cpu, elem_type
# add_subdirectory("test_special")                       # @connection, @raw, @tags, @udt
# add_subdirectory("test_string")                        # string calls (M9), str_* attributes
# add_subdirectory("test_tag_attributes")                # cpu, read_cache_ms
# add_subdirectory("test_tag_listing_reread")            # @tags
# add_subdirectory("test_tag_type_attribute")            # plc_tag_get_byte_array_attribute (M9)
# add_subdirectory("test_timeout_next")                  # READ_COMPLETED delivered before plc_tag_read() returns
# add_subdirectory("trigger_double_free")                # cpu
