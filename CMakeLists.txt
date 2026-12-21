cmake_minimum_required(VERSION 3.14)
project(ekit VERSION 0.2.0 LANGUAGES CXX)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(EKIT_STANDALONE ON)
else()
    set(EKIT_STANDALONE OFF)
endif()

option(EKIT_BUILD_TESTS "Build the ekit test suite" ${EKIT_STANDALONE})
option(EKIT_BUILD_QUERY_BENCHMARK "Build the sparse query coverage benchmark" OFF)
option(EKIT_BUILD_BENCHMARKS "Build the ekit benchmark suite" OFF)
set(EKIT_TOMCAT_SCENE_WORLD_DIR "" CACHE PATH "Optional directory containing TomCat dev_ekit's SceneWorld.h")
option(EKIT_BUILD_EXAMPLES "Build the ekit examples" ${EKIT_STANDALONE})
option(EKIT_BUILD_BOIDS "Build the boids case study" ${EKIT_STANDALONE})
option(EKIT_BUILD_BOIDS_LIVE "Build the boids GLFW live viewer (needs local GLFW)" ${EKIT_STANDALONE})
option(EKIT_BUILD_ENTT_COMPARE "Build the ekit vs EnTT comparison benchmark (needs local EnTT)" ${EKIT_STANDALONE})
set(EKIT_GLFW_ROOT "" CACHE PATH "Path to a local GLFW checkout (NOT part of this repo)")

# ---------------------------------------------------------------------------
# Header-only library
# ---------------------------------------------------------------------------
add_library(ekit INTERFACE)
add_library(ekit::ekit ALIAS ekit)

target_include_directories(ekit INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

target_compile_features(ekit INTERFACE cxx_std_20)

# std::thread / std::atomic
find_package(Threads REQUIRED)
target_link_libraries(ekit INTERFACE Threads::Threads)

# ---------------------------------------------------------------------------
# Examples
# ---------------------------------------------------------------------------
if (EKIT_BUILD_QUERY_BENCHMARK OR EKIT_BUILD_BENCHMARKS)
    add_executable(ekit_sparse_query_bench benchmarks/sparse_query.cpp)
    target_link_libraries(ekit_sparse_query_bench PRIVATE ekit)
    add_executable(ekit_access_paths_bench benchmarks/access_paths.cpp)
    target_link_libraries(ekit_access_paths_bench PRIVATE ekit)
    add_executable(ekit_random_create_bench benchmarks/random_create.cpp)
    target_link_libraries(ekit_random_create_bench PRIVATE ekit)
    add_executable(ekit_v02_bench benchmarks/v02_suite.cpp)
    target_link_libraries(ekit_v02_bench PRIVATE ekit)
    add_executable(ekit_v02_features_bench benchmarks/v02_features_bench.cpp)
    target_link_libraries(ekit_v02_features_bench PRIVATE ekit)
    add_executable(ekit_v03_incremental_bench benchmarks/v03_incremental_bench.cpp)
    target_link_libraries(ekit_v03_incremental_bench PRIVATE ekit)
    if (EKIT_TOMCAT_SCENE_WORLD_DIR)
        add_executable(ekit_tomcat_scene_bench benchmarks/tomcat_scene_world.cpp)
        target_link_libraries(ekit_tomcat_scene_bench PRIVATE ekit)
        target_include_directories(ekit_tomcat_scene_bench PRIVATE "${EKIT_TOMCAT_SCENE_WORLD_DIR}")
    endif()
endif()

if (EKIT_BUILD_EXAMPLES)
    add_executable(ekit_basic examples/basic.cpp)
    target_link_libraries(ekit_basic PRIVATE ekit)

    add_executable(ekit_ergonomic examples/ergonomic.cpp)
    target_link_libraries(ekit_ergonomic PRIVATE ekit)
endif()

# ---------------------------------------------------------------------------
# Boids case study
# ---------------------------------------------------------------------------
if (EKIT_BUILD_BOIDS)
    add_subdirectory(examples/boids)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if (EKIT_BUILD_TESTS)
    enable_testing()
    add_executable(ekit_tests tests/tests.cpp tests/sparse_lifetime.cpp tests/sparse_query.cpp tests/paged_storage.cpp
                   tests/review_regressions.cpp tests/scene_integration.cpp
                   tests/v02_features.cpp tests/randomized_consistency.cpp tests/v03_features.cpp)
    target_link_libraries(ekit_tests PRIVATE ekit)
    if (MSVC)
        target_compile_options(ekit_tests PRIVATE /bigobj)
    endif()
    add_test(NAME ekit_tests COMMAND ekit_tests)
    add_executable(ekit_allocation_tests tests/allocation_failures.cpp)
    target_link_libraries(ekit_allocation_tests PRIVATE ekit)
    add_test(NAME ekit_allocation_tests COMMAND ekit_allocation_tests)
    set_tests_properties(ekit_allocation_tests PROPERTIES TIMEOUT 30)
endif()
