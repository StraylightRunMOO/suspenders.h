cmake_minimum_required(VERSION 3.16)
project(libsuspenders VERSION 1.4.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SUSPENDERS_WERROR "Treat warnings as errors" ON)
set(SUSPENDERS_SANITIZE "off" CACHE STRING
    "Sanitizer: off, address, undefined, address,undefined, or thread")
set(SUSPENDERS_MEMENTO_SOURCE "" CACHE PATH
    "Optional local Memento source tree (uses include/memento.h). Empty = FetchContent v3.1.1.")

# Compiler flags
if(MSVC)
    add_compile_options(/W4 /O2)
else()
    add_compile_options(-Wall -Wextra -pedantic -O2)
    # Strict -std=c11 hides POSIX/GNU declarations in glibc; the library needs
    # sockets, clock_gettime, nanosleep, pthreads, io_uring.
    add_compile_definitions(_GNU_SOURCE)
    if(SUSPENDERS_WERROR)
        add_compile_options(-Werror)
    endif()
endif()

if(NOT SUSPENDERS_SANITIZE STREQUAL "off")
    add_compile_options(-fsanitize=${SUSPENDERS_SANITIZE} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${SUSPENDERS_SANITIZE})
    message(STATUS "Sanitizers enabled: ${SUSPENDERS_SANITIZE}")
endif()

# ---------------------------------------------------------------------------
# Memento (header-only) — FetchContent v3.1.1, or local tree override.
# v3.0.3 clears the per-CPU heap slots in memento_shutdown. v3.1.1 adds
# MEMENTO_PLATFORM_WASM (posix_memalign spans, no mprotect guards).
# Use Populate (not MakeAvailable) so we only take the header; memento's own
# CMake tests/examples stay out of this project's ctest graph, and we avoid
# its BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include path (wrong when nested).
# ---------------------------------------------------------------------------
include(FetchContent)
if(SUSPENDERS_MEMENTO_SOURCE)
    if(NOT EXISTS "${SUSPENDERS_MEMENTO_SOURCE}/include/memento.h")
        message(FATAL_ERROR
            "SUSPENDERS_MEMENTO_SOURCE=${SUSPENDERS_MEMENTO_SOURCE} has no include/memento.h")
    endif()
    set(memento_SOURCE_DIR "${SUSPENDERS_MEMENTO_SOURCE}")
    message(STATUS "Memento: local ${memento_SOURCE_DIR}")
else()
    FetchContent_Declare(
        memento
        GIT_REPOSITORY https://github.com/StraylightRunMOO/memento.git
        GIT_TAG        v3.1.1
        GIT_SHALLOW    TRUE
    )
    FetchContent_GetProperties(memento)
    if(NOT memento_POPULATED)
        FetchContent_Populate(memento)
    endif()
    message(STATUS "Memento: FetchContent v3.1.1 -> ${memento_SOURCE_DIR}")
endif()
set(MEMENTO_INCLUDE_DIR "${memento_SOURCE_DIR}/include")

# Platform-specific setup
if(EMSCRIPTEN)
    message(STATUS "Platform: Wasm/Emscripten - nop backend, no stackful coroutines")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Find liburing - try pkg-config first, then manual search
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(LIBURING liburing>=2.0)
    endif()

    if(NOT LIBURING_FOUND)
        find_path(LIBURING_INCLUDE_DIR
            NAMES liburing.h
            PATHS /usr/include /usr/local/include
        )
        find_library(LIBURING_LIBRARY
            NAMES uring uring.so.2 uring-ffi
            PATHS /usr/lib /usr/local/lib
                  /usr/lib/aarch64-linux-gnu
                  /usr/lib/x86_64-linux-gnu
                  /usr/lib/arm-linux-gnueabihf
        )
        if(LIBURING_INCLUDE_DIR AND LIBURING_LIBRARY)
            set(LIBURING_FOUND TRUE)
            set(LIBURING_INCLUDE_DIRS ${LIBURING_INCLUDE_DIR})
            set(LIBURING_LIBRARIES ${LIBURING_LIBRARY})
            set(LIBURING_CFLAGS_OTHER "")
            message(STATUS "Found liburing: ${LIBURING_LIBRARY}")
        else()
            message(FATAL_ERROR "liburing not found. Please install liburing-dev or liburing-devel")
        endif()
    else()
        message(STATUS "Found liburing via pkg-config")
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME MATCHES "BSD")
    message(STATUS "Platform: macOS/BSD - using kqueue backend")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    message(STATUS "Platform: Windows - using WSAPoll backend")
else()
    message(STATUS "Platform: Generic POSIX - using poll backend")
endif()

if(EMSCRIPTEN)
    # Browser: no liburing, no OpenSSL/QUIC, no helper pthreads.
    set(LIBURING_FOUND FALSE)
    set(OPENSSL_FOUND FALSE)
else()
    find_package(Threads REQUIRED)
    find_library(MATH_LIBRARY m)
    find_package(OpenSSL)
    if(OPENSSL_FOUND)
        message(STATUS "OpenSSL: ${OPENSSL_VERSION} (QUIC hose)")
    else()
        message(STATUS "OpenSSL: not found — quic:// transport disabled")
    endif()
endif()

# Common include directories (memento is third-party: SYSTEM quiets its -Wunused
# under our -Werror; still need a non-SYSTEM path so #include "memento.h" works
# when consumers build without SYSTEM).
set(SUSPENDERS_INCLUDE_DIRS include)
if(LIBURING_FOUND)
    list(APPEND SUSPENDERS_INCLUDE_DIRS ${LIBURING_INCLUDE_DIRS})
endif()

# Common link libraries
if(EMSCRIPTEN)
    set(SUSPENDERS_LINK_LIBS "")
else()
    set(SUSPENDERS_LINK_LIBS Threads::Threads)
endif()
if(LIBURING_FOUND)
    list(APPEND SUSPENDERS_LINK_LIBS ${LIBURING_LIBRARIES})
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    list(APPEND SUSPENDERS_LINK_LIBS ws2_32)
endif()
if(OPENSSL_FOUND AND NOT CMAKE_SYSTEM_NAME STREQUAL "Windows")
    list(APPEND SUSPENDERS_LINK_LIBS OpenSSL::SSL OpenSSL::Crypto)
    add_compile_definitions(SUSPENDERS_HAVE_OPENSSL=1)
endif()

# Helper to add a C target
function(add_suspenders_executable name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE ${SUSPENDERS_INCLUDE_DIRS})
    target_include_directories(${name} SYSTEM PRIVATE "${MEMENTO_INCLUDE_DIR}")
    target_link_libraries(${name} PRIVATE ${SUSPENDERS_LINK_LIBS})
    if(LIBURING_CFLAGS_OTHER)
        target_compile_options(${name} PRIVATE ${LIBURING_CFLAGS_OTHER})
    endif()
endfunction()

# Demo
add_suspenders_executable(suspenders-demo src/main.c)

# Tests
enable_testing()
add_suspenders_executable(suspenders-tests tests/test_main.c)
add_test(NAME suspenders_unit_tests COMMAND suspenders-tests)

add_suspenders_executable(suspenders-wasm-smoke tests/test_wasm_smoke.c)
add_test(NAME suspenders_wasm_smoke COMMAND suspenders-wasm-smoke)

add_suspenders_executable(test-memento tests/test_memento.c)
add_test(NAME memento_unit_tests COMMAND test-memento)

# Same suite pinned to the portable poll backend (keeps the readiness path verified)
add_suspenders_executable(suspenders-tests-poll tests/test_main.c)
target_compile_definitions(suspenders-tests-poll PRIVATE SUSPENDERS_FORCE_POLL)
add_test(NAME suspenders_unit_tests_poll COMMAND suspenders-tests-poll)

# One reader and one writer on one stream socket, native backend and poll.
if(NOT EMSCRIPTEN AND NOT WIN32)
    add_suspenders_executable(suspenders-duplex-poll tests/test_duplex_io.c)
    target_compile_definitions(suspenders-duplex-poll PRIVATE SUSPENDERS_FORCE_POLL)
    add_test(NAME suspenders_duplex_poll COMMAND suspenders-duplex-poll)
    add_suspenders_executable(suspenders-duplex tests/test_duplex_io.c)
    add_test(NAME suspenders_duplex COMMAND suspenders-duplex)
    add_suspenders_executable(suspenders-legacy-entry tests/test_legacy_entry.c)
    add_test(NAME suspenders_legacy_entry COMMAND suspenders-legacy-entry)
    set_tests_properties(suspenders_legacy_entry PROPERTIES TIMEOUT 10)
    add_suspenders_executable(suspenders-affinity-poll tests/test_transport_affinity.c)
    target_compile_definitions(suspenders-affinity-poll PRIVATE SUSPENDERS_FORCE_POLL)
    add_test(NAME suspenders_transport_affinity_poll COMMAND suspenders-affinity-poll)
    add_suspenders_executable(suspenders-affinity tests/test_transport_affinity.c)
    add_test(NAME suspenders_transport_affinity COMMAND suspenders-affinity)
    set_tests_properties(suspenders_transport_affinity_poll suspenders_transport_affinity
                         PROPERTIES TIMEOUT 45)

endif()

# Benchmarks
add_suspenders_executable(suspenders-benchmark benchmarks/benchmark_suspenders.c)
target_link_libraries(suspenders-benchmark PRIVATE ${MATH_LIBRARY})
target_compile_options(suspenders-benchmark PRIVATE -O3)

add_suspenders_executable(suspenders-switch benchmarks/suspenders_switch.c)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    target_compile_options(suspenders-switch PRIVATE -O3 -march=armv8.2-a)
else()
    target_compile_options(suspenders-switch PRIVATE -O3)
endif()

add_suspenders_executable(suspenders-bench-channels benchmarks/benchmark_channels.c)
target_compile_options(suspenders-bench-channels PRIVATE -O3)

add_suspenders_executable(suspenders-bench-hose benchmarks/benchmark_hose.c)
target_compile_options(suspenders-bench-hose PRIVATE -O3)

add_suspenders_executable(suspenders-bench-cycles benchmarks/benchmark_cycles.c)
target_compile_options(suspenders-bench-cycles PRIVATE -O3)

# C examples
foreach(example tcp_pingpong tcp_echo udp_echo unix_echo channel_demo
                suspend_resume_demo thread_pool dispatch_demo event_loop
                pipeline select_mux sync_primitives chat_server timeout_retry)
    add_suspenders_executable(${example} examples/${example}.c)
endforeach()

# C++ examples (<name>.cc builds target <name>_cc; simple.cc -> simple_cc)
function(add_suspenders_cc_executable name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE ${SUSPENDERS_INCLUDE_DIRS})
    target_include_directories(${name} SYSTEM PRIVATE "${MEMENTO_INCLUDE_DIR}")
    target_link_libraries(${name} PRIVATE ${SUSPENDERS_LINK_LIBS})
    if(LIBURING_CFLAGS_OTHER)
        target_compile_options(${name} PRIVATE ${LIBURING_CFLAGS_OTHER})
    endif()
endfunction()

add_suspenders_cc_executable(simple_cc examples/simple.cc)
add_suspenders_cc_executable(thread_pool_cc examples/thread_pool.cc)
add_suspenders_cc_executable(dispatch_demo_cc examples/dispatch_demo.cc)
add_suspenders_cc_executable(event_loop_cc examples/event_loop.cc)
add_suspenders_cc_executable(pipeline_cc examples/pipeline.cc)
add_suspenders_cc_executable(chat_server_cc examples/chat_server.cc)
add_suspenders_cc_executable(scatter_gather_cc examples/scatter_gather.cc)

# Install: headers + pkg-config (header-only library)
include(GNUInstallDirs)
install(FILES include/suspenders.h include/suspenders.hpp
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES "${MEMENTO_INCLUDE_DIR}/memento.h"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/suspenders)
if(EXISTS "${MEMENTO_INCLUDE_DIR}/memento.hpp")
    install(FILES "${MEMENTO_INCLUDE_DIR}/memento.hpp"
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/suspenders)
endif()
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/suspenders.pc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/suspenders.pc"
    @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/suspenders.pc"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# Print configuration summary
message(STATUS "")
message(STATUS "Configuration Summary:")
message(STATUS "  Version:        ${PROJECT_VERSION}")
message(STATUS "  C Compiler:     ${CMAKE_C_COMPILER}")
message(STATUS "  Platform:       ${CMAKE_SYSTEM_NAME}")
message(STATUS "  Sanitizers:     ${SUSPENDERS_SANITIZE}")
message(STATUS "  Memento:        ${MEMENTO_INCLUDE_DIR}")
if(EMSCRIPTEN)
    message(STATUS "  Backend:        nop (Wasm; pump(0), no stackful crs)")
elseif(LIBURING_FOUND)
    message(STATUS "  Backend:        io_uring (runtime: poll if kernel < 5.19) (${LIBURING_LIBRARIES})")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME MATCHES "BSD")
    message(STATUS "  Backend:        kqueue")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    message(STATUS "  Backend:        WSAPoll")
else()
    message(STATUS "  Backend:        poll")
endif()
message(STATUS "  Install prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "")
