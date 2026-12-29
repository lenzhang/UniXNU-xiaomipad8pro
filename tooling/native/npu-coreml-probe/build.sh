#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build npu-coreml-probe for the NPU lane (D1): arm64e against the host's macOS SDK, CoreML + Foundation
# (+ Vision, Core Text, Core Graphics, Core Video and ImageIO for the `vision` mode; Metal and the MPS
# frameworks for the `--mps-device` mode), and the libcdsprpc port's C sources (tooling/native/fastrpc/src)
# compiled in beside the probe, so the calculator round trip needs no dylib at run time. The binary is
# never committed.
# Usage: build.sh [OUTPUT]      (default: npu-coreml-probe beside this script)
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
repo=$(cd -- "$here/../../.." && pwd -P)
fastrpc=$repo/tooling/native/fastrpc
# MPSMatrix / MPSNeuralNetwork are nested inside MetalPerformanceShaders.framework and carry an
# allowable_clients link restriction, so they are never linked directly: the umbrella
# MetalPerformanceShaders re-exports them (reexported-libraries) and exports their classes, so linking
# the umbrella alone satisfies MPSMatrixMultiplication / MPSCNNConvolution. -F points at the nested
# Frameworks dir so the umbrella's #import <MPSMatrix/...> headers resolve.
sdk=$(xcrun --sdk macosx --show-sdk-path)
mps_nested=$sdk/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks
out=${1:-$here/npu-coreml-probe}
mkdir -p "$(dirname "$out")"
exec xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror -fobjc-arc \
    -F "$mps_nested" \
    -I "$fastrpc/include" -I "$fastrpc/src" -I "$repo/package/PianoFastrpc" -I "$repo/tooling/native/piano-fastrpc-hello" \
    "$here/npu-coreml-probe.mm" \
    "$fastrpc/src/remote_darwin.c" "$fastrpc/src/rpcmem_darwin.c" \
    "$fastrpc/src/transport_ioconnect.c" "$fastrpc/src/dspqueue_darwin.c" "$fastrpc/src/dspqueue_rpc_stub.c" \
    -o "$out" \
    -lc++ \
    -framework CoreML -framework Foundation -framework IOKit \
    -framework Vision -framework CoreText -framework CoreGraphics -framework CoreVideo -framework ImageIO \
    -framework Metal -framework MetalPerformanceShaders
