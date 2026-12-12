# libcdsprpc on Darwin (the NPU lane's S4)

The FastRPC userland over the S3 kernel driver **PianoFastrpc**: the Darwin port of qualcomm/fastrpc's
libcdsprpc (BSD-3; `UPSTREAM` carries the licence entry, `LICENSE` the text). Everything the kernel side
replaced is absent by design — no daemons, no dma-buf fds, no PD lifecycle calls: the kernel boots the
unsigned PD from the device's dsp_a partition and serves the shell's file requests.

## Layout

- `include/` — the ported public headers: `remote.h` (the remote API + the scalar packing), `remote64.h`,
  `rpcmem.h`, `AEEStdErr.h`, and ours: `cdsprpc_darwin.h` (the user client's ABI structures + the transport
  seam).
- `src/remote_darwin.c` — open/invoke/close; the open and the close ride the shell's remotectl service
  (well-known handle 0, methods 0/1) with the IDL stubs' wire; an rpcmem pointer in an invoke arg travels
  as a mapped DMA buffer (its handle in the `fd` field), a plain pointer travels inline.
- `src/rpcmem_darwin.c` — `rpcmem_alloc` = the ALLOC selector + `IOConnectMapMemory64` (uncached both
  sides); `rpcmem_to_fd` = the user client's buffer handle; each allocation can be up to 8 MiB.
- `src/transport_ioconnect.c` — the only replaced file (the Linux ioctl wrapper's job): IOKit user client
  calls. Errors: IOReturn → errno; the DSP's retval travels on success (the kernel ABI's contract,
  `package/PianoFastrpc/PianoFastrpcUser.h`).
- `tests/fastrpc_port_host.cpp` — the fake user client (the transport ops backed by malloc) + a fake shell
  answering the wire: the remotectl shapes byte-exact, the calculator round trip, mapped args, the error
  paths.
- `../piano-fastrpc-hello/` — the "hello" CLI: opens the module `calculator` (the shell's mod_table loads
  `libcalculator_skel.so` and its `calculator_skel_invoke`), calls `calculator_add(2, 3)`, expects 5
  (S4-USERLAND.md §2's gate). `hello_module.h` maps a `libX.so` / `libX_skel.so` argument to the module `X`:
  the shell builds `lib<name>_skel.so` from whatever it is given, so `libcalculator.so` would ask for
  `liblibcalculator.so_skel.so` and fail with `AEE_EUNABLETOLOAD` (0x80000406).
  The open sends the module's qaic-stub URI `file:///libcalculator_skel.so?calculator_skel_invoke`
  (`pf_hello_uri`, no `_modver`). With the bare name the add still works, but the close kills the PD and
  answers 0x8000040d: the shell's `mod_table_close` asserts on the URI's NULL file slot around the
  dlclose (pad1 m187/m193; see `hello_module.h`).

## Build

`./build-fastrpc.sh` → `out/fastrpc/`: `libcdsprpc.dylib` (install name `@rpath/libcdsprpc.dylib`),
`piano-fastrpc-hello`, the host test binary. Host-only: on a Mac without the tablet the tests run against
the fake and the CLI answers "driver is absent" (exit 2).

## On the tablet (the RAM image)

1. Put the DSP-side `libcalculator_skel.so` into the kernel's libdir (`piano-fastrpc-libdir=`, default
   `/usr/lib/npu-dsp`), or into `/private/var/piano/npu-dsp`, the directory the driver tries when
   the libdir answers `ENOENT` (`tooling/userland/stage.py` fills it with the shell and the libc++
   pair; `docs/userland.md` section 3). It is fetched at run time from qualcomm/fastrpc's
   `test/linux/` (a Hexagon binary, never committed here).
2. Ship `libcdsprpc.dylib` + `piano-fastrpc-hello` in the image's tooling layer; run with the dylib's
   directory on `DYLD_LIBRARY_PATH` (or install both into a rpath'd location).
3. Boot with `piano-cdsp=1 piano-fastrpc=1` (S2+S3's boot; the PD must be at stage 8/serving first).
4. `piano-fastrpc-hello` — expect `opened calculator as handle N` (N > 20: a dynamic handle),
   `calculator_add(2, 3) = 5`, and `the round trip is green`; read
   `machdep.piano_fastrpc_state`'s serve counters and the kernel's invoke trace lines against it.

## llama.cpp's Hexagon backend

`LLAMA-HEXAGON.md` (this directory) documents the macOS host build of ggml-hexagon against this dylib and
the DSP-side library build (Hexagon SDK in a Linux container on the mini — steps, never the SDK here).
