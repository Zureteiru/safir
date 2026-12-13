#!/usr/bin/env bash
# GCC + ASan/UBSan build of the core and the hook-script tests (MicroQuickJS needs GCC/Clang).
# The fast gate runs it in the safir Docker image when the host compiler is MSVC:
#   docker run --rm --entrypoint bash -v "<repo>:/w" safir:latest /w/tools/gate_hookjs.sh /w
set -euo pipefail
SRC="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
BUILD=/tmp/safir_gcc
# Avoid intermittent GCC ASan startup failures with PIE on Docker Desktop.
cmake -S "$SRC" -B "$BUILD" -DSAFIR_TARGET=HOST -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
    -DCMAKE_EXE_LINKER_FLAGS=-no-pie -DCMAKE_C_FLAGS=-Wno-error=format-truncation > /dev/null
cmake --build "$BUILD" --target safir_hook_js_tests -j"$(nproc)" 2>&1 | awk 'tolower($0) ~ /error|warning/'
timeout -k 5s 120s "$BUILD/safir_hook_js_tests"
