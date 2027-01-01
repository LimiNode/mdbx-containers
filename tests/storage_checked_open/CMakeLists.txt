cmake_minimum_required(VERSION 3.18)
project(mdbxc_storage_checked_open LANGUAGES CXX)

if(NOT CMAKE_CXX_STANDARD MATCHES "^(11|17)$")
    message(FATAL_ERROR "Choose -DCMAKE_CXX_STANDARD=11 or 17")
endif()
option(OBSERVE_UNCHECKED_ALIAS "Reproduce a deletion through an incompatible wrapper" OFF)
option(REQUIRE_CHECKED_OPEN "Require MXCT v1 admission" ON)
if(OBSERVE_UNCHECKED_ALIAS AND REQUIRE_CHECKED_OPEN)
    message(FATAL_ERROR "Observation and acceptance are separate runs")
endif()
find_package(mdbx_containers CONFIG REQUIRED)
find_package(Threads REQUIRED)

enable_testing()
function(add_case mode kind action tracking sync)
    add_test(NAME "alias_${mode}_${kind}_${action}_${tracking}_s${sync}"
        COMMAND "${CMAKE_COMMAND}" "-DPROGRAM=$<TARGET_FILE:alias_s${sync}>"
            "-DMODE=${mode}" "-DKIND=${kind}" "-DACTION=${action}" "-DTRACKING=${tracking}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/run.cmake")
endfunction()

foreach(sync 0 1)
    add_executable(alias_s${sync} alias.cpp)
    if(REQUIRE_CHECKED_OPEN)
        target_compile_definitions(alias_s${sync} PRIVATE MDBXC_TEST_CHECKED_STORAGE=1)
    endif()
    target_compile_definitions(alias_s${sync} PRIVATE MDBXC_SYNC_ENABLED=${sync})
    target_link_libraries(alias_s${sync} PRIVATE mdbx_containers::mdbx_containers Threads::Threads)
    set_target_properties(alias_s${sync} PROPERTIES CXX_EXTENSIONS OFF CXX_STANDARD_REQUIRED ON)
    foreach(tracking tracked untracked)
        add_case(control strict read ${tracking} ${sync})
        add_case(compatible strict read ${tracking} ${sync})
        if(OBSERVE_UNCHECKED_ALIAS)
            set(mode observe)
        elseif(REQUIRE_CHECKED_OPEN)
            set(mode checked)
        else()
            continue()
        endif()
        foreach(kind strict ordinary set)
            foreach(action read automatic external rollback)
                add_case(${mode} ${kind} ${action} ${tracking} ${sync})
            endforeach()
        endforeach()
    endforeach()
endforeach()

# Optional second fixture: separate processes and different native versions.
if(TAG_ROOT OR TAG_NATIVE_INCLUDE OR TAG_NATIVE_LIBRARY)
    if(NOT REQUIRE_CHECKED_OPEN OR NOT EXISTS "${TAG_ROOT}/include/mdbx_containers.hpp"
       OR NOT EXISTS "${TAG_NATIVE_INCLUDE}/mdbx.h" OR NOT EXISTS "${TAG_NATIVE_LIBRARY}")
        message(FATAL_ERROR "Historical admission requires the v1.0.1 source, native include and library")
    endif()
    function(add_tag_executable target src)
        add_executable(${target} "${src}")
        target_include_directories(${target} PRIVATE "${TAG_ROOT}/include" "${TAG_NATIVE_INCLUDE}")
        target_link_libraries(${target} PRIVATE "${TAG_NATIVE_LIBRARY}" Threads::Threads)
        if(WIN32)
            target_link_libraries(${target} PRIVATE ntdll)
        endif()
        if(MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 8)
            target_link_options(${target} PRIVATE "-Wl,--undefined=_tls_used")
        endif()
        set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF CXX_STANDARD_REQUIRED ON)
    endfunction()
    add_tag_executable(tag_writer v101.cpp)
    add_executable(checked_reader adoption.cpp)
    target_link_libraries(checked_reader PRIVATE mdbx_containers::mdbx_containers Threads::Threads)
    set_target_properties(checked_reader PROPERTIES CXX_EXTENSIONS OFF CXX_STANDARD_REQUIRED ON)
    add_test(NAME adoption_v101 COMMAND "${CMAKE_COMMAND}"
        "-DWRITER=$<TARGET_FILE:tag_writer>" "-DREADER=$<TARGET_FILE:checked_reader>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/adoption.cmake")

    # Keep both the historical reader and writer out of the installed
    # package's include and link graph. Only logical records cross processes.
    set(migration "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/migrate_v101")
    add_tag_executable(mdbxc_v101_export "${migration}/export.cpp")
    add_tag_executable(migration_writer migration_writer.cpp)
    add_executable(mdbxc_checked_import "${migration}/import.cpp")
    add_executable(migration_probe migration_probe.cpp)
    foreach(target IN ITEMS mdbxc_checked_import migration_probe)
        target_link_libraries(${target} PRIVATE mdbx_containers::mdbx_containers)
        target_compile_definitions(${target} PRIVATE MDBXC_SYNC_ENABLED=0)
        set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF CXX_STANDARD_REQUIRED ON)
    endforeach()
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_test(NAME migration_v101 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/migration_test.py" "${migration}/migrate.py"
        "$<TARGET_FILE:migration_writer>" "$<TARGET_FILE:migration_probe>"
        "$<TARGET_FILE:mdbxc_v101_export>" "$<TARGET_FILE:mdbxc_checked_import>")
    set_tests_properties(migration_v101 PROPERTIES TIMEOUT 180)

    add_tag_executable(secondary_source secondary_source.cpp)
    add_executable(secondary_target secondary_target.cpp)
    target_link_libraries(secondary_target PRIVATE mdbx_containers::mdbx_containers)
    target_compile_definitions(secondary_target PRIVATE MDBXC_SYNC_ENABLED=0)
    set_target_properties(secondary_target PROPERTIES CXX_EXTENSIONS OFF CXX_STANDARD_REQUIRED ON)
    add_test(NAME migration_secondary_index_v101 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/secondary_test.py"
        "$<TARGET_FILE:secondary_source>" "$<TARGET_FILE:secondary_target>")
    set_tests_properties(migration_secondary_index_v101 PROPERTIES TIMEOUT 120)
endif()
