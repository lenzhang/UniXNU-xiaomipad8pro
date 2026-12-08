#!/bin/bash
set -euo pipefail
p=$(cd "$(dirname "$0")" && pwd -P)
tree="$p/nam2-r4a"
root="$p/part8/lavapipe-p8pushreader"
logs="$p/logs"
replay="$p/part4-repro/replay"
old="$tree/build/part3-lavapipe"
nam="$tree/build/p8pushreader-arm64/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
icd="$tree/build/part3-trace/wrap-arm64.dylib"
injector="$tree/build/part8-toolkit/libgminject.dylib"
mkdir -p "$root"/{tmp,home,apple,software}
export TMPDIR="$root/tmp/" CFFIXED_USER_HOME="$root/home" MESA_SHADER_CACHE_DISABLE=true
export NMB_LVP_TEST_DOMAINS=1 NMB_LOG_STDERR=1
export REAL_ICD="$old/meson/src/gallium/targets/lavapipe/libvulkan_lvp.dylib"
unset NATIVE_METAL_INPROC_COMPILER NATIVE_METAL_COMPILER_SERVICE NATIVE_METAL_NO_SHADER_CACHE
status=0

check() {
    local label=$1
    shift
    if "$@" >"$logs/p8pushreader-lvp-$label.log" 2>&1; then
        printf '%s PASS\n' "$label"
    else
        printf '%s FAIL\n' "$label"
        status=1
    fi
}

icb() {
    local label="$1" binary="$2" cache="$root/icb-$1"
    mkdir -p "$cache"
    NATIVE_METAL_SHARED_CACHE_DIR="$cache" "$binary" "$nam" "$icd" "$cache" || return
    grep -Fqx 'RESULT PASS' "$logs/p8pushreader-lvp-$label.log"
}
# Part 8: the four-command probe rebuilt from its part-6 source with the GPU leg's pixel as the
# compacted execution leaves a strip and a triangle of one part: grouped by topology stream.
check icb-inherited icb icb-inherited "$tree/build/part8/icb-inherited-arm64"
check icb-command-owned icb icb-command-owned "$old/command-owned"
for row in clamped empty out-of-range prefix; do
    check "icb-$row" icb "icb-$row" "$old/edges/$row"
done
# Part 8: the probe's 300,000-command buffer, its inherited records compacted by the GPU and run
# in parts by count through the region's slots; the CPU range and five GPU-written ranges (the
# scene's two commands, one across parts, one from inside a part, one clamped past the commands,
# an empty one) read their pixels back.
check icb-chunks icb icb-chunks "$tree/build/part8/icb-check-arm64"
grep -Fqx 'CPU-written range ICB pixel 255 0 0 255' "$logs/p8pushreader-lvp-icb-chunks.log" || status=1
grep -Fqx 'GPU-written range ICB pixel 0 0 255 255' "$logs/p8pushreader-lvp-icb-chunks.log" || status=1
grep -Fqx 'GPU-written range ICB of mixed topologies pixel 255 0 0 255' "$logs/p8pushreader-lvp-icb-chunks.log" || status=1
big='range ICB of 300000 commands pixel'
for line in "CPU-written $big 255 0 0 255" \
            "GPU-written $big 0 0 255 255" \
            "GPU-written $big 0 255 0 255" \
            "GPU-written $big 255 0 0 255" \
            "GPU-written $big 0 0 0 255"; do
    grep -Fqx "$line" "$logs/p8pushreader-lvp-icb-chunks.log" || status=1
done
# The blue leg twice: the scene's two commands and the range clamped past the commands.
[ "$(grep -Fc "GPU-written $big 0 0 255 255" "$logs/p8pushreader-lvp-icb-chunks.log")" = 2 ] || status=1

gmi() {
    local label=$1
    shift
    local cache="$root/cache-$label" trace="$root/gmi-$label"
    mkdir -p "$cache" "$trace"
    /opt/homebrew/bin/genv DYLD_INSERT_LIBRARIES="$injector" GMI_NAM="$nam" GMI_TURNIP="$icd" \
        GMI_NAM_CACHE="$cache/" NATIVE_METAL_SHARED_CACHE_DIR="$cache" GMI_DIR="$trace" \
        GMI_FRAMES= GMI_STAGING_MB=1 "$@" || return
    awk -v "path=own NAM $nam (Turnip $icd,"         'index($0, path) && /class NativeBridgeMetalDevice$/ {print; found=1} END {exit !found}' "$trace"/gmi-*.log
}

check deferred-apple "$replay/gmreplay-arm64" run "$replay" "$root/apple" source-00183
check deferred-nam gmi deferred "$replay/gmreplay-arm64" run "$replay" "$root/software" source-00183
diff -rq "$root/apple" "$root/software" -x progress.txt -x progress.log > "$logs/p8pushreader-lvp-deferred-diff.log" || status=1

for mode in ffast-math fno-fast-math; do
    check "bfloat-$mode" gmi "$mode" "$p/part5/bfloat-bool" "$p/part5/bfloat-bool-$mode.metallib"
    diff -u <(grep '^bfloat' "$logs/part5-bfloat-bool-$mode-apple.log") \
        <(grep '^bfloat' "$logs/p8pushreader-lvp-bfloat-$mode.log") > "$logs/p8pushreader-lvp-bfloat-$mode-diff.log" || status=1
done
exit "$status"
