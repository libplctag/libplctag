message("Building tools.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

# Build tool executables
add_subdirectory("ab_server")
# ponytail: these link the library; skipped until the MVP library has sources.
if(TARGET plctag_static)
    add_subdirectory("tag_rw2")
    add_subdirectory("list_tags_cip")
endif()
