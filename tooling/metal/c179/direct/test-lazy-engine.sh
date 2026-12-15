#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test driver for the lazy Direct compute engine lifecycle in DirectSession.inc
# and DirectCompute.inc. Runs plain, ASan, and TSan builds with PIANO_TEST_NO_REAL_DEVICE=1.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
direct_build=${1:-"$root/out/direct-a830/arm64"}
out=${2:-"$root/out/lazy-engine-host"}
modes=${PIANO_LAZY_TEST_MODES:-"none address thread"}

library="$direct_build/src/piano-direct-a830/libpiano_a830_direct.dylib"
metallib="$direct_build/src/piano-direct-a830/vector_add.metallib"
textures_metallib="$direct_build/src/piano-direct-a830/phase2_textures.metallib"
rt_metallib="$direct_build/src/piano-direct-a830/intersector.metallib"
gpu_bvh_metallib="$direct_build/src/piano-direct-a830/gpu_bvh.metallib"
if [ ! -f "$library" ] || [ ! -f "$metallib" ] || [ ! -f "$textures_metallib" ] || [ ! -f "$rt_metallib" ] || [ ! -f "$gpu_bvh_metallib" ]; then
    echo "missing arm64 direct-a830 build under $direct_build (run DIRECT_A830_ARCH=arm64 tooling/metal/direct-a830/build.sh --test first)" >&2
    exit 1
fi
arch=$(xcrun lipo -archs "$library")
mkdir -p "$out"
out=$(cd "$out" && pwd)

includes=(
    -I"$here"
    -I"$root/tooling/metal/direct-a830"
    -I"$root/tooling/metal/turnip-a830/frontend"
    -I"$root/package/PianoA830/adreno830"
    -I"$root/package/NativeGopDisplay"
)

for mode in $modes; do
    mode_dir="$out/$mode"
    mkdir -p "$mode_dir/scratch"
    flags=(-target "$arch-apple-macos14.0" -std=c++20 -O2 -Wall -Wextra
           -Wno-unused-function -Wno-missing-field-initializers)
    lib_for_mode="$library"
    if [ "$mode" != none ]; then
        flags+=(-fsanitize="$mode" -fno-omit-frame-pointer)
        # Use a matching sanitized direct library if present; otherwise link the plain library.
        case "$mode" in
            thread) cand="$(dirname "$direct_build")/${arch}-tsan/src/piano-direct-a830/libpiano_a830_direct.dylib" ;;
            address) cand="$(dirname "$direct_build")/${arch}-asan/src/piano-direct-a830/libpiano_a830_direct.dylib" ;;
            *) cand="" ;;
        esac
        if [ -n "$cand" ] && [ -f "$cand" ]; then
            lib_for_mode="$cand"
        fi
    fi

    echo "=== lazy-session-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    xcrun clang++ "${flags[@]}" "${includes[@]}" -Wexit-time-destructors -Werror=exit-time-destructors \
        -c -x objective-c++ -fobjc-arc "$here/DirectFailureAccounting.cpp" \
        -o "$mode_dir/direct-failure-accounting.o"
    xcrun clang++ "${flags[@]}" "${includes[@]}" -DPIANO_LAZY_FAKE_ICD -dynamiclib \
        -x c++ "$here/lazy_session_tests.mm" \
        -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/lazy-fake-icd.dylib"
    xcrun clang++ "${flags[@]}" "${includes[@]}" -x objective-c++ -fobjc-arc \
        "$here/lazy_session_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" \
        "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/lazy-session-tests"

    run_env=(env PIANO_TEST_NO_REAL_DEVICE=1)
    if [ "$mode" = address ]; then
        run_env+=(ASAN_OPTIONS="detect_leaks=0:halt_on_error=1")
    elif [ "$mode" = thread ]; then
        run_env+=(TSAN_OPTIONS="halt_on_error=1")
    fi
    "${run_env[@]}" "$mode_dir/lazy-session-tests" \
        "$mode_dir/lazy-fake-icd.dylib" "$metallib" "$mode_dir/scratch"

    echo "=== failure-accounting-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    xcrun clang++ "${flags[@]}" "${includes[@]}" -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc "$here/failure_accounting_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" \
        "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/failure-accounting-tests"
    "${run_env[@]}" "$mode_dir/failure-accounting-tests" \
        "$metallib" "$textures_metallib" "$rt_metallib"

    echo "=== pure-failure-accounting-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    python3 "$here/extract-source-compiler.py" \
        "$root/tooling/metal/c179/adapter/NativeBridgeMetalFrontend.mm" \
        "$mode_dir/DirectSourceCompiler.inc"
    xcrun clang++ "${flags[@]}" -I"$mode_dir" "${includes[@]}" -DPIANO_TEST_PURE_DIRECT \
        -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc "$here/failure_accounting_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" \
        "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/pure-failure-accounting-tests"
    "${run_env[@]}" "$mode_dir/pure-failure-accounting-tests" "$metallib"

    echo "=== exit-safety-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    xcrun clang++ "${flags[@]}" "${includes[@]}" -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc "$here/exit_safety_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" \
        "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/exit-safety-tests"
    "${run_env[@]}" "$mode_dir/exit-safety-tests" \
        "$mode_dir/lazy-fake-icd.dylib" "$metallib" "$mode_dir/scratch" \
        "${PIANO_EXIT_SAFETY_ITERS:-100}"

    echo "=== exit-safety-part2-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    part2_bundle="$mode_dir/part2-bundle/Contents"
    mkdir -p "$part2_bundle/MacOS" "$part2_bundle/Resources"
    cp "$gpu_bvh_metallib" "$part2_bundle/Resources/gpu_bvh.metallib"
    xcrun clang++ "${flags[@]}" -I"$mode_dir" "${includes[@]}" \
        -I"$root/tooling/metal/nam-ssbo-range/source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend" \
        -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc \
        "$here/exit_safety_part2_tests.mm" \
        "$root/tooling/metal/nam-ssbo-range/host/glcoreir/GLCoreIRInProcess.mm" \
        -x none "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOKit -framework CoreFoundation \
        -o "$part2_bundle/MacOS/exit-safety-part2-tests"
    "${run_env[@]}" "$part2_bundle/MacOS/exit-safety-part2-tests" \
        "$mode_dir/scratch" "${PIANO_EXIT_SAFETY_ITERS:-100}"
done
echo "PASS lazy-session-tests + failure-accounting-tests + pure-failure-accounting-tests + exit-safety-tests + exit-safety-part2-tests ($modes)"
