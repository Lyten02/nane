#!/usr/bin/env bash
# Configures (once), builds and tests the Linux Release tree build/linux-release.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [[ ${1:-Release} != Release ]]; then
    echo "Usage: ${0##*/} [Release]" >&2
    exit 2
fi
build=$root/build/linux-release

if [[ ! -f $build/build.ninja ]]; then
    cmake -S "$root" -B "$build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DNANE_ENABLE_VALIDATION=OFF
fi
cmake --build "$build" --parallel
# nane_renderer_skinning_tests needs a Wayland or X11 session with a Vulkan 1.3 driver.
ctest --test-dir "$build" --output-on-failure
