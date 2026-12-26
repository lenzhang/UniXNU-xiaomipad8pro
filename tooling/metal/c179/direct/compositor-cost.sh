#!/bin/bash
# SPDX-License-Identifier: MIT
# Gate row "compositor cost": what a displayed frame costs WindowServer with the NEW bundle against the INSTALLED one, on
# CompositorCostHost.mm's scenes at 3048x2032 with two and three frames in flight. Every userland step runs it.
#
# usage: compositor-cost.sh INSTALLED.bundle NEW.bundle TREE
#   TREE       a built source tree: its out/direct-a830/arm64e (DIRECT_A830_BUILD overrides) has the register headers. The
#              fake kernel is this checkout's, so both bundles must speak its ABI. A bundle since 760c4c87c has no compute
#              fake kernel in its library: it gets the tree's libpiano_a830_direct_mock.a.
#
# Limits, NEW against INSTALLED (compositor-cost.py):
#   + 2 %      instructions per frame of the main thread, and of all other threads, once Core Animation has compiled the scene's
#              shaders; the fake kernel's own are taken off
#   + 5 %      kernel calls, submits, waits, allocations, maps, temporary bytes, passes + colour flushes (each cleans the
#              caches once) per frame, and the most temporary bytes in flight
#   + 50 MiB   GPU memory while frames run, and its peak: one full-screen surface of 8 bytes per pixel, the scratch every pass shares
#   +  4 MiB   GPU memory six seconds after the last frame
#   captures   not more of them early, and their passes in the ring at most 20 % later
# Exit 0 only when every row holds.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
[ "$#" = 3 ] || { sed -n '3,20p' "$0" >&2; exit 2; }
installed=$(cd "$1" && pwd) && new=$(cd "$2" && pwd) && tree=$(cd "$3" && pwd) || exit 2
root=$(cd "$here/../../../.." && pwd)
build=${DIRECT_A830_BUILD:-$tree/out/direct-a830/arm64e}
mesa="$(dirname "$build")/mesa"
direct="$root/tooling/metal/direct-a830"
out=$(mktemp -d "${TMPDIR:-/tmp}/compositor-cost.XXXXXX") || exit 1
trap 'rm -rf "$out"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

prepare() { # NAME BUNDLE
    local dir=$out/$1 library="$2/Contents/MacOS/libpiano_a830_direct.dylib" arch
    mkdir -p "$dir/home/Library/Preferences"
    arch=$(xcrun lipo -archs "$library") || return 1
    local flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20) link=("$library")
    xcrun nm -gU "$library" | grep make_mock >/dev/null || link=("$build/src/piano-direct-a830/libpiano_a830_direct_mock.a" "$library")
    xcrun clang++ "${flags[@]}" -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -I "$direct" -I "$root/package/PianoA830/adreno830" \
        -I "$root/package/PianoA830/kits/AdrenoPM4" -I "$root/package/NativeGopDisplay" -I "$mesa/include" -I "$mesa/src" \
        -I "$mesa/src/freedreno/common" -I "$build/src/freedreno/registers/adreno" -I "$root/tooling/metal/turnip-a830/frontend" \
        -dynamiclib -Wl,-headerpad_max_install_names -x objective-c++ -Wno-deprecated-declarations \
        "$here/DirectBundleInterposer.cpp" -x c++ "$direct/render/DirectRenderMock.cpp" -x none "${link[@]}" \
        -framework IOKit -framework CoreFoundation -framework Foundation -framework Metal -framework IOSurface \
        -o "$dir/iokit.dylib" >"$dir/build.log" 2>&1 &&
    xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$dir/iokit.dylib" 2>>"$dir/build.log" &&
    xcrun clang++ "${flags[@]}" -fobjc-arc "$here/CompositorCostHost.mm" -framework Foundation -framework Metal \
        -framework QuartzCore -framework CoreGraphics -framework IOSurface -o "$dir/host" >>"$dir/build.log" 2>&1 &&
    codesign --force --sign - --timestamp=none "$dir/iokit.dylib" "$dir/host" 2>>"$dir/build.log" ||
        { tail -20 "$dir/build.log"; echo "COMPOSITOR COST FAIL: host build for $2"; return 1; }
}
prepare installed "$installed" & a=$!
prepare new "$new" & b=$!
wait "$a" && wait "$b" || exit 1

run() { # NAME BUNDLE SCENE FRAMES IN-FLIGHT [VAR=VALUE]
    local dir=$out/$1 bundle=$2 scene=$3 frames=$4 flight=$5 tmp
    shift 5
    tmp=$(mktemp -d "$dir/tmp.XXXXXX") || return 1
    env -u PIANO_METAL_DIRECT -u PIANO_METAL_DIRECT_RENDER -u PIANO_DIRECT_MERGE_PASSES -u PIANO_DIRECT_RENDER_MODE "$@" \
        DYLD_INSERT_LIBRARIES="$dir/iokit.dylib" PIANO_PHASE3_HOST_TMP="$tmp/" CFFIXED_USER_HOME="$dir/home" TMPDIR="$tmp/" \
        NATIVE_METAL_NO_SHADER_CACHE=1 "$dir/host" "$bundle" "$scene" "$frames" "$flight" >"$tmp/run.log" 2>&1
    local rc=$?
    grep '^compositor-cost ' "$tmp/run.log" >>"$dir/lines" && [ "$rc" = 0 ] ||
        { tail -5 "$tmp/run.log"; echo "COMPOSITOR COST FAIL: $dir $scene rc=$rc"; return 1; }
}
# The counts repeat exactly; of the instructions the least of three runs counts, the two bundles taking turns.
for round in 1 2 3; do
    for row in "desktop 40 3" "weather 20 3" "capture 40 3"; do
        read -r scene frames flight <<<"$row"
        run installed "$installed" "$scene" "$frames" "$flight" COMPOSITOR_COST_NO_IDLE=1 || exit 1
        run new "$new" "$scene" "$frames" "$flight" COMPOSITOR_COST_NO_IDLE=1 || exit 1
    done
done
# Two frames in flight, and the memory that stays: six seconds of sleep each, so side by side.
pids=()
for scene in desktop weather; do
    run installed "$installed" "$scene" 20 2 & pids+=($!)
    run new "$new" "$scene" 20 2 & pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid" || exit 1; done
python3 -B "$here/compositor-cost.py" "$out/installed/lines" "$out/new/lines"
