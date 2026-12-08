#!/bin/bash
set -eu
piano=$(cd "$(dirname "$0")/../.." && pwd -P)
tree="$piano/build/translator-rebase/nam2-r4a"
logs="$piano/build/translator-rebase/logs"
bundle="$tree/build/host-candidate-p8pushreader/NativeAdrenoMetal.bundle"
files="$bundle/Contents/MacOS"
probes="$tree/build/part8-toolkit"
shim="$tree/build/hostsim/libhostiokit.dylib"
export HOSTSIM_GPU=a830 HOSTSIM_VA=16 HOSTSIM_PAGE_SIZE=16384 TU_DARWIN_SERVICE=AGXAccelerator NMB_LOG_STDERR=1
unset NATIVE_METAL_INPROC_COMPILER NATIVE_METAL_COMPILER_SERVICE NATIVE_METAL_NO_SHADER_CACHE
runs=$(mktemp -d "$tree/build/p8pushreader-verified.XXXXXX")
nam="$files/NativeAdrenoMetal"
icd="$files/libvulkan_freedreno.dylib"
printf 'Host run %s\n' "$runs"
failed=0
check() {
    local label="$1"
    shift
    local cache="$runs/$label"
    mkdir -p "$cache"
    if "$@" >"$logs/p8pushreader-exact-$label.log" 2>&1; then
        printf '%s PASS\n' "$label"
    else
        printf '%s FAIL\n' "$label"
        failed=1
    fi
}

check paths python3 -B "$piano/tooling/metal/check-bundle-paths.py" "$bundle" --checkout "$piano" --checkout "$tree"
check icb-stream "$tree/scripts/test-icb-hostsim.sh" "$nam" "$icd" "$probes/icb-check"
check icb-drawstate "$tree/scripts/test-icb-drawstate.sh" "$nam" "$icd" "$probes/icb-check"
check signature codesign --verify --deep --strict --verbose=2 "$bundle"
check gl-worker /usr/bin/env WORKER="$files/nam-gl-compiler" OUT="$runs/gl-worker" bash "$piano/tooling/metal/nam-ssbo-range/host/glcoreir/test-glcoreir-host.sh"

sim() {
    local label="$1" executable="$2"
    shift 2
    local cache="$runs/$label"
    local args=()
    for arg in "$@"; do
        args+=("${arg//@CACHE@/$cache}")
    done
    check "$label" /opt/homebrew/bin/genv "DYLD_INSERT_LIBRARIES=$shim" "NATIVE_METAL_SHARED_CACHE_DIR=$cache" "$executable" "${args[@]}"
}
sim a830 "$probes/bridge-smoke" "$nam" "$icd" @CACHE@
sim icb "$probes/icb-check" "$nam" "$icd" @CACHE@ --submission-only
sim coreimage "$probes/coreimage-check" on descriptor "$nam" "$icd" @CACHE@
sim failed-event "$probes/failed-event-check" "$nam" "$icd" @CACHE@
sim compiler "$probes/oop-compiler-check" "$nam" "$icd" @CACHE@
check compiler-marker grep -Fx 'PASS: MTLLibraryErrorDomain / MTLLibraryErrorCompileFailure' "$logs/p8pushreader-exact-compiler.log"
sim bc "$probes/bc-capability-host" "$nam" "$icd" @CACHE@
sim compiler-stress "$probes/oop-compiler-check" "$nam" "$icd" @CACHE@ --stress
sim compiler-unreachable /opt/homebrew/bin/genv NATIVE_METAL_COMPILER_SERVICE=com.apple.MTLCompilerService.Unreachable "$probes/oop-compiler-check" "$nam" "$icd" @CACHE@ --transport-failure
sim compiler-inproc /opt/homebrew/bin/genv NATIVE_METAL_INPROC_COMPILER=1 "$probes/oop-compiler-check" "$nam" "$icd" @CACHE@
exit "$failed"
