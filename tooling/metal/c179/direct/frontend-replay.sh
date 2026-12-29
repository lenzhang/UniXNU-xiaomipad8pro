#!/bin/bash
# SPDX-License-Identifier: MIT
# Gate row "replay RECORDING on TREE": feeds a front-end recording (FrontendRecord.hpp, PFR1; taken on a tablet with
# the DirectFrontRecord.inc trigger, or synthetic) through TREE's Direct front end and engine over the bundle-host
# harness's fake PianoA830, with synthetic payloads of the recorded sizes, and reports what the front end did:
# command buffers total / failed (with the failure-detail histogram), display holds taken / ended / failed, swaps
# shown / dropped, merged passes and pass-end reasons, GPU submissions, transient peak, credit waits, tile bytes.
#
# usage: frontend-replay.sh RECORDING TREE [--fast] [--keep DIR] [--record-to DIR] [--expect 'NAME OP VALUE' ...]
#   RECORDING  a .pfr file, or synthetic:NAME (recordings/synth_recordings.py: vectorkit-fence-every-encoder,
#              vectorkit-pair, ws-loginwindow)
#   TREE       a source tree built with the producer recipe (its bundle in TREE/out/metal-unified/pure-direct, named
#              after TREE's ABI by plugin-name.py, and TREE/out/direct-a830/arm64e beside its mesa sources);
#              DIRECT_BUNDLE / DIRECT_A830_BUILD override the two paths. The interposer and the mock kernel are
#              compiled from TREE's sources (the fake kernel speaks TREE's ABI); the replay host and the analyzer are
#              this checkout's.
#   --fast     do not pace commits by their recorded time stamps
#   --expect   e.g. 'merged_passes>0', 'gpu_submissions<=60', 'holds_failed==0' (analyze-frontend-replay.py)
#   --record-to DIR  arm TREE's front-end recorder (DirectFrontRecord.inc) for the replay itself: a trigger with a
#              token in the replay process's temporary directory, reported root-owned by the host-only
#              frontend-replay-root-trigger.c interposer; DIR receives the recording the front end makes of the replayed
#              calls (the round-trip check of the recorder)
# Exit 0 only when the replay ran, no command buffer failed and every expectation holds.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
if [ "$#" -lt 2 ]; then
    sed -n '2,20p' "$0" >&2
    exit 2
fi
recording=$1
tree=$(cd "$2" && pwd) || exit 2
shift 2
fast=
keep=
record_to=
expects=()
while [ "$#" -gt 0 ]; do
    case $1 in
        --fast) fast=--fast; shift ;;
        --keep) keep=$2; shift 2 ;;
        --record-to) record_to=$2; shift 2 ;;
        --expect) expects+=(--expect "$2"); shift 2 ;;
        *) echo "unknown argument $1" >&2; exit 2 ;;
    esac
done
bundle=${DIRECT_BUNDLE:-}
if [ -z "$bundle" ]; then
    bundle_name=$(python3 "$here/../../../k27/plugin-name.py" \
        --header "$tree/package/PianoA830/adreno830/NativeAdrenoABI.h" --bundle) || exit 1
    bundle=$tree/out/metal-unified/pure-direct/$bundle_name
fi
build=${DIRECT_A830_BUILD:-$tree/out/direct-a830/arm64e}
[ -f "$bundle/Contents/MacOS/NativeAdrenoMetal" ] || { echo "REPLAY GATE FAIL: no bundle at $bundle"; exit 1; }
[ -f "$build/src/piano-direct-a830/render/DirectRenderTests.metallib" ] ||
    { echo "REPLAY GATE FAIL: no direct-a830 build with the render test metallib at $build"; exit 1; }
out=$(mktemp -d "${TMPDIR:-/tmp}/frontend-replay.XXXXXX") || exit 1
stream_pid=
cleanup() {
    if [ -n "$stream_pid" ]; then kill "$stream_pid" 2>/dev/null; wait "$stream_pid" 2>/dev/null; fi
    if [ -n "$keep" ]; then mkdir -p "$keep" && cp "$out"/*.log "$out"/*.json "$keep"/ 2>/dev/null; fi
    rm -rf "$out"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
case $recording in
    synthetic:*)
        python3 -B "$here/recordings/synth_recordings.py" "$out" "${recording#synthetic:}" >/dev/null || exit 1
        recording="$out/${recording#synthetic:}.pfr" ;;
esac
[ -f "$recording" ] || { echo "REPLAY GATE FAIL: no recording $recording"; exit 1; }
head -1 "$recording" | grep -q '^pfr 1 ' || { echo "REPLAY GATE FAIL: $recording is not a PFR1 recording"; exit 1; }
name=$(basename "$recording")
# The swaps of a tablet's recording, where it leaves no doubt about them; without them the hold counts are n/a.
if python3 -B "$here/recordings/annotate_scanout.py" "$recording" "$out/annotated.pfr"; then recording=$out/annotated.pfr
elif [ "$?" != 3 ]; then echo "REPLAY GATE FAIL: annotate_scanout.py"; exit 1; fi

# The interposer and mock of TREE, built as test-ca-desktop-host.sh builds them.
src=$tree/tooling/metal/c179/direct
direct="$tree/tooling/metal/direct-a830"
source="$(dirname "$build")/mesa"
library="$bundle/Contents/MacOS/libpiano_a830_direct.dylib"
arch=$(xcrun lipo -archs "$library") || exit 1
flags=(-target "$arch-apple-macos14.0" -O2 -std=c++20 -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC
    -I "$direct" -I "$tree/package/PianoA830/adreno830" -I "$tree/package/PianoA830/kits/AdrenoPM4"
    -I "$tree/package/NativeGopDisplay"
    -I "$source/include" -I "$source/src" -I "$source/src/freedreno/common"
    -I "$build/src/freedreno/registers/adreno" -I "$tree/tooling/metal/turnip-a830/frontend")
sanitizer=()
if [ "${PIANO_BUNDLE_SANITIZE:-none}" != none ]; then
    sanitizer=(-fsanitize="$PIANO_BUNDLE_SANITIZE" -fno-omit-frame-pointer)
    flags+=("${sanitizer[@]}")
    export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:halt_on_error=1}
    export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
fi
mkdir -p "$out/home/Library/Preferences" "$out/tmp"
xcrun clang++ "${flags[@]}" -dynamiclib -Wl,-headerpad_max_install_names -x objective-c++ -Wno-deprecated-declarations \
    "$src/DirectBundleInterposer.cpp" -x c++ "$direct/render/DirectRenderMock.cpp" -x none \
    "$build/src/piano-direct-a830/libpiano_a830_direct_mock.a" "$library" -framework IOKit -framework CoreFoundation -framework Foundation -framework Metal -framework IOSurface \
    -o "$out/phase3-iokit.dylib" >"$out/build.log" 2>&1 || { tail -20 "$out/build.log"; echo "REPLAY GATE FAIL: interposer build"; exit 1; }
xcrun install_name_tool -change @loader_path/libpiano_a830_direct.dylib "$library" "$out/phase3-iokit.dylib"
codesign --force --sign - --timestamp=none "$out/phase3-iokit.dylib" 2>/dev/null
# Metal's compiler service is answered in the host.
. "$direct/tests/slim-service/metal-service.sh"
metal_service "$arch" "$out/metal-service.dylib" >>"$out/build.log" 2>&1 || { tail -20 "$out/build.log"; echo "REPLAY GATE FAIL: metal-service build"; exit 1; }
# A process name of its own, so the unified-log read below sees this run only.
host="fr-replay-$$"
xcrun clang++ -target "$arch-apple-macos14.0" -O2 -std=c++20 -fobjc-arc -Wall -Werror ${sanitizer[@]+"${sanitizer[@]}"} \
    -I "$here" "$here/FrontendReplayHost.mm" -framework Foundation -framework Metal -framework IOSurface \
    -o "$out/$host" >>"$out/build.log" 2>&1 || { tail -20 "$out/build.log"; echo "REPLAY GATE FAIL: replay host build"; exit 1; }
codesign --force --sign - --timestamp=none "$out/$host" 2>/dev/null

inserted="$out/phase3-iokit.dylib:$out/metal-service.dylib"
if [ -n "$record_to" ]; then
    mkdir -p "$record_to" "$out/tmp" || exit 1
    record_to=$(cd "$record_to" && pwd)
    program=$(head -1 "$recording" | tr ' ' '\n' | sed -n 's/^program=//p')
    (umask 077 && echo "token=roundtrip seconds=120 max_mb=64" >"$out/tmp/piano-frontend-record.${program:-unknown}")
    xcrun clang -target "$arch-apple-macos14.0" -O2 -Wall -Werror -dynamiclib "$here/frontend-replay-root-trigger.c" \
        -o "$out/root-trigger.dylib" >>"$out/build.log" 2>&1 || { tail -5 "$out/build.log"; echo "REPLAY GATE FAIL: root-trigger build"; exit 1; }
    codesign --force --sign - --timestamp=none "$out/root-trigger.dylib" 2>/dev/null
    inserted="$inserted:$out/root-trigger.dylib"
fi
# The front end's 10 s batch line (transient peak, credit waits) goes to the unified log only.
log stream --style compact --level default \
    --predicate "process == \"$host\" AND subsystem == \"com.unixnu.piano.direct\"" >"$out/unified.log" 2>/dev/null &
stream_pid=$!
sleep 1
env -u PIANO_DIRECT_UCHE_BARRIER -u PIANO_METAL_DIRECT -u PIANO_METAL_DIRECT_COMPUTE -u PIANO_METAL_DIRECT_RENDER \
    -u NMB_DEVICE_BASE_NSOBJECT -u PIANO_METAL_DIRECT_RT -u PIANO_DIRECT_RENDER_MODE \
    -u PIANO_DIRECT_PIPELINE_DISPATCHES -u PIANO_DIRECT_PIPELINE_PASSES -u PIANO_DIRECT_COALESCE_COMMANDS \
    -u PIANO_DIRECT_ISOLATE_KERNELS -u PIANO_DIRECT_COMPUTE_DEPTH -u PIANO_DIRECT_MERGE_PASSES \
    -u PIANO_DIRECT_MAX_DISPATCHES -u PIANO_DIRECT_MAX_ENCODER_DISPATCHES -u PIANO_DIRECT_FENCE_TIMEOUT_MS \
    -u PIANO_DIRECT_TRACE_TRIGGER -u PIANO_DIRECT_TRACE_OUTPUT \
    DYLD_INSERT_LIBRARIES="$inserted" \
    PIANO_PHASE3_HOST_TMP="$out/tmp/" CFFIXED_USER_HOME="$out/home" TMPDIR="$out/tmp/" NATIVE_METAL_NO_SHADER_CACHE=1 \
    TU_DARWIN_VIRTGPU=0 PIANO_METAL_DIRECT_STATS=1 FRONTEND_REPLAY_STATS_TAIL=1 \
    "$out/$host" "$bundle" "$build/src/piano-direct-a830/render/DirectRenderTests.metallib" "$recording" $fast \
    >"$out/replay.log" 2>&1
rc=$?
sleep 2
kill "$stream_pid" 2>/dev/null; wait "$stream_pid" 2>/dev/null; stream_pid=
echo "replay-exit rc=$rc" >>"$out/replay.log"
if [ -n "$record_to" ]; then
    recorded=$(ls "$out/tmp/"piano-frontend-record.*.pfr 2>/dev/null)
    [ -n "$recorded" ] || { echo "REPLAY GATE FAIL: --record-to: the front end wrote no recording"; exit 1; }
    cp $recorded "$record_to/" && echo "recorded: $(cd "$record_to" && ls piano-frontend-record.*.pfr | tr '\n' ' ')"
fi
cat "$out/unified.log" >>"$out/replay.log"
# A crash is a failed run, whatever the counters say.
if [ "$rc" != 0 ]; then
    grep -E '^replay-error|Assertion|abort|ERROR:|SUMMARY:' "$out/replay.log" | grep -v -i -E 'KEY|TOKEN|SECRET|PASSWORD' | head -10
    echo "REPLAY GATE FAIL: replay host exited $rc"
    exit 1
fi
echo "replay $name on $(basename "$tree") ($(head -1 "$recording" | cut -c1-120))"
python3 -B "$here/analyze-frontend-replay.py" "$out/replay.log" --json "$out/counters.json" ${expects[@]+"${expects[@]}"}
