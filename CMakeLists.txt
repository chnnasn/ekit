cmake_minimum_required(VERSION 3.14)
project(ekit VERSION 1.0.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(EKIT_STANDALONE ON)
else()
    set(EKIT_STANDALONE OFF)
endif()

option(EKIT_INSTALL "Generate install targets for ekit" ${EKIT_STANDALONE})
option(EKIT_BUILD_TESTS "Build the ekit test suite" ${EKIT_STANDALONE})
option(EKIT_BUILD_QUERY_BENCHMARK "Build the sparse query coverage benchmark" OFF)
option(EKIT_BUILD_BENCHMARKS "Build the ekit benchmark suite" OFF)
set(EKIT_TOMCAT_SCENE_WORLD_DIR "" CACHE PATH "Optional directory containing TomCat dev_ekit's SceneWorld.h")
option(EKIT_BUILD_EXAMPLES "Build the ekit examples" ${EKIT_STANDALONE})
option(EKIT_BUILD_BOIDS "Build the boids case study" ${EKIT_STANDALONE})
option(EKIT_BUILD_BOIDS_LIVE "Build the boids GLFW live viewer (needs local GLFW)" ${EKIT_STANDALONE})
option(EKIT_BUILD_ENTT_COMPARE "Build the ekit vs EnTT comparison benchmark (needs local EnTT)" ${EKIT_STANDALONE})
set(EKIT_GLFW_ROOT "" CACHE PATH "Path to a local GLFW checkout (NOT part of this repo)")
set(EKIT_ENABLE_ASSERTS "AUTO" CACHE STRING "Enable ekit runtime asserts (AUTO, ON, or OFF)")
set_property(CACHE EKIT_ENABLE_ASSERTS PROPERTY STRINGS AUTO ON OFF)
option(EKIT_ENABLE_PROFILING "Enable ekit profiling macro" OFF)
option(EKIT_ENABLE_VALIDATION "Enable ekit validation macro" OFF)
option(EKIT_ENABLE_SANITIZERS "Enable ASan/UBSan on GCC/Clang" OFF)

# ---------------------------------------------------------------------------
# Header-only library
# ---------------------------------------------------------------------------
add_library(ekit INTERFACE)
add_library(ekit::ekit ALIAS ekit)

target_include_directories(ekit INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

target_compile_features(ekit INTERFACE cxx_std_20)

string(TOUPPER "${EKIT_ENABLE_ASSERTS}" _ekit_asserts_mode)
if(_ekit_asserts_mode STREQUAL "AUTO")
    # Default: follow NDEBUG in config.hpp
elseif(_ekit_asserts_mode MATCHES "^(ON|1|TRUE)$")
    target_compile_definitions(ekit INTERFACE $<BUILD_INTERFACE:EKIT_ENABLE_ASSERTS=1>)
elseif(_ekit_asserts_mode MATCHES "^(OFF|0|FALSE)$")
    target_compile_definitions(ekit INTERFACE $<BUILD_INTERFACE:EKIT_ENABLE_ASSERTS=0>)
else()
    message(FATAL_ERROR
        "Invalid EKIT_ENABLE_ASSERTS value '${EKIT_ENABLE_ASSERTS}'. "
        "Expected one of: AUTO, ON, 1, TRUE, OFF, 0, FALSE.")
endif()
if(EKIT_ENABLE_PROFILING)
    target_compile_definitions(ekit INTERFACE $<BUILD_INTERFACE:EKIT_ENABLE_PROFILING=1>)
endif()
if(EKIT_ENABLE_VALIDATION)
    target_compile_definitions(ekit INTERFACE $<BUILD_INTERFACE:EKIT_ENABLE_VALIDATION=1>)
endif()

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
                   tests/v02_features.cpp tests/randomized_consistency.cpp tests/v03_features.cpp
                   tests/v04_features.cpp tests/v05_chunk_memory.cpp tests/v06_features.cpp
                   tests/v07_features.cpp tests/v08_diagnostics.cpp tests/v09_engine_integration.cpp
                   tests/v10_perf_features.cpp tests/v10_scheduler_hybrid.cpp)
    target_link_libraries(ekit_tests PRIVATE ekit)
    if (MSVC)
        target_compile_options(ekit_tests PRIVATE /bigobj)
    endif()
    add_test(NAME ekit_tests COMMAND ekit_tests)

    add_executable(ekit_multi_tu_tests tests/multi_tu_a.cpp tests/multi_tu_b.cpp)
    target_link_libraries(ekit_multi_tu_tests PRIVATE ekit)
    if (MSVC)
        target_compile_options(ekit_multi_tu_tests PRIVATE /bigobj)
    endif()
    add_test(NAME ekit_multi_tu_tests COMMAND ekit_multi_tu_tests)

    add_executable(ekit_allocation_tests tests/allocation_failures.cpp)
    target_link_libraries(ekit_allocation_tests PRIVATE ekit)
    add_test(NAME ekit_allocation_tests COMMAND ekit_allocation_tests)
    set_tests_properties(ekit_allocation_tests PROPERTIES TIMEOUT 30)

    if (EKIT_ENABLE_SANITIZERS AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(_ekit_test_target ekit_tests ekit_multi_tu_tests ekit_allocation_tests)
            target_compile_options(${_ekit_test_target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${_ekit_test_target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        endforeach()
    endif()
endif()

# ---------------------------------------------------------------------------
# Install & CMake package export
# ---------------------------------------------------------------------------
if(EKIT_INSTALL)
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ekitConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/ekitConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ekit"
    )

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/ekitConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
        ARCH_INDEPENDENT
    )

    install(TARGETS ekit EXPORT ekitTargets)
    install(DIRECTORY include/ekit DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    install(EXPORT ekitTargets
        FILE ekitTargets.cmake
        NAMESPACE ekit::
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ekit"
    )
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/ekitConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/ekitConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ekit"
    )
endif()
