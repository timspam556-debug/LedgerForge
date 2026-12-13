cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(LedgerForgeRecoveryFaults LANGUAGES CXX)
    include(CTest)
endif()

# This gate exercises actual production components using a separate test-only
# friend fixture and fault adapter. Never build it into a production target.
if(NOT BUILD_TESTING)
    return()
endif()

get_filename_component(ledgerforge_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_subdirectory("${ledgerforge_root}/src/domain" domain_dependency)
    add_subdirectory("${ledgerforge_root}/src/storage/codec" codec_dependency)
    add_subdirectory("${ledgerforge_root}/src/storage/platform" platform_dependency)
    add_subdirectory("${ledgerforge_root}/src/storage/file_ops" file_ops_dependency)
    add_subdirectory("${ledgerforge_root}/src/storage/journal" journal_dependency)
    add_subdirectory("${ledgerforge_root}/src/storage/recovery" recovery_dependency)
    add_subdirectory("${ledgerforge_root}/tests/support/fault_file" fault_file_dependency)
endif()

if(NOT TARGET ledgerforge_recovery OR NOT TARGET ledgerforge_fault_file)
    message(FATAL_ERROR "recovery_faults requires ledgerforge_recovery and ledgerforge_fault_file")
endif()

add_executable(ledgerforge_recovery_fault_tests recovery_fault_tests.cpp)
target_link_libraries(ledgerforge_recovery_fault_tests PRIVATE ledgerforge_recovery ledgerforge_fault_file)
set_target_properties(ledgerforge_recovery_fault_tests PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(ledgerforge_recovery_fault_tests PRIVATE /W4 /permissive-)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ledgerforge_recovery_fault_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

foreach(case reads repair namespace snapshot)
    add_test(NAME recovery_faults.${case} COMMAND ledgerforge_recovery_fault_tests ${case})
    set_tests_properties(recovery_faults.${case} PROPERTIES TIMEOUT 90)
endforeach()
