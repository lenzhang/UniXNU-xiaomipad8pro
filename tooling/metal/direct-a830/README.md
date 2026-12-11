# Direct PianoA830 compute, phase 1

`libpiano_a830_direct.dylib` compiles logical-addressing compute SPIR-V and
submits PM4 over the PianoA830 UserClient ABI. The CLI runs four compute
fixtures through either the mock or the native IOKit transport. The mock
compiles real shaders, decodes the wire submissions, checks GPU addresses and
simulates fence writeback. The native runner also checks the numerical results
against CPU references.

## Build and run on the Mac host

Use an Apple Silicon Mac with Xcode, Ninja, Python, Bison 3 and Flex.
`glslangValidator` builds the GLSL fixtures and is required by `--test`.
The script stages the Mesa commit from [the Metal inputs ledger](../UPSTREAM)
and the PianoA830 headers inside `out/direct-a830/`. Set
`DIRECT_A830_MESA_GIT` to an existing Git directory containing the pinned
commit to use a local source cache. The build enables Mesa's NIR, SPIR-V and
Freedreno compiler targets with the graphics API drivers disabled.

```sh
tooling/metal/direct-a830/build.sh --test
DIRECT_A830_ARCH=arm64 tooling/metal/direct-a830/build.sh --test

bin=out/direct-a830/arm64e/src/piano-direct-a830
"$bin/piano-direct-metal-compute" --mock "$bin"
```

On an authorized PianoA830 system, the corresponding hardware invocation
uses `--native` and the same fixture directory. The prototype's hardware
qualification remains pending.

## Submission and memory

- The IOKit transport uses the `NativeAdrenoGpu` service and the published
  open type. Query and GetDeviceInfo supply the actual client VA window,
  GPU address width, cache policy, object size and chip identity. BoAlloc,
  BoMap and the CPU-map lease back the slab allocator.
- The allocator reuses 256-byte-aligned slices in 64 KiB slabs and retains
  idle dedicated BOs for larger allocations. It releases CPU mappings before
  BoFree and keeps an IOVA reserved until cleanup succeeds. CPU writes must
  finish before dispatch. CPU reads of GPU writes must follow the fence.
- Each ABI Submit entry is an IB1. The primary IB1 calls the engine's
  immutable compute preamble as an IB2, then programs shader and group
  registers, uploads the CS UBO descriptors, marks compute mode and issues
  CP_EXEC_CS. The preamble is built once and called per job because the
  physical ring can switch contexts between jobs.
- The compiler lowers storage-buffer accesses to bounds-checked global
  loads/stores. Each binding has one UBO vec4 containing the low and high IOVA
  words, byte length and a zero reserved word. The application supplies
  4-byte-aligned offsets and lengths.
- Each dependent slab is referenced by a two-dword NOP IB when it lacks a
  primary IB reference. The kernel then pins every command, executable and
  data BO through the ABI fence, including during connection teardown.
  The compute stream flushes UCHE and writes its own completion word. The
  userspace FIFO recycles the slot after the kernel fence and writeback agree.
- The mock admits four jobs. The current ordinary native client admission is
  one job by default and two with the kernel's existing setting. The runner
  uses a four-slot queue and waits for the oldest fence on native backpressure.

## NativeAdrenoMetal handoff

`NBDirectComputeEngine` is the compute-only integration interface. Its
factory checks `PIANO_METAL_DIRECT_COMPUTE=1` in the environment and then
in the boot arguments when the environment key is absent. Integration points
in the existing frontend are:

| Frontend entry point | Direct action |
| --- | --- |
| Device initialization | Call `create_if_enabled()` before creating the legacy device for a compute-only session. |
| `NBDeviceMethods` buffer creation | Wrap `new_buffer(length)` in the frontend's buffer object. Use `contents()` for CPU access. |
| `NBComputePipeline` creation | Pass validated logical compute SPIR-V to `new_pipeline`. Publish the resulting workgroup size and execution width. |
| `NBComputeEncoder` | Record the pipeline, the buffer slices and `dispatch_threadgroups` on the direct encoder. |
| Command buffer commit and completion | Call `commit()` and use `wait()` on its fence. If a later dispatch fails, `last_fence()` covers the previously accepted work. |

The host suite exercises this interface end to end. The installed plugin
still needs to select the route and supply the shader artifact. Phase 1
accepts validated SPIR-V with fixed-size workgroups, set-0 single storage
buffer bindings and shared workgroup memory. The frontend owns MSL/AIR
translation. Texture, sampler, indirect dispatch, storage atomics,
private-memory shaders and mixed graphics/compute command buffers require
additional support. The A830 compiler catalog reports wave64, with the Gen8
register settings following Mesa's chip-specific thread-size rules.
