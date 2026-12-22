#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run locally on the qualification device. The ws mode observes an already installed kit.
set -euo pipefail

fail() { echo "FAIL: $*" >&2; exit 1; }
sha() { shasum -a 256 "$1" | awk '{print $1}'; }

if [[ $# != 3 && $# != 4 ]]; then
    echo 'usage: bash qualify-a830.sh oop CANDIDATE LOG_DIR' >&2
    echo '       bash qualify-a830.sh ws  CANDIDATE LOG_DIR INSTALLED_NAM' >&2
    exit 2
fi
mode=$1
kit=$(cd "$2" && pwd -P)
mkdir -p "$3"
out=$(cd "$3" && pwd -P)
(cd "$kit" && shasum -a 256 -c SHA256SUMS) > "$out/candidate-check.txt"

gpu_layout() {
    ioreg -r -n NativeAdrenoGpu -l | awk '/"NativeAdrenoClient(VaEndMiB|InputBits)" = /' > "$out/gpu-va.txt"
    # The SMMU's whole 48-bit input: 26213 places, the last window ends at 262142 GiB.
    grep -Eq '"NativeAdrenoClientVaEndMiB" = 268433408$' "$out/gpu-va.txt" &&
        grep -Eq '"NativeAdrenoClientInputBits" = 48$' "$out/gpu-va.txt" || fail '256 TiB client aperture readback'
}

boot_log() {
    local started=$1
    log show --start "$started" --style compact --info --debug \
        --predicate 'process == "WindowServer" OR (process BEGINSWITH "kernel" AND eventMessage CONTAINS "PianoA830")' \
        > "$out/windowserver-a830.log"
    if grep -Ei 'PianoA830.*(gpu fault cb0|GPU RECOVER|GPU recovery event)|DeviceLost|surface import refused: no-copy buffer|WSCompositeDestinationCreateWithMetalTexture' \
        "$out/windowserver-a830.log" > "$out/faults.txt"; then
        fail "GPU recovery or compositor fault in $out/faults.txt"
    fi
}

case $mode in
oop)
    [[ $# == 3 ]] || fail 'oop takes a candidate and a log directory'
    gpu_layout
    mkdir -p "$out/cache" "$out/gmi" "$out/tmp"
    export TU_DARWIN_SERVICE=AGXAccelerator TMPDIR="$out/tmp/"
    "$kit/purgeability-probe" "$kit/NativeAdrenoMetal" "$kit/libvulkan_freedreno.dylib" "$out/cache" \
        > "$out/purgeability-probe.txt" 2>&1
    grep -q '^PASS:' "$out/purgeability-probe.txt" || fail 'Metal state and readback probe'

    pid=
    : > "$out/injection.txt"
    trap 'if [[ -n $pid ]]; then kill -TERM "$pid" 2>/dev/null || true; fi' EXIT
    climb() {
        local name=$1
        shift
        env "$@" "$kit/piano-gpubench" --alloc-climb 1 11 --step-delay 2 \
            > "$out/$name.txt" 2>&1 &
        pid=$!
        local rc=0 ready=0
        for ((sample=0; sample<120; sample++)); do
            if [[ $name == candidate && ! -s $out/injection.txt ]]; then
                # Retry while dyld and libgminject are still opening the candidate.
                vmmap -w "$pid" > "$out/candidate-vmmap.txt" 2>&1 || true
                grep -F "$kit/NativeAdrenoMetal" "$out/candidate-vmmap.txt" > "$out/injection.txt" || true
            fi
            if grep -q '^GPUBENCH_ALLOC_TOP ' "$out/$name.txt"; then ready=1; break; fi
            kill -0 "$pid" 2>/dev/null || break
            sleep 2
        done
        kill -TERM "$pid" 2>/dev/null || true
        wait "$pid" || rc=$?
        pid=
        [[ $ready == 1 && ( $rc == 0 || $rc == 4 ) ]] || fail "$name did not reach a clean ceiling"
        grep -q '^GPUBENCH_ALLOC_RELEASE ' "$out/$name.txt" || fail "$name did not release its buffers"
        if grep -Ei 'DeviceLost|touch=(error|hang)' "$out/$name.txt"; then fail "$name GPU error"; fi
        ceiling=$(awk '/^GPUBENCH_ALLOC_TOP / {sub("held_bytes=", "", $2); print $2; exit}' "$out/$name.txt")
        [[ $ceiling =~ ^[0-9]+$ ]] || fail "$name ceiling was not reported in bytes"
    }
    climb control -u DYLD_INSERT_LIBRARIES
    control=$ceiling
    climb candidate "DYLD_INSERT_LIBRARIES=$kit/libgminject.dylib" "GMI_NAM=$kit/NativeAdrenoMetal" \
        "GMI_TURNIP=$kit/libvulkan_freedreno.dylib" "GMI_DIR=$out/gmi" "GMI_NAM_CACHE=$out/cache/" GMI_STAGING_MB=4
    injected=$ceiling
    [[ -s $out/injection.txt ]] || fail 'candidate absent from the benchmark process map'
    ((control >= 9 * 1024**3 && injected >= 9 * 1024**3 && injected + 1024**3 >= control)) ||
        fail "unexpected 512 GiB kit climb ceiling (control $control, candidate $injected)"
    printf 'PASS: out-of-process A830 probe and allocation climb, control=%s candidate=%s bytes\n' "$control" "$injected"
    ;;
ws)
    [[ $# == 4 ]] || fail 'ws needs the path of the installed NAM executable'
    installed=$(cd "$(dirname "$4")" && pwd -P)/$(basename "$4")
    [[ $(sha "$installed") == "$(sha "$kit/NativeAdrenoMetal")" ]] || fail 'installed NAM SHA-256'
    codesign --verify --strict "$installed"
    gpu_layout
    started=$(sysctl -n kern.boottime | awk -F '[=,]' '{gsub(/ /, "", $2); print $2}')
    started=$(date -r "$started" '+%Y-%m-%d %H:%M:%S')
    ws=$(pgrep -x WindowServer)
    console=$(stat -f '%Su' /dev/console)
    [[ $console != root && $console != loginwindow && -n $console ]] || fail 'no logged-in desktop user'
    finder=$(pgrep -u "$console" -x Finder)
    vmmap -w "$ws" > "$out/windowserver-vmmap.txt"
    grep -F "$installed" "$out/windowserver-vmmap.txt" > "$out/windowserver-nam.txt" || fail 'candidate absent from WindowServer'
    echo 'Exercise display composites during the next two minutes by moving or resizing windows and opening Mission Control.'
    for ((sample=0; sample<60; sample++)); do
        [[ $(pgrep -x WindowServer) == "$ws" && $(pgrep -u "$console" -x Finder) == "$finder" &&
           $(stat -f '%Su' /dev/console) == "$console" ]] || fail 'desktop gate regressed'
        printf '%s ws=%s finder=%s user=%s\n' "$(date '+%H:%M:%S')" "$ws" "$finder" "$console"
        sleep 2
    done > "$out/desktop-liveness.txt"
    boot_log "$started"
    printf 'PASS: WindowServer %s and Finder %s stayed live with the candidate mapped\n' "$ws" "$finder"
    ;;
*) fail 'expected oop or ws' ;;
esac
