#!/bin/bash
# Builds and runs the VM benchmarks with g++ -O2. Relative costs; each engine's own build will differ.
cd "$(dirname "$0")" && C=../SwagScriptCore
g++ -std=c++20 -O2 -DNDEBUG -w -DSWAG_STANDALONE -I$C/Public $C/Private/*.cpp bench.cpp -o swagbench && ./swagbench
