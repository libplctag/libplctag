message("Building examples.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_MINSIZEREL}")
endif()

 # message("CMAKE_C_FLAGS = ${CMAKE_C_FLAGS}")
 # message("CMAKE_CXX_FLAGS = ${CMAKE_CXX_FLAGS}")

 set(EXAMPLE_EXECUTABLES
  async
#  bits         (bit tags, plc_tag_get_bit(): out of the MVP)
#  data_dumper  (in backup/)
#  get_identity (@identity: out of the MVP)
#  multithread  (plc_tag_lock(): out of the MVP)
#  shared_tag   (find_or_create_tag, destroy_tag_after_idle_sec: out of the MVP)
  simple
#  strings      (string calls: out of the MVP)
)

if(TARGET plctag_static)
foreach(example ${EXAMPLE_EXECUTABLES})
    # message("${example}:${CMAKE_BUILD_TYPE} is being compiled with flags=${CMAKE_C_FLAGS}")

    add_executable(${example} "${CMAKE_CURRENT_SOURCE_DIR}/${example}.c" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/utils/compat_utils.c")
    target_include_directories(${example} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../tools/utils")

    # STATIC_C_LINKER_OPTIONS (cmake_toolchains/clang_or_gcc.cmake) already goes static-free when
    # sanitizers are enabled, same as every other target (tools, tests) that uses it.
    target_link_options(${example} PRIVATE ${STATIC_C_LINKER_OPTIONS} ${EXTRA_LINK_FLAGS})

    # Link with the static library and apply static linking flags
    target_link_libraries(${example} plctag_static ${EXTRA_LINKER_LIBS})

    # if(STATIC_LINK_OPTIONS)
    #     set(EXTRA_LINK_OPTIONS "${EXTRA_LINK_OPTIONS} ${STATIC_LINK_OPTIONS}")
    # endif()

    # if(EXTRA_LINK_OPTIONS)
    #     target_link_options(${example} PRIVATE ${EXTRA_LINK_OPTIONS})
    # endif()
endforeach()
endif()
