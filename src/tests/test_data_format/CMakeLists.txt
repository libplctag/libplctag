message("Building test_data_format.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

set(TEST_DATA_FORMAT_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/test_data_format.c
)

add_executable(test_data_format ${TEST_DATA_FORMAT_FILES})


target_link_libraries(test_data_format PUBLIC plctag_static ${EXTRA_LINKER_LIBS})
target_link_options(test_data_format PRIVATE ${STATIC_C_LINKER_OPTIONS} ${EXTRA_LINK_FLAGS})
