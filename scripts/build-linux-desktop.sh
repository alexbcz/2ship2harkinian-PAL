#!/usr/bin/env bash
set -euo pipefail

cmake -S . -B build-cmake -GNinja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/usr/local \
  -DSDL2_DIR=/usr/local/lib/cmake/SDL2 \
  -Wno-dev

cmake --build build-cmake
