cmake_minimum_required(VERSION 3.20)
project(bumpalloc_bench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (BUMP_SANITIZE AND NOT BUMP_SANITIZE STREQUAL "none")
    message(WARNING "BUMP_SANITIZE='${BUMP_SANITIZE}' is active; benchmark timings will be skewed. Use the 'release-clean' preset for accurate numbers.")
endif ()

find_package(benchmark QUIET)
if (NOT benchmark_FOUND)
    include(FetchContent)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(googlebenchmark
            GIT_REPOSITORY https://github.com/google/benchmark.git
            GIT_TAG        v1.9.1
            GIT_SHALLOW    TRUE
            FIND_PACKAGE_ARGS NAMES benchmark
    )
    FetchContent_MakeAvailable(googlebenchmark)
endif ()

add_executable(bumpalloc_bench bench.cpp)
target_link_libraries(bumpalloc_bench PRIVATE bumpalloc benchmark::benchmark_main)

find_package(Threads REQUIRED)
target_link_libraries(bumpalloc_bench PRIVATE Threads::Threads)

if (COMMAND bump_apply_sanitizers)
    bump_apply_sanitizers(bumpalloc_bench)
else ()
    target_compile_options(bumpalloc_bench PRIVATE -Wall -Wextra -Wpedantic -Wempty-body)
endif ()

if (CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT CMAKE_CROSSCOMPILING)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-march=native" COMPILER_SUPPORTS_MARCH_NATIVE)
    if (COMPILER_SUPPORTS_MARCH_NATIVE)
        target_compile_options(bumpalloc_bench PRIVATE -march=native)
    endif ()
endif ()