cmake_minimum_required(VERSION 3.20)

project(graph_engine VERSION 0.7.0 LANGUAGES CXX)

if (CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(GRAPH_ENGINE_IS_TOP_LEVEL ON)
else()
    set(GRAPH_ENGINE_IS_TOP_LEVEL OFF)
endif()
option(GRAPH_ENGINE_BUILD_TESTS "Build graph_engine tests and example"
       ${GRAPH_ENGINE_IS_TOP_LEVEL})
option(GRAPH_ENGINE_BUILD_BENCH "Build graph_engine benchmark"
       ${GRAPH_ENGINE_IS_TOP_LEVEL})

find_package(Threads REQUIRED)

add_library(graph_engine_compile_options INTERFACE)
target_compile_options(graph_engine_compile_options INTERFACE
    -Wall -Wextra -Wpedantic
)

# Same discovery rules as the Makefile: src/*.cpp and tests/*.cpp.
file(GLOB GRAPH_ENGINE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

add_library(graph_engine STATIC ${GRAPH_ENGINE_SOURCES})
add_library(graph::graph_engine ALIAS graph_engine)

target_compile_features(graph_engine PUBLIC cxx_std_20)
target_include_directories(graph_engine
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(graph_engine
    PUBLIC Threads::Threads
    PRIVATE graph_engine_compile_options
)

if (GRAPH_ENGINE_BUILD_BENCH)
    add_executable(graph_bench bench/bench.cpp)
    target_link_libraries(graph_bench
        PRIVATE graph_engine graph_engine_compile_options)
endif()

# POSIX target (Linux/macOS) with GCC or Clang; Windows/MSVC is not targeted.
if (GRAPH_ENGINE_BUILD_TESTS)
    enable_testing()

    file(GLOB GRAPH_ENGINE_TEST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
    add_executable(graph_tests ${GRAPH_ENGINE_TEST_SOURCES})
    target_link_libraries(graph_tests
        PRIVATE graph_engine graph_engine_compile_options)
    add_test(NAME graph_tests COMMAND graph_tests)
    set_tests_properties(graph_tests PROPERTIES TIMEOUT 120)

    add_executable(graph_example examples/basic.cpp)
    target_link_libraries(graph_example
        PRIVATE graph_engine graph_engine_compile_options)
    add_test(NAME graph_example COMMAND graph_example)

    add_executable(graph_example_inputs examples/per_run_inputs.cpp)
    target_link_libraries(graph_example_inputs
        PRIVATE graph_engine graph_engine_compile_options)
    add_test(NAME graph_example_inputs COMMAND graph_example_inputs)

    add_executable(graph_example_fanout examples/fan_out.cpp)
    target_link_libraries(graph_example_fanout
        PRIVATE graph_engine graph_engine_compile_options)
    add_test(NAME graph_example_fanout COMMAND graph_example_fanout)

    add_executable(graph_example_failures examples/failure_handling.cpp)
    target_link_libraries(graph_example_failures
        PRIVATE graph_engine graph_engine_compile_options)
    add_test(NAME graph_example_failures COMMAND graph_example_failures)
endif()
