#!/bin/bash
# Build the neural-engine helper (piano-aned-helper) and its test tools for the tablet (arm64 macOS).
# usage: [LLAMA_CPP_DIR=<built llama.cpp tree>] build-anehelper.sh OUT_DIR [CONTROL_HEADER_DIR]   (absolute paths)
#   CONTROL_HEADER_DIR holds PianoAneControl.h (default: package/PianoAne of this checkout).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-anehelper.sh OUT_DIR [CONTROL_HEADER_DIR]}"
ctl="${2:-$here/../../../../package/PianoAne}"
[ -f "$ctl/PianoAneControl.h" ] || { echo "build-anehelper: no PianoAneControl.h in $ctl" >&2; exit 1; }
mkdir -p "$out"
flags=(-arch arm64 -O2 -Wall -Wextra -Werror -DACCELERATE_NEW_LAPACK)
cd "$here"
xcrun clang "${flags[@]}" -I "$ctl" -o "$out/piano-aned-helper" anehelper_main.c -framework CoreFoundation -framework IOKit
xcrun clang "${flags[@]}" -I "$ctl" -o "$out/piano-aned-helper-proof" anehelper_proof.c anecore.c anestore.c anegraph.c \
    -framework Accelerate -framework CoreFoundation -framework IOKit
xcrun clang "${flags[@]}" -o "$out/anegraph_run" anegraph.c anegraph_run.c -framework Accelerate -framework CoreFoundation
xcrun clang -arch arm64 -fobjc-arc -O1 -Wall -o "$out/ane_client_probe" tests/ane_client_probe.m -framework Foundation -framework IOSurface
built=("$out/piano-aned-helper" "$out/piano-aned-helper-proof" "$out/anegraph_run" "$out/ane_client_probe")
# The NPU-leg probe: the same graphs through the graph library (llama.cpp's ggml) and its backends. Built only when
# LLAMA_CPP_DIR names a built tree of the pinned revision (see tooling/native/fastrpc/LLAMA-HEXAGON.md); it finds the
# library next to itself (copy libggml*.dylib and the backend modules into the same folder on the tablet).
if [ -n "${LLAMA_CPP_DIR:-}" ] && [ -d "$LLAMA_CPP_DIR/build/bin" ]; then
    xcrun clang "${flags[@]}" -I "$LLAMA_CPP_DIR/ggml/include" -o "$out/anegraph_ggml_run" anegraph_ggml_run.c aneggml.c anegraph.c \
        -L "$LLAMA_CPP_DIR/build/bin" -lggml -lggml-base -Wl,-rpath,@loader_path -framework Accelerate -framework CoreFoundation
    built+=("$out/anegraph_ggml_run")
fi
codesign -s - -f "${built[@]}" 2>/dev/null
shasum -a 256 "${built[@]}" | sed "s|$out/||"
