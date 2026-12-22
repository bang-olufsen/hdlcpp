#!/bin/bash
# Builds and runs the unit tests with sanitizers: address,undefined (default) or thread
set -e

SANITIZERS=${1:-address,undefined}
BUILD_DIR=.build-${SANITIZERS//,/-}

cmake -S . -B "$BUILD_DIR" -DBUILD_TESTING=1 -DBUILD_EXTERNAL=1 -DHDLCPP_PYTHON=0 \
    -DHDLCPP_SANITIZERS="$SANITIZERS" -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_STANDARD=20 -DCMAKE_CXX_FLAGS="-O1"
cmake --build "$BUILD_DIR" -j "$(nproc)"
ctest --test-dir "$BUILD_DIR" --output-on-failure --timeout 120
