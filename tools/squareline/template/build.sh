#!/bin/sh
# Build for one chip: sh build.sh [esp32s31|esp32s3]
set -e
cd "$(dirname "$0")"
target=${1:-esp32s31}
cmake -S . -B "build-$target" -DESPIX_TARGET="$target"
cmake --build "build-$target" --parallel
