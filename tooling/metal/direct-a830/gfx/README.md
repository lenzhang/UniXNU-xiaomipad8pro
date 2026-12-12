# A830 direct graphics compiler

`DirectGraphicsPipeline::compile` accepts linked Metal vertex and fragment
entries from Apple metallib or AIR bytes. The pinned AIR translator assigns
the shader interface and produces SPIR-V in memory. Mesa VTN imports that
interface into NIR, and ir3 compiles the rendering vertex shader, hardware
binning vertex shader, and pixel shader for chip `0x44050001`. The build links
the translator, VTN, ir3, and FDL without a graphics API runtime.

## Pipeline and draw setup

1. Compile the pair with the Metal attachment formats and raster sample count.
   `program` describes each binary and its vertex fetch destinations. An
   attribute's Metal index and its dense VFD fetch slot are both reported.
2. Upload the selected program's entire binary at a 128-byte-aligned IOVA.
   Use `prepare` to create its data UBO and 64-byte descriptor slots. Buffer
   records hold a byte-bounded IOVA and length. Upload any
   `constant_blob` bytes separately and bind their range when preparing
   the stage. Descriptor bases are stage-specific. Sampled textures and
   runtime samplers use the shared direct texture packer. The compiler
   supplies the constexpr sampler state.
3. Allocate the reported private memory, if any, and keep the shader,
   resources, and uploads resident through completion. Pass those ranges
   to `emit` for the appropriate shader variant. Keep memory writes disjoint
   from executable and read-only state. Provide stable read-only storage
   for the data and descriptor tables.
4. Append VFD source state and the draw packet to each returned state
   segment. Use the matching VFD slots and supply the draw's vertex and
   instance offsets. The caller owns the viewport, scissor, blend, depth
   and stencil tests, index and vertex memory bounds, cache management,
   and submission. The GMEM tiler takes the completed binning and rendering
   IBs. A vertex shader that writes device memory requires a path that
   does not replay its side effects.

The emitter uses Mesa's Gen8 XML names for shader `BASE`, `INSTR_SIZE`,
`PROGRAM_COUNTER_OFFSET`, `SP_PS` and `SP_HLSQ_MODE_CNTL`. It emits linked VPC
locations, interpolation, VFD destinations, system value registers, MRT
and depth mappings, and fragment sample state. Mesa's A830 device profile
selects Wave64 for these graphics programs. `discard_fragment()` lowers to
shader kill instructions and the emitter chooses late depth tests when
required by shader outputs or side effects.

The direct interface covers ordinary vertex and fragment entry points with
scalar and vector attributes, stage-local buffers, sampled texture/sampler
bindings, user varyings, and attachment outputs. Function-constant overrides,
texture or sampler handle arrays, framebuffer fetch, and shader stages beyond
VS/FS require additional interface work. AIR translation follows the pinned
translator's coverage behavior when a shader combines per-sample execution
with whole-pixel coverage.

## Host verification

Run `./test_gfx.sh` on Apple Silicon with Xcode's Metal toolchain, Python 3,
Ninja, Bison and the parent AIR build's Rust nightly. It builds the pinned
Mesa objects and the AIR translator under ignored `out/`. It accepts
`DIRECT_A830_MESA_GIT` and `DIRECT_A830_TRANSLATOR_GIT` as read-only pinned Git
repositories. By default it runs Release and combined ASan/UBSan on both arm64 and arm64e.
Use `GFX_ARCHES=arm64 GFX_CONFIGS=debug` to run with Mesa assertions or
`--build-only` to produce the Mach-O artifacts.

Each configuration produces `libpiano_a830_gfx.dylib` and
`direct-graphics-tests` under `out/<arch>-<config>/src/piano-direct-a830/`.
The tests compile Apple-produced shader libraries, disassemble the generated
ir3 binaries, check register and PM4 fields, compose the two state streams
with the GMEM tiler, and reject malformed packets and residency ranges.
The runner checks both artifacts with `otool -L`.
