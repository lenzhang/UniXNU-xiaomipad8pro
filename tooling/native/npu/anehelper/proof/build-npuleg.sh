#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Assemble the NPU-leg probe folder for the tablet (arm64 macOS): anegraph_ggml_run, the graph library (ggml from the
# pinned llama.cpp revision, see DirectInfer), its CPU backend, its Hexagon backend built as a
# loadable module against this checkout's libcdsprpc port, and that port. Everything lands in OUT_DIR; nothing is
# written into the checkout.
# usage: build-npuleg.sh OUT_DIR LLAMA_CPP_DIR      (absolute paths; LLAMA_CPP_DIR is a tree built with
#        -DGGML_BACKEND_DL=ON -DBUILD_SHARED_LIBS=ON, targets ggml ggml-base ggml-cpu)
# The DSP-side library (libggml-htp-v79.so) is not built here and never enters the repository or a release kit; on
# the tablet it is staged where PianoFastrpc looks (docs/drivers/cdsp.md).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?usage: build-npuleg.sh OUT_DIR LLAMA_CPP_DIR}"
L="${2:?usage: build-npuleg.sh OUT_DIR LLAMA_CPP_DIR}"
F="$here/../../../fastrpc"
SRC="$L/ggml/src/ggml-hexagon"
bin="$L/build/bin"
[ -f "$bin/libggml-cpu.so" ] || { echo "build-npuleg: no built ggml in $bin" >&2; exit 1; }
mkdir -p "$out"
tmp="$(mktemp -d)"; trap 'rm -r "$tmp"' EXIT

cp "$bin/libggml.0.29.0.dylib" "$bin/libggml-base.0.29.0.dylib" "$bin/libggml-cpu.so" "$out/"
ln -sf libggml.0.29.0.dylib "$out/libggml.0.dylib"
ln -sf libggml-base.0.29.0.dylib "$out/libggml-base.0.dylib"

xcrun clang -arch arm64 -std=c11 -Wall -Wextra -Werror -dynamiclib -O2 -I "$F/include" -I "$F/src" -I "$here/../../../../package/PianoFastrpc" \
    -install_name @rpath/libcdsprpc.dylib -o "$out/libcdsprpc.dylib" \
    "$F/src/remote_darwin.c" "$F/src/rpcmem_darwin.c" "$F/src/transport_ioconnect.c" \
    "$F/src/dspqueue_darwin.c" "$F/src/dspqueue_rpc_stub.c" -framework IOKit -framework CoreFoundation
ln -sf libcdsprpc.dylib "$out/libcdsprpc.so"          # the name the backend's driver glue opens

# The backend as a loadable module: the library's loader only takes modules that export ggml_backend_init, which the
# source defines under GGML_BACKEND_DL (a plain build of the same files is skipped without a word).
xcrun clang -arch arm64 -std=c11 -Wall -Wextra -Werror -O2 -I "$F/include" -I "$F/llama-shim/htp_iface" \
    -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$tmp/htp_iface_stub.o"
xcrun clang++ -arch arm64 -std=c++17 -O2 -w -dynamiclib -DGGML_BACKEND_DL -DGGML_BACKEND_SHARED -DGGML_SHARED \
    -I "$L/ggml/include" -I "$L/ggml/src" -I "$SRC" -I "$F/include" -I "$F/llama-shim" -I "$F/llama-shim/htp_iface" \
    "$SRC/ggml-hexagon.cpp" "$SRC/htp-drv.cpp" "$SRC/htp-fusion.cpp" "$SRC/htp-kparams.cpp" "$SRC/htp-opnode.cpp" \
    "$SRC/htp-repack.cpp" "$tmp/htp_iface_stub.o" -L "$bin" -lggml-base -Wl,-rpath,@loader_path \
    -install_name @rpath/libggml-hexagon.so -o "$out/libggml-hexagon.so"
nm -gU "$out/libggml-hexagon.so" | grep -q '_ggml_backend_init$' || { echo "build-npuleg: the module has no loader entry" >&2; exit 1; }

flags=(-arch arm64 -O2 -Wall -Wextra -Werror -DACCELERATE_NEW_LAPACK)
cd "$here"
xcrun clang "${flags[@]}" -I "$L/ggml/include" -o "$out/anegraph_ggml_run" anegraph_ggml_run.c aneggml.c anegraph.c \
    -L "$bin" -lggml -lggml-base -Wl,-rpath,@loader_path -framework Accelerate -framework CoreFoundation
files=(anegraph_ggml_run libggml.0.29.0.dylib libggml-base.0.29.0.dylib libggml-cpu.so libggml-hexagon.so libcdsprpc.dylib)
(cd "$out" && codesign -s - -f "${files[@]}" 2>/dev/null && shasum -a 256 "${files[@]}")
