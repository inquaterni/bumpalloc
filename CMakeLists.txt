cmake_minimum_required(VERSION 3.20)
project(bumpalloc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(_bump_build_types Debug Release RelWithDebInfo MinSizeRel Hardened)

get_property(_bump_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if (_bump_multi_config)
    set(CMAKE_CONFIGURATION_TYPES "${_bump_build_types}" CACHE STRING "Build profiles" FORCE)
else ()
    if (NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build profile" FORCE)
    endif ()
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS ${_bump_build_types})
    if (NOT CMAKE_BUILD_TYPE IN_LIST _bump_build_types)
        message(FATAL_ERROR "Invalid CMAKE_BUILD_TYPE='${CMAKE_BUILD_TYPE}'. Use one of: ${_bump_build_types}")
    endif ()
endif ()

option(BUMP_WERROR   "Treat warnings as errors"                         OFF)
option(BUMP_LTO      "Link-time optimization (Release/MinSizeRel only)" OFF)
option(BUMP_NATIVE   "Compile with -march=native"                       ON)
option(BUMP_COVERAGE "Instrument for gcov/llvm-cov coverage"            OFF)

set(CMAKE_CXX_FLAGS_DEBUG          "-O0 -g3 -fno-omit-frame-pointer -D_GLIBCXX_ASSERTIONS")
set(CMAKE_CXX_FLAGS_RELEASE        "-O3 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g -DNDEBUG -fno-omit-frame-pointer")
set(CMAKE_CXX_FLAGS_MINSIZEREL     "-Os -DNDEBUG")

set(_bump_hardened -O2 -g -DNDEBUG -D_GLIBCXX_ASSERTIONS
        -fstack-protector-strong -fstack-clash-protection -fno-plt)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i[3-6]86")
    list(APPEND _bump_hardened -fcf-protection=full)
elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    list(APPEND _bump_hardened -mbranch-protection=standard)
endif ()
string(REPLACE ";" " " CMAKE_CXX_FLAGS_HARDENED "${_bump_hardened}")
set(CMAKE_EXE_LINKER_FLAGS_HARDENED "-Wl,-z,relro,-z,now,-z,noexecstack")

set(BUMP_SANITIZE "address" CACHE STRING "Sanitizer preset: none | address | thread | memory | leak | undefined | hwaddress | cfi | safestack | all_ubsan")
set_property(CACHE BUMP_SANITIZE PROPERTY STRINGS none address thread memory leak undefined hwaddress cfi safestack all_ubsan)

set(_bump_san "")
set(_bump_extra_san_flags -fno-omit-frame-pointer -fno-sanitize-recover=all)

if (BUMP_SANITIZE STREQUAL "none")
    set(_bump_san "")
    set(_bump_extra_san_flags "")
elseif (BUMP_SANITIZE STREQUAL "address")
    set(_bump_san -fsanitize=address,leak,undefined)
    list(APPEND _bump_extra_san_flags -fsanitize-address-use-after-scope)
elseif (BUMP_SANITIZE STREQUAL "thread")
    set(_bump_san -fsanitize=thread)
elseif (BUMP_SANITIZE STREQUAL "memory")
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "MemorySanitizer (memory) requires Clang.")
    endif ()
    set(_bump_san -fsanitize=memory)
    list(APPEND _bump_extra_san_flags -fsanitize-memory-track-origins=2)
elseif (BUMP_SANITIZE STREQUAL "leak")
    set(_bump_san -fsanitize=leak)
elseif (BUMP_SANITIZE STREQUAL "undefined")
    set(_bump_san -fsanitize=undefined)
elseif (BUMP_SANITIZE STREQUAL "all_ubsan")
    set(_bump_san -fsanitize=undefined,bounds,float-divide-by-zero)
    if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        list(APPEND _bump_san -fsanitize=implicit-conversion,nullability,local-bounds)
    elseif (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        list(APPEND _bump_san -fsanitize=bounds-strict)
    endif ()
elseif (BUMP_SANITIZE STREQUAL "hwaddress")
    set(_bump_san -fsanitize=hwaddress)
elseif (BUMP_SANITIZE STREQUAL "cfi")
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "Control Flow Integrity (cfi) requires Clang.")
    endif ()
    set(_bump_san -fsanitize=cfi)
    list(APPEND _bump_extra_san_flags -flto -fvisibility=hidden)
elseif (BUMP_SANITIZE STREQUAL "safestack")
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "SafeStack requires Clang.")
    endif ()
    set(_bump_san -fsanitize=safe-stack)
else ()
    message(FATAL_ERROR "Invalid BUMP_SANITIZE='${BUMP_SANITIZE}'.")
endif ()

include(CheckIPOSupported)
if (BUMP_LTO)
    check_ipo_supported(RESULT _bump_ipo_ok OUTPUT _bump_ipo_msg LANGUAGES CXX)
    if (NOT _bump_ipo_ok)
        message(WARNING "BUMP_LTO requested but unsupported: ${_bump_ipo_msg}")
    endif ()
endif ()

function(bump_configure_target target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wempty-body)
    if (BUMP_WERROR)
        target_compile_options(${target} PRIVATE -Werror)
    endif ()
    if (BUMP_NATIVE)
        target_compile_options(${target} PRIVATE -march=native)
    endif ()
    if (BUMP_COVERAGE)
        target_compile_options(${target} PRIVATE --coverage -O0 -g)
        target_link_options(${target} PUBLIC --coverage)
    endif ()

    target_compile_options(${target} PRIVATE $<$<CONFIG:Hardened>:-fPIE>)
    target_link_options(${target} PUBLIC $<$<CONFIG:Hardened>:-pie>)
    if (NOT _bump_san)
        target_compile_options(${target} PRIVATE $<$<CONFIG:Hardened>:-U_FORTIFY_SOURCE>
                $<$<CONFIG:Hardened>:-D_FORTIFY_SOURCE=2>)
    endif ()

    if (BUMP_LTO AND _bump_ipo_ok)
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL ON)
    endif ()

    if (_bump_san)
        target_compile_options(${target} PRIVATE ${_bump_san} ${_bump_extra_san_flags} -g)
        target_link_options(${target} PUBLIC ${_bump_san} ${_bump_extra_san_flags})
    endif ()
endfunction()

function(bump_apply_sanitizers target)
    bump_configure_target(${target})
endfunction()

add_library(bumpalloc STATIC
        include/bumpalloc.h
        bumpalloc.cpp
        include/std_allocator.h
)

target_include_directories(bumpalloc PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

bump_configure_target(bumpalloc)

option(BUMP_BUILD_TESTS "Build bumpalloc test suite" ON)
if (BUMP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif ()

message(STATUS "bumpalloc: profile=${CMAKE_BUILD_TYPE}${CMAKE_CONFIGURATION_TYPES} sanitize=${BUMP_SANITIZE} "
        "lto=${BUMP_LTO} native=${BUMP_NATIVE} coverage=${BUMP_COVERAGE} werror=${BUMP_WERROR}")

add_subdirectory(bench)