#!/usr/bin/env bash
# Run from the http-server root. A fresh directory prevents stale package hits.
set -euo pipefail
config=${1:?expected Debug or Release}
mkdir -- "${2:?expected a new build directory}"
root=$(realpath -- "$2")
pin=618367879c30245a7e18866b5ab66e4a7b78418a
src="$root/producer/src"
build="$root/producer/build"
prefix="$root/relocated install"

git init -q "$src"
git -C "$src" fetch --depth=1 https://github.com/JacobBorden/NetworkingLibrary.git "$pin"
git -C "$src" checkout -q --detach FETCH_HEAD
test "$(git -C "$src" rev-parse HEAD)" = "$pin"
echo "Verified NetworkingLibrary package source: $pin"

cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE="$config" \
  -DBUILD_TESTING=OFF -DNETWORKINGLIBRARY_INSTALL_LOOPBACK=ON
cmake --build "$build" --parallel 2
cmake --install "$build" --prefix "$root/stage"
mv "$root/stage" "$prefix"
# The exported target must work without the original source and build paths.
mv "$root/producer" "$root/producer-away"

cmake -S . -B "$root/consumer" -G Ninja -DCMAKE_BUILD_TYPE="$config" \
  -DBUILD_TESTING=ON -DHTTP_SERVER_TRANSPORT_TEST=installed \
  -DHTTP_SERVER_LOOPBACK_PREFIX="$prefix"
cmake --build "$root/consumer" --parallel 2 --verbose
ctest --test-dir "$root/consumer" --output-on-failure --no-tests=error
