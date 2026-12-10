# ggml-hexagon's host side on macOS — the build (the NPU lane's S4)

What this is: llama.cpp's Hexagon backend, host side only, built on macOS arm64 against **our**
libcdsprpc port (`out/fastrpc/libcdsprpc.dylib`) instead of the Linux library. Build only — the runtime
path needs the tablet (S4's step 4) and answers CPU fallback whenever the CDSP is absent.

## What was built, and what runs where

- `out/fastrpc/llama-hexagon/libggml-hexagon.dylib` — the backend (ggml-hexagon.cpp + htp-*.cpp +
  htp-drv.cpp, unchanged, MIT), plus our htp_iface stub (`llama-shim/htp_iface/htp_iface_stub.c`). It
  dlopens `libcdsprpc.so` at `htpdrv_init()` (htp-drv.cpp). The build puts the port
  alongside it and exposes the same host backend as `libggml-htp.dylib` for the smoke test.
- `libggml-base.dylib` from the llama.cpp tree (CPU-only configure: Metal OFF, examples/tests/server OFF).
- On this host (no tablet, no driver): `htpdrv_init()` loads our dylib fine, the first `remote_handle64_open`
  answers `AEE_ECONNREFUSED` (the driver is absent), the backend's registration/init fails, llama.cpp
  runs on the CPU. On the tablet: the driver opens, the PD is up (S3 stage 8), and the backend's session
  init proceeds to `dspqueue_create` — which answers `AEE_EUNSUPPORTED` (our kernel has no dspqueue yet),
  so the CPU fallback happens there. That is the honest S4 state; a kernel dspqueue service is the next
  stage's work if the tokens/s measurement wants the HTP.

## The build steps (the commands build-llama-hexagon.sh runs)

1. The llama.cpp tree at the pinned commit, under the ignored build output:
   `git clone --filter=blob:none --no-checkout https://github.com/ggml-org/llama.cpp out/fastrpc/llama.cpp`
   `git -C out/fastrpc/llama.cpp checkout e1f7593c3`   (the Ubuntu packaging's pin; MIT)
2. The CPU base: `cmake -S out/fastrpc/llama.cpp -B out/fastrpc/llama.cpp/build -DCMAKE_BUILD_TYPE=Release
   -DGGML_METAL=OFF -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF -DLLAMA_BUILD_SERVER=OFF
   -DLLAMA_CURL=OFF && cmake --build out/fastrpc/llama.cpp/build --target ggml`
3. The backend: `./build-llama-hexagon.sh` — compiles the host sources + the htp_iface stub with the
   port's headers (`include/`) and the compile shims (`llama-shim/`: domain.h, the SDK header's shapes;
   htp_iface.h, the qaic-style client declarations), links ggml-base, drops `libcdsprpc.so` beside it
   for the dlopen.
4. The script loads `libggml-htp.dylib` and checks the driver function table, remote-open failure, queue fallback,
   and allocation without a driver. For an app-level CPU fallback run, `llama-cli -m <gguf> -p "..."` with `LD_LIBRARY_PATH`-equivalent pointing at the build
   (`DYLD_LIBRARY_PATH=out/fastrpc/llama-hexagon:...`) prints the backend registry without the Hexagon
   device (the CPU fallback, visible in the log) — the "device absent" half of the milestone.

## The DSP-side libraries (steps for the mini — not built here)

The Hexagon SDK v6.7.0.0 is a Linux build tool (~740 MiB, build-only licence — never shipped, never
downloaded in this run; RESEARCH.md §3). On the mini, in a Linux container:

1. Install the SDK (snapdragon-toolchain, the Ubuntu packaging's source) and the QuRT/Hexagon tools;
   `HEXAGON_SDK_ROOT` at the SDK, `HEXAGON_TOOLS_ROOT` at the compiler.
2. Build the HTP skeleton for the board's DSP arch (v75 for SM8750's CDSP) from the same llama.cpp tree:
   `cmake -S ggml/src/ggml-hexagon/htp -B <build> -DCMAKE_TOOLCHAIN_FILE=cmake-toolchain.cmake
   -DHEXAGON_SDK_ROOT=... -DHEXAGON_TOOLS_ROOT=... -DDSP_VERSION=v75` — this runs qaic over
   `htp_iface.idl` (the skeleton that unpacks our hand-written stub's invocations) and cross-compiles
   `libggml-htp-v75.so` (Hexagon ELF, Quartz-compatible). The other arch versions (v73/v79/v81/v85)
   build the same way; v75 is the one this board needs.
3. The QNN/HTP support libraries the backend dlopens come from the SDK's prebuilts (Hexagon ELFs, build
   products of the same SDK).
4. Ship into the kernel's libdir (`piano-fastrpc-libdir=`, default `/usr/lib/npu-dsp`):
   `libggml-htp-v75.so` + the QNN libs; record SHA-256s like firmware/npu/source.json does. The DSP
   fetches them through the reverse file service when the backend opens the session URI
   (`libggml-htp-v75.so?htp_iface_skel_handle_invoke&_modver=1.0` — ggml-hexagon.cpp's open_session).
5. The model (Qwen3-0.6B-Q4_0 GGUF) downloads at run time — not a vendor blob.

The wire caveat to verify on the tablet: the stub's invocations here are hand-written to the qaic
conventions (verified against qualcomm/fastrpc's generated stubs: natural-alignment primIn packing,
primIn counted in the sc's nIn, primROut as pra[0] for rout-only methods); the qaic skeleton on the DSP
is generated from the same IDL. The first on-device session (S4 step 4) is the real check — a marshalling
mismatch names itself in the invoke's retval (the S4 error-path read).

## Not in this run

- The Qwen3 tokens/s measurement (needs the tablet boots; S4-USERLAND.md §Implementation's plan).
- The kernel dspqueue service (the backend's execution path) — a later stage.
- The Hexagon SDK (never downloaded here).
