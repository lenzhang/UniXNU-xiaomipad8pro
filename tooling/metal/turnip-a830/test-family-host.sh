#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Check that ANGLE, app, system, GLD and ML images see the same device.
# Usage: test-family-host.sh BUNDLE SHIM [METALLIB]
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}; METALLIB=${3:-}
OUT=${OUT:-/tmp/family-host-$$}
OUT=$(python3 -c 'import os,sys;print(os.path.realpath(sys.argv[1]))' "$OUT")
mkdir -p "$OUT/as-angle" "$OUT/as-other" "$OUT/cache" "$OUT/as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS" \
  "$OUT/as-mps/MetalPerformanceShaders.framework/Versions/A"
mkdir -p "$OUT/sysroot/System/Library/Frameworks/FamilySystem.framework" \
  "$OUT/sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A"
S=$D/tooling/metal/turnip-a830
CC=(xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -O1)
"${CC[@]}" -std=c++17 -x objective-c++ "$S/family_host.mm" -o "$OUT/family_host" -framework Foundation -framework Metal
for n in as-angle/libGLESv2.dylib as-other/libFamilyOther.dylib as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer \
         sysroot/System/Library/Frameworks/FamilySystem.framework/FamilySystem \
         as-mps/MetalPerformanceShaders.framework/Versions/A/MPSCore \
         sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/MPSCore; do
  xcrun clang -target arm64e-apple-macos14.0 -fobjc-arc -O1 -dynamiclib -x objective-c "$S/family_asker.m" -o "$OUT/$n" -framework Metal
done
M=$BUNDLE/Contents/MacOS
EXTRA=()   # NAME=VALUE... for the next run or runexe only (frontend 0016's switches)
run() {   # run LABEL ARGS...: family_host over the hostsim, its output in OUT/LABEL.txt, the plugin's NBLOG lines in OUT/LABEL.err
  local label=$1 status=0; shift
  env ${EXTRA[@]+"${EXTRA[@]}"} DYLD_INSERT_LIBRARIES=$SHIM HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
    "$OUT/family_host" "$@" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" ${METALLIB:+"$METALLIB"} \
    > "$OUT/$label.txt" 2> "$OUT/$label.err" || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
  EXTRA=()
}
fail=0
# Retain the former opt-out and system-path cases to catch stale caller filters.
run as-angle --as "$OUT/as-angle/libGLESv2.dylib" --expect-mac2 --self-mac2
run as-other --as "$OUT/as-other/libFamilyOther.dylib" --expect-mac2 --self-mac2
EXTRA=(NMB_APP_MAC2=0); run as-off --as "$OUT/as-other/libFamilyOther.dylib" --expect-mac2 --self-mac2
EXTRA=("NMB_SYSTEM_IMAGE_ROOT=$OUT/sysroot")
run as-system --as "$OUT/sysroot/System/Library/Frameworks/FamilySystem.framework/FamilySystem" --expect-mac2 --self-mac2
run as-gld --as "$OUT/as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer" --expect-mac2 --self-mac2
run as-mps --as "$OUT/as-mps/MetalPerformanceShaders.framework/Versions/A/MPSCore" --expect-mac2 --self-mac2
EXTRA=("NMB_SYSTEM_IMAGE_ROOT=$OUT/sysroot")
run as-mps-system --as "$OUT/sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/MPSCore" --expect-mac2 --self-mac2
mkdir -p "$OUT/exe/as-angle" "$OUT/exe/WebGPU.framework"
cp "$OUT/family_host" "$OUT/exe/as-angle/libGLESv2.dylib"; cp "$OUT/family_host" "$OUT/exe/WebGPU.framework/WebGPU"
runexe() {   # runexe LABEL EXE ARGS...
  local label=$1 exe=$2 status=0; shift 2
  env ${EXTRA[@]+"${EXTRA[@]}"} DYLD_INSERT_LIBRARIES=$SHIM HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
    "$exe" "$@" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" > "$OUT/$label.txt" 2> "$OUT/$label.err" \
    || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
  EXTRA=()
}
runexe exe-angle "$OUT/exe/as-angle/libGLESv2.dylib" --expect-mac2
runexe exe-webgpu "$OUT/exe/WebGPU.framework/WebGPU"
runexe exe-self "$OUT/family_host" --expect-mac2
EXTRA=(NMB_APP_MAC2=0); runexe exe-self-off "$OUT/family_host" --expect-mac2
want() {   # want FILE LINE: the exact line is in FILE
  if grep -qxF "$2" "$1"; then echo "PASS $(basename "$1" .txt): $2"; else echo "FAIL $(basename "$1" .txt): no '$2'"; fail=1; fi
}
for f in as-angle as-other as-off as-system as-gld as-mps as-mps-system exe-angle exe-webgpu exe-self exe-self-off; do
  want "$OUT/$f.txt" 'RESULT PASS'
  for fam in Apple1 Apple2 Apple3 Apple4 Apple5 Apple6 Apple7 Common1 Common2 Common3 Mac1 Mac2 Metal3; do
    want "$OUT/$f.txt" "family $fam = 1"
    if [[ $f == as-* ]]; then want "$OUT/$f.txt" "self family $fam = 1"; fi
  done
  for fam in Apple8 Apple9 Apple10 Metal4; do
    want "$OUT/$f.txt" "family $fam = 0"
    if [[ $f == as-* ]]; then want "$OUT/$f.txt" "self family $fam = 0"; fi
  done
  want "$OUT/$f.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 1) = PASS'
  want "$OUT/$f.txt" 'gate angle-metal-renderer-available (default device in Mac2) = PASS'
  want "$OUT/$f.txt" 'gate angle-require-gpu-family2 (Apple1 or Mac2) = PASS'
  want "$OUT/$f.txt" 'gate gld-unknown-gpu (Apple7 or Apple5) = PASS'
  want "$OUT/$f.txt" 'angle es version = 3.0 (WebGL2)'
  want "$OUT/$f.txt" 'dawn limits row = Mac2'
  want "$OUT/$f.txt" 'gate sampler-aniso64-clamped = PASS'
  want "$OUT/$f.txt" 'supportsShaderBarycentricCoordinates = 1'
  want "$OUT/$f.txt" 'barycentricCoordsSupported = 1'
done
# UniXNU-piano (0022): the six SPI device properties MPS/MPSGraph/CoreML read, answered since 0013 - the exact selectors of macOS
# 27.3's Metal.framework, the method-table types its readers use, this device's truthful values. Printed by every run, wanted once.
want "$OUT/as-other.txt" 'spi gpuCoreCount = answered type Q value 8'
want "$OUT/as-other.txt" 'spi maxVertexAmplificationCount = answered type Q value 8'
want "$OUT/as-other.txt" 'spi maxComputeThreadgroupMemory = answered type Q value 65536'
want "$OUT/as-other.txt" 'spi isLargeMRTSupported = answered type B value 1'
want "$OUT/as-other.txt" 'spi supportsComputeCompressedTextureWrite = answered type B value 0'
want "$OUT/as-other.txt" 'spi supportsConditionalLoadStore = answered type B value 0'
# 0016's known-positive for the barycentric answer: the Apple7 rows the answer is read from hold a row this device refuses and no
# barycentric row.
if grep -q '^blocker 1007: Tile shaders' "$OUT/as-other.txt" && ! grep -q '^blocker 1007: Barycentric' "$OUT/as-other.txt"; then
  echo "PASS as-other: the Apple7 rows refuse tile shaders and not barycentric coordinates"
else echo "FAIL as-other: the Apple7 rows are not as 0016 reads them"; fail=1; fi
[ -n "$METALLIB" ] && want "$OUT/as-angle.txt" 'gate angle-internal-shaders = PASS'
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
