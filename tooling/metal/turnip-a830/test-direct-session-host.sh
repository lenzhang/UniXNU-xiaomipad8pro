#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
if [ "$#" != 4 ] && [ "$#" != 5 ]; then
  echo "usage: $0 TURNIP-ICD DIRECT-DYLIB MESA-SOURCE OUTPUT-DIR [BUNDLE]" >&2
  exit 2
fi
root=$(cd "$(dirname "$0")/../../.." && pwd)
out=$4
mkdir -p "$out"
out=$(cd "$out" && pwd)
library=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
flags=(-target arm64e-apple-macos14.0 -std=c++20 -O2 -Wall -Wextra
       -Wno-missing-field-initializers -Wno-unused-function)
if [ "${PIANO_HOST_ASAN:-0}" = 1 ]; then
  flags+=(-fsanitize=address -fno-omit-frame-pointer)
fi
includes=(-I"$root/tooling/metal/direct-a830" -I"$root/tooling/metal/turnip-a830/frontend"
          -I"$root/package/PianoA830/adreno830" -I"$3/include")
source="$root/tooling/metal/turnip-a830/tests/direct-session-host.cpp"
link=("$library" "-Wl,-rpath,$(dirname "$library")" -framework IOKit -framework CoreFoundation)
xcrun clang++ "${flags[@]}" "${includes[@]}" -DPIANO_HOST_INTERPOSER -dynamiclib "$source" "${link[@]}" -o "$out/fake-iokit.dylib"
xcrun clang++ "${flags[@]}" "${includes[@]}" -x objective-c++ -fobjc-arc -c "$source" -o "$out/direct-session-host.o"
xcrun clang++ "${flags[@]}" "$out/direct-session-host.o" "${link[@]}" -framework Foundation -framework Metal -o "$out/direct-session-host"
env DYLD_INSERT_LIBRARIES="$out/fake-iokit.dylib" PIANO_METAL_DIRECT_COMPUTE=1 TU_DARWIN_VIRTGPU=0 \
  "$out/direct-session-host" "$1"
if [ "$#" = 5 ]; then
  mkdir -p "$out/cache"
  executable="$5/Contents/MacOS/NativeAdrenoMetal"
  icd="$5/Contents/MacOS/libvulkan_freedreno.dylib"
  fixture="$(dirname "$library")/gb71_compute.metallib"
  for rt in 0 1; do
    env DYLD_INSERT_LIBRARIES="$out/fake-iokit.dylib" PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_RT="$rt" \
      TU_DARWIN_VIRTGPU=0 NMB_DEVICE_BASE_NSOBJECT=1 "$out/direct-session-host" "$icd" "$executable" "$out/cache" "$fixture"
  done
  cycles="$root/tooling/metal/turnip-a830/tests/cycles-function-constants.metal"
  xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -c "$cycles" -o "$out/cycles.air"
  xcrun --sdk macosx metallib "$out/cycles.air" -o "$out/cycles.metallib"
  for direct in 0 1; do
    mkdir -p "$out/cache-cycles-$direct"
    env DYLD_INSERT_LIBRARIES="$out/fake-iokit.dylib" PIANO_METAL_DIRECT_COMPUTE="$direct" PIANO_METAL_DIRECT_RT=0 \
      TU_DARWIN_VIRTGPU=0 TU_DARWIN_SERVICE=PianoHostFakeAdreno NMB_DEVICE_BASE_NSOBJECT=1 \
      "$out/direct-session-host" "$icd" "$executable" "$out/cache-cycles-$direct" "$out/cycles.metallib" --cycles-constants
  done
fi
