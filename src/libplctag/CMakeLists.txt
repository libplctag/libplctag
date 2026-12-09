message("Building libplctag library.")

# generate version file from CMake info.
CONFIGURE_FILE("${CMAKE_CURRENT_LIST_DIR}/lib/version.h.in" "${CMAKE_CURRENT_LIST_DIR}/lib/version.h" @ONLY)

# Parse libplctag.h to generate internal debug constants
# This creates add_custom_command for debug_generated.h and debug_module_names.c
# The .c file is included in libplctag_SRCS below, so CMake tracks the dependency automatically
# include("${CMAKE_CURRENT_LIST_DIR}/cmake/ParseLibplctagHeader.cmake")
# parse_libplctag_header(
#     "${CMAKE_CURRENT_LIST_DIR}/lib/libplctag.h"
#     "${CMAKE_CURRENT_LIST_DIR}/../utils/debug_generated.h"
#     "${CMAKE_CURRENT_LIST_DIR}/../utils/debug_module_names.c"
# )
# DEBUG_GENERATED_NAMES_C is now set and used in libplctag_SRCS

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_DEBUG}")
    set(EXTRA_LINK_FLAGS "${EXTRA_LINK_FLAGS} ${EXTRA_LINK_FLAGS_DEBUG}")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${EXTRA_LINK_FLAGS_DEBUG}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${EXTRA_LINK_FLAGS_DEBUG}")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_MINSIZEREL}")
    set(EXTRA_LINK_FLAGS "${EXTRA_LINK_FLAGS} ${EXTRA_LINK_FLAGS_MINSIZEREL}")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${EXTRA_LINK_FLAGS_MINSIZEREL}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${EXTRA_LINK_FLAGS_MINSIZEREL}")
endif()

# message("CMAKE_C_FLAGS = ${CMAKE_C_FLAGS}")

# message("Adding AB protocol sources to build.")
# add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/protocols/ab")

# set up the library sources
set ( libplctag_SRCS
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/init.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/init.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/conn_stats.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/conn_stats.h"
                     "${CMAKE_CURRENT_LIST_DIR}/lib/libplctag.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/lib.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/tag.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/tag_attribs.c"
                     "${CMAKE_CURRENT_LIST_DIR}/lib/version.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/lib/version.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/protocols/mb/modbus.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/protocols/mb/modbus.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/protocols/system/system.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/protocols/system/system.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/protocols/system/tag.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/atomic_utils.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/atomic_utils.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/attr.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/attr.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/byteorder.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/debug.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/debug.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/debug_module_names.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/hash.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/hash.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/hashtable.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/hashtable.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/macros.h"
                     "${CMAKE_CURRENT_LIST_DIR}/../utils/random_utils.c"
                     "${CMAKE_CURRENT_LIST_DIR}/../utils/random_utils.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/rc.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/rc.h"
                     "${CMAKE_CURRENT_LIST_DIR}/../utils/backoff.c"
                     "${CMAKE_CURRENT_LIST_DIR}/../utils/backoff.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/time_utils.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/time_utils.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/vector.c"
#                    "${CMAKE_CURRENT_LIST_DIR}/../utils/vector.h"
#                    "${CMAKE_CURRENT_LIST_DIR}/../platform/platform_common.c"
#                    "${PLATFORM_SHIM_PATH}/platform.c"
#                    "${PLATFORM_SHIM_PATH}/platform.h"
    )

# list(APPEND libplctag_SRCS "${AB_PROTOCOL_SOURCES}")

# MVP sources (docs/MVP_plan.md), relative to src/.  Each is added once it exists, so the build works at every phase.
set(libplctag_MVP_FILES
    utils/native.h utils/native.c utils/bytes.h utils/debug.h utils/debug.c
    libplctag/lib/mvp_limits.h libplctag/protocols/cip/frame.h libplctag/protocols/cip/cip_limits.h
    libplctag/lib/attr_list.h libplctag/lib/attr.h libplctag/lib/attr.c
    libplctag/protocols/cip/cip.h libplctag/protocols/cip/cip.c libplctag/protocols/cip/io.c
    libplctag/lib/tag.h libplctag/protocols/cip/cip_ops.h libplctag/protocols/cip/cip_ops.c libplctag/lib/lib.c)
set(libplctag_MVP_C_SRCS "")
foreach(mvp_file ${libplctag_MVP_FILES})
    set(mvp_path "${CMAKE_CURRENT_LIST_DIR}/../${mvp_file}")
    if(EXISTS "${mvp_path}")
        list(APPEND libplctag_SRCS "${mvp_path}")
        if(mvp_file MATCHES "\\.c$")
            list(APPEND libplctag_MVP_C_SRCS "${mvp_path}")
        endif()
    endif()
endforeach()

# Brace lint: every control statement has braces (.clang-tidy at the repository root).  Run with: cmake --build . --target lint
find_program(CLANG_TIDY_EXE NAMES clang-tidy)
if(CLANG_TIDY_EXE AND libplctag_MVP_C_SRCS)
    add_custom_target(lint
        COMMAND ${CLANG_TIDY_EXE} ${libplctag_MVP_C_SRCS} -- -std=c11 -I${CMAKE_CURRENT_LIST_DIR}/..
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "clang-tidy brace check on the library sources")
endif()

# ponytail: lib.c has the whole public API only at the end of MVP Phase 6, which sets this ON.  Until then the
# library, and every target that links it, is skipped; the MVP unit tests compile the sources directly.
set(libplctag_MVP_API_COMPLETE OFF)
if(NOT libplctag_MVP_API_COMPLETE)
    message(STATUS "libplctag: the MVP public API is not complete yet.  The library, and every target that links it, is skipped.")
else()


macro(print_all_ar_link_variables)
    message(STATUS "print_all_ar_link_variables------------------------------------------{")
    get_cmake_property(_variableNames VARIABLES)
    foreach (_variableName ${_variableNames})
        string(REGEX MATCH "^CMAKE_AR.*" MATCHED_STR "${_variableName}")
        if(MATCHED_STR)
            message(STATUS "${_variableName}=${${_variableName}}")
        endif()
            
        string(REGEX MATCH ".*LINK.*" MATCHED_STR "${_variableName}")
        if(MATCHED_STR)
            message(STATUS "${_variableName}=${${_variableName}}")
        endif()
    endforeach()
    message(STATUS "print_all_ar_link_variables------------------------------------------}")
endmacro()

# Debugging
# print_all_ar_link_variables()

# libatomic only where 64-bit atomics need it.  Linking it anyway breaks musl-gcc binaries on
# hosts with no musl libatomic.so.1.
include(CheckCSourceCompiles)
check_c_source_compiles("#include <stdatomic.h>
#include <stdint.h>
int main(void) { _Atomic int64_t x = 0; return (int)atomic_fetch_add(&x, 1); }" PLCTAG_ATOMICS_WITHOUT_LIB)

# shared library
# Note: No add_dependencies needed - DEBUG_GENERATED_NAMES_C in sources triggers generation automatically
add_library(plctag_dyn SHARED ${libplctag_SRCS} )
target_link_libraries(plctag_dyn ${EXTRA_LINKER_LIBS})
# Link atomic library for 64-bit atomic operations on 32-bit ARM
# Link math library (main library may use sqrt in some places)
if(UNIX AND NOT APPLE)
    if(NOT PLCTAG_ATOMICS_WITHOUT_LIB)
        target_link_libraries(plctag_dyn atomic)
    endif()
    target_link_libraries(plctag_dyn m)
elseif(UNIX)
    # macOS: link math library
    target_link_libraries(plctag_dyn m)
endif()
set_target_properties(plctag_dyn PROPERTIES
    VERSION "${libplctag_VERSION_MAJOR}.${libplctag_VERSION_MINOR}.${libplctag_VERSION_PATCH}"
    SOVERSION "${libplctag_VERSION_MAJOR}.${libplctag_VERSION_MINOR}"
    OUTPUT_NAME "plctag"
)

# if(EXTRA_LINK_FLAGS)
#     target_link_options(plctag_dyn PUBLIC "${EXTRA_LINK_FLAGS}")
# endif()

if(PLATFORM_WINDOWS)
    target_compile_definitions(plctag_dyn PUBLIC -D_CRT_SECURE_NO_WARNINGS)
endif(PLATFORM_WINDOWS)

if(LIBPLCTAG_ENABLE_COVERAGE)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(plctag_dyn PRIVATE --coverage)
        target_link_options(plctag_dyn PUBLIC --coverage)
    endif()
endif()

install(TARGETS plctag_dyn
    LIBRARY DESTINATION lib${LIB_SUFFIX}
    COMPONENT runtime)

# static library
# Note: No add_dependencies needed - DEBUG_GENERATED_NAMES_C in sources triggers generation automatically
add_library(plctag_static STATIC ${libplctag_SRCS} )
target_link_libraries(plctag_static ${EXTRA_LINKER_LIBS})
# Link atomic library for 64-bit atomic operations on 32-bit ARM
# Link math library (main library may use sqrt in some places)
if(UNIX AND NOT APPLE)
    if(NOT PLCTAG_ATOMICS_WITHOUT_LIB)
        target_link_libraries(plctag_static atomic)
    endif()
    target_link_libraries(plctag_static m)
elseif(UNIX)
    # macOS: link math library
    target_link_libraries(plctag_static m)
endif()
set_target_properties(plctag_static PROPERTIES SOVERSION "${libplctag_VERSION_MAJOR}.${libplctag_VERSION_MINOR}" OUTPUT_NAME "plctag_static")
target_compile_definitions(plctag_static PUBLIC -DLIBPLCTAG_STATIC=1)

# if(STATIC_LINK_OPTIONS)
#     target_link_options(plctag_static PUBLIC "${EXTRA_LINK_FLAGS} ${STATIC_LINK_OPTIONS}")
# endif()

if(PLATFORM_WINDOWS)
    target_compile_definitions(plctag_static PUBLIC -D_CRT_SECURE_NO_WARNINGS)
endif(PLATFORM_WINDOWS)

if(LIBPLCTAG_ENABLE_COVERAGE)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(plctag_static PRIVATE --coverage)
        target_link_options(plctag_static PUBLIC --coverage)
    endif()
endif()

endif()

# make sure the .h file is in the output directory
CONFIGURE_FILE("${CMAKE_CURRENT_LIST_DIR}/lib/libplctag.h" "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}/libplctag.h" COPYONLY)

if(TARGET plctag_static)
    install(TARGETS plctag_static
        ARCHIVE DESTINATION lib${LIB_SUFFIX}
        COMPONENT devel)
endif()

install(FILES "${CMAKE_CURRENT_LIST_DIR}/lib/libplctag.h"
    DESTINATION include
    COMPONENT devel)

if(EXISTS "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}/libplctag.pc")
    install(FILES "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}/libplctag.pc"
            DESTINATION "lib${LIB_SUFFIX}/pkgconfig"
            COMPONENT devel)
endif()
