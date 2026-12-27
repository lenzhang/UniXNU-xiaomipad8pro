#!/bin/bash
# SPDX-License-Identifier: MIT
# Metal command queues against PianoA830's submission queues, on the host:
#   test-direct-commands-queues.sh BUNDLE DIRECT-A830-BUILD OUTPUT-DIR [CASE ...]
# BUNDLE and DIRECT-A830-BUILD as for test-bundle-host.sh.
set -euo pipefail
[ "$#" -ge 3 ] || { sed -n '3,5p' "$0" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
bundle=$(cd "$1" && pwd)
build=$(cd "$2" && pwd)
mkdir -p "$3/tmp" "$3/home/Library/Preferences"
out=$(cd "$3" && pwd)
shift 3
direct="$root/tooling/metal/direct-a830"
source="$(dirname "$build")/mesa"
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library")
flags=(-target "$arch-apple-macos14.0" -O1 -std=c++20 -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$here" -I "$direct" -I "$root/package/PianoA830/adreno830" -I "$root/package/PianoA830/kits/AdrenoPM4"
    -I "$root/package/NativeGopDisplay"
    -I "$source/include" -I "$source/src" -I "$source/src/freedreno/common"
    -I "$build/src/freedreno/registers/adreno" -I "$root/tooling/metal/turnip-a830/frontend"
    -Wno-deprecated-declarations '-Wno-#pragma-messages' -Wl,-headerpad_max_install_names)
xcrun clang++ "${flags[@]}" -dynamiclib -x objective-c++ "$here/DirectCommandsQueueKernel.cpp" \
    -x c++ "$direct/render/DirectRenderMock.cpp" -x none \
    "$build/src/piano-direct-a830/libpiano_a830_direct_mock.a" "$library" \
    -framework IOKit -framework CoreFoundation -framework IOSurface -framework Metal -o "$out/queue-kernel.dylib" &
kernel=$!
xcrun clang++ "${flags[@]}" -fobjc-arc "$here/DirectCommandsQueueTests.mm" -framework Foundation -framework Metal \
    -o "$out/direct-commands-queue-tests"
wait "$kernel"
xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$out/queue-kernel.dylib"
codesign --force --sign - --timestamp=none "$out/queue-kernel.dylib" "$out/direct-commands-queue-tests" 2>/dev/null
xcrun -sdk macosx metal -c "$here/DirectCommandsQueueTests.metal" -o "$out/kernel.air"
xcrun -sdk macosx metallib "$out/kernel.air" -o "$out/kernel.metallib"
if [ "$#" -eq 0 ]; then
    while IFS= read -r name; do set -- "$@" "$name"; done < <("$out/direct-commands-queue-tests" --list)
fi
passed=0 failed=0
for name; do
    status=0
    result=$(env DYLD_INSERT_LIBRARIES="$out/queue-kernel.dylib" PIANO_PHASE3_HOST_TMP="$out/tmp/" \
        CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/" NATIVE_METAL_NO_SHADER_CACHE=1 TU_DARWIN_VIRTGPU=0 \
        "$out/direct-commands-queue-tests" "$bundle" "$out/kernel.metallib" "$name" 2>"$out/$name.err") || status=$?
    if [ "$status" -eq 0 ]; then
        passed=$((passed + 1))
        echo "$result"
    else
        failed=$((failed + 1))
        echo "${result:-FAIL $name: ended with $status (see $out/$name.err)}"
    fi
done
echo "Direct command queues: $passed passed, $failed failed"
[ "$failed" -eq 0 ]
