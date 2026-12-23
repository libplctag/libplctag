message("Building test_read_write_events.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

set(TEST_READ_WRITE_EVENTS_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/test_read_write_events.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../utils/compat_utils.c
)

add_executable(test_read_write_events ${TEST_READ_WRITE_EVENTS_FILES})

target_include_directories(test_read_write_events PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../utils)

target_link_libraries(test_read_write_events PUBLIC plctag_static ${EXTRA_LINKER_LIBS})
target_link_options(test_read_write_events PRIVATE ${STATIC_C_LINKER_OPTIONS} ${EXTRA_LINK_FLAGS})
