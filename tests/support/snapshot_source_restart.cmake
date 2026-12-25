foreach(mode IN ITEMS manifest complete logical)
    foreach(phase IN ITEMS seed restart rng-failure rng-collision)
        execute_process(COMMAND "${PROBE}" "${mode}" "${phase}"
            RESULT_VARIABLE result)
        if(NOT result STREQUAL "0")
            message(FATAL_ERROR "Snapshot source restart (${mode}/${phase}): ${result}")
        endif()
    endforeach()
endforeach()
