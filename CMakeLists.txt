cmake_minimum_required(VERSION 3.20)

project(
    lock_free_order_matching_engine
    VERSION 0.1.0
    DESCRIPTION "Phase 1 memory foundation for a lock-free order matching engine"
    LANGUAGES CXX
)

include(FetchContent)
include(CTest)
find_package(Threads REQUIRED)

option(ORDER_MATCHING_BUILD_BENCHMARKS "Build Google Benchmark targets" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(order_matching_core INTERFACE)
target_include_directories(
    order_matching_core
    INTERFACE
        ${PROJECT_SOURCE_DIR}/include
)
target_compile_features(order_matching_core INTERFACE cxx_std_20)
target_compile_definitions(order_matching_core INTERFACE _GNU_SOURCE)
target_compile_options(
    order_matching_core
    INTERFACE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
)
target_link_libraries(order_matching_core INTERFACE Threads::Threads)

if(BUILD_TESTING)
    add_executable(
        fixed_object_pool_smoke
        tests/fixed_object_pool_smoke.cpp
    )
    target_link_libraries(fixed_object_pool_smoke PRIVATE order_matching_core)
    add_test(NAME fixed_object_pool_smoke COMMAND fixed_object_pool_smoke)

    add_executable(
        matching_engine_tests
        tests/matching_engine_tests.cpp
    )
    target_link_libraries(matching_engine_tests PRIVATE order_matching_core)
    add_test(NAME matching_engine_tests COMMAND matching_engine_tests)

    add_executable(
        communication_layer_tests
        tests/communication_layer_tests.cpp
    )
    target_link_libraries(communication_layer_tests PRIVATE order_matching_core)
    add_test(NAME communication_layer_tests COMMAND communication_layer_tests)

    add_executable(
        network_gateway_tests
        tests/network_gateway_tests.cpp
    )
    target_link_libraries(network_gateway_tests PRIVATE order_matching_core)
    add_test(NAME network_gateway_tests COMMAND network_gateway_tests)

    add_executable(
        latency_measurement_tests
        tests/latency_measurement_tests.cpp
    )
    target_link_libraries(latency_measurement_tests PRIVATE order_matching_core)
    add_test(NAME latency_measurement_tests COMMAND latency_measurement_tests)
endif()

add_executable(
    latency_profile
    tools/latency_profile.cpp
)
target_link_libraries(latency_profile PRIVATE order_matching_core)

if(ORDER_MATCHING_BUILD_BENCHMARKS)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        googlebenchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG v1.9.4
    )
    FetchContent_MakeAvailable(googlebenchmark)

    add_executable(
        allocation_benchmark
        benchmarks/allocation_benchmark.cpp
    )
    target_link_libraries(
        allocation_benchmark
        PRIVATE
            benchmark::benchmark
            order_matching_core
    )
endif()
