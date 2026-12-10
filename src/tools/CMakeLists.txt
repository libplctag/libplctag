message("Building tools.")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
endif()

# Build tool executables
add_subdirectory("ab_server")
# ponytail: written for the old library; off until MVP Phase 9.
if(TARGET plctag_static AND LIBPLCTAG_MVP_OLD_TARGETS)
    add_subdirectory("tag_rw2")
    add_subdirectory("list_tags_cip")
endif()
