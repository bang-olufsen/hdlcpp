#!/bin/bash
# Builds the libFuzzer target with clang and runs it: scripts/fuzz.sh [seconds] (default 60)
# The corpus is kept in .build-fuzz/corpus, crashes are written to .build-fuzz/artifacts.
set -e

SECONDS_TO_RUN=${1:-60}
if ! [[ "$SECONDS_TO_RUN" =~ ^[1-9][0-9]*$ ]]; then
    echo "Usage: $0 [seconds]" >&2
    exit 1
fi
BUILD_DIR=.build-fuzz

cmake -S . -B "$BUILD_DIR" -DBUILD_TESTING=0 -DHDLCPP_FUZZ=1 -DCMAKE_CXX_COMPILER="${CXX:-clang++}"
cmake --build "$BUILD_DIR" -j "$(nproc)"

mkdir -p "$BUILD_DIR/corpus" "$BUILD_DIR/artifacts"
"$BUILD_DIR/fuzz/fuzz-hdlcpp" -max_total_time="$SECONDS_TO_RUN" -print_final_stats=1 \
    -artifact_prefix="$BUILD_DIR/artifacts/" "$BUILD_DIR/corpus"
