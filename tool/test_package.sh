#!/usr/bin/env bash
# Build and install the library, then use every component from another project with find_package().
#
#   CXX=g++-14 tool/test_package.sh [more options for CMake, like -DBUILD_SHARED_LIBS=ON]
set -euo pipefail
cd "$(dirname "$0")/.."
OUT="$(mktemp -d)"; trap 'rm -rf "$OUT"' EXIT
JOBS="${JOBS:-4}"
cmake -S . -B "$OUT/build" -DCMAKE_BUILD_TYPE=Release -DQBUEM_WERROR=ON \
  -DQBUEM_BUILD_TESTS=OFF -DQBUEM_BUILD_BENCH=OFF -DQBUEM_BUILD_EXAMPLES=OFF "$@"
cmake --build "$OUT/build" --parallel "$JOBS"
cmake --install "$OUT/build" --prefix "$OUT/installed"
cmake -S tests/package -B "$OUT/use" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$OUT/installed" "$@"
cmake --build "$OUT/use" --parallel "$JOBS"
ctest --test-dir "$OUT/use" --output-on-failure
