cmake_minimum_required(VERSION 3.18)

project(mdbxc_installed_lowercase_mdbx LANGUAGES CXX)

find_package(mdbx_containers CONFIG REQUIRED)

get_target_property(_installed_includes mdbx_containers::mdbx_containers
    INTERFACE_INCLUDE_DIRECTORIES)
if(NOT mdbx_containers_INCLUDE_DIRS IN_LIST _installed_includes OR
   NOT EXISTS "${mdbx_containers_INCLUDE_DIRS}/mdbx_containers.hpp")
    message(FATAL_ERROR "Package include variable does not identify the installed headers")
endif()

if(NOT TARGET mdbx::mdbx)
    message(FATAL_ERROR "lowercase mdbxConfig did not provide mdbx::mdbx")
endif()

add_library(installed_lowercase_mdbx_smoke OBJECT main.cpp)
target_compile_features(installed_lowercase_mdbx_smoke PRIVATE cxx_std_11)
target_link_libraries(installed_lowercase_mdbx_smoke PRIVATE
    mdbx_containers::mdbx_containers)
