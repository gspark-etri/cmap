cmake_minimum_required(VERSION 3.16)
project(cmap
    VERSION 0.1.0
    DESCRIPTION "Continuous, Compressed, Accelerator-assisted Hotness MAP"
    LANGUAGES C
)

# ============================================================================
# Build Options
# ============================================================================

option(CMAP_BUILD_DAEMON    "Build cmapd daemon" ON)
option(CMAP_BUILD_TOOLS     "Build CLI tools" ON)
option(CMAP_BUILD_TESTS     "Build tests" ON)
option(CMAP_BUILD_EBPF      "Build eBPF programs" ON)
option(CMAP_BUILD_ADAPTERS  "Build policy adapters" ON)

option(CMAP_ENABLE_IAA      "Enable Intel IAA support" ON)
option(CMAP_ENABLE_DSA      "Enable Intel DSA support" ON)
option(CMAP_ENABLE_AVX512   "Enable AVX-512 optimizations" ON)
option(CMAP_ENABLE_AMX      "Enable Intel AMX support" OFF)

option(CMAP_DEBUG           "Enable debug logging" OFF)
option(CMAP_ASAN            "Enable AddressSanitizer" OFF)

# ============================================================================
# Compiler Settings
# ============================================================================

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# Default to Release build
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Common flags
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wpedantic")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-unused-parameter")
set(CMAKE_C_FLAGS_DEBUG "-g -O0")
set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG")

# AVX-512 flags
if(CMAP_ENABLE_AVX512)
    include(CheckCCompilerFlag)
    check_c_compiler_flag("-mavx512f" HAVE_AVX512F)
    check_c_compiler_flag("-mavx512bw" HAVE_AVX512BW)
    check_c_compiler_flag("-mavx512vl" HAVE_AVX512VL)

    if(HAVE_AVX512F AND HAVE_AVX512BW AND HAVE_AVX512VL)
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -mavx512f -mavx512bw -mavx512vl")
        add_definitions(-DCMAP_HAVE_AVX512=1)
        message(STATUS "AVX-512 support enabled")
    else()
        message(WARNING "AVX-512 not supported by compiler, falling back to SSE")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -msse4.2")
    endif()
endif()

# Debug options
if(CMAP_DEBUG)
    add_definitions(-DCMAP_DEBUG=1)
endif()

# AddressSanitizer
if(CMAP_ASAN)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=address -fno-omit-frame-pointer")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")
endif()

# ============================================================================
# Find Dependencies
# ============================================================================

# Required: pthreads
find_package(Threads REQUIRED)

# Required: numa library
find_library(NUMA_LIBRARY numa)
find_path(NUMA_INCLUDE_DIR numa.h)
if(NOT NUMA_LIBRARY OR NOT NUMA_INCLUDE_DIR)
    message(FATAL_ERROR "libnuma not found. Install with: apt install libnuma-dev")
endif()
message(STATUS "Found libnuma: ${NUMA_LIBRARY}")

# Optional: libbpf (for eBPF)
if(CMAP_BUILD_EBPF)
    find_library(BPF_LIBRARY bpf)
    find_path(BPF_INCLUDE_DIR bpf/libbpf.h)
    if(BPF_LIBRARY AND BPF_INCLUDE_DIR)
        add_definitions(-DCMAP_HAVE_BPF=1)
        message(STATUS "Found libbpf: ${BPF_LIBRARY}")
    else()
        message(WARNING "libbpf not found, eBPF support disabled")
        set(CMAP_BUILD_EBPF OFF)
    endif()
endif()

# Optional: accel-config (for IAA/DSA)
if(CMAP_ENABLE_IAA OR CMAP_ENABLE_DSA)
    find_library(ACCEL_LIBRARY accel-config)
    find_path(ACCEL_INCLUDE_DIR accel-config/libaccel_config.h)
    if(ACCEL_LIBRARY AND ACCEL_INCLUDE_DIR)
        add_definitions(-DCMAP_HAVE_ACCEL=1)
        if(CMAP_ENABLE_IAA)
            add_definitions(-DCMAP_HAVE_IAA=1)
        endif()
        if(CMAP_ENABLE_DSA)
            add_definitions(-DCMAP_HAVE_DSA=1)
        endif()
        message(STATUS "Found accel-config: ${ACCEL_LIBRARY}")
    else()
        message(WARNING "accel-config not found, IAA/DSA support disabled")
        set(CMAP_ENABLE_IAA OFF)
        set(CMAP_ENABLE_DSA OFF)
    endif()
endif()

# ============================================================================
# Include Directories
# ============================================================================

include_directories(
    ${CMAKE_SOURCE_DIR}/include
    ${NUMA_INCLUDE_DIR}
)

if(CMAP_BUILD_EBPF AND BPF_INCLUDE_DIR)
    include_directories(${BPF_INCLUDE_DIR})
endif()

if((CMAP_ENABLE_IAA OR CMAP_ENABLE_DSA) AND ACCEL_INCLUDE_DIR)
    include_directories(${ACCEL_INCLUDE_DIR})
endif()

# ============================================================================
# Library Sources
# ============================================================================

set(CMAP_CORE_SOURCES
    src/core/context.c
    src/core/column.c
    src/core/buffer.c
    src/core/numa.c
    src/core/error.c
)

set(CMAP_SCAN_SOURCES
    src/scan/scan.c
    src/scan/scan_simd.c
    src/scan/bitset.c
)

set(CMAP_MIGRATE_SOURCES
    src/migrate/migrate.c
    src/migrate/migrate_kernel.c
    src/migrate/regulation.c
)

set(CMAP_MERGE_SOURCES
    src/merge/merge.c
    src/merge/merge_simd.c
)

set(CMAP_INGEST_SOURCES
    src/ingest/ingest.c
)

set(CMAP_ACCEL_SOURCES
    src/accel/accel.c
    src/accel/emulation.c
)

# Conditional accelerator sources
if(CMAP_ENABLE_IAA)
    list(APPEND CMAP_SCAN_SOURCES src/scan/scan_iaa.c)
    list(APPEND CMAP_ACCEL_SOURCES src/accel/iaa.c)
endif()

if(CMAP_ENABLE_DSA)
    list(APPEND CMAP_MIGRATE_SOURCES src/migrate/migrate_dsa.c)
    list(APPEND CMAP_ACCEL_SOURCES src/accel/dsa.c)
endif()

# All library sources
set(CMAP_LIB_SOURCES
    ${CMAP_CORE_SOURCES}
    ${CMAP_SCAN_SOURCES}
    ${CMAP_MIGRATE_SOURCES}
    ${CMAP_MERGE_SOURCES}
    ${CMAP_INGEST_SOURCES}
    ${CMAP_ACCEL_SOURCES}
)

# ============================================================================
# Build libcmap
# ============================================================================

add_library(cmap SHARED ${CMAP_LIB_SOURCES})
target_link_libraries(cmap
    ${NUMA_LIBRARY}
    ${CMAKE_THREAD_LIBS_INIT}
    m
)

if((CMAP_ENABLE_IAA OR CMAP_ENABLE_DSA) AND ACCEL_LIBRARY)
    target_link_libraries(cmap ${ACCEL_LIBRARY})
endif()

# Static library too
add_library(cmap_static STATIC ${CMAP_LIB_SOURCES})
target_link_libraries(cmap_static
    ${NUMA_LIBRARY}
    ${CMAKE_THREAD_LIBS_INIT}
    m
)

# Set version properties
set_target_properties(cmap PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
)

# ============================================================================
# Build Daemon
# ============================================================================

if(CMAP_BUILD_DAEMON)
    set(DAEMON_SOURCES
        daemon/main.c
        daemon/config.c
        daemon/workers/ingest_worker.c
        daemon/workers/scan_worker.c
        daemon/workers/migrate_worker.c
        daemon/workers/merge_worker.c
        daemon/policy/policy.c
        daemon/metrics/metrics.c
    )

    add_executable(cmapd ${DAEMON_SOURCES})
    target_link_libraries(cmapd cmap)

    if(CMAP_BUILD_EBPF AND BPF_LIBRARY)
        target_link_libraries(cmapd ${BPF_LIBRARY})
    endif()
endif()

# ============================================================================
# Build Tools
# ============================================================================

if(CMAP_BUILD_TOOLS)
    add_executable(cmap_stats tools/cmap_stats.c)
    target_link_libraries(cmap_stats cmap)

    add_executable(cmap_scan tools/cmap_scan.c)
    target_link_libraries(cmap_scan cmap)

    add_executable(cmap_migrate tools/cmap_migrate.c)
    target_link_libraries(cmap_migrate cmap)

    add_executable(cmap_bench tools/cmap_bench.c)
    target_link_libraries(cmap_bench cmap)
endif()

# ============================================================================
# Build Adapters
# ============================================================================

if(CMAP_BUILD_ADAPTERS)
    add_library(cmap_tpp_adapter SHARED
        adapters/tpp/tpp_adapter.c
    )
    target_link_libraries(cmap_tpp_adapter cmap)

    add_library(cmap_damon_adapter SHARED
        adapters/damon/damon_adapter.c
    )
    target_link_libraries(cmap_damon_adapter cmap)
endif()

# ============================================================================
# Build Tests
# ============================================================================

if(CMAP_BUILD_TESTS)
    enable_testing()

    add_executable(test_column tests/unit/test_column.c)
    target_link_libraries(test_column cmap_static)
    add_test(NAME test_column COMMAND test_column)

    add_executable(test_scan tests/unit/test_scan.c)
    target_link_libraries(test_scan cmap_static)
    add_test(NAME test_scan COMMAND test_scan)

    add_executable(test_bitset tests/unit/test_bitset.c)
    target_link_libraries(test_bitset cmap_static)
    add_test(NAME test_bitset COMMAND test_bitset)
endif()

# ============================================================================
# Installation
# ============================================================================

install(TARGETS cmap cmap_static
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
)

install(DIRECTORY include/cmap
    DESTINATION include
)

if(CMAP_BUILD_DAEMON)
    install(TARGETS cmapd RUNTIME DESTINATION bin)
endif()

if(CMAP_BUILD_TOOLS)
    install(TARGETS cmap_stats cmap_scan cmap_migrate cmap_bench
        RUNTIME DESTINATION bin
    )
endif()

# ============================================================================
# Summary
# ============================================================================

message(STATUS "")
message(STATUS "CMAP Configuration Summary:")
message(STATUS "  Version:        ${PROJECT_VERSION}")
message(STATUS "  Build type:     ${CMAKE_BUILD_TYPE}")
message(STATUS "  C Compiler:     ${CMAKE_C_COMPILER}")
message(STATUS "")
message(STATUS "  Components:")
message(STATUS "    Daemon:       ${CMAP_BUILD_DAEMON}")
message(STATUS "    Tools:        ${CMAP_BUILD_TOOLS}")
message(STATUS "    Tests:        ${CMAP_BUILD_TESTS}")
message(STATUS "    eBPF:         ${CMAP_BUILD_EBPF}")
message(STATUS "    Adapters:     ${CMAP_BUILD_ADAPTERS}")
message(STATUS "")
message(STATUS "  Accelerators:")
message(STATUS "    IAA:          ${CMAP_ENABLE_IAA}")
message(STATUS "    DSA:          ${CMAP_ENABLE_DSA}")
message(STATUS "    AVX-512:      ${CMAP_ENABLE_AVX512}")
message(STATUS "    AMX:          ${CMAP_ENABLE_AMX}")
message(STATUS "")
