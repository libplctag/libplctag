# Define a top-level unit test directory

message("Building unit tests with mini_mock (local CMocka-macro stand-in, see mini_mock.h).")

# Redirect initialize_modules()'s dependencies to the mocks in test_init.c at compile
# time. This works because init.c is listed in add_executable() below and so is compiled
# here rather than taken from the prebuilt archive -- we control its preprocessing.
#
# The previous approach used -Wl,--wrap, which is GNU ld only and kept this test off
# macOS and MSVC entirely. Plain -D uses no linker features at all, so it works
# everywhere. See the comment in test_init.c for why link-order shadowing is not an
# option (the mocked *_init functions share object files with the *_teardown functions
# that destroy_modules() genuinely needs).
#
# Caveat: this only reaches code compiled into this target. Mocking a function called
# from deep inside the prebuilt library would need something else.
set(MOCK_DEFINITIONS
    "refcount_startup=mock_refcount_startup"
    "cip_conn_startup=mock_cip_conn_startup"
    "mb_init=mock_mb_init"
)

# test_init: tests initialize_modules()
# DISABLED until rolled-back code returns: test_init mocks the newer startup order.
# add_executable(test_init 
#     test_init.c 
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/lib/init.c
# )

# # Add necessary includes
# target_include_directories(test_init PRIVATE
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
# )

# # If you have platform headers or utils
# target_include_directories(test_init PRIVATE
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
#     ${PLATFORM_SHIM_PATH}
# )

# target_link_libraries(test_init PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# target_compile_definitions(test_init PRIVATE ${MOCK_DEFINITIONS})

# test_platform_str: tests str_to_int() in the platform shim.
# No mocks, so no MOCK_DEFINITIONS -- it links and calls the real functions.
add_executable(test_platform_str test_platform_str.c)

target_include_directories(test_platform_str PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_platform_str PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_fo_classify: the Forward Open reply classifier, one reply per row of its table.
add_executable(test_fo_classify test_fo_classify.c)

target_include_directories(test_fo_classify PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_fo_classify PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_fo_classify COMMAND test_fo_classify)

# test_cpp_api: the public header compiles as C++ and links against the C library.
add_executable(test_cpp_api test_cpp_api.cpp)

target_link_libraries(test_cpp_api PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_cpp_api COMMAND test_cpp_api)

# test_tag_name_bounds: tests the CIP tag name encoder's bounds checks.
# Tag creation encodes the name before any network I/O, so this needs no PLC.
add_executable(test_tag_name_bounds test_tag_name_bounds.c)

target_include_directories(test_tag_name_bounds PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_tag_name_bounds PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_pccc_address: PCCC logical address parsing, named fields included (#688).
add_executable(test_pccc_address test_pccc_address.c)

target_include_directories(test_pccc_address PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_pccc_address PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_conn_path_fc: Forward Close header (P1) and the 8-bit encoded path bound (P2).
# Compiles session.c in to reach the static Forward Close encoder.
add_executable(test_conn_path_fc test_conn_path_fc.c)

target_include_directories(test_conn_path_fc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_conn_path_fc PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_cip_build_leak: a CIP request builder that fails frees its request (known issue 12).
# Compiles eip_cip.c in with the session calls replaced.
add_executable(test_cip_build_leak test_cip_build_leak.c)

target_include_directories(test_cip_build_leak PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_cip_build_leak PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# the same source for the special_tags.c and special_udt.c builders, which cannot share a translation unit with eip_cip.c.
add_executable(test_cip_special_build_leak test_cip_build_leak.c)

target_compile_definitions(test_cip_special_build_leak PRIVATE SPECIAL_BUILDERS)

target_include_directories(test_cip_special_build_leak PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_cip_special_build_leak PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# the same source for the writes in pccc.c and eip_lgx_pccc.c.
add_executable(test_pccc_write test_cip_build_leak.c)

target_compile_definitions(test_pccc_write PRIVATE PCCC_BUILDERS)

target_include_directories(test_pccc_write PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_pccc_write PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_bounded_copy: the structural bounds on mem_copy_bounded() and the PCCC encode_data().
# Pure computation over small heap buffers, so the sanitizer build is the real check -- no PLC.
add_executable(test_bounded_copy test_bounded_copy.c)

target_include_directories(test_bounded_copy PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_bounded_copy PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_tag_id_wrap: tag ID assignment after the counter wraps onto live tags (#681).
# Compiles lib.c in to set next_tag_id by hand.
add_executable(test_tag_id_wrap test_tag_id_wrap.c)

target_include_directories(test_tag_id_wrap PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_tag_id_wrap PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_attr_case: attribute names in tag strings match without regard to case.
add_executable(test_attr_case test_attr_case.c)

target_include_directories(test_attr_case PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_attr_case PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_backoff: tests the shared connection retry backoff. Pure computation -- no socket,
# no PLC, no threads -- so it runs anywhere and in milliseconds. It is also the UB check
# for the retry path: the sanitizer build traps a bad shift inside backoff_wait_ms().
add_executable(test_backoff test_backoff.c)

target_include_directories(test_backoff PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_backoff PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_tag_schedule: the protocol handlers' sorted active-tag list.  Pure computation.
add_executable(test_byte_slice test_byte_slice.c)

target_include_directories(test_byte_slice PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

add_executable(test_byte_buffer test_byte_buffer.c)

target_include_directories(test_byte_buffer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_byte_buffer PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_udt_size: R4, the UDT field definition size from the PLC's word count.
add_executable(test_udt_size test_udt_size.c)

target_include_directories(test_udt_size PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_udt_size PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_cip_read_type_limit: a read reply cannot hold more than its type allows.
add_executable(test_cip_read_type_limit test_cip_read_type_limit.c)

target_include_directories(test_cip_read_type_limit PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_cip_read_type_limit PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_omron_udt_walk: an Omron UDT's next member instance must go up, or the walk can loop.
add_executable(test_omron_udt_walk test_omron_udt_walk.c)

target_include_directories(test_omron_udt_walk PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_omron_udt_walk PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_special_json: data_format=json, the @tags and @udt/N encoders on hand-built data.
add_executable(test_special_json test_special_json.c)

target_include_directories(test_special_json PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_special_json PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# add_executable(test_tag_schedule test_tag_schedule.c)

# target_include_directories(test_tag_schedule PRIVATE
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
#     ${PLATFORM_SHIM_PATH}
# )

# target_link_libraries(test_tag_schedule PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_debug_limit: the per call site log limit in pdebug().  Pure computation.
add_executable(test_debug_limit test_debug_limit.c)

target_include_directories(test_debug_limit PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_debug_limit PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_tag_size_changes: every accessor stays inside a tag size that grows and shrinks.
add_executable(test_tag_size_changes test_tag_size_changes.c)

target_include_directories(test_tag_size_changes PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_tag_size_changes PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_tag_size_changes COMMAND test_tag_size_changes)

# test_string_safety: the string calls and the size calls with hostile offsets, lengths and strings.
add_executable(test_string_safety test_string_safety.c)

target_include_directories(test_string_safety PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_string_safety PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_string_safety COMMAND test_string_safety)

# test_lib_safety: API safety in lib.c (review C1, C4, C6, C7, C8).  Compiles lib.c in to hook
# rc_dec() and mem_free().
add_executable(test_lib_safety test_lib_safety.c)

target_include_directories(test_lib_safety PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_lib_safety PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_lib_safety COMMAND test_lib_safety)

# test_modbus_safety: Modbus create and destroy safety (review M1, M2).  Compiles modbus.c in
# to fail vector_create() on demand.
add_executable(test_modbus_safety test_modbus_safety.c)

target_include_directories(test_modbus_safety PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_modbus_safety PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_modbus_safety COMMAND test_modbus_safety)

# test_connect_log: each connection's thread logs its own address.  Compiles platform.c in for
# its DETAIL lines.
add_executable(test_connect_log test_connect_log.c)

target_include_directories(test_connect_log PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${PLATFORM_SHIM_PATH}
)

target_link_libraries(test_connect_log PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_test(NAME unit_test_connect_log COMMAND test_connect_log)

# test_eip_response_validation: checks that a response whose EIP header does not answer the
# request we sent is rejected. It uses POSIX sockets directly to stand up a hostile server,
# because the library's own socket shim is internal, so it is skipped on Windows.
set(EXTRA_UNIT_TESTS "")

if(NOT WIN32)
    add_executable(test_eip_response_validation test_eip_response_validation.c)

    target_include_directories(test_eip_response_validation PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
        ${PLATFORM_SHIM_PATH}
    )

    target_link_libraries(test_eip_response_validation PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

    add_test(NAME unit_test_eip_response_validation COMMAND test_eip_response_validation)

    set(EXTRA_UNIT_TESTS test_eip_response_validation)

    # test_eip_refused_request: issue #697.  A raw tag's request goes bare by default, and a CIP refusal
    # of a whole Multiple Service Packet reaches the tags once, without a retry.  POSIX sockets, so not on Windows.
    add_executable(test_eip_refused_request test_eip_refused_request.c)

    target_include_directories(test_eip_refused_request PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
        ${PLATFORM_SHIM_PATH}
    )

    target_link_libraries(test_eip_refused_request PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

    add_test(NAME unit_test_eip_refused_request COMMAND test_eip_refused_request)

    set(EXTRA_UNIT_TESTS ${EXTRA_UNIT_TESTS} test_eip_refused_request)

    # test_eip_forward_open_peer_close: checks that a peer close (FIN) at Forward Open
    # errors the session instead of livelocking the session handler. Same POSIX-socket
    # hostile-server pattern, so likewise skipped on Windows.
    add_executable(test_eip_forward_open_peer_close test_eip_forward_open_peer_close.c)

    target_include_directories(test_eip_forward_open_peer_close PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
        ${PLATFORM_SHIM_PATH}
    )

    target_link_libraries(test_eip_forward_open_peer_close PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

    add_test(NAME unit_test_eip_forward_open_peer_close COMMAND test_eip_forward_open_peer_close)

    set(EXTRA_UNIT_TESTS ${EXTRA_UNIT_TESTS} test_eip_forward_open_peer_close)

    # test_fo_try_limit: a PLC cannot keep the library busy at the Forward Open. POSIX
    # sockets again, so likewise skipped on Windows.
    add_executable(test_fo_try_limit test_fo_try_limit.c)

    target_include_directories(test_fo_try_limit PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    )

    target_link_libraries(test_fo_try_limit PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

    add_test(NAME unit_test_fo_try_limit COMMAND test_fo_try_limit)

    set(EXTRA_UNIT_TESTS ${EXTRA_UNIT_TESTS} test_fo_try_limit)

    # test_socket_high_fd: checks that the socket shim still works when every descriptor it
    # opens is above FD_SETSIZE. It calls the shim directly, which is internal to the
    # library, and the descriptor limit it manipulates is POSIX, so it is skipped on Windows.
    add_executable(test_socket_high_fd test_socket_high_fd.c)

    target_include_directories(test_socket_high_fd PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
        ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
        ${PLATFORM_SHIM_PATH}
    )

    target_link_libraries(test_socket_high_fd PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

    add_test(NAME unit_test_socket_high_fd COMMAND test_socket_high_fd)

    set(EXTRA_UNIT_TESTS ${EXTRA_UNIT_TESTS} test_socket_high_fd)

    # unit_test_exported_symbols: the static library defines no global internal data a user
    # program could collide with (review M3).  Uses nm, so POSIX only.
    add_test(NAME unit_test_exported_symbols
             COMMAND sh -c "! nm -g '$<TARGET_FILE:plctag_static>' | grep -E ' [BDCS] _?(mb_mutex|plcs|modbus_tag_byte_order)$'")

    # unit_test_static_api_hidden: the static library exports no plc_tag_* function, so a
    # shared library linking it does not re-export the API (issue #692).
    add_test(NAME unit_test_static_api_hidden
             COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check_static_exports.sh $<TARGET_FILE:plctag_static>)
endif()

# test_cip_status: the CIP error status prefix parser and the status codes the Forward Open
# negotiation branches on.  Pure functions over a byte buffer -- no socket and no PLC.
# add_executable(test_cip_status test_cip_status.c)

# target_include_directories(test_cip_status PRIVATE
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
#     ${PLATFORM_SHIM_PATH}
# )

# target_link_libraries(test_cip_status PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# test_cip_family: how a CIP family is picked.  A wrong pick makes one family behave like
# another rather than raising an error, and no tag-creating test can see that without a PLC
# of every family.
# add_executable(test_cip_family test_cip_family.c)

# target_include_directories(test_cip_family PRIVATE
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
#     ${PLATFORM_SHIM_PATH}
# )

# target_link_libraries(test_cip_family PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# add_executable(test_conn_leak test_conn_leak.c)

# target_include_directories(test_conn_leak PRIVATE
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../libplctag/modules
#     ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
#     ${PLATFORM_SHIM_PATH}
# )

# target_link_libraries(test_conn_leak PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

# Register the unit tests with CTest
# add_test(NAME unit_test_cip_status COMMAND test_cip_status)
# add_test(NAME unit_test_cip_family COMMAND test_cip_family)
# add_test(NAME unit_test_conn_leak COMMAND test_conn_leak)
# add_test(NAME unit_test_init COMMAND test_init)
add_test(NAME unit_test_platform_str COMMAND test_platform_str)
add_test(NAME unit_test_tag_name_bounds COMMAND test_tag_name_bounds)
add_test(NAME unit_test_pccc_address COMMAND test_pccc_address)
add_test(NAME unit_test_tag_id_wrap COMMAND test_tag_id_wrap)
add_test(NAME unit_test_attr_case COMMAND test_attr_case)
add_test(NAME unit_test_bounded_copy COMMAND test_bounded_copy)
add_test(NAME unit_test_conn_path_fc COMMAND test_conn_path_fc)
add_test(NAME unit_test_cip_build_leak COMMAND test_cip_build_leak)
add_test(NAME unit_test_cip_special_build_leak COMMAND test_cip_special_build_leak)
add_test(NAME unit_test_pccc_write COMMAND test_pccc_write)
add_test(NAME unit_test_backoff COMMAND test_backoff)
add_test(NAME unit_test_byte_slice COMMAND test_byte_slice)
add_test(NAME unit_test_byte_buffer COMMAND test_byte_buffer)
add_test(NAME unit_test_udt_size COMMAND test_udt_size)
add_test(NAME unit_test_special_json COMMAND test_special_json)
add_test(NAME unit_test_omron_udt_walk COMMAND test_omron_udt_walk)
add_test(NAME unit_test_cip_read_type_limit COMMAND test_cip_read_type_limit)
# add_test(NAME unit_test_tag_schedule COMMAND test_tag_schedule)
add_test(NAME unit_test_debug_limit COMMAND test_debug_limit)

# Create a convenient `make unit_tests` target
add_custom_target(unit_tests
# DISABLED until rolled-back code returns: DEPENDS test_init test_platform_str test_tag_name_bounds test_backoff test_byte_slice test_byte_buffer test_udt_size test_tag_schedule test_debug_limit test_cip_status ${EXTRA_UNIT_TESTS}
    DEPENDS test_platform_str test_fo_classify test_tag_name_bounds test_backoff test_byte_slice test_byte_buffer test_debug_limit test_bounded_copy test_conn_path_fc test_cip_build_leak test_cip_special_build_leak test_udt_size test_lib_safety test_modbus_safety test_connect_log ${EXTRA_UNIT_TESTS}
    COMMAND ${CMAKE_CTEST_COMMAND} -R "unit_test" --output-on-failure
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running unit tests"
)