#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Build piano-fastrpc-import for the tablet, with the libcdsprpc port's sources compiled in, so it needs no dylib there. The binary is
# never committed.
# Usage: build-kit.sh [KITDIR]      (default: out/piano-fastrpc-import; writes KITDIR/piano-fastrpc-import)
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
repo=$(cd -- "$here/../../.." && pwd -P)
fastrpc=$repo/tooling/native/fastrpc
kit=${1:-$repo/out/piano-fastrpc-import}
mkdir -p "$kit"
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=15.0 -std=c11 -O2 -Wall -Wextra -Werror \
    -I "$fastrpc/include" -I "$fastrpc/src" -I "$repo/package/PianoFastrpc" \
    "$here/piano-fastrpc-import.c" "$fastrpc/src/import_darwin.c" "$fastrpc/src/remote_darwin.c" \
    "$fastrpc/src/rpcmem_darwin.c" "$fastrpc/src/transport_ioconnect.c" \
    -o "$kit/piano-fastrpc-import" -framework IOKit -framework CoreFoundation
codesign -s - -f "$kit/piano-fastrpc-import" 2>/dev/null
echo "built $kit/piano-fastrpc-import"
