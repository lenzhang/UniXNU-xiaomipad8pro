#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
if [ "$#" -lt 3 ]; then
    echo "usage: $0 BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [CASE ...]" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
bundle=$(cd "$1" && pwd)
build=$(cd "$2" && pwd)
mkdir -p "$3"
out=$(cd "$3" && pwd)
mkdir -p "$out/home/Library/Preferences" "$out/tmp"
shift 3
direct="$root/tooling/metal/direct-a830"
source="$(dirname "$build")/mesa"
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library")
flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20 -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$direct" -I "$root/package/PianoA830/adreno830" -I "$root/package/PianoA830/kits/AdrenoPM4"
    -I "$root/package/NativeGopDisplay"
    -I "$source/include" -I "$source/src" -I "$source/src/freedreno/common"
    -I "$build/src/freedreno/registers/adreno" -I "$root/tooling/metal/turnip-a830/frontend")
if [ "${PIANO_BUNDLE_SANITIZE:-none}" != none ]; then
    flags+=(-fsanitize="$PIANO_BUNDLE_SANITIZE" -fno-omit-frame-pointer)
    export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1}
    export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
fi
xcrun clang++ "${flags[@]}" -dynamiclib -Wl,-headerpad_max_install_names "$here/DirectBundleInterposer.cpp" "$direct/render/DirectRenderMock.cpp" \
    "$library" -framework IOKit -framework CoreFoundation -o "$out/phase3-iokit.dylib"
xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$out/phase3-iokit.dylib"
codesign --force --sign - --timestamp=none "$out/phase3-iokit.dylib"
xcrun clang++ "${flags[@]}" -fobjc-arc "$here/DirectBundleHost.mm" \
    -framework Foundation -framework Metal -framework IOSurface -framework MetalPerformanceShadersGraph \
    -framework QuartzCore -o "$out/direct-bundle-host"
codesign --force --sign - --timestamp=none "$out/direct-bundle-host"
case $# in
  0)
    if [ -f "$bundle/Contents/MacOS/libvulkan_freedreno.dylib" ]; then
        set -- bgra hdr mesh msaa mixed source generic-private enqueue unsupported timeout hybrid-default hybrid-master \
            hybrid-single-switch hybrid-render-disabled
        if [ "$(cat "$bundle/../release" 2>/dev/null || true)" = installed-direct ]; then
            set -- "$@" spare-client spare-limited spare-native
        fi
    else
        set -- bgra hdr mesh msaa mixed source generic-private enqueue unsupported timeout pure-default master linked
    fi
    set -- "$@" video-planes xr10 rt rt-fuse real-mtldevice drawable large-buffer heaps batched pipeline pipeline-busy pipeline-timeout depth1-drain depth2-prefix depth2-prefix-timeout depth4-default-stream window window-busy window-timeout window-joined window-joined-busy window-joined-timeout window-joined-split-timeout hazard-serial hazard-concurrent hazard-offset uche-full uche-turnip uche-128 scratch isolate binding-reuse binding-heap vector-triad-source subgroup-budget \
        mps-convolution mps-matrix mps-edge mps-depthwise mps-super-resolution cycles-Blender cycles-geekbench_aarch64 cycles-WindowServer cycles-PianoGpuBench cycles-Blender-helper ;;
esac
run_bundle_case() {
    env -u PIANO_DIRECT_UCHE_BARRIER -u PIANO_METAL_DIRECT -u PIANO_METAL_DIRECT_COMPUTE -u PIANO_METAL_DIRECT_RENDER -u NMB_DEVICE_BASE_NSOBJECT \
        -u METAL2VULKAN_IMAGE_SPARE_MIB -u TU_DARWIN_BO_CACHE_MB -u TU_DARWIN_BO_CACHE_SMALL_MB \
        -u PIANO_DIRECT_PIPELINE_DISPATCHES -u PIANO_DIRECT_PIPELINE_PASSES -u PIANO_DIRECT_COALESCE_COMMANDS \
        -u PIANO_DIRECT_ISOLATE_KERNELS -u PIANO_DIRECT_COMPUTE_DEPTH -u PIANO_DIRECT_MERGE_PASSES -u PIANO_DIRECT_MAX_DISPATCHES -u PIANO_DIRECT_MAX_ENCODER_DISPATCHES -u PIANO_DIRECT_FENCE_TIMEOUT_MS \
        DYLD_INSERT_LIBRARIES="$out/phase3-iokit.dylib" \
        PIANO_PHASE3_HOST_TMP="$out/tmp/" CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/" NATIVE_METAL_NO_SHADER_CACHE=1 \
        ${options[@]+"${options[@]}"} \
        PIANO_METAL_DIRECT_RT="$rt" PIANO_DIRECT_RENDER_MODE=auto TU_DARWIN_VIRTGPU=0 \
        "$out/direct-bundle-host" "$bundle" "$build/src/piano-direct-a830/render/DirectRenderTests.metallib" \
        "$build/src/piano-direct-a830/gb71_compute.metallib" \
        "$build/src/piano-direct-a830/generic_private.metallib" "$scenario"
}
passed=0
for scenario; do
    options=(PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_RENDER=1 NMB_DEVICE_BASE_NSOBJECT=1)
    rt=0
    test_name=$scenario
    case "$test_name" in
        grid-partition|pack-tile-payload) scenario=mps-edge ;;
    esac
    case "$scenario" in
        rt|rt-fuse) rt=1 ;;
        isolate) options+=(PIANO_DIRECT_COMPUTE_DEPTH=2 PIANO_DIRECT_MERGE_PASSES=1 PIANO_DIRECT_ISOLATE_KERNELS=other,spill) ;;
        uche-full|uche-turnip|uche-128)
            mode=turnip
            if [ "$scenario" = uche-full ]; then mode=full; fi
            options+=(PIANO_DIRECT_UCHE_BARRIER="$mode" PIANO_DIRECT_TRACE_COMPUTE=1
                PIANO_DIRECT_PIPELINE_PASSES=1 PIANO_DIRECT_PIPELINE_DISPATCHES=1
                PIANO_DIRECT_COMPUTE_DEPTH=2 PIANO_DIRECT_MAX_DISPATCHES=128)
            scenario=hazard-serial
            if [ "$test_name" = uche-128 ]; then scenario=binding-reuse; fi ;;
        hazard-*) options+=(PIANO_DIRECT_PIPELINE_PASSES=1 PIANO_DIRECT_PIPELINE_DISPATCHES=1) ;;
        window*)
            options+=(PIANO_DIRECT_COMPUTE_DEPTH=4 PIANO_DIRECT_MAX_DISPATCHES=64 PIANO_DIRECT_PIPELINE_DISPATCHES=1)
            if [[ "$scenario" == window-joined* ]]; then options+=(PIANO_DIRECT_COALESCE_COMMANDS=1); fi ;;
        scratch) options+=(PIANO_DIRECT_COMPUTE_DEPTH=2 PIANO_DIRECT_MAX_DISPATCHES=1) ;;
        # The pipeline cases count 16-dispatch chunks, depth-two waits, full barriers and the
        # 320-dispatch encoder limit: the previous defaults, now explicit overrides. The shipped
        # profile is exercised by the window and hazard cases and by the unset-env default run.
        pipeline|pipeline-busy|pipeline-timeout)
            options+=(PIANO_DIRECT_MAX_DISPATCHES=16 PIANO_DIRECT_MAX_ENCODER_DISPATCHES=320
                PIANO_DIRECT_COMPUTE_DEPTH=2 PIANO_DIRECT_PIPELINE_DISPATCHES=0
                PIANO_DIRECT_PIPELINE_PASSES=0 PIANO_DIRECT_UCHE_BARRIER=full) ;;
        depth1-drain) options+=(PIANO_DIRECT_COMPUTE_DEPTH=1 PIANO_METAL_DIRECT_STATS=1) ;;
        depth2-prefix) options+=(PIANO_DIRECT_COMPUTE_DEPTH=2 PIANO_METAL_DIRECT_STATS=1) ;;
        depth2-prefix-timeout) options+=(PIANO_DIRECT_COMPUTE_DEPTH=2) ;;
        depth4-default-stream) options+=(PIANO_METAL_DIRECT_STATS=1) ;;
        # Keep a serial control.
        # The capacity-split check counts 16-dispatch chunks: the previous default, now an override.
        batched) options=(PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_RENDER=1 PIANO_DIRECT_COMPUTE_DEPTH=1 PIANO_DIRECT_MERGE_PASSES=0 PIANO_DIRECT_MAX_DISPATCHES=16) ;;
        master|hybrid-master) options+=(PIANO_METAL_DIRECT=0) ;;
        pure-default|hybrid-default) options=() ;;
        hybrid-single-switch) options=(PIANO_METAL_DIRECT=1) ;;
        hybrid-render-disabled) options=(PIANO_METAL_DIRECT=1 PIANO_METAL_DIRECT_RENDER=0 NMB_DEVICE_BASE_NSOBJECT=1) ;;
        drawable)
            options=()
            if [ -f "$bundle/Contents/MacOS/libvulkan_freedreno.dylib" ]; then
                options=(PIANO_METAL_DIRECT=1)
            fi ;;
        xr10|real-mtldevice|heaps|vector-triad-source|mps-convolution|mps-matrix|mps-edge|mps-depthwise|mps-super-resolution) options=(PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_RENDER=1) ;;
        # The Vulkan-device cases pin render off: since row 2 (direct_defaults.h) the hybrid's default is the Direct
        # device for every program except WindowServer. hybrid-default checks that new default.
        icb-shareable) options=(NMB_DEVICE_BASE_NSOBJECT=1 PIANO_METAL_DIRECT_RENDER=0) ;;
        cycles-*|spare-native|spare-client) options=(PIANO_METAL_DIRECT_RENDER=0) ;;
        spare-limited) options=(METAL2VULKAN_IMAGE_SPARE_MIB=52 PIANO_METAL_DIRECT_RENDER=0) ;;
    esac
    echo "$arch ${PIANO_BUNDLE_SANITIZE:-none} $test_name"
    # Keep MPSGraph's pipeline cache separate for the two devices.
    if [ "$scenario" = mps-edge ] || [ "$scenario" = mps-depthwise ]; then
        "$out/direct-bundle-host" --apple-graph "$scenario"
    fi
    case "$test_name" in
        uche-*)
            trace="$out/$test_name.log"
            run_bundle_case >"$trace" 2>&1 || { tail -30 "$trace"; exit 1; }
            grep -m 1 '^mock-pm4 ' "$trace" || { tail "$trace"; exit 1; }
            # Count decoded primary packets, independent of the engine's trace.
            awk -v name="$test_name" '
                /^mock-pm4 / {
                    ++ibs
                    delete packet
                    for (i = 2; i <= NF; ++i) {
                        split($i, f, "=")
                        n[f[1]] += f[2]
                        packet[f[1]] = f[2]
                    }
                    # The gather alternates 64-dword halves of a 512-byte
                    # view. Each pair is disjoint. The following reuse of
                    # the first half orders the entire preceding pair.
                    if (name == "uche-128" && (packet["flush"] != 1 || packet["cche"] != 63 ||
                         packet["idle"] != 126 || packet["timestamps"] != 1))
                        bad = 1
                }
                END {
                    if (name == "uche-full")
                        ok = n["clean"] == 11 && n["invalidate"] == 11 && !n["cche"] && n["me"] == 11 && n["idle"] == 11
                    else if (name == "uche-turnip")
                        ok = n["clean"] == 2 && n["invalidate"] == 1 && n["cche"] == 10 && n["me"] == 1 && n["idle"] == 21
                    else
                        ok = !bad && ibs == 96 && n["flush"] == 96 && n["cche"] == 96 * 63 && n["idle"] == 2 * n["cche"] && !n["me"] && !n["invalidate"] && !n["clean"]
                    exit !ok
                }' "$trace" || { tail -30 "$trace"; exit 1; } ;;
        pack-tile-payload)
            # Share one native cache in both directions. The first matrix
            # exchanges 128 records and uses two words of vote scratch.
            options+=(PIANO_DIRECT_TRACE_COMPUTE=1 PIANO_DIRECT_GRID_PARTITION=0
                PIANO_DIRECT_SHADER_CACHE_DIR="$(mktemp -d "$out/payload.XXXXXXXX")")
            for setting in unset 1 0 invalid; do
                trace="$out/$test_name-$setting.log"
                (
                    unset PIANO_DIRECT_PACK_TILE_PAYLOAD
                    if [ "$setting" != unset ]; then export PIANO_DIRECT_PACK_TILE_PAYLOAD="$setting"; fi
                    run_bundle_case
                ) >"$trace" 2>&1 || { tail -30 "$trace"; exit 1; }
                awk -v setting="$setting" '
                    /^direct-dispatch / {
                        if (/ continuation=1 /) exit 1
                        for (i = 2; i <= NF; ++i)
                            if ($i ~ /^shared=/) {
                                bytes = substr($i, 8) + 0
                                expected = 8192 + (setting == "1" ? 128 * 16 : 128 * 20 + 8)
                                if (++n == 1 && bytes != expected) exit 1
                            }
                    }
                    END { if (!n) exit 1 }
                ' "$trace" || { tail -30 "$trace"; exit 1; }
            done ;;
        grid-partition)
            # Reuse the same cache across processes. Slabs compiled by the
            # opt-in run must not be selected by a later whole-grid run.
            options+=(PIANO_DIRECT_TRACE_COMPUTE=1 PIANO_DIRECT_SHADER_CACHE_DIR="$(mktemp -d "$out/grid.XXXXXXXX")")
            for setting in unset 1 0 invalid; do
                trace="$out/$test_name-$setting.log"
                (
                    unset PIANO_DIRECT_GRID_PARTITION
                    if [ "$setting" != unset ]; then export PIANO_DIRECT_GRID_PARTITION="$setting"; fi
                    run_bundle_case
                ) >"$trace" 2>&1 || { tail -30 "$trace"; exit 1; }
                # The second matrix in mps-edge has a fitting slab pair.
                awk -v setting="$setting" '
                    /^direct-dispatch / {
                        if (/ continuation=1 /) ++tails
                        else ++regions
                        for (i = 2; i <= NF; ++i)
                            if ($i ~ /^groups=/) {
                                split(substr($i, 8), g, ",")
                                groups[regions] += g[1] * g[2] * g[3]
                            }
                    }
                    END {
                        if (!regions || (setting == "1" ? !tails : tails)) exit 1
                        for (i = 1; i <= regions; ++i) {
                            if (!groups[i]) exit 1
                            print groups[i]
                        }
                    }
                ' "$trace" >"$trace.groups" || { tail -30 "$trace"; exit 1; }
                diff -u "$out/$test_name-unset.log.groups" "$trace.groups"
            done ;;
        depth1-drain|depth2-prefix|depth4-default-stream)
            trace="$out/$test_name.log"
            run_bundle_case >"$trace" 2>&1 || { tail -40 "$trace"; exit 1; }
            awk -v name="$test_name" '
                /^native-metal compute: / {
                    seen_compute = 1
                    for (i = 3; i <= NF; ++i) {
                        split($i, f, "=")
                        c[f[1]] = f[2] + 0
                    }
                }
                /^native-metal direct: / {
                    seen_direct = 1
                    for (i = 3; i <= NF; ++i) {
                        if ($i ~ /=/) {
                            split($i, f, "=")
                            d[f[1]] = f[2] + 0
                        }
                    }
                }
                END {
                    if (!seen_compute || !seen_direct) exit 1
                    if (name == "depth4-default-stream") {
                        ok = c["fence_waits"] == 4 && c["busy_retries"] == 0 && c["peak_in_flight"] == 4 &&
                             d["command_buffers"] == 2 && d["batched_command_buffers"] == 2 &&
                             d["compute_submits"] == 12 && d["native_dispatches"] == 768 &&
                             d["native_blits"] == 3 && d["command_buffer_errors"] == 0
                    } else {
                        want_peak = (name == "depth2-prefix") ? 2 : 1
                        want_waits = (name == "depth2-prefix") ? 13 : 16
                        ok = c["fence_waits"] == want_waits && c["busy_retries"] == 0 && c["peak_in_flight"] == want_peak &&
                             d["command_buffers"] == 5 && d["batched_command_buffers"] == 3 &&
                             d["compute_submits"] == 16 && d["native_dispatches"] == 898 &&
                             d["native_blits"] == 4 && d["command_buffer_errors"] == 2
                        printf "cb=%d batched=%d submits=%d dispatches=%d blits=%d errors=%d\n",
                               d["command_buffers"], d["batched_command_buffers"], d["compute_submits"],
                               d["native_dispatches"], d["native_blits"], d["command_buffer_errors"] > "/dev/stdout"
                    }
                    exit !ok
                }
            ' "$trace" >"$trace.counters" || { tail -40 "$trace"; exit 1; }
            if [ "$test_name" = depth2-prefix ] && [ -f "$out/depth1-drain.log" ]; then
                diff -u <(grep '^depth-chain-result ' "$out/depth1-drain.log") <(grep '^depth-chain-result ' "$trace")
                diff -u "$out/depth1-drain.log.counters" "$trace.counters"
            fi
            grep -E '^(depth-chain-result|depth4-stream|native-metal (compute|direct):)' "$trace" ;;
        *) run_bundle_case ;;
    esac
    passed=$((passed + 1))
done
echo "PASS $passed bundle cases"
