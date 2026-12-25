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
xcrun clang++ "${flags[@]}" "$out/direct-session-host.o" \
  "$(dirname "$library")/libpiano_a830_direct_mock.a" "${link[@]}" -framework Foundation -framework Metal -o "$out/direct-session-host"
host_env=(env -u PIANO_METAL_DIRECT -u PIANO_METAL_DIRECT_COMPUTE -u PIANO_METAL_DIRECT_RT
          DYLD_INSERT_LIBRARIES="$out/fake-iokit.dylib" TU_DARWIN_VIRTGPU=0
          TU_DARWIN_SERVICE=PianoHostFakeAdreno NMB_DEVICE_BASE_NSOBJECT=1)
host="$out/direct-session-host"
on=(PIANO_METAL_DIRECT_COMPUTE=1)
"${host_env[@]}" "${on[@]}" "$host" "$1"
"${host_env[@]}" "$host" "$1" # shipped default: compute on without any knob
"${host_env[@]}" PIANO_METAL_DIRECT_COMPUTE=0 PIANO_METAL_DIRECT_RT=1 "$host" "$1"
"${host_env[@]}" "${on[@]}" "$host" "$1" --connection-slot
glslangValidator -V "$root/tooling/metal/direct-a830/kernels/vector-add.comp" -o "$out/vector-add.spv"
for lifetime in --retired --timeout --wait-error --submit-reply; do
  "${host_env[@]}" "${on[@]}" "$host" "$1" "$lifetime" "$out/vector-add.spv"
done
for fault in --owned-timeout --owned-wait-error --owned-submit-reply; do
  "${host_env[@]}" "${on[@]}" "$host" "$1" "$fault" "$out/vector-add.spv"
done

run_disabled() {
  local name=$1
  shift
  echo "Direct disabled fixture: $name"
  "${host_env[@]}" "$@" "$host" "$turnip_icd" --direct-disabled
  if [ -n "${bundle_icd:-}" ]; then
    "${host_env[@]}" "$@" "$host" "$bundle_icd" "$executable" "$out/cache" "$fixture" --direct-disabled
  fi
}
turnip_icd=$1
if [ "$#" = 5 ]; then
  mkdir -p "$out/cache"
  executable="$5/Contents/MacOS/NativeAdrenoMetal"
  bundle_icd="$5/Contents/MacOS/libvulkan_freedreno.dylib"
  fixture="$(dirname "$library")/gb71_compute.metallib"
  "${host_env[@]}" PIANO_METAL_DIRECT_COMPUTE=0 PIANO_METAL_DIRECT_RT=0 \
    "$host" "$bundle_icd" "$executable" "$out/cache" "$fixture"
  for rt in 0 1; do
    "${host_env[@]}" "${on[@]}" PIANO_METAL_DIRECT_RT="$rt" "$host" "$bundle_icd" "$executable" "$out/cache" "$fixture"
  done
  cycles="$root/tooling/metal/turnip-a830/tests/cycles-function-constants.metal"
  xcrun --sdk macosx metal -std=metal3.1 -mmacosx-version-min=14.0 -c "$cycles" -o "$out/cycles.air"
  xcrun --sdk macosx metallib "$out/cycles.air" -o "$out/cycles.metallib"
  for direct in 0 1; do
    mkdir -p "$out/cache-cycles-$direct"
    "${host_env[@]}" PIANO_METAL_DIRECT_COMPUTE="$direct" PIANO_METAL_DIRECT_RT=0 \
      "$host" "$bundle_icd" "$executable" "$out/cache-cycles-$direct" "$out/cycles.metallib" --cycles-constants
  done
  generic="$(dirname "$library")/generic_private.metallib"
  if [ -f "$generic" ]; then
    mkdir -p "$out/cache-generic" "$out/cache-shareable"
    "${host_env[@]}" PIANO_METAL_DIRECT_COMPUTE=0 PIANO_METAL_DIRECT_RT=0 \
      "$host" "$bundle_icd" "$executable" "$out/cache-generic" "$generic" --generic-private
    "${host_env[@]}" PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_RT=0 \
      "$host" "$bundle_icd" "$executable" "$out/cache-shareable" "$generic" --shareable-no-copy
  fi
fi
# Direct compute is the shipped default now: a plain run is the enabled case (above). The old
# default-off fixture is the explicit override below.
run_disabled compute-off PIANO_METAL_DIRECT_COMPUTE=0
run_disabled compute-and-rt-off PIANO_METAL_DIRECT_COMPUTE=0 PIANO_METAL_DIRECT_RT=0
run_disabled master-off PIANO_METAL_DIRECT=0 PIANO_METAL_DIRECT_COMPUTE=1 PIANO_METAL_DIRECT_RT=1
