cmake_minimum_required(VERSION 3.25)
project(LumaCinema VERSION 0.7.0 LANGUAGES CXX)

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" LUMA_TARGET_ARCH)
if(NOT LUMA_TARGET_ARCH MATCHES "^(x86_64|amd64)$")
    message(FATAL_ERROR
        "LumaCinema supports Linux x86_64 only; detected unsupported target architecture '${CMAKE_SYSTEM_PROCESSOR}'.")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CTest)

add_subdirectory(player)
