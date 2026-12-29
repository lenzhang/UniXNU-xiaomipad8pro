#!/bin/bash
# SPDX-License-Identifier: MIT
# Host test driver for the lazy Direct compute engine lifecycle in DirectSession.inc
# and DirectCompute.inc. Runs plain, ASan, and TSan builds with PIANO_TEST_NO_REAL_DEVICE=1.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
has_direct_build() {
    local cand=$1
    [ -f "$cand/src/piano-direct-a830/libpiano_a830_direct.dylib" ] &&
    [ -f "$cand/src/piano-direct-a830/vector_add.metallib" ] &&
    [ -f "$cand/src/piano-direct-a830/phase2_textures.metallib" ] &&
    [ -f "$cand/src/piano-direct-a830/intersector.metallib" ] &&
    [ -f "$cand/src/piano-direct-a830/gpu_bvh.metallib" ] &&
    [ -d "$(dirname "$cand")/mesa/include" ] &&
    [ -d "$(dirname "$cand")/mesa/src/piano-direct-a830/piano" ] &&
    [ -d "$cand/src/freedreno/registers/adreno" ]
}
direct_build=${1:-${DIRECT_A830_BUILD:-}}
if [ -z "$direct_build" ]; then
    # Only this tree's own build: another worktree's build runs other code.
    for cand in "$root/out/direct-a830/arm64"; do
        if has_direct_build "$cand"; then
            direct_build=$cand
            break
        fi
    done
    if [ -z "$direct_build" ]; then
        echo "SKIP: arm64 direct-a830 build not found (run DIRECT_A830_ARCH=arm64 tooling/metal/direct-a830/build.sh --test or set DIRECT_A830_BUILD)"
        exit 0
    fi
fi
modes=${PIANO_LAZY_TEST_MODES:-"none address thread"}

library="$direct_build/src/piano-direct-a830/libpiano_a830_direct.dylib"
metallib="$direct_build/src/piano-direct-a830/vector_add.metallib"
textures_metallib="$direct_build/src/piano-direct-a830/phase2_textures.metallib"
rt_metallib="$direct_build/src/piano-direct-a830/intersector.metallib"
gpu_bvh_metallib="$direct_build/src/piano-direct-a830/gpu_bvh.metallib"
if ! has_direct_build "$direct_build"; then
    echo "missing arm64 direct-a830 build under $direct_build (run DIRECT_A830_ARCH=arm64 tooling/metal/direct-a830/build.sh --test first)" >&2
    exit 1
fi
direct_build=$(cd "$direct_build" && pwd)
direct_root=$(cd "$(dirname "$direct_build")" && pwd)
library="$direct_build/src/piano-direct-a830/libpiano_a830_direct.dylib"
metallib="$direct_build/src/piano-direct-a830/vector_add.metallib"
textures_metallib="$direct_build/src/piano-direct-a830/phase2_textures.metallib"
rt_metallib="$direct_build/src/piano-direct-a830/intersector.metallib"
gpu_bvh_metallib="$direct_build/src/piano-direct-a830/gpu_bvh.metallib"
arch=$(xcrun lipo -archs "$library")
if [ "$#" -ge 2 ]; then
    mkdir -p "$2"
    out=$(cd "$2" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/lazy-engine-host.XXXXXX")
    trap 'rm -rf "$out"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
fi

# Exercise the installed frontend's actual routing and local NSError methods.
# Keep the bridge and scheduler mocked, including a trap for Vulkan dispatch.
inputs="$root/tooling/metal/nam-ssbo-range/source/build/c179-frontend-inputs"
# A pure bundle must resolve accounting without frontend.o or bridge symbols.
(
    stage=$(mktemp -d "$out/pure-link.XXXXXXXX")
    trap 'rm -rf "$stage"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    mkdir "$stage/work"
    ln -s "$inputs/AdrenoMetal" "$stage/work/frontend"
    ln -s "$inputs/piano" "$stage/work/piano"
    echo installed-direct >"$stage/release"
    PIANO_BUNDLE_ARCH="$arch" bash "$here/../relink-plugin.sh" --no-vulkan-icd "$stage" "$library"
    echo "PASS pure Direct plugin link without frontend or Vulkan"
)

frontend="$inputs/piano/tooling/metal/turnip-a830/frontend"
python3 "$frontend/piano-frontend-patch.py" "$inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm" \
    "$out/frontend.mm" 2>"$out/frontend-patch.log"
for patch in "$frontend"/*.patch "$here/frontend-installed.patch"; do
    LC_ALL=C /usr/bin/patch -s -f -F 0 -V never -r /dev/null "$out/frontend.mm" <"$patch"
done
python3 - "$out" "$here" <<'PYTEST'
import pathlib, sys
out, here = map(pathlib.Path, sys.argv[1:])
source = (out / 'frontend.mm').read_text()

def section(start, end, after=''):
    i = source.index(start, source.index(after))
    return source[i:source.index(end, i)]

native = section('- (DirectEncoder *)nativeCompute {', '\n}', '@implementation NBEncoder {') + '\n}\n'
start = source.rindex('\n', 0, source.index('dispatchNative:')) + 1
dispatch = source[start:source.index('\n}', start)+2] + '\n'
encoder = native + dispatch
encoder += section('- (void)dispatch:(MTLSize)size ', '- (void)useResource:', '@implementation NBComputeEncoder\n')
(out / 'TestComputeEncoder.inc').write_text(encoder)
(out / 'TestCommandBuffer.inc').write_text(section('- (void)refuse:(NSString *)what {',
    '- (void)debugMarker:', '@implementation NBCommandBuffer\n'))
inline = section('- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {',
    '- (void)setIndirectCommandBuffer:', '@implementation NBEncoder {')
(out / 'TestInlineBytes.inc').write_text(inline)
acceleration = (here / 'DirectAcceleration.inc').read_text()
start = acceleration.index('- (void)writeCompactedAccelerationStructureSize:')
(out / 'TestCompactedSize.inc').write_text(acceleration[start:acceleration.index('@end', start)])
(out / 'TestMissing.inc').write_text(section('static void logMissing(id self,SEL selector) {',
    'static void answerMissing(id self,NSInvocation *invocation)'))
# Both overlays must route the two dispatch entry points identically.
for name in ('frontend.patch', 'frontend-installed.patch'):
    additions = [line[1:] for line in (here / name).read_text().splitlines() if line.startswith('+')]
    if any(method.strip() not in '\n'.join(additions) for method in (native, dispatch)):
        raise SystemExit(name + ' native dispatch differs from the tested frontend')
    if not all(line in additions for line in inline.splitlines() if 'NSData *copy=' in line):
        raise SystemExit(name + ' copies inline bytes in another way than the tested frontend')
    calls = [line for line in additions if '[self dispatchNative:' in line or 'nmb_compute_dispatch' in line]
    if calls != [line for line in encoder.splitlines() if '[self dispatchNative:' in line or 'nmb_compute_dispatch' in line]:
        raise SystemExit(name + ' dispatch routing differs from the tested frontend')
PYTEST

includes=(
    -I"$out"
    -I"$here"
    -I"$root/tooling/metal/direct-a830"
    -I"$root/tooling/metal/turnip-a830/frontend"
    -I"$root/package/PianoA830/adreno830"
    -I"$root/package/NativeGopDisplay"
    # mock.hpp pulls in the generated register headers (fd6_hw.h, a8xx_descriptors.xml.h)
    -I"$direct_root/mesa/include"
    -I"$direct_root/mesa/src"
    -I"$direct_root/mesa/src/freedreno/common"
    -I"$direct_build/src/freedreno/registers/adreno"
)

source "$root/tooling/metal/direct-a830/tests/slim-service/metal-service.sh"
metal_service "$arch" "$out/metal-service.dylib"
for mode in $modes; do
    mode_dir="$out/$mode"
    mkdir -p "$mode_dir/scratch"
    flags=(-target "$arch-apple-macos14.0" -std=c++20 -O2 -Wall -Wextra
           -Wno-unused-function -Wno-missing-field-initializers
           # mock.hpp reaches Mesa's c11 thread/time headers through fd6_hw.h
           -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC)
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

    mock_for_mode="$(dirname "$lib_for_mode")/libpiano_a830_direct_mock.a"
    # The driver sends its compiles away. This is the driver with a compiler in the test process, so it links first.
    compiler_for_mode="$(dirname "$lib_for_mode")/libpiano_a830_direct_loopback.dylib"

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
        "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/lazy-session-tests"

    run_env=(env PIANO_TEST_NO_REAL_DEVICE=1 DYLD_INSERT_LIBRARIES="$out/metal-service.dylib")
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
        "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation \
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
        "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/pure-failure-accounting-tests"
    "${run_env[@]}" "$mode_dir/pure-failure-accounting-tests" "$metallib"

    echo "=== sharedevent-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    # The render engine's blit/render work submits as a tagged manifest, which the
    # stock compute-only mock refuses. GraphicsMock extends that mock at the test
    # boundary (BO/IOVA/CPU-map still run through it); it lives in the render test
    # target, so build it here. It needs the generated piano register headers.
    xcrun clang++ "${flags[@]}" -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC \
        -I"$root/tooling/metal/direct-a830/render" -I"$root/tooling/metal/direct-a830" \
        -I"$direct_root/mesa/include" -I"$direct_root/mesa/src" \
        -I"$direct_root/mesa/src/freedreno/common" \
        -I"$direct_root/mesa/src/piano-direct-a830/piano" \
        -I"$direct_build/src/freedreno/registers/adreno" \
        -c -x c++ "$root/tooling/metal/direct-a830/render/DirectRenderMock.cpp" \
        -o "$mode_dir/DirectRenderMock.o"
    xcrun clang++ "${flags[@]}" -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC "${includes[@]}" \
        -I"$mode_dir" -I"$root/tooling/metal/direct-a830/render" \
        -I"$direct_root/mesa/include" -I"$direct_root/mesa/src" \
        -I"$direct_root/mesa/src/freedreno/common" \
        -I"$direct_root/mesa/src/piano-direct-a830/piano" \
        -I"$direct_build/src/freedreno/registers/adreno" \
        -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc "$here/sharedevent_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" "$mode_dir/DirectRenderMock.o" \
        "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/sharedevent-tests"
    "${run_env[@]}" "$mode_dir/sharedevent-tests"

    echo "=== ws-sharedevent-verify-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    xcrun clang++ "${flags[@]}" -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC "${includes[@]}" \
        -I"$mode_dir" -I"$root/tooling/metal/direct-a830/render" \
        -I"$direct_root/mesa/include" -I"$direct_root/mesa/src" \
        -I"$direct_root/mesa/src/freedreno/common" \
        -I"$direct_root/mesa/src/piano-direct-a830/piano" \
        -I"$direct_build/src/freedreno/registers/adreno" \
        -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc "$here/ws_sharedevent_verify_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" "$mode_dir/DirectRenderMock.o" \
        "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation \
        -o "$mode_dir/ws-sharedevent-verify-tests"
    "${run_env[@]}" "$mode_dir/ws-sharedevent-verify-tests"

    echo "=== exit-safety-tests ($arch sanitize=$mode lib=$(basename "$(dirname "$(dirname "$(dirname "$lib_for_mode")")")")) ==="
    xcrun clang++ "${flags[@]}" "${includes[@]}" -Wexit-time-destructors -Werror=exit-time-destructors \
        -x objective-c++ -fobjc-arc "$here/exit_safety_tests.mm" -x none \
        "$mode_dir/direct-failure-accounting.o" \
        "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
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
        -x none "$mock_for_mode" "$compiler_for_mode" "$lib_for_mode" "-Wl,-rpath,$(dirname "$lib_for_mode")" \
        -framework Foundation -framework Metal -framework IOKit -framework CoreFoundation \
        -o "$part2_bundle/MacOS/exit-safety-part2-tests"
    "${run_env[@]}" "$part2_bundle/MacOS/exit-safety-part2-tests" \
        "$mode_dir/scratch" "${PIANO_EXIT_SAFETY_ITERS:-100}"
done
echo "PASS lazy-session-tests + failure-accounting-tests + pure-failure-accounting-tests + sharedevent-tests + ws-sharedevent-verify-tests + exit-safety-tests + exit-safety-part2-tests ($modes)"
