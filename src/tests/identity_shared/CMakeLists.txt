message("Building identity_shared.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

add_executable(identity_shared ${CMAKE_CURRENT_SOURCE_DIR}/identity_shared.c)

target_link_libraries(identity_shared PUBLIC plctag_static ${EXTRA_LINKER_LIBS})
target_link_options(identity_shared PRIVATE ${STATIC_C_LINKER_OPTIONS} ${EXTRA_LINK_FLAGS})
