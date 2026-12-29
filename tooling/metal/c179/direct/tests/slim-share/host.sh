#!/bin/bash
# SPDX-License-Identifier: MIT
# Shared textures between two processes, on this Mac's own Metal device (the reference) and on the
# Direct bundle over the host's mock kernel. BUNDLE and BUILD are those of test-bundle-host.sh.
#   nice -n 19 tooling/metal/c179/direct/tests/slim-share/host.sh BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [CASE ...]
set -euo pipefail
[ "$#" -ge 3 ] || { echo "usage: $0 BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [CASE ...]" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
direct=$(cd "$here/../.." && pwd)
root=$(cd "$direct/../../../.." && pwd)
bundle=$(cd "$1" && pwd)
build=$(cd "$2" && pwd)
mkdir -p "$3/home/Library/Preferences" "$3/tmp"
out=$(cd "$3" && pwd)
shift 3
[ "$#" -gt 0 ] || set -- identity formats exit reuse planes frames
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library")
engine="$root/tooling/metal/direct-a830"
mesa="$(dirname "$build")/mesa"
flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20 -Wno-deprecated-declarations -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$direct" -I "$engine" -I "$root/package/PianoA830/adreno830" -I "$root/package/PianoA830/kits/AdrenoPM4"
    -I "$root/package/NativeGopDisplay" -I "$mesa/include" -I "$mesa/src" -I "$mesa/src/freedreno/common"
    -I "$build/src/freedreno/registers/adreno" -I "$root/tooling/metal/turnip-a830/frontend")
frameworks=(-framework Foundation -framework IOKit -framework CoreFoundation -framework IOSurface -framework Metal)
xcrun clang++ "${flags[@]}" -fobjc-arc -Wall -Werror "$here/share.mm" "${frameworks[@]}" -o "$out/share" &
program=$!
xcrun clang++ "${flags[@]}" -DPIANO_BUNDLE_STENCIL_AUDIT -dynamiclib -Wl,-headerpad_max_install_names \
    -x objective-c++ "$direct/DirectBundleInterposer.cpp" -x c++ "$engine/render/DirectRenderMock.cpp" -x none \
    "$build/src/piano-direct-a830/libpiano_a830_direct_mock.a" "$library" "${frameworks[@]}" -o "$out/mock.dylib"
wait "$program"
xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$out/mock.dylib"
codesign --force --sign - --timestamp=none "$out/mock.dylib"
# Metal's compiler service is answered in the host.
. "$engine/tests/slim-service/metal-service.sh"
metal_service "$arch" "$out/metal-service.dylib"

# One process pair per case and device. The cases share nothing, so they run side by side.
pids=()
names=()
for case; do
    "$out/share" "$case" >"$out/reference-$case.log" 2>&1 &
    pids+=($!); names+=("reference-$case")
    env DYLD_INSERT_LIBRARIES="$out/mock.dylib:$out/metal-service.dylib" PIANO_PHASE3_HOST_TMP="$out/tmp/" CFFIXED_USER_HOME="$out/home" \
        TMPDIR="$out/tmp/" NATIVE_METAL_NO_SHADER_CACHE=1 TU_DARWIN_VIRTGPU=0 \
        "$out/share" --bundle "$bundle" "$case" >"$out/direct-$case.log" 2>&1 &
    pids+=($!); names+=("direct-$case")
done
failed=0
for i in "${!pids[@]}"; do
    status=0
    wait "${pids[$i]}" || status=$?
    sed "s/^/${names[$i]}: /" "$out/${names[$i]}.log"
    [ "$status" = 0 ] || { echo "${names[$i]}: exit $status"; failed=$((failed + 1)); }
done
echo "slim-share: $(($# * 2 - failed)) of $(($# * 2)) runs passed"
[ "$failed" = 0 ]
