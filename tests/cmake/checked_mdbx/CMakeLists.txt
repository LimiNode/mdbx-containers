cmake_minimum_required(VERSION 3.18)
project(mdbxc_checked_reads LANGUAGES C CXX)

# Compile the amalgamation ourselves: a Release libmdbx can omit the DBI
# validity assertion in mdbx_cmp even if the C++ test assertions are active.
if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" OR MSVC)
    message(FATAL_ERROR "The checked provider smoke needs a GNU-style C compiler")
endif()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(MDBXC_CHECKED_SOURCE "${root}/external/libmdbx" CACHE PATH "libmdbx amalgamation")
find_package(Threads REQUIRED)
add_library(checked_provider STATIC "${MDBXC_CHECKED_SOURCE}/mdbx.c")
target_include_directories(checked_provider PUBLIC "${MDBXC_CHECKED_SOURCE}")
target_compile_options(checked_provider PRIVATE -UNDEBUG)
# 0.14 requires an explicit checking level; 0.13 uses NDEBUG instead.
target_compile_definitions(checked_provider PRIVATE MDBX_CHECKING=2)
target_link_libraries(checked_provider PUBLIC Threads::Threads)
if(MINGW)
    target_link_libraries(checked_provider PUBLIC ntdll)
endif()
add_library(mdbx::mdbx ALIAS checked_provider)

enable_testing()
set(MDBXC_BUILD_TESTS ON CACHE BOOL "" FORCE)
set(MDBXC_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(MDBXC_USE_ASAN OFF CACHE BOOL "" FORCE)
add_subdirectory("${root}" containers)
