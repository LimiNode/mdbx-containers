cmake_minimum_required(VERSION 3.18)
project(mdbxc_installed_compatibility LANGUAGES CXX)

find_package(mdbx_containers CONFIG REQUIRED)
if(NOT EXISTS "${MDBXC_PREVIOUS_INCLUDE}/mdbx_containers/tables.hpp")
    message(FATAL_ERROR "MDBXC_PREVIOUS_INCLUDE must point at earlier public headers")
endif()

function(build_pair suffix source)
    add_executable(previous${suffix} "${source}")
    add_executable(candidate${suffix} "${source}")
    target_include_directories(previous${suffix} PRIVATE "${MDBXC_PREVIOUS_INCLUDE}")
    target_link_libraries(previous${suffix} PRIVATE mdbx::mdbx)
    target_link_libraries(candidate${suffix} PRIVATE mdbx_containers::mdbx_containers)
    target_compile_definitions(candidate${suffix} PRIVATE MDBXC_CANDIDATE=1)
    if(MDBXC_PREVIOUS_STANDARD)
        set_target_properties(previous${suffix} PROPERTIES CXX_STANDARD "${MDBXC_PREVIOUS_STANDARD}")
    endif()
    set_target_properties(candidate${suffix} previous${suffix}
        PROPERTIES CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endfunction()

build_pair("" main.cpp)
build_pair(_sync restart.cpp)
target_compile_definitions(previous_sync PRIVATE MDBXC_SYNC_ENABLED=1)
target_compile_definitions(candidate_sync PRIVATE MDBXC_SYNC_ENABLED=1)
enable_testing()

foreach(writer previous candidate)
    set(reader previous)
    if(writer STREQUAL previous)
        set(reader candidate)
    endif()
    add_test(NAME ${writer}_to_${reader}
        COMMAND "${CMAKE_COMMAND}"
            "-DWRITER=$<TARGET_FILE:${writer}>"
            "-DREADER=$<TARGET_FILE:${reader}>"
            "-DLEGACY=$<TARGET_FILE:previous>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/reopen.cmake")
    add_test(NAME ${writer}_to_${reader}_sync
        COMMAND "${CMAKE_COMMAND}"
            "-DWRITER=$<TARGET_FILE:${writer}_sync>"
            "-DREADER=$<TARGET_FILE:${reader}_sync>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/restart.cmake")
endforeach()

option(MDBXC_MEASURE_INSPECTION "Measure warm catalog probes and tracked access" OFF)
if(MDBXC_MEASURE_INSPECTION)
    add_executable(inspection_cost inspection.cpp)
    target_link_libraries(inspection_cost PRIVATE mdbx_containers::mdbx_containers)
    add_test(NAME inspection_cost COMMAND "${CMAKE_COMMAND}"
        "-DPROGRAM=$<TARGET_FILE:inspection_cost>" -P "${CMAKE_CURRENT_SOURCE_DIR}/inspect.cmake")
endif()
