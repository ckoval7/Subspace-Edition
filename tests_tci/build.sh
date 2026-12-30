#!/bin/sh
# Build and run the TCI tests. See CMakeLists.txt.
set -e
cd "$(dirname "$0")"
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
