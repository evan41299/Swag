#!/bin/bash
# Builds and runs the core tests with g++, no engine: SWAG_STANDALONE swaps Unreal's Core types for
# SwagScriptCore/Public/Standalone/SwagStandalone.h (see SwagPlatform.h). Every core .cpp is compiled, so this
# also proves the core still builds without Unreal. (CMake users: `cmake -B build && cmake --build build && ctest --test-dir build`.)
cd "$(dirname "$0")" && C=../SwagScriptCore
g++ -std=c++20 -O0 -g -Wall -Wshadow -Wsign-compare -Werror -Wno-error=unused-variable -DSWAG_STANDALONE -I$C/Public \
	$C/Private/*.cpp core_tests.cpp -o swagtest && ./swagtest
