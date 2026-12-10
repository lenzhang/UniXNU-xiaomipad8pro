#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# usage: test-stitch-dag-host.sh NAM TURNIP HOSTSIM TRANSLATOR NEW_OUTPUT_DIR
# TRANSLATOR is the read-only rebase checkout. The test copies its tracked sources
# and local Cargo.lock before extending engine_stitched with the compiler output.
# Pass - for TRANSLATOR to run the Metal and MPS cases without the Rust tests.
set -euo pipefail

if [ "$#" -ne 5 ]; then
    echo "usage: $0 NAM TURNIP HOSTSIM TRANSLATOR NEW_OUTPUT_DIR" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
nam=$(realpath "$1")
turnip=$(realpath "$2")
hostsim=$(realpath "$3")
mkdir "$5"
out=$(cd "$5" && pwd)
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

if [[ $4 == - ]]; then exit 0; fi
translator=$(cd "$4" && pwd)
mkdir "$out/translator"
export PATH="$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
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
