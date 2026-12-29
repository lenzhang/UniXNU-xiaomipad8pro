#!/bin/bash
# SPDX-License-Identifier: MIT
# The WebGPU blit shapes of transfers.mm, first on this Mac's own Metal device (are the expectations Metal's?), then
# through the Direct bundle over the mock kernel connection. No device is reached.
#
#   test-transfers.sh BUNDLE HOST-MOCK-KIT OUTPUT-DIR [REPLAY]
#
# With REPLAY (from ../dawn/build.sh), Dawn also encodes the workload's copy cases for the bundle. The mock executes CP and 2D
# engine copies, not shaders, so these are the cases without one.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
if [ "$#" -ne 3 ] && [ "$#" -ne 4 ]; then
    echo "usage: $0 BUNDLE HOST-MOCK-KIT OUTPUT-DIR [REPLAY]" >&2
    exit 2
fi
bundle=$(cd "$1" && pwd)
kit=$(cd "$2" && pwd)
mkdir -p "$3/home/Library/Preferences" "$3/tmp"
out=$(cd "$3" && pwd)
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library")
flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20 -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$kit")
xcrun clang++ "${flags[@]}" -fobjc-arc -Wall -Wextra "$here/transfers.mm" -framework Foundation -framework Metal \
    -framework CoreGraphics -o "$out/transfers"
codesign --force --sign - --timestamp=none "$out/transfers"
"$out/transfers" --apple
# The optional host kit supplies DirectBundleHost.hpp and both interposers for this bundle.
host=(CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/" NATIVE_METAL_NO_SHADER_CACHE=1)
env "${host[@]}" DYLD_INSERT_LIBRARIES="$kit/mock.dylib:$kit/metal-service.dylib" "$out/transfers" "$bundle"
[ "$#" -eq 4 ] || exit 0
xcrun clang++ "${flags[@]}" -fobjc-arc -Wall -Wextra -dynamiclib -undefined dynamic_lookup "$here/metal-device.mm" \
    -framework Foundation -framework Metal -o "$out/device.dylib"
codesign --force --sign - --timestamp=none "$out/device.dylib"
copies=$(node -p 'require(process.argv[1]).cases.map(c => c.id).filter(id => /^(buffer|texture|aspect)\.|oversized|neighbours/.test(id)).join()' \
    "$here/../page/workload.js")
node "$here/../dawn/record.mjs" trace "$out/trace.json" 2 listed "$copies"
env "${host[@]}" DIRECT_BUNDLE="$bundle" DYLD_INSERT_LIBRARIES="$kit/mock.dylib:$kit/metal-service.dylib:$out/device.dylib" "$4" "$out/trace.json" "$out/answers.json"
node "$here/../dawn/record.mjs" result "$out/trace.json" "$out/answers.json" "$out/dawn.json"
python3 "$here/../compare.py" "$out/dawn.json"
