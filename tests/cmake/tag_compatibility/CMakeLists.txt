cmake_minimum_required(VERSION 3.18)
project(mdbxc_tag_compatibility LANGUAGES CXX)

if(NOT CMAKE_CXX_STANDARD MATCHES "^(11|17)$")
    message(FATAL_ERROR "Run each historical probe with CMAKE_CXX_STANDARD=11 or 17")
endif()
find_package(mdbx_containers CONFIG REQUIRED)
foreach(root MDBXC_TAG_INCLUDE MDBXC_BASELINE_INCLUDE)
    if(NOT EXISTS "${${root}}/mdbx_containers/AnyValueTable.hpp")
        message(FATAL_ERROR "${root} must point to separate public headers")
    endif()
endforeach()

# Keep each header-only version in its own process. No network checkout.
add_executable(tag main.cpp)
add_executable(baseline main.cpp)
add_executable(candidate main.cpp)
target_include_directories(tag PRIVATE "${MDBXC_TAG_INCLUDE}")
target_include_directories(baseline PRIVATE "${MDBXC_BASELINE_INCLUDE}")
target_compile_definitions(tag PRIVATE MDBXC_HISTORIC_TAG=1)
target_link_libraries(tag PRIVATE mdbx::mdbx)
target_link_libraries(baseline PRIVATE mdbx::mdbx)
target_link_libraries(candidate PRIVATE mdbx_containers::mdbx_containers)
set_target_properties(tag baseline candidate PROPERTIES CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)

option(MDBXC_REQUIRE_TAG_PARITY "Require unchanged v1.0.1 semantics instead of checking exact differences" OFF)
enable_testing()

foreach(writer tag baseline candidate)
    foreach(reader tag baseline candidate)
        if(writer STREQUAL reader)
            continue()
        endif()
        foreach(kind map untagged tagged)
            set(expected 0)
            if(kind STREQUAL "tagged" AND NOT MDBXC_REQUIRE_TAG_PARITY)
                if(writer STREQUAL "tag")
                    set(expected 10)
                elseif(reader STREQUAL "tag")
                    set(expected 11)
                endif()
            endif()
            add_test(NAME ${writer}_to_${reader}_${kind} COMMAND "${CMAKE_COMMAND}"
                "-DWRITER=$<TARGET_FILE:${writer}>"
                "-DREADER=$<TARGET_FILE:${reader}>"
                "-DKIND=${kind}" "-DEXPECTED=${expected}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/check.cmake")
        endforeach()
    endforeach()
    if(CMAKE_CXX_STANDARD GREATER_EQUAL 17)
        set(expected 0)
        if(NOT writer STREQUAL "tag" AND NOT MDBXC_REQUIRE_TAG_PARITY)
            set(expected 12)
        endif()
        add_test(NAME ${writer}_config COMMAND "${CMAKE_COMMAND}"
            "-DREADER=$<TARGET_FILE:${writer}>"
            "-DKIND=config" "-DEXPECTED=${expected}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check.cmake")
    endif()
endforeach()
