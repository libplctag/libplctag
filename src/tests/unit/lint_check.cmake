# U28: runs clang-tidy on FILE and fails unless it reports exactly EXPECTED missing-brace diagnostics.
# Usage: cmake -DCLANG_TIDY=<exe> -DFILE=<file> -DINCLUDE=<dir> -DEXPECTED=<n> -P lint_check.cmake
execute_process(COMMAND ${CLANG_TIDY} ${FILE} -- -std=c11 -I${INCLUDE}
                OUTPUT_VARIABLE out ERROR_VARIABLE err)
string(REGEX MATCHALL "statement should be inside braces" hits "${out}")
list(LENGTH hits count)
if(NOT count EQUAL EXPECTED)
    message(FATAL_ERROR "expected ${EXPECTED} brace diagnostics in ${FILE}, got ${count}\n${out}${err}")
endif()
