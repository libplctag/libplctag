message("Building tools.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

# Build tool executables
add_subdirectory("ab_server")
if(TARGET plctag_static)
    add_subdirectory("tag_rw2")
endif()
# add_subdirectory("list_tags_cip")  # @tags and @udt, out of the MVP (docs/MVP_TODO.md)
