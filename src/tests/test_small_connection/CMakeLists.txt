message("Building test_small_connection.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

add_executable(test_small_connection ${CMAKE_CURRENT_SOURCE_DIR}/test_small_connection.c)

target_link_libraries(test_small_connection PRIVATE plctag_static ${EXTRA_LINKER_LIBS})
target_link_options(test_small_connection PRIVATE ${STATIC_C_LINKER_OPTIONS} ${EXTRA_LINK_FLAGS})
