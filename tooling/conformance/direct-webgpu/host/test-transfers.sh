#!/bin/bash
# SPDX-License-Identifier: MIT
# The WebGPU blit shapes of transfers.mm, first on this Mac's own Metal device (are the expectations Metal's?), then
# through the Direct bundle over the mock kernel connection. No device is reached.
#
#   test-transfers.sh BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [REPLAY]
#
# With REPLAY (from ../dawn/build.sh), Dawn also encodes the workload's copy cases for the bundle. The mock executes CP and 2D
# engine copies, not shaders, so these are the cases without one.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
if [ "$#" -ne 3 ] && [ "$#" -ne 4 ]; then
    echo "usage: $0 BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [REPLAY]" >&2
    exit 2
fi
bundle=$(cd "$1" && pwd)
build=$(cd "$2" && pwd)
mkdir -p "$3/home/Library/Preferences" "$3/tmp"
out=$(cd "$3" && pwd)
metal="$root/tooling/metal/direct-a830"
frontend="$root/tooling/metal/c179/direct"
mesa="$(dirname "$build")/mesa"
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library")
flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20 -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$metal" -I "$frontend" -I "$root/package/PianoA830/adreno830" -I "$root/package/PianoA830/kits/AdrenoPM4"
    -I "$root/package/NativeGopDisplay" -I "$mesa/include" -I "$mesa/src" -I "$mesa/src/freedreno/common"
    -I "$build/src/freedreno/registers/adreno" -I "$root/tooling/metal/turnip-a830/frontend")
xcrun clang++ "${flags[@]}" -fobjc-arc -Wall -Wextra "$here/transfers.mm" -framework Foundation -framework Metal \
    -framework CoreGraphics -o "$out/transfers"
codesign --force --sign - --timestamp=none "$out/transfers"
"$out/transfers" --apple
# The mock connection of test-bundle-host.sh.
xcrun clang++ "${flags[@]}" -dynamiclib -Wl,-headerpad_max_install_names -x objective-c++ -Wno-deprecated-declarations \
    "$frontend/DirectBundleInterposer.cpp" -x c++ "$metal/render/DirectRenderMock.cpp" -x none \
    "$build/src/piano-direct-a830/libpiano_a830_direct_mock.a" "$library" -framework IOKit -framework CoreFoundation \
    -framework IOSurface -framework Metal -o "$out/mock.dylib"
xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$out/mock.dylib"
codesign --force --sign - --timestamp=none "$out/mock.dylib"
# Metal's compiler service is answered in the host.
. "$metal/tests/slim-service/metal-service.sh"
metal_service "$arch" "$out/metal-service.dylib"
host=(CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/" NATIVE_METAL_NO_SHADER_CACHE=1)
env "${host[@]}" DYLD_INSERT_LIBRARIES="$out/mock.dylib:$out/metal-service.dylib" "$out/transfers" "$bundle"
[ "$#" -eq 4 ] || exit 0
xcrun clang++ "${flags[@]}" -fobjc-arc -Wall -Wextra -dynamiclib -undefined dynamic_lookup "$here/metal-device.mm" \
    -framework Foundation -framework Metal -o "$out/device.dylib"
codesign --force --sign - --timestamp=none "$out/device.dylib"
copies=$(node -p 'require(process.argv[1]).cases.map(c => c.id).filter(id => /^(buffer|texture|aspect)\.|oversized|neighbours/.test(id)).join()' \
    "$here/../page/workload.js")
node "$here/../dawn/record.mjs" trace "$out/trace.json" 2 listed "$copies"
env "${host[@]}" DIRECT_BUNDLE="$bundle" DYLD_INSERT_LIBRARIES="$out/mock.dylib:$out/metal-service.dylib:$out/device.dylib" "$4" "$out/trace.json" "$out/answers.json"
node "$here/../dawn/record.mjs" result "$out/trace.json" "$out/answers.json" "$out/dawn.json"
python3 "$here/../compare.py" "$out/dawn.json"
