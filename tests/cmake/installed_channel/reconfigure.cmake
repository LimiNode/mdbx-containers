cmake_minimum_required(VERSION 3.18)

# Test find_package's own cache without modifying a real installation.
# The CONFIG stub isolates version-file selection from native dependencies.
string(RANDOM LENGTH 16 leaf)
set(work "${CMAKE_CURRENT_BINARY_DIR}/reconfigure-${leaf}")
set(dir "${work}/active/lib/cmake/mdbx_containers")
file(MAKE_DIRECTORY "${dir}")
set(version_file "${dir}/mdbx_containersConfigVersion.cmake")
file(WRITE "${dir}/mdbx_containersConfig.cmake" "# test only\n")
include(CMakePackageConfigHelpers)
write_basic_package_version_file("${version_file}" VERSION 1.0.1
    COMPATIBILITY SameMajorVersion ARCH_INDEPENDENT)

function(configure_consumer stage)
    set(generator_args "")
    if(TEST_GENERATOR)
        list(APPEND generator_args -G "${TEST_GENERATOR}")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}/cache"
        ${generator_args} -B "${work}/consumer" "-DPREFIX=${work}/active" "-DSTAGE=${stage}"
        RESULT_VARIABLE rc)
    if(NOT rc STREQUAL "0")
        message(FATAL_ERROR "Cache test failed: ${stage}")
    endif()
endfunction()

configure_consumer(release)
set(fallback "${work}/stable/lib/cmake/mdbx_containers")
file(MAKE_DIRECTORY "${fallback}")
configure_file("${version_file}" "${fallback}/mdbx_containersConfigVersion.cmake" COPYONLY)
configure_file("${dir}/mdbx_containersConfig.cmake" "${fallback}/mdbx_containersConfig.cmake" COPYONLY)
configure_file("${TEST_PACKAGE_DIR}/mdbx_containersConfigVersion.cmake" "${version_file}" COPYONLY)
configure_consumer(replaced)
configure_consumer(competing)
configure_consumer(pinned)
configure_consumer(revoked)
