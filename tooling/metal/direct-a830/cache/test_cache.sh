#!/bin/bash
# SPDX-License-Identifier: MIT
# Builds and runs the DirectShaderCache host tests. Standalone: a Mac with Xcode
# is enough, there is no Mesa, Vulkan or network step.
#
#   tooling/metal/direct-a830/cache/test_cache.sh [ARCH ...]   default: arm64 arm64e
#
# For each architecture it builds three binaries from DirectShaderCache.cpp and
# DirectShaderCacheTests.cpp and runs each one:
#   release  -O2
#   asan     AddressSanitizer + UndefinedBehaviorSanitizer, errors are fatal
#   tsan     ThreadSanitizer
# Binaries and logs go to out/direct-a830/cache-tests/ below the repository root,
# or to DIRECT_CACHE_TEST_OUT. Exit status 1 when any run fails.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out=${DIRECT_CACHE_TEST_OUT:-"$root/out/direct-a830/cache-tests"}
targets=("$@")
[ ${#targets[@]} -ne 0 ] || targets=(arm64 arm64e)

sdk=$(xcrun --sdk macosx --show-sdk-path)
compiler=$(xcrun --sdk macosx --find clang++)
sources=("$here/DirectShaderCache.cpp" "$here/DirectShaderCacheTests.cpp")
flags=(-std=c++20 -Wall -Wextra -Werror -Wshadow -g)
mkdir -p "$out"
failed=0

run() { # name, environment...
    local name=$1
    shift
    local log="$out/$name.log" status=0
    "$@" "$out/tests-$name" > "$log" 2>&1 || status=$?
    # A sanitizer report fails the run even when the process itself exited with 0.
    if [ "$status" -ne 0 ] || grep -qE 'Sanitizer|runtime error' "$log"; then
        failed=$((failed + 1))
        echo "FAIL $name (exit $status)"
        grep -E 'FAIL|Sanitizer|runtime error' "$log" | head -20 || true
    else
        echo "PASS $name: $(tail -n 1 "$log")"
    fi
}

for arch in "${targets[@]}"; do
    case "$arch" in
        arm64 | arm64e) ;;
        *)
            echo "unsupported architecture: $arch" >&2
            exit 2
            ;;
    esac
    common=("${flags[@]}" -target "$arch-apple-macos14.0" -isysroot "$sdk")
    "$compiler" "${common[@]}" -O2 -Wconversion -c "${sources[0]}" -o "$out/DirectShaderCache-$arch.o"
    "$compiler" "${common[@]}" -O2 "${sources[@]}" -o "$out/tests-$arch-release"
    "$compiler" "${common[@]}" -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        -fno-omit-frame-pointer "${sources[@]}" -o "$out/tests-$arch-asan"
    "$compiler" "${common[@]}" -O1 -fsanitize=thread -fno-omit-frame-pointer \
        "${sources[@]}" -o "$out/tests-$arch-tsan"
    # Apple Clang's ASan runtime on this platform has no leak detection.
    run "$arch-release" env
    run "$arch-asan" env ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1
    run "$arch-tsan" env TSAN_OPTIONS=halt_on_error=1
done

echo "$((${#targets[@]} * 3)) runs, $failed failed"
[ "$failed" -eq 0 ]
