#!/bin/bash
# SPDX-License-Identifier: MIT
# Run only the texture descriptor suite with the same Mesa pin as the direct driver.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out="$root/out/direct-a830"
configs=(arm64 arm64e arm64-asan-ubsan arm64e-asan-ubsan)
if (($#)); then configs=("$@"); fi
for config in "${configs[@]}"; do
    case "$config" in
        arm64|arm64e) sanitize=none ;;
        arm64-asan|arm64e-asan) sanitize=address ;;
        arm64-ubsan|arm64e-ubsan) sanitize=undefined ;;
        arm64-asan-ubsan|arm64e-asan-ubsan) sanitize=address,undefined ;;
        *) echo "unknown configuration: $config" >&2; exit 2 ;;
    esac
    DIRECT_A830_ARCH=${config%%-*} DIRECT_A830_SANITIZE=$sanitize "$here/../build.sh"
    binary="$out/$config/src/piano-direct-a830/tex/piano-direct-texture-tests"
    ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1} \
    UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1} \
        "$out/venv/bin/meson" test -C "$out/$config" --suite piano-direct-tex --print-errorlogs
    [[ $(xcrun lipo -archs "$binary") == "${config%%-*}" ]]
done
