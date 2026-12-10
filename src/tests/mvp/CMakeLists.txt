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
                 S25 S26 S27 S28 S29 S30 S31 S32)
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
endif()
