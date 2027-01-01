cmake_minimum_required(VERSION 3.18)
project(sync_history LANGUAGES CXX)
if(NOT CMAKE_CXX_STANDARD MATCHES "^(11|17)$")
    message(FATAL_ERROR "Choose -DCMAKE_CXX_STANDARD=11 or 17")
endif()
option(OBSERVE_V1_FORK "Reproduce unsafe behavior on the pre-lineage raw protocols" OFF)

find_package(mdbx_containers CONFIG REQUIRED)
find_package(Threads REQUIRED)
add_executable(history history.cpp)
target_compile_definitions(history PRIVATE MDBXC_SYNC_ENABLED=1)
target_link_libraries(history PRIVATE mdbx_containers::mdbx_containers Threads::Threads)
set_target_properties(history PROPERTIES CXX_EXTENSIONS OFF CXX_STANDARD_REQUIRED ON)
if(MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    target_link_options(history PRIVATE "-Wl,--undefined=_tls_used")
endif()

enable_testing()
function(history_case scenario)
    add_test(NAME history_${scenario} COMMAND "${CMAKE_COMMAND}"
        "-DPROGRAM=$<TARGET_FILE:history>" "-DSCENARIO=${scenario}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/run.cmake")
endfunction()

history_case(control)
if(OBSERVE_V1_FORK)
    history_case(observe)
endif()
