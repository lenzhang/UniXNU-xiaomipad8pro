#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# usage: test-stitch-dag-host.sh [NAM TURNIP HOSTSIM TRANSLATOR NEW_OUTPUT_DIR]
# Defaults (with 0 args): resolve local hybrid NAM, Turnip ICD, hostsim shim, and
# rebase translator checkout into a temporary output directory.
# TRANSLATOR is the read-only rebase checkout. The test copies its tracked sources
# and local Cargo.lock before extending engine_stitched with the compiler output.
# Pass - for TRANSLATOR to run the Metal and MPS cases without the Rust tests.
set -euo pipefail
unset "${!GIT_@}"

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../../.." && pwd)
user_home=$(python3 -B -c 'import os, pwd; print(pwd.getpwuid(os.getuid()).pw_dir)')
if [ "$#" -eq 0 ]; then
    common_dir=$(git -C "$root" rev-parse --git-common-dir 2>/dev/null || true)
    common_root=
    if [ -n "$common_dir" ]; then
        case "$common_dir" in
            /*) common_root=$(cd "$common_dir/.." 2>/dev/null && pwd || true) ;;
            *) common_root=$(cd "$root/$common_dir/.." 2>/dev/null && pwd || true) ;;
        esac
    fi
    is_stitch_nam() {
        [ -f "$1" ] &&
        [ "$(nm -gU "$1" 2>/dev/null | grep -c ' _native_bridge_metal_open$')" -ge 1 ] &&
        [ "$(strings -a "$1" 2>/dev/null | grep -Fc 'newLibraryWithDAG:functions:error:')" -ge 1 ]
    }
    is_stitch_translator() {
        [ -d "$1" ] &&
        [ -f "$1/Cargo.lock" ] &&
        [ -f "$1/crates/metal2vulkan/src/tests/engine_stitched.rs" ] &&
        [ -f "$1/crates/metal2vulkan-conformance/probes/stitched_function_linked.m" ] &&
        git -C "$1" rev-parse --verify HEAD >/dev/null 2>&1
    }
    nam_input=${STITCH_DAG_NAM:-}
    if [ -n "$nam_input" ]; then
        is_stitch_nam "$nam_input" || { echo "FAIL: STITCH_DAG_NAM lacks bridge DAG stitching: $nam_input" >&2; exit 2; }
    else
        for cand in "$root/out/metal-unified/hybrid/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal" \
                    ${common_root:+"$common_root/out/metal-unified/hybrid/NativeAdrenoMetal6.bundle/Contents/MacOS/NativeAdrenoMetal"} \
                    "$user_home/scratch/nam-ws-frame-overlap-1214/out/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal" \
                    "$user_home/scratch/nam-memoryless-1214/out/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"; do
            if is_stitch_nam "$cand"; then
                nam_input=$cand
                break
            fi
        done
    fi
    turnip_input=${STITCH_DAG_TURNIP:-}
    if [ -n "$turnip_input" ]; then
        [ -f "$turnip_input" ] || { echo "FAIL: STITCH_DAG_TURNIP not found: $turnip_input" >&2; exit 2; }
    else
        for cand in ${nam_input:+"$(dirname "$nam_input")/libvulkan_freedreno.dylib"} \
                    "$root/out/turnip-a830/libvulkan_freedreno.dylib" \
                    ${common_root:+"$common_root/out/turnip-a830/libvulkan_freedreno.dylib"}; do
            if [ -f "$cand" ]; then
                turnip_input=$cand
                break
            fi
        done
    fi
    hostsim_input=${STITCH_DAG_HOSTSIM:-}
    if [ -n "$hostsim_input" ]; then
        [ -f "$hostsim_input" ] || { echo "FAIL: STITCH_DAG_HOSTSIM not found: $hostsim_input" >&2; exit 2; }
    fi
    translator_input=${STITCH_DAG_TRANSLATOR:-}
    if [ -n "$translator_input" ]; then
        [ "$translator_input" = - ] || is_stitch_translator "$translator_input" || {
            echo "FAIL: STITCH_DAG_TRANSLATOR is not a rebase translator checkout: $translator_input" >&2
            exit 2
        }
    else
        for cand in "$user_home/scratch/wt-rebase-translator-1210"; do
            if is_stitch_translator "$cand"; then
                translator_input=$cand
                break
            fi
        done
    fi
    if [ -z "$nam_input" ] || [ -z "$turnip_input" ] || [ -z "$translator_input" ]; then
        echo "SKIP: stitch-dag inputs not found (nam=${nam_input:-missing} turnip=${turnip_input:-missing} translator=${translator_input:-missing})"
        exit 0
    fi
    nam=$(realpath "$nam_input")
    turnip=$(realpath "$turnip_input")
    out=$(mktemp -d "${TMPDIR:-/tmp}/stitch-dag-host.XXXXXX")
    trap 'rm -rf "$out"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    if [ -n "$hostsim_input" ]; then
        hostsim=$(realpath "$hostsim_input")
    else
        # Build the macOS ABI-v3 A830 hostsim shim directly from this worktree's kernel sources.
        hs="$out/hostsim"
        pkg="$root/package/PianoA830"
        a830="$pkg/adreno830"
        smmu="$pkg/kits/ArmSmmu4K"
        pm4="$pkg/kits/AdrenoPM4"
        sim="$a830/tests/hostsim"
        inc="$hs/host-include"
        mkdir -p "$inc/IOKit" "$inc/kern"
        for hdr in IOKit/IOTypes.h IOKit/IOReturn.h IOKit/IOBufferMemoryDescriptor.h IOKit/IOLib.h kern/task.h; do
            printf '#include "XnuMemoryFixture.h"\n' > "$inc/$hdr"
        done
        printf '#include "Adreno830HostClock.h"\n' > "$inc/kern/clock.h"
        hs_objs=()
        for src in ArmSmmu4KContext ArmSmmu4KProgram ArmSmmu4KLive ArmSmmu4KStreams ArmSmmu4KMmio ArmSmmu4K ArmSmmu4KPaged; do
            xcrun clang -target arm64e-apple-macos14.0 -std=c11 -O1 -fPIC -I "$smmu" -c "$smmu/$src.c" -o "$hs/$src.o"
            hs_objs+=("$hs/$src.o")
        done
        xcrun clang -target arm64e-apple-macos14.0 -std=c11 -O1 -fPIC -I "$smmu" -c "$pm4/AdrenoPM4.c" -o "$hs/AdrenoPM4.o"
        hs_objs+=("$hs/AdrenoPM4.o")
        hs_kflags=(-target arm64e-apple-macos14.0 -std=c++23 -O1 -fPIC -DADRENO830_HOST_TEST -DADRENO830_MACOS
            -I "$inc" -I "$a830/tests" -I "$a830" -I "$smmu" -I "$pm4" -I "$a830/platform/sm8750")
        for src in NativeAdrenoMemory NativeAdrenoSmmuMemory NativeAdrenoVm NativeAdrenoRing A830Rings tests/A830HostSched NativeAdrenoSubmit \
                   NativeAdrenoUserClient NativeAdrenoTimer NativeAdrenoSmmuContext NativeAdrenoGpuContext \
                   NativeAdrenoGmuContext NativeAdrenoGmuMemory; do
            xcrun clang++ "${hs_kflags[@]}" -c "$a830/$src.cpp" -o "$hs/${src##*/}.o"
            hs_objs+=("$hs/${src##*/}.o")
        done
        xcrun clang++ "${hs_kflags[@]}" -c "$sim/host_gpu_service.cpp" -o "$hs/host_gpu_service.o"
        hs_objs+=("$hs/host_gpu_service.o")
        python3 -B - "$sim/host_iokit_shim.cpp" "$hs/host_iokit_shim.cpp" <<'PY'
from pathlib import Path
import sys
src, dst = map(Path, sys.argv[1:])
text = src.read_text()
renamed = text.replace('if(!strcmp(name,"IOAcceleratorES"))',
                       'if(!strcmp(name,"IOAcceleratorES") || !strcmp(name,"AGXAccelerator"))')
if renamed == text:
    raise SystemExit("host_iokit_shim.cpp lacks expected IOAcceleratorES match")
dst.write_text(renamed)
PY
        xcrun clang++ -target arm64e-apple-macos14.0 -std=c++17 -O1 -fPIC -I "$sim" -c "$hs/host_iokit_shim.cpp" -o "$hs/host_iokit_shim.o"
        hs_objs+=("$hs/host_iokit_shim.o")
        xcrun clang++ -target arm64e-apple-macos14.0 -dynamiclib -o "$hs/libhostiokit.dylib" \
            "${hs_objs[@]}" -framework IOKit -framework CoreFoundation
        hostsim="$hs/libhostiokit.dylib"
    fi
elif [ "$#" -ne 5 ]; then
    echo "usage: $0 NAM TURNIP HOSTSIM TRANSLATOR NEW_OUTPUT_DIR" >&2
    exit 2
else
    nam=$(realpath "$1")
    turnip=$(realpath "$2")
    hostsim=$(realpath "$3")
    translator_input=$4
    mkdir "$5"
    out=$(cd "$5" && pwd)
fi
mkdir "$out/cache" "$out/tmp"
export TMPDIR="$out/tmp/"

xcrun metal -c "$here/stitch-inputs.metal" -o "$out/stitch-inputs.air"
xcrun metallib "$out/stitch-inputs.air" -o "$out/stitch-inputs.metallib"
cxx=(xcrun clang++ -target arm64e-apple-macos14.0 -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror)
"${cxx[@]}" -dynamiclib -install_name @rpath/libstitch-compiler-trace.dylib -framework Foundation \
    "$here/stitch-compiler-trace.mm" -o "$out/libstitch-compiler-trace.dylib"
"${cxx[@]}" -framework Foundation -framework Metal -framework MetalPerformanceShaders -framework MetalPerformanceShadersGraph \
    -Wl,-rpath,@loader_path -L"$out" -lstitch-compiler-trace \
    "$here/stitch-dag-host.mm" -o "$out/stitch-dag-host"
bridge_environment=(env -u MTL_DEBUG_LAYER -u NATIVE_METAL_INPROC_COMPILER -u NATIVE_METAL_COMPILER_SERVICE
    DYLD_INSERT_LIBRARIES="$out/libstitch-compiler-trace.dylib:$hostsim" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16
    NATIVE_METAL_NO_SHADER_CACHE=1 TU_DARWIN_SERVICE="${TU_DARWIN_SERVICE:-AGXAccelerator}")
bridge_args=("$out/stitch-dag-host" "$nam" "$turnip" "$out/cache" "$out/stitch-inputs.metallib" "$out")
"${bridge_environment[@]}" "${bridge_args[@]}" 2>&1 | tee "$out/bridge.log"
"${bridge_environment[@]}" "${bridge_args[@]}" mps 2>&1 | tee "$out/mps.log"

if [[ $translator_input == - ]]; then exit 0; fi
translator=$(cd "$translator_input" && pwd)
mkdir "$out/translator"
export PATH="$user_home/.cargo/bin:$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export CARGO_HOME=${CARGO_HOME:-$user_home/.cargo}
export RUSTUP_HOME=${RUSTUP_HOME:-$user_home/.rustup}
export CARGO_NET_OFFLINE=true
export CARGO_INCREMENTAL=0
export LLVM_AS=${LLVM_AS:-$(command -v llvm-as)}
git -C "$translator" archive HEAD | tar -xf - -C "$out/translator"
cp "$translator/Cargo.lock" "$out/translator/Cargo.lock"
src="$out/translator/crates"
tests="$src/metal2vulkan/src/tests"
cp "$here/engine_bridge_dag.rs" "$tests/"
printf '\ninclude!("engine_bridge_dag.rs");\n' >> "$tests/engine_stitched.rs"

xcrun clang -fobjc-arc -framework Foundation -framework Metal \
    "$src/metal2vulkan-conformance/probes/stitched_function_linked.m" -o "$out/apple-stitch"
env -u MTL_DEBUG_LAYER "$out/apple-stitch" dump "$out/apple.metallib" | tee "$out/apple.log"
test -s "$out/apple.metallib"

cd "$out/translator"
NAM_DAG_BRIDGE_METALLIB="$out/bridge.metallib" NAM_DAG_APPLE_METALLIB="$out/apple.metallib" CARGO_TARGET_DIR="$out/target" \
    cargo test --locked --offline -p metal2vulkan --lib engine_stitched 2>&1 | tee "$out/engine-stitched.log"
