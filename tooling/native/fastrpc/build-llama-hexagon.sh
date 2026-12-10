#!/bin/bash
# Build ggml-hexagon's host side (llama.cpp @ e1f7593, MIT — see UPSTREAM and LLAMA-HEXAGON.md) on macOS
# arm64 against the libcdsprpc Darwin port. Requires the llama.cpp tree (LLAMA_CPP_DIR, default
# out/fastrpc/llama.cpp) with the CPU base built (libggml-base in build/bin). Build only: the backend dlopens
# libcdsprpc at htpdrv_init() (a symlink sits next to the product); without the tablet everything answers
# the CPU-fallback path.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
F=$D/tooling/native/fastrpc
L=${LLAMA_CPP_DIR:-$D/out/fastrpc/llama.cpp}
SRC=$L/ggml/src/ggml-hexagon
O=$D/out/fastrpc/llama-hexagon
mkdir -p "$O"
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}

echo "== libggml-hexagon.dylib (host side) against $L"
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -O2 \
    -I "$F/include" -I "$F/llama-shim/htp_iface" \
    -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$O/htp_iface_stub.o"
"$CXX_BIN" -std=c++17 -O2 -dynamiclib \
    -I "$L/ggml/include" -I "$L/ggml/src" -I "$SRC" \
    -I "$F/include" -I "$F/llama-shim" -I "$F/llama-shim/htp_iface" \
    "$SRC/ggml-hexagon.cpp" "$SRC/htp-drv.cpp" "$SRC/htp-fusion.cpp" "$SRC/htp-kparams.cpp" \
    "$SRC/htp-opnode.cpp" "$SRC/htp-repack.cpp" "$O/htp_iface_stub.o" \
    -L "$L/build/bin" -lggml-base -Wl,-rpath,@loader_path \
    -install_name @rpath/libggml-hexagon.dylib -o "$O/libggml-hexagon.dylib"

# the dlopen name the driver glue asks for (htp-drv.cpp: "libcdsprpc.so"), and the ggml-base the
# backend links (llama.cpp's install_name is @rpath/libggml-base.0.dylib)
ln -sf libggml-hexagon.dylib "$O/libggml-htp.dylib"
ln -sf ../libcdsprpc.dylib "$O/libcdsprpc.so"
# Dereference the build output so the backend directory can be copied to another host.
cp -L "$L/build/bin/libggml-base.0.dylib" "$O/libggml-base.0.dylib.new"
mv -f "$O/libggml-base.0.dylib.new" "$O/libggml-base.0.dylib"

echo "== the smoke: the backend's dlopen/dlsym surface and the CPU-fallback chain"
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror -O2 -I "$F/include" "$F/tests/llama_hexagon_smoke.cpp" -o "$O/llama_hexagon_smoke"
DYLD_LIBRARY_PATH="$O" "$O/llama_hexagon_smoke" "$O/libggml-htp.dylib"

echo "== the built backend"
otool -L "$O/libggml-hexagon.dylib" | sed -n '1,8p'
nm -gU "$O/libggml-hexagon.dylib" | grep -c "ggml_backend" | xargs echo "exported ggml_backend symbols:"
echo "llama-hexagon build green in $O"
