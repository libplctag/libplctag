# MVP system tests (docs/MVP_tests.md, S, W and X).  run_mvp_tests.py starts ab_server with each test's flags.
# mvp_system uses only the public API; mvp_white and mvp_stress compile the library sources in, to read the library's state.

add_executable(mvp_system mvp_system.c)
target_link_libraries(mvp_system PRIVATE plctag_static ${EXTRA_LINKER_LIBS})

add_executable(mvp_white mvp_white.c)
target_link_libraries(mvp_white PRIVATE ${EXTRA_LINKER_LIBS})

add_executable(mvp_stress mvp_stress.c)
target_link_libraries(mvp_stress PRIVATE ${EXTRA_LINKER_LIBS})
if(WIN32)
    target_link_libraries(mvp_stress PRIVATE psapi)
endif()

find_package(Python3 COMPONENTS Interpreter)

# ab_server is defined later (src/tools), so it is named only in generator expressions
if(Python3_FOUND)
    foreach(test S1 S2 S3 S4 S5 S6 S7 S8 S9 S10 S11 S12 S13 S14 S15 S16 S17 S18 S19 S20 S21 S22 S23 S24
                 S25 S26 S27 S28 S29 S30 S31 S32 S33 S34)
        add_test(NAME mvp_system_${test}
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/run_mvp_tests.py
                         $<TARGET_FILE:ab_server> $<TARGET_FILE:mvp_system> ${test})
    endforeach()

    foreach(test W1 W2 W3 W4)
        add_test(NAME mvp_white_${test}
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/run_mvp_tests.py
                         $<TARGET_FILE:ab_server> $<TARGET_FILE:mvp_white> ${test})
    endforeach()

    foreach(test X1 X2 X3 X4 X5)
        add_test(NAME mvp_stress_${test}
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/run_mvp_tests.py
                         $<TARGET_FILE:ab_server> $<TARGET_FILE:mvp_stress> ${test})
    endforeach()

    # X4 runs 10 minutes; "ctest -LE long" leaves it out
    set_tests_properties(mvp_stress_X4 PROPERTIES LABELS long)

    # W1 needs port 44818, so it cannot run beside another test on that port
    set_tests_properties(mvp_white_W1 PROPERTIES RUN_SERIAL TRUE)

    # Old programs that run against the MVP (docs/MVP_plan.md, Phase 9), each with the ab_server flags the old
    # simulator runner gave it.  expect: empty for exit 0, else a regular expression the output must match.
    function(mvp_old name expect flags program)
        add_test(NAME mvp_old_${name}
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/run_mvp_tests.py
                         $<TARGET_FILE:ab_server> $<TARGET_FILE:${program}> --old "${flags}" ${ARGN})
        set_tests_properties(mvp_old_${name} PROPERTIES FAIL_REGULAR_EXPRESSION "Sanitizer|runtime error")
        if(expect)
            set_tests_properties(mvp_old_${name} PROPERTIES PASS_REGULAR_EXPRESSION "${expect}")
        endif()
    endfunction()

    set(CLX "--plc=ControlLogix --path=1,0 --tag=TestBigArray:DINT[2000] --tag=Test_Array_1:DINT[1000]")
    set(T "protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix")

    mvp_old(tag_rw2_rw "" "${CLX}" tag_rw2 --type=sint32 "--tag=${T}&elem_count=10&name=TestBigArray"
            --write=1,2,3,4,5,6,7,8,9,10)
    mvp_old(tag_rw2_slot16 "" "--plc=ControlLogix --path=1,16 --tag=TestBigArray:DINT[2000]" tag_rw2 --type=sint32
            "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,16&plc=ControlLogix&elem_count=10&name=TestBigArray"
            --write=1,2,3)
    mvp_old(tag_rw2_missing_tag "PLCTAG_ERR_BAD_PARAM" "${CLX}" tag_rw2 --type=sint32 "--tag=${T}&name=NoSuchTagAtAll")
    mvp_old(tag_rw2_index_oob "PLCTAG_ERR_BAD_PARAM" "${CLX}" tag_rw2 --type=sint32 "--tag=${T}&name=TestBigArray[9999]")
    mvp_old(tag_rw2_elem_count_0 "PLCTAG_ERR_BAD_PARAM" "${CLX}" tag_rw2 --type=sint32
            "--tag=${T}&elem_count=0&name=TestBigArray")
    mvp_old(tag_rw2_startup_close "" "${CLX} --startup-close-ms=3000" tag_rw2 --type=sint32
            "--tag=${T}&name=TestBigArray" --timeout=10000)
    mvp_old(tag_rw2_small_forward_open "" "${CLX} --reject_size=1 --supported_size=16" tag_rw2 --type=sint32
            "--tag=${T}&name=TestBigArray" --timeout=10000)
    mvp_old(tag_rw2_delay_timeout "PLCTAG_ERR_TIMEOUT" "${CLX} --delay-ms=5000" tag_rw2 --type=sint32
            "--tag=${T}&name=TestBigArray" --timeout=1000)
    foreach(corrupt conn_id short_cpf short_cip eip_cmd session context)
        mvp_old(tag_rw2_corrupt_${corrupt} "PLCTAG_ERR_TIMEOUT" "${CLX} --corrupt=${corrupt}:100" tag_rw2 --type=sint32
                "--tag=${T}&name=TestBigArray")
    endforeach()

    mvp_old(cip_ops_abort_packed "" "${CLX} --delay-ms=100" test_cip_ops --mode=abort-packed --count=20 "--base=${T}")
    mvp_old(cip_ops_destroy_in_flight "" "${CLX} --delay-ms=50" test_cip_ops --mode=destroy-in-flight --count=10
            "--base=${T}")
    mvp_old(cip_ops_many_tags "" "${CLX}" test_cip_ops --mode=many-tags --count=450 "--base=${T}")
    mvp_old(write_before_read_abort "" "${CLX}" test_write_before_read --abort-create-read
            "--tag=${T}&elem_count=1&name=Test_Array_1" "--tag=${T}&elem_count=1000&name=Test_Array_1")
    mvp_old(write_before_read_missing "" "${CLX}" test_write_before_read --missing-tag "--tag=${T}&name=No_Such_Tag")
    mvp_old(shutdown_restart "" "${CLX}" test_shutdown_restart "--tag=${T}&name=TestBigArray")
    mvp_old(create_shutdown_race "" "" test_create_shutdown_race)
    mvp_old(thread_stress "" "${CLX}" thread_stress 20 "${T}&name=TestBigArray")
    mvp_old(parallel_write "" "${CLX}" test_parallel_write "--tag=${T}&name=TestBigArray[0]"
            "--tag=${T}&name=TestBigArray[1]" --rounds=20)
    # Phase 10 (docs/simplified_libplctag_plan.md)
    mvp_old(set_size_fixed_system "" "" test_set_size_fixed "--tag=protocol=system&name=version")
    mvp_old(callback "" "${CLX}" test_callback
            "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&cpu=LGX&elem_count=10&name=TestBigArray")
    mvp_old(callback_ex_async "" "${CLX}" test_callback_ex_async
            "--tag=protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&cpu=LGX&elem_count=10&name=TestBigArray")
    set(API_TAGS "--tag=TestReal:REAL[1] --tag=TestLReal:LREAL[1] --tag=TestLint:LINT[1] --tag=TestSint:SINT[1]")
    set(API "protocol=ab-eip&gateway=127.0.0.1:{PORT}&path=1,0&plc=ControlLogix&elem_count=1")
    mvp_old(lib_api_coverage "" "${CLX} ${API_TAGS}" test_lib_api_coverage
            "--real-tag=${API}&elem_type=REAL&name=TestReal" "--lreal-tag=${API}&elem_type=LREAL&name=TestLReal"
            "--lint-tag=${API}&elem_type=LINT&name=TestLint" "--sint-tag=${API}&elem_type=SINT&name=TestSint"
            "--byteorder-tag=${API}&name=TestBigArray")
    mvp_old(array_notation "" "${CLX}" test_array_notation "127.0.0.1:{PORT}" "1,0" TestBigArray 5)

    # these name 127.0.0.1 with the default port, so they run alone, as W1 does
    mvp_old(callback_ex "" "${CLX} --port=44818" test_callback_ex)
    mvp_old(simultaneous_rw "" "" test_simultaneous_rw_ab_server)
    set_tests_properties(mvp_old_callback_ex PROPERTIES RUN_SERIAL TRUE)
    # it starts ./ab_server itself
    set_tests_properties(mvp_old_simultaneous_rw PROPERTIES RUN_SERIAL TRUE WORKING_DIRECTORY $<TARGET_FILE_DIR:ab_server>)

    if(BUILD_EXAMPLES)
        set(CLX_EXAMPLES "${CLX} --tag=TestBOOL:BOOL[1] --tag=TestSTRINGArray:STRING[4]")
        mvp_old(example_simple "" "${CLX}" simple "--tag=${T}&elem_count=10&name=TestBigArray")
        mvp_old(example_async "" "${CLX}" async "--tag=${T}&name=TestBigArray[%d]")
        mvp_old(example_bits "" "${CLX_EXAMPLES}" bits "--tag=${T}&name=TestBOOL")
        mvp_old(example_strings "" "${CLX_EXAMPLES}" strings "--tag=${T}&elem_count=4&name=TestSTRINGArray" --write)
        mvp_old(example_multithread "" "${CLX}" multithread "--tag=${T}&name=TestBigArray[0]" --seconds=2)
    endif()
endif()
