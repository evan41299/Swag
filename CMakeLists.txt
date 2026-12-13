# Swag language core, standalone (no Unreal). Any CMake project can embed it:
#   add_subdirectory(extern/swag)        # e.g. as a git submodule
#   target_link_libraries(my_game PRIVATE swag::core)
cmake_minimum_required(VERSION 3.21)
project(Swag LANGUAGES CXX)

option(SWAG_BUILD_TESTS "Build the core tests (and, top level, the benchmark)" ${PROJECT_IS_TOP_LEVEL})

file(GLOB SWAG_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/SwagScriptCore/Private/*.cpp)
add_library(swag_core STATIC ${SWAG_SOURCES})
add_library(swag::core ALIAS swag_core)
target_compile_definitions(swag_core PUBLIC SWAG_STANDALONE)
target_include_directories(swag_core SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/SwagScriptCore/Public)
target_compile_features(swag_core PUBLIC cxx_std_20)

if(PROJECT_IS_TOP_LEVEL)
    # Developing Swag itself: the same strict flags as tests/build.sh.
    target_compile_options(swag_core PRIVATE -Wall -Wshadow -Wsign-compare -Werror -Wno-error=unused-variable)
else()
    target_compile_options(swag_core PRIVATE -w) # third-party to the embedding project
endif()

if(SWAG_BUILD_TESTS)
    enable_testing()
    add_executable(swag_core_tests tests/core_tests.cpp)
    target_link_libraries(swag_core_tests PRIVATE swag::core)
    target_compile_options(swag_core_tests PRIVATE -w)
    add_test(NAME swag_core_tests COMMAND swag_core_tests)

    if(PROJECT_IS_TOP_LEVEL)
        add_executable(swag_bench tests/bench.cpp)
        target_link_libraries(swag_bench PRIVATE swag::core)
        target_compile_options(swag_bench PRIVATE -w)
    endif()
endif()
