cmake_minimum_required(VERSION 3.20)
project(LedgerForge VERSION 0.1.0 LANGUAGES CXX)

include(CTest)

# First-wave components retain standalone configure support and share root CTest.
add_subdirectory(src/domain)
add_subdirectory(src/storage/codec)
add_subdirectory(src/storage/platform)
add_subdirectory(src/storage/file_ops)
add_subdirectory(src/engine/queue)
add_subdirectory(src/storage/journal)
add_subdirectory(src/transport/json)
add_subdirectory(src/storage/recovery)
add_subdirectory(src/engine/serial)
add_subdirectory(src/transport/lines)
add_subdirectory(apps/ledgerctl_memory)
add_subdirectory(apps/ledgerd)

if(BUILD_TESTING)
    add_subdirectory(tests/support/fault_file)
endif()
add_subdirectory(src/engine/concurrent)
add_subdirectory(src/transport/http)
add_subdirectory(src/transport/http_command)
add_subdirectory(apps/ledgerhttp)
add_subdirectory(apps/ledgerctl)
add_subdirectory(src/bench/workload)

# The SQLite comparator is opt-in for local offline builds. Native CI
# explicitly provisions the exact pinned amalgamation before configuring.
option(LEDGERFORGE_BUILD_SQLITE_BASELINE "Build the verified SQLite comparator" OFF)
if(LEDGERFORGE_BUILD_SQLITE_BASELINE)
    add_subdirectory(benchmarks/sqlite)
    add_subdirectory(apps/ledgerbench)
endif()

if(BUILD_TESTING)
    add_subdirectory(tests/integration/recovery_faults)
    add_subdirectory(tests/integration/serial_fault_gate)
    add_subdirectory(tests/integration/serial_group)
    add_subdirectory(tests/crash/serial)
    add_subdirectory(tests/integration/concurrent_reads)
    add_subdirectory(tests/property/concurrency)
    add_subdirectory(tests/integration/e2e)
    add_subdirectory(tests/crash/group)
    add_executable(ledgerforge_foundation_smoke tests/foundation_smoke.cpp)
    target_compile_features(ledgerforge_foundation_smoke PRIVATE cxx_std_20)
    set_target_properties(ledgerforge_foundation_smoke PROPERTIES
        CXX_EXTENSIONS OFF
    )

    if(MSVC)
        target_compile_options(ledgerforge_foundation_smoke PRIVATE /W4 /permissive-)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(ledgerforge_foundation_smoke PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    add_test(NAME foundation_smoke COMMAND ledgerforge_foundation_smoke)
endif()
