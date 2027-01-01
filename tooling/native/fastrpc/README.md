# libcdsprpc on Darwin (the NPU lane's S4)

The FastRPC userland over the S3 kernel driver **PianoFastrpc**: the Darwin port of qualcomm/fastrpc's
libcdsprpc (BSD-3; `UPSTREAM` carries the licence entry, `LICENSE` the text). Everything the kernel side
replaced is absent by design — no daemons, no dma-buf fds: the kernel makes this client's DSP process at the
first call that needs one, from the device's own shell file, and serves its file requests.

The library ends that process as the reference does (`remote_handle64_close`, qualcomm/fastrpc 8f59273): the 64-bit
close of the last open handle ends the DSP process instead of closing the module, and everything the process had goes
with it: heap, `fastrpc_mmap` registrations, queues and power votes. `rpcmem` buffers stay. A process that died answers
`AEE_ECONNRESET` (104) until its handles are closed; the next open gets a new one. An open that finds a dead process
with no handle open reports that error once.

## Layout

- `include/` — the 6 ported Qualcomm BSD-3 public headers (`remote.h`, `remote64.h`, `rpcmem.h`, `dspqueue.h`,
  `AEEStdDef.h`, `AEEStdErr.h`), `dspqueue_shared.h`, and ours: `cdsprpc_darwin.h` (the user client's ABI
  structures + the transport seam, sharing `package/PianoFastrpc/PianoFastrpcWire.h`) and `fastrpc_import.h` (public:
  read-only imports of files, `docs/drivers/cdsp.md`).
- `src/remote_darwin.c` — open/invoke/close; the open and the close ride the shell's remotectl service
  (well-known handle 0, methods 0/1) with the IDL stubs' wire; an rpcmem pointer in an invoke arg travels
  as a mapped DMA buffer (its handle in the `fd` field), a plain pointer travels inline. An open or close the
  DSP refuses is logged with the loader's own text (`fastrpc-user: open ... refused by the DSP: 0x..., dlerror
  "..."`), and `pf_remote_dlerror()` keeps that text for the calling thread: the code alone is the same for a missing
  file and for a damaged ELF header.
- `src/rpcmem_darwin.c` uses ALLOC and `IOConnectMapMemory64` for write-combined mappings.
  `rpcmem_to_fd` returns the user client's handle. The kernel wires ordinary pages for each buffer and
  gives them one contiguous DSP address through the SMMU.
- `src/transport_ioconnect.c` — the only replaced file (the Linux ioctl wrapper's job): IOKit user client
  calls. Errors: IOReturn → errno; the DSP's retval travels on success (the kernel ABI's contract,
  `package/PianoFastrpc/PianoFastrpcUser.h`).
- `src/import_darwin.c` — `fastrpc_import.h` over the user client's selectors 12 to 14.
- `tests/fastrpc_port_host.cpp` — the fake user client (the transport ops backed by host mappings) + a fake shell
  answering the wire: the remotectl shapes byte-exact, the calculator round trip, mapped args, the error
  paths.
- `tests/rpcmem_free_host.c` — `rpcmem_free` over the real transport and a kernel that refuses: with
  `PIANO_FASTRPC_TRACE=1` a failed unmap or free is one line on stderr.
- `tests/calculator_skel.c` (+ `calculator_skel.h`, `calculator_skel.ld`) — the DSP-side calculator skel,
  built for Hexagon v75 by `build-calculator-skel.sh` and for the host into the tests, whose fake shell
  calls the same entry points the CDSP shell does.
- `../piano-fastrpc-hello/` — the "hello" CLI: opens the module `calculator` (the shell's mod_table loads
  `libcalculator_skel.so` and its `calculator_skel_handle_invoke`), calls `calculator_add(2, 3)`, expects 5
  (S4-USERLAND.md §2's gate). `hello_module.h` maps a `libX.so` / `libX_skel.so` argument to the module `X`:
  the shell builds `lib<name>_skel.so` from whatever it is given, so `libcalculator.so` would ask for
  `liblibcalculator.so_skel.so` and fail with `AEE_EUNABLETOLOAD` (0x80000406).
  The open sends the module's qaic-stub URI
  `file:///libcalculator_skel.so?calculator_skel_handle_invoke&_modver=1.0` (`pf_hello_uri`), and the add
  is method 2. Both parts of the URI are required by `fastrpc_shell_unsigned_3`:
  - with the bare name the add still works, but the close kills the PD and answers 0x8000040d: the shell's
    `mod_table_close` asserts on the URI's NULL file slot around the dlclose (pad1 m187/m193);
  - a `file://` URI without `_modver=1.0` is refused by `parse_uri` with 0x80000404
    (`AEE_EVERSIONNOTSUPPORT`) before anything loads (pad1 m194);
  - with `_modver=1.0` the symbol is a `handle_invoke(uint64_t h, uint32_t sc, remote_arg *pra)`: the shell
    calls method 0 (sc 0x00020001) to open the skel's 64-bit handle and method 1 (sc 0x01000010) to close
    it, so the module's own methods start at 2. See `hello_module.h` for the addresses.

- `../piano-fastrpc-dspqueue/` — the queue probe. `--rpcmem BYTES` runs only its buffer leg and `--queue-only [--hold S]`
  only its queue leg; neither opens a DSP library file.

- `../piano-fastrpc-import/` — measures a read-only import and its windows on the tablet (`build-kit.sh`).

## Build

`./build-fastrpc.sh` → `out/fastrpc/`: `libcdsprpc.dylib` (install name `@rpath/libcdsprpc.dylib`),
`piano-fastrpc-hello`, the host test binary. Host-only: on a Mac without the tablet the tests run against
the fake and the CLI answers "driver is absent" (exit 2).

## On the tablet (the RAM image)

1. Put the DSP-side `libcalculator_skel.so` into the kernel's libdir (`piano-fastrpc-libdir=`, default
   `/usr/lib/npu-dsp`), or into `/private/var/piano/npu-dsp`, the directory the driver tries when
   the libdir answers `ENOENT` (`tooling/userland/stage.py` fills it with the shell and the libc++
   pair; `docs/userland.md` section 3). Build it from `tests/calculator_skel.c` with
   `HEXAGON_CLANG=<llvm clang> HEXAGON_LD=<ld.lld> ./build-calculator-skel.sh` (a Hexagon binary, never
   committed here). It exports `calculator_skel_handle_invoke` (the URI open) and
   `calculator_skel_invoke` (a bare-name open).
2. Ship `libcdsprpc.dylib` + `piano-fastrpc-hello` in the image's tooling layer; run with the dylib's
   directory on `DYLD_LIBRARY_PATH` (or install both into a rpath'd location).
3. Boot with `piano-cdsp=1 piano-fastrpc=1` (S2+S3's boot; the driver must be at stage 8/serving first).
4. `piano-fastrpc-hello` — expect `opened calculator as handle N` (N > 20: a dynamic handle),
   `calculator_add(2, 3) = 5`, and `the round trip is green`; read
   `machdep.piano_fastrpc_state`'s serve counters and the kernel's invoke trace lines against it.

## Public userland contract (`DirectInfer` & unmodified `llama.cpp` Hexagon backend)

`configs/userland.toml` (`unit = "piano-fastrpc-tools"`) stages:
- `/usr/local/lib/libcdsprpc.dylib` and the symlink `/usr/local/lib/libcdsprpc.so -> libcdsprpc.dylib`
  (so unmodified `llama.cpp` `dlopen("libcdsprpc.so", ...)` resolves it via dyld's default fallback search path);
- `/usr/local/include/piano-fastrpc/{remote.h,remote64.h,rpcmem.h,dspqueue.h,AEEStdDef.h,AEEStdErr.h,fastrpc_import.h}`;
- `/usr/local/lib/piano-dsp` (`root:admin`, `0775`), searched by `PianoFastrpc` after `dsp_a`/`dsp_b`
  (`DspVolume`), `piano-fastrpc-libdir`, and `/private/var/piano/npu-dsp` so application DSP skeletons
  (such as `DirectInfer`'s `libggml-htp-v79.so`) can be installed without root or SIP changes.

The `llama.cpp` Hexagon host backend build and inference tooling live in the standalone
[DirectInfer](https://github.com/lenzhang/DirectInfer) repository.
