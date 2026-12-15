include("${CMAKE_CURRENT_LIST_DIR}/../installed_compatibility/scratch.cmake")

function(step program operation expected)
    execute_process(COMMAND "${program}" "${operation}" "${KIND}"
        WORKING_DIRECTORY "${dir}" RESULT_VARIABLE status TIMEOUT 30)
    if(NOT status STREQUAL "${expected}")
        message(FATAL_ERROR "${program} ${operation} ${KIND}: expected ${expected}, got ${status}")
    endif()
endfunction()

if(KIND STREQUAL "config")
    step("${READER}" check "${EXPECTED}")
else()
    step("${WRITER}" write 0)
    step("${READER}" read "${EXPECTED}")
    step("${WRITER}" read 0)
endif()
