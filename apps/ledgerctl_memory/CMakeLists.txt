cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(LedgerForgeMemoryCLI LANGUAGES CXX)
    include(CTest)
endif()

set(ledgerforge_memory_root "${CMAKE_CURRENT_LIST_DIR}/../..")
if(NOT TARGET ledgerforge_protocol)
    add_subdirectory("${ledgerforge_memory_root}/src/transport/json" "${CMAKE_CURRENT_BINARY_DIR}/protocol")
endif()
if(NOT TARGET ledgerforge_line_reader)
    add_subdirectory("${ledgerforge_memory_root}/src/transport/lines" "${CMAKE_CURRENT_BINARY_DIR}/lines")
endif()

add_library(ledgerforge_memory_runner STATIC memory_runner.cpp)
target_link_libraries(ledgerforge_memory_runner PUBLIC ledgerforge_protocol ledgerforge_line_reader)
target_compile_features(ledgerforge_memory_runner PUBLIC cxx_std_20)

add_executable(ledgerctl_memory main.cpp)
target_link_libraries(ledgerctl_memory PRIVATE ledgerforge_memory_runner)

function(ledgerforge_memory_warnings target)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()
ledgerforge_memory_warnings(ledgerforge_memory_runner)
ledgerforge_memory_warnings(ledgerctl_memory)

if(BUILD_TESTING)
    add_executable(ledgerforge_memory_streams "${ledgerforge_memory_root}/tests/integration/cli_memory/memory_stream_tests.cpp")
    target_include_directories(ledgerforge_memory_streams PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
    target_link_libraries(ledgerforge_memory_streams PRIVATE ledgerforge_memory_runner)
    ledgerforge_memory_warnings(ledgerforge_memory_streams)
    add_test(NAME memory_cli_streams COMMAND ledgerforge_memory_streams)

    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME memory_cli_subprocess
        COMMAND "${Python3_EXECUTABLE}"
        "${ledgerforge_memory_root}/tests/integration/cli_memory/test_memory_cli.py"
        "$<TARGET_FILE:ledgerctl_memory>")
    set_tests_properties(memory_cli_streams memory_cli_subprocess PROPERTIES TIMEOUT 30)
endif()
