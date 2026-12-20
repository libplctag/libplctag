message("Building test_string_size_change.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

set(TEST_STRING_SIZE_CHANGE_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/test_string_size_change.c
)

add_executable(test_string_size_change ${TEST_STRING_SIZE_CHANGE_FILES})


target_link_libraries(test_string_size_change PUBLIC plctag_static ${EXTRA_LINKER_LIBS})
target_link_options(test_string_size_change PRIVATE ${STATIC_C_LINKER_OPTIONS} ${EXTRA_LINK_FLAGS})
