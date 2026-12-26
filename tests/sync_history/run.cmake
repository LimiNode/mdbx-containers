# Give every invocation its own directory, including ctest --repeat.
string(RANDOM LENGTH 16 serial)
set(dir "${CMAKE_CURRENT_BINARY_DIR}/fixtures/${serial}")
if(EXISTS "${dir}")
    message(FATAL_ERROR "Refuse to reuse a fixture")
endif()
file(MAKE_DIRECTORY "${dir}")
message(STATUS "History fixtures: ${dir}")
execute_process(COMMAND "${PROGRAM}" "${SCENARIO}" WORKING_DIRECTORY "${dir}"
    TIMEOUT 120 RESULT_VARIABLE status)
if(NOT status STREQUAL "0")
    message(FATAL_ERROR "History ${SCENARIO} failed: ${status}")
endif()
