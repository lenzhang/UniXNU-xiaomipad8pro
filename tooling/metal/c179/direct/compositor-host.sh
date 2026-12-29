# SPDX-License-Identifier: MIT
# Sourced by compositor-cost.sh and register-state.sh: CompositorCostHost.mm over the fake kernel, one per bundle.
# Reads $here (this directory), $tree (a built source tree) and $out (a scratch directory).
root=$(cd "$here/../../../.." && pwd)
build=${DIRECT_A830_BUILD:-$tree/out/direct-a830/arm64e}
mesa="$(dirname "$build")/mesa"
direct="$root/tooling/metal/direct-a830"

# Metal's compiler service is answered in the host.
. "$direct/tests/slim-service/metal-service.sh"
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
    metal_service "$arch" "$dir/metal-service.dylib" 2>>"$dir/build.log" &&
    codesign --force --sign - --timestamp=none "$dir/iokit.dylib" "$dir/host" 2>>"$dir/build.log" ||
        { tail -20 "$dir/build.log"; echo "COMPOSITOR HOST FAIL: host build for $2"; return 1; }
}
run() { # NAME BUNDLE SCENE FRAMES IN-FLIGHT [VAR=VALUE]
    local dir=$out/$1 bundle=$2 scene=$3 frames=$4 flight=$5 tmp
    shift 5
    tmp=$(mktemp -d "$dir/tmp.XXXXXX") || return 1
    env -u PIANO_METAL_DIRECT -u PIANO_METAL_DIRECT_RENDER -u PIANO_DIRECT_MERGE_PASSES -u PIANO_DIRECT_RENDER_MODE "$@" \
        DYLD_INSERT_LIBRARIES="$dir/iokit.dylib:$dir/metal-service.dylib" PIANO_PHASE3_HOST_TMP="$tmp/" CFFIXED_USER_HOME="$dir/home" TMPDIR="$tmp/" \
        NATIVE_METAL_NO_SHADER_CACHE=1 "$dir/host" "$bundle" "$scene" "$frames" "$flight" >"$tmp/run.log" 2>&1
    local rc=$?
    grep '^compositor-cost ' "$tmp/run.log" >>"$dir/lines" && [ "$rc" = 0 ] ||
        { tail -5 "$tmp/run.log"; echo "COMPOSITOR HOST FAIL: $dir $scene rc=$rc"; return 1; }
}
