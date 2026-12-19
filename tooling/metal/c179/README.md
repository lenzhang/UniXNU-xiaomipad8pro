# c17.8 and c17.9 NativeAdrenoMetal

The installed c17.8 bridge uses metal2vulkan at `624bab3918de5b978e1101517abca2b4fa426565` from [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan). The c17.9 candidate adds the bounded texture-handle fix for GravityMark. Both use the checked-in adapter snapshot and the frontend recipe at UniXNU-piano `5673e143`. See [UPSTREAM](../UPSTREAM) for component licenses and the dependency chain.

The release manifests preserve the original ordered patch hashes and therefore the original runtime IDs. The bridge and fork patches apply directly to the pinned upstream. `recover-c178.patch` captures the effective app series and the additional changes recovered from the exact c17.8 tree, including the copied-buffer lifetime and unknown module flags fixes. The preparer then applies the original YCbCr plane patch. For c17.9 it applies the GravityMark patch next. Each final tree is verified against its release digest. The frontend uses the adapter snapshot with the bridge-only render memory barrier change reversed. The c179 relink also applies the G13 execution-width correction.

Run from the UniXNU-piano root. Use Xcode 27.2 (27B52), macOS SDK 27.2 (26B118), LLVM 23.1.6 and Rust nightly 2026-11-15 with `rust-src`. Set `LLVM_AS` to the pinned assembler if needed. The separate Turnip dylib uses the in-tree Mesa 0001–0019 build.

```sh
release=c178
translator_repo=/path/to/metal2vulkan
build_dir="$PWD/out/metal-$release"
mkdir -p out
tooling/metal/c179/prepare-bridge.sh "$release" "$translator_repo" "$build_dir"
python3 tooling/metal/build-metal-bridge.py "$build_dir/bridge-inputs/$release.json" "$build_dir/bridge.a"
tooling/metal/c179/relink-plugin.sh "$build_dir" "$build_dir/bridge.a"
codesign --verify --strict "$build_dir/NativeAdrenoMetal"
```

| Release | Translator tree SHA-256 | Runtime ID | Recorded bridge archive SHA-256 | Recorded executable SHA-256 | CDHash |
| --- | --- | --- | --- | --- | --- |
| c17.8 | `2339edba98a6c1c52e48008ead98504de14d2a30651acfa53df26a3e9765ac35` | `ff08220c6eddefe6333725c0db9ca475` | `a6163652c2e298a8693aab64b7944c91d38e2176627d6c72c98b2c957df45c5c` | `f2ef16448c1cf1d11798323f9dd598971403d62fadc08e5c93e3003584c0db09` | `4e9ba50b2e08bd6b33cc92e3c32fbd9314e76eca` |
| c17.9 | `a965bb1ef6e2cb9ee86d33438c3c76dffc703130bd55d5f206bce88661232375` | `41f8fa2fd273a93991cf37fb6c05fe90` | `2e5f39e6c216006a0297f67da6ee6271b204c54b259ff0bfbb1c0fe4cfe51211` | `7d115c8cfd1df4e5dc9fdd7354319838989ede5b8f15c252dcc171f15c746983` | `d672cf1f4b33924b377a49ff32a7f366880b4a2c` |

Cargo includes absolute path-dependency identities in crate metadata. A clean build in a relocated workspace can produce different archive and executable hashes with the same verified source. For an exact c17.8 relink, prepare c178 and pass the archive matching the recorded SHA-256 to `relink-plugin.sh`. The archival c17.8 source rebuild used the original Cargo manifest paths under a read-only sandbox, with Rust compiler and build-script paths redirected to the digest-checked translator and adapter. For a new signature, derive the CDHash from the final linked bytes before packaging.

The c17.9 release pairs this executable with Turnip 0019 SHA-256 `121f738113a056ac2c75b2fba8c4cc964fbb922e98b06eec7ea32e9c8e754637`. Install both inside the bundle’s `Contents/MacOS`. The GravityMark fixture checksums are in `bridge-inputs/fixtures/gmark-deferred/SHA256SUMS`.

## Direct Adreno 830 bundle

For Step 3.6.20, prepare c179 and build the arm64e Direct library as described
below. Use the installed ICB and MPS lineage to build both signed bundles in
one invocation.

```sh
tooling/metal/nam-ssbo-range/build-installed-lineage.sh --piano-direct \
  "$build_dir" "$PWD/out/metal-unified" \
  "$PWD/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib" \
  "${TURNIP_BUILD_DIR:-$PWD/out/turnip-a830}/libvulkan_freedreno.dylib"
```

The output directory contains `hybrid/NativeAdrenoMetal.bundle`,
`pure-direct/NativeAdrenoMetal.bundle` and the Hybrid bridge archive.
The Hybrid bundle includes the installed frontend's `nam-gl-compiler` helper.
`direct/test-bundle-host.sh` runs `real-mtldevice` in both bundles and exercises
linked AIR in Pure. Run its `icb-shareable` case against the installed Hybrid
bundle to exercise the bit-20 no-copy import and ICB dispatch.

### Archival c179 Direct rebuild

Prepare c179 as above, build the arm64e direct library with
`tooling/metal/direct-a830/build.sh`, and build the Turnip ICD with
`tooling/metal/build-turnip-a830.sh --icd-only`. The ICD includes patch 0032.
Use both bridge overlays when linking the complete bundle:

```sh
python3 tooling/metal/build-metal-bridge.py "$build_dir/bridge-inputs/c179.json" \
  "$build_dir/bridge-direct.a" --piano-purgeable --piano-direct
tooling/metal/c179/relink-plugin.sh "$build_dir" "$build_dir/bridge-direct.a" \
  "$PWD/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib" \
  "${TURNIP_BUILD_DIR:-$PWD/out/turnip-a830}/libvulkan_freedreno.dylib"
```

The signed hybrid output is `$build_dir/NativeAdrenoMetal.bundle`. With
`PIANO_METAL_DIRECT=1` it opens one PianoA830 `0x4147` connection for
native render, compute, blit, and scanout. Both serial and concurrent compute
passes record into the command buffer. Its worker submits and retires
bounded compute chunks in order. Pass merging keeps explicit barriers inside
the IB and preserves the order of small ordinary BO blits. Set
`PIANO_DIRECT_MERGE_PASSES=0` to split at barriers instead. The default
mixed-pass limit is 64 dispatches per chunk (`PIANO_DIRECT_MAX_DISPATCHES=1..256`).
With merging enabled and command joins disabled, a batch from one compute
encoder without blits uses the same 64 when neither variable is set, and up to
320 with `PIANO_DIRECT_MAX_ENCODER_DISPATCHES=1..320`. An explicit mixed-pass
limit applies here too unless that variable overrides it. The extended window
counts rectangular remainder regions.
The engine validates each dispatch and the primary IB before submission.
The default depth is four (`PIANO_DIRECT_COMPUTE_DEPTH=1..6`). The default
client wait per fence is 30,000 ms (`PIANO_DIRECT_FENCE_TIMEOUT_MS`).

At every compute depth of two or more, the window's depth gate retires only
the preceding prefix (`engine.wait(previous)`) and keeps the most recently
submitted IB queued while the CPU encodes the next chunk, bounding in-flight
work to the configured depth. Depth one keeps the full per-chunk drain
(`engine.wait(tail)`), since there is nothing to overlap. The final window
drain, FIFO completion order, per-IB writeback tag verification, timeout
abandonment and once-per-IB `nativeDispatches`/`nativeBlits` accounting
remain unchanged across all depths; `depth1-drain`, `depth2-prefix`,
`depth2-prefix-timeout` and `depth4-default-stream` cover these paths in
`direct/test-bundle-host.sh`.

With merging and a depth above one, `PIANO_DIRECT_COALESCE_COMMANDS=1`
can join adjacent committed single-IB compute commands behind full GPU
dependencies. A split compute command can also share its final fence wait
with queued single-IB followers. Its chunks stay separate and are issued
only once. The worker never waits for new followers. A queue hole, event,
presentation, explicit residency or other task ends the group. Render
staging and blits that require a separate manifest retain their boundaries.
Pipelined dispatches allow eligible independent launches to omit state waits.
Pipelined passes apply the GPU and host range checks across compute encoders.
Both are on by default and need merged passes; `PIANO_DIRECT_PIPELINE_DISPATCHES=0`
or `PIANO_DIRECT_PIPELINE_PASSES=0` turns them off. Explicit barriers and
overlapping writes retain their dependencies.

The defaults above, the UCHE barrier (`turnip` by default,
`PIANO_DIRECT_UCHE_BARRIER=full` restores the original framing) and Direct
compute below form the shipped Direct profile: a plain app launch gets it
without any environment. See "Direct Metal scheduling and diagnostics" in
`tooling/metal/direct-a830/README.md` for the table and the overrides.

The frontend publishes drawables after GPU retirement.
The display owns DPU flip and lease decisions and can offer an IOSurface to
the same connection for an opaque BGRA GPU copy or RGBA16F conversion.
Unsupported Direct encoder operations produce a Metal command-buffer error.

The hybrid default selects the c179 Turnip frontend. Setting
`PIANO_METAL_DIRECT_RENDER=0` also selects that frontend when the master switch is on.
In that frontend,
supported compute dispatches go through Direct by default in every process except
`WindowServer` (the compositor moves only after its own drag A/B).
Device open keeps only Turnip's VA-only aperture partition and session snapshot;
`NBDirectComputeEngine` (its IOKit tunnel probe, shader-cache scan, and physically
backed preamble/ring BOs) is created lazily on the first compute or RT need through
`directEngine()` with failure remembered so processes that only render or blit pay
zero Direct engine cost.
`PIANO_METAL_DIRECT_COMPUTE=0`, or the boot arg `PIANO_METAL_DIRECT_COMPUTE=0`,
turns that off; `=1` turns it on, also for `WindowServer`. The Direct render
frontend (`PIANO_METAL_DIRECT_RENDER=1`) and compute ray queries
(`PIANO_METAL_DIRECT_RT=1`, on a device with the raytracing fuse) stay off by
default. The Metal pipeline and device execution widths report 32 for the G13
framework ABI.

For a pure Direct bundle, prepare a fresh c179 build directory and relink with
the Direct library alone.

```sh
tooling/metal/c179/relink-plugin.sh --no-vulkan-icd "$pure_build_dir" \
  "$PWD/out/direct-a830/stage-arm64e/libpiano_a830_direct.dylib"
```

The pure build links the Direct frontend and compiler without the Vulkan
bridge archive or ICD. It selects Direct at startup. `PIANO_METAL_DIRECT=0`
disables the Direct session in either bundle. The hybrid then selects Turnip,
and the pure bundle declines device creation.

On `NAMDirectDevice`, set `PIANO_METAL_DIRECT_RT=1` to opt into compute ray
queries. This also requires the accelerator's raytracing fuse. The default
remains off because the supported Metal subset covers static geometry builds
and compute intersectors. Render-stage queries and custom intersection
function tables are unavailable. The device can build a single static triangle
or bounding-box geometry per BLAS and indexed instances with a common BLAS
heap per TLAS. The TLAS itself can occupy another heap. Finish the acceleration
encoder before recording the dependent compute encoder. The worker orders
GPU builds and checks the matching build generations before submitting a
trace. The `rt` host case uses Apple Metal to execute the decoded build passes
and the Direct mock to check the resulting resident tree and trace submit.
The `rt-fuse` case exercises a device without the feature.

A shader that implements traversal with ordinary Metal buffers retains its own
algorithm. The Direct buffer wrapper shares a borrowed mapping across dispatches.
Heap buffers share one lazy compute binding per heap. Each child retains its
own placement, extent and reservation through retirement. Each dispatch still
supplies its own offset and length. `binding-reuse` and `binding-heap` check
the ranges, count BO maps and imports, and time encoding with five buffers.

Metal source compiled at run time (`newLibraryWithSource:options:error:` on
`NAMDirectDevice`) takes the caller's `MTLCompileOptions.additionalCompilerArguments`
after the device's own arguments, so a caller's choice wins. Core Image
depends on it: `+[CIKernel kernelsWithString:]` compiles its run-time header,
which includes `CIKernelMetalLib.h` unless `__BUILDING_RUNTIME_COMPILE_HEADER__`
is defined, and Core Image passes that define only through the additional
arguments. The Direct compiler fragment is cut from the unpatched adapter
(frontend 0009 never reaches it), so the forwarding lives in
`DirectDynamicLibrary.inc`. The pure Direct case of
`direct/test-lazy-engine.sh` covers it: Core Image's header tail compiles with
the define, is refused at the include without it, and a kernel that needs a
caller's `-D` exists only with it. With `PIANO_CI_RUNTIME_SOURCE` and
`PIANO_CI_RUNTIME_KERNEL` (a run-time source captured from a Core Image
process, kept outside the repository) it also compiles that source; with
`PIANO_CI_DAG`, `PIANO_CI_DAG_KERNEL`, `PIANO_CI_DAG_FUNCTIONS` and
`PIANO_CI_STDLIB` it links, translates and encodes the captured render DAG.

OpenGL (Apple's renderer over Metal, label `com.apple.metal.gl`) builds its shaders with the device SPI
`newFunctionWithGLCoreIR:inputsDescription:functionType:` and each state-dependent variant with
`newFunctionWithPluginData:bitcodeType:`. On `NAMDirectDevice` the record is translated in the client with the
system's own GL compiler, as Apple's MTLCompiler does in its service: `libGLVMPlugin32023`'s
`oglCodeGenServiceGenerateIR` makes the LLVM module, the renderer's `GLDBuiltins.bc` supplies the `gld_air.*`
bodies, and the AIR bitcode takes the library path above. A variant keeps the generator's return data, which
the pipeline reflection answers as `vertexPluginReturnData` / `fragmentPluginReturnData` (the property list
the renderer binds its textures and samplers by). Every LLVM context installs a diagnostic handler first:
LLVM's own handling of a bad record ends the process. The translation is serialized on a 16 MiB stack like
the source compiler and kept by content. `DirectGLCompiler.inc`, `DirectGLTranslate.inc`,
`DirectGLConvert.inc` and `DirectGLCoreIR.inc` hold it; GLSL ES records (`newFunctionWithGLESIR:`) are
refused by name. The pure case of `direct/test-lazy-engine.sh` writes its records as LLVM IR text; with
`PIANO_GL_CAPTURE_DIR` (records Apple's renderer handed its own device on this Mac, kept outside the
repository) it builds those pipelines and compares reflection and plugin return data with Apple's.
`direct/test-bundle-host.sh`'s `dm-97-gl-on-direct` runs the system's OpenGL renderer on the Direct device
itself (the host transport hands it the device through `MTLCopyAllDevices` and answers the IOAccelerator
enumeration). A GL frame is drawn with a viewport of negative height, which the raster operand module takes
since its signed-dimension change: a `libpiano_a830_direct` built before that refuses the first draw
(`viewport height is negative`), and the case reports that by name until the library is rebuilt. Three answers
of that case are Apple's, measured on this Mac: `canGenerateMipmapLevels` is no for every texture (a yes sends
Apple's renderer down a path that ends the process on `glGenerateMipmap`), `commitAndHold` commits (Metal's
commit with `wakeOnCommit` cleared), and `setLineWidth:` accepts any width (one-pixel lines).

`direct/test-bundle-host.sh BUNDLE DIRECT-A830-BUILD OUTPUT-DIR` exercises the
loaded bundle through Metal with simulated GPU and display transports. For
both bundle types it checks automatic and placement heaps, concurrent and
serial compute batching, runtime MSL buffer reads through Gen8 ISAM, and an
MPSGraph convolution that uses native private memory. Set
`PIANO_METAL_DIRECT_STATS=1` to include the selected Direct device and counts
of pipeline variants, command buffers, native dispatches, blits, buffer binding
requests and binding creations at exit. `binding_creations` counts borrowed
roots. The separate backing line counts successful Metal allocations and
imports, heap roots (included in creations), and child views. Making a view
does not import or map memory.

The installed hybrid sets the WindowServer image reserve to 53 MiB. A native
3200×2136 RGBA16Float target takes 53,848 KiB on A830. Keeping one block
lets the runtime reuse its memory when the image recycler evicts a target.
The existing address-space cap, pressure release and ten-second expiry
still apply. Turnip keeps its separate 8 MiB large and 16 MiB small BO caches.
The host suite runs `spare-client spare-limited spare-native` for a hybrid
next to its `installed-direct` release file. Pass these three case names
explicitly for a relocated installed hybrid. The tests count successful BO
allocation bytes as four widths rotate through the image recycler, check
the 52 MiB control and verify ordinary client defaults.

For attribution, enable `PIANO_DIRECT_TRACE_COMPUTE=1`. The encoder, command
and sync lines report encoding and host calls. Compare the hexadecimal
`requested` and `isam` masks on each dispatch. `range_loss` and `alias_loss`
identify slots removed by the range and overlap checks, respectively.
`dwords` includes inline framing and the preamble call when present.
IB and retirement lines count logical import bytes, mapping requests and
actual sync calls. Direct coherent mappings share one barrier per submission
or verified retirement prefix. Staged copies and cache flushes remain
per mapping. Disable tracing for timing runs.

For arm64 test bundles set `PIANO_BUNDLE_ARCH=arm64`, build the bridge with
`--arch arm64`, and build the ICD with `TURNIP_ICD_ARCH=arm64` and `--icd-only`.
For instrumented bundles use `PIANO_BUNDLE_SANITIZE=address,undefined` for
both the relink and the host harness and pass the matching Direct library.

The host suite exercises the bundle and ICD using a simulated kernel
connection. Pass the ICD, direct dylib, prepared Mesa source directory, a
scratch output directory, and the optional bundle to
`tooling/metal/turnip-a830/test-direct-session-host.sh`. Set `PIANO_HOST_ASAN=1` and pass the arm64e ASan direct dylib to instrument the
harness and direct library. `tooling/metal/c179/direct/test-lazy-engine.sh`
exercises `DirectSession.inc` and `DirectCompute.inc` against a mock ICD and
mock kernel ledger under plain, ASan, and TSan builds with
`PIANO_TEST_NO_REAL_DEVICE=1`. Its pure Direct step builds the production
`DirectMetal.mm` over the same compiler fragment the bundle links. It needs an
arm64 Direct build; name one with `DIRECT_A830_BUILD` or it skips.

## Clip distances, vertex amplification and cubemap views on the Direct device

Three things the app tour found refused on Step 74 are drawn now. Each is a
general path with no application named.

- **Clip distances.** A vertex function's `[[clip_distance]]` array reaches
  ir3's `VARYING_SLOT_CLIP_DIST0/1` pair and from there `PC_VS_CNTL`,
  `VPC_VS_CLIP_CULL_CNTL` and `GRAS_CL_VS_CLIP_CULL_DISTANCE`, in the
  binning and the rendering pass. The limit is the hardware's: eight planes
  (Turnip's `maxClipDistances`, `maxCullDistances` and their sum), four per
  VPC slot. A ninth is refused by the translator as a limit.
- **Vertex amplification.** `maxVertexAmplificationCount` is 6 (Turnip's
  `MAX_VIEWS` on this generation) and `supportsVertexAmplificationCount:`
  answers 1 to 6. Each amplification of a draw is a draw of its own: the
  pipeline compiled for the draw's count, with the amplification's id and
  render target slice offset as words of the draw (`GFX_AMP_INDEX`,
  `GFX_AMP_LAYER`) in place of a hardware view. This is the route the
  translator's own binder takes where Vulkan's multiview cannot express
  Metal's view mappings; it costs one vertex pass per amplification and no
  multi-position hardware. A pipeline whose maximum is above one keeps its
  descriptor and compiles the pipeline for a count on the first draw of
  that count. Not applied: a view mapping's viewport offset, and
  `[[viewport_array_index]]` above zero; the encoder has one viewport.
  Draws recorded in an indirect command buffer take no amplification.
- **A count that is not whole primitives** is a draw: the complete
  primitives are drawn and the incomplete one dropped, as Metal does.
- **Cubemap views.** A cube's six faces are its slices: a cube view, a
  cube-array view, a face-array view and a single-face view are accepted
  from a cube or cube-array parent, with Metal's rules (a length in whole
  cubes for the cube types, any start face).

The graphics shader cache artifact is version 4 (a stage records whether it
belongs to an amplified pipeline), so graphics records written before this
change are not read.

Host checks: render scenarios `clip-distance` and `vertex-amplification`
(`out/direct-a830/arm64/src/piano-direct-a830/render/direct-render-tests`
with the `DirectRenderTests.metallib`, `.air` and `DirectScanoutKernels.air`
beside it), bundle cases `dm-97-cube-texture-view` and
`dm-98-vertex-amplification` (`tooling/metal/c179/direct/test-bundle-host.sh`
in its pure-Direct form), and the vfd `incomplete-primitives` test.

## Texture usage on the Direct device

A Direct texture answers the usage of the descriptor it was made from, except
that `MTLTextureUsageUnknown` is answered with all four usages (ShaderRead |
ShaderWrite | RenderTarget | PixelFormatView), which is what the system
device's texture answers for the same descriptor (measured on an Apple M5 Pro
on 2026-12-19: a plain, an IOSurface and a Core Animation drawable texture
alike; an explicit usage is answered as given, a view answers its parent's).
Core Animation asks for every `CAMetalLayer` drawable of a layer whose
`framebufferOnly` is NO with `newTextureWithDescriptor:iosurface:plane:` and a
private descriptor whose usage is Unknown (with `framebufferOnly` YES it writes
RenderTarget into the descriptor instead). Answering Unknown made Core Image
refuse each such texture as a render destination: `-[CIRenderDestination
initWithMTLTexture:commandBuffer:]` reads the texture's depth, type and usage
and needs ShaderWrite, so Photo Booth logged "texture usage must include
MTLTextureUsageShaderWrite. The destination is nil." on every preview frame
(Step 75). `isFramebufferOnly` still answers NO for every Direct texture.

Host check: bundle case `dm-101-drawable-usage`, which compares Direct's usage
answers and Core Image's destination verdicts with the system device's for the
same creation calls and renders through the real Core Image into a Direct
drawable.

Core Image also logs, once each at error level, "Unable to find a compatible
slice for binary archive at …/ubershader_archive_bin.metallib" and
"…/ci_uberwrapper_bin.metallib". That is the designed fallback, not a fault:
its loader asks `+[_MTLBinaryArchive archiveTypeAtURL:device:error:]`, Metal
composes the device's slice id from `targetDeviceArchitecture` (Direct's own:
cpuType 0x01000013, subType 0x130) and finds no slice of that id in Apple's
archives, so Core Image goes on to compile its kernels from source. Bundle
case `dm-102-archive-fallback` pins it: the system device loads both archives,
Core Image's loader and `newBinaryArchiveWithDescriptor:` claim neither on
Direct, and the latter refuses with `MTLBinaryArchiveErrorInvalidFile`.
