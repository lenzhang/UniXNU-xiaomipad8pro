#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the early proof line for the tablet (arm64 macOS): the synchronous helper that a developer starts by hand
# (piano-aned-helper-proof, options on its command line), the plain graph runner and, with LLAMA_CPP_DIR, the ggml probe.
# None of it is staged or installed; the installed helper is built by ../build-anehelper.sh.
# usage: [LLAMA_CPP_DIR=<built llama.cpp tree>] build-proof.sh OUT_DIR [CONTROL_HEADER_DIR]   (absolute paths)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-proof.sh OUT_DIR [CONTROL_HEADER_DIR]}"
ctl="${2:-$here/../../../../../package/PianoAne}"
[ -f "$ctl/PianoAneControl.h" ] || { echo "build-proof: no PianoAneControl.h in $ctl" >&2; exit 1; }
mkdir -p "$out"
flags=(-arch arm64 -O2 -Wall -Wextra -Werror -DACCELERATE_NEW_LAPACK)
cd "$here"
xcrun clang "${flags[@]}" -I "$ctl" -o "$out/piano-aned-helper-proof" anehelper_proof.c anecore.c anestore.c anegraph.c \
    -framework Accelerate -framework CoreFoundation -framework IOKit
xcrun clang "${flags[@]}" -o "$out/anegraph_run_proof" anegraph.c anegraph_run.c -framework Accelerate -framework CoreFoundation
built=("$out/piano-aned-helper-proof" "$out/anegraph_run_proof")
if [ -n "${LLAMA_CPP_DIR:-}" ] && [ -d "$LLAMA_CPP_DIR/build/bin" ]; then
    xcrun clang "${flags[@]}" -I "$LLAMA_CPP_DIR/ggml/include" -o "$out/anegraph_ggml_run" anegraph_ggml_run.c aneggml.c anegraph.c \
        -L "$LLAMA_CPP_DIR/build/bin" -lggml -lggml-base -Wl,-rpath,@loader_path -framework Accelerate -framework CoreFoundation
    built+=("$out/anegraph_ggml_run")
fi
codesign -s - -f "${built[@]}" 2>/dev/null
shasum -a 256 "${built[@]}" | sed "s|$out/||"
