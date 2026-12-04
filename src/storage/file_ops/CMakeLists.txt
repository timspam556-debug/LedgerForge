cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(LedgerForgeFileOps LANGUAGES CXX)
    include(CTest)
    # Standalone builds use the real, already-reviewed platform adapter.
    add_subdirectory("../platform" platform_dependency)
endif()

# Aggregate builds must add the platform component before this one.
if(NOT TARGET ledgerforge_durable_file)
    message(FATAL_ERROR "ledgerforge_file_ops requires ledgerforge_durable_file")
endif()

get_filename_component(ledgerforge_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

add_library(ledgerforge_file_ops STATIC file_ops.cpp)
target_link_libraries(ledgerforge_file_ops PUBLIC ledgerforge_durable_file)
target_compile_features(ledgerforge_file_ops PUBLIC cxx_std_20)
target_include_directories(ledgerforge_file_ops PUBLIC "${ledgerforge_root}/include")
set_target_properties(ledgerforge_file_ops PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(ledgerforge_file_ops PRIVATE /W4 /permissive-)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ledgerforge_file_ops PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(BUILD_TESTING)
    add_executable(ledgerforge_file_ops_tests
        "${ledgerforge_root}/tests/unit/file_ops/file_ops_tests.cpp")
    target_link_libraries(ledgerforge_file_ops_tests PRIVATE ledgerforge_file_ops)
    set_target_properties(ledgerforge_file_ops_tests PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        target_compile_options(ledgerforge_file_ops_tests PRIVATE /W4 /permissive-)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(ledgerforge_file_ops_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME file_ops_native COMMAND ledgerforge_file_ops_tests)
    set_tests_properties(file_ops_native PROPERTIES TIMEOUT 30)
endif()
