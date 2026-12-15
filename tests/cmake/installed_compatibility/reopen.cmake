include("${CMAKE_CURRENT_LIST_DIR}/scratch.cmake")

function(invoke program operation)
    execute_process(COMMAND "${program}" "${operation}" records.mdbx
        WORKING_DIRECTORY "${dir}" RESULT_VARIABLE status TIMEOUT 30)
    if(NOT status STREQUAL "0")
        message(FATAL_ERROR "${program} ${operation} failed in ${dir}: ${status}")
    endif()
endfunction()

invoke("${WRITER}" write)
invoke("${READER}" read)
invoke("${LEGACY}" legacy)
invoke("${WRITER}" read)
