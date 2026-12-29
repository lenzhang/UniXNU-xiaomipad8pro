#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Build the pad kit's binary for the dspqueue gate: piano-fastrpc-dspqueue as arm64e against the host's macOS SDK
# with the libcdsprpc port's C sources compiled in beside it (the way npu-coreml-probe and the D2 matmul CLI are
# built), so the pad needs no dylib. The binary is never committed.
# Usage: build-kit.sh [KITDIR]      (default: kit/ beside this script; writes KITDIR/piano-fastrpc-dspqueue and
#                                    KITDIR/SHA256SUMS)
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
repo=$(cd -- "$here/../../.." && pwd -P)
fastrpc=$repo/tooling/native/fastrpc
kit=${1:-$here/kit}
mkdir -p "$kit"
xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror \
    -I "$fastrpc/include" -I "$fastrpc/src" -I "$fastrpc/llama-shim/htp_iface" \
    -I "$repo/package/PianoFastrpc" -I "$repo/tooling/native/piano-fastrpc-hello" \
    "$here/piano-fastrpc-dspqueue.c" "$fastrpc/llama-shim/htp_iface/htp_iface_stub.c" \
    "$fastrpc/src/remote_darwin.c" "$fastrpc/src/rpcmem_darwin.c" "$fastrpc/src/transport_ioconnect.c" \
    "$fastrpc/src/dspqueue_darwin.c" "$fastrpc/src/dspqueue_rpc_stub.c" \
    -o "$kit/piano-fastrpc-dspqueue" \
    -framework IOKit -framework CoreFoundation
(cd "$kit" && shasum -a 256 piano-fastrpc-dspqueue > SHA256SUMS)
echo "built $kit/piano-fastrpc-dspqueue ($(cut -c1-16 "$kit/SHA256SUMS"))"
