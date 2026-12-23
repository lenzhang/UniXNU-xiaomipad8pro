# Direct PianoA830 compute

`libpiano_a830_direct.dylib` compiles Metal AIR and logical-addressing
compute SPIR-V for Adreno 830, then submits Gen8 PM4 through the PianoA830
UserClient. The direct runner and library depend on neither the Metal framework
nor a Vulkan runtime. The mock validates packets, referenced GPU ranges and
fence writeback. The Apple Metal reference tests separately run the same MSL
fixtures on the Mac GPU and compare their results with CPU calculations.

The Direct blit encoder generates mipmaps for single-sample 2D and 2D-array
color textures. The copy engine has no scaled path, so the encoder uses
ordered compute dispatches with a dependency between levels. Linear surfaces
use a word-packed kernel. Tiled surfaces use single-level texture views and
a clamped linear sampler, including the linear tail. Both paths filter sRGB
in linear light and keep alpha linear. A single level needs no work.

## Build and run on the Mac host

Use Apple Silicon with Xcode and its Metal toolchain, Ninja, Python, Bison 3,
Flex and Rust `nightly-2026-11-15` with `rust-src` for arm64e. The test suite
uses `glslangValidator` and `spirv-val`. Put `llvm-as` on the path at Meson
configuration time for the generic private pointer fixture. Set
`PIANO_TEST_NO_DISASSEMBLY=1` for metadata and packet checks without ISA
disassembly, including the separate graphics suite. The build stages Mesa and the
[c179 translator revision](../c179/README.md) in `out/direct-a830/`. The
optional `DIRECT_A830_MESA_GIT` and `DIRECT_A830_TRANSLATOR_GIT` variables
point to local Git caches containing the revisions.

```sh
tooling/metal/direct-a830/build.sh --test
DIRECT_A830_ARCH=arm64 tooling/metal/direct-a830/build.sh --test

bin=out/direct-a830/arm64e/src/piano-direct-a830
"$bin/piano-direct-metal-compute" --mock --silicon-verify --bench "$bin"
"$bin/piano-direct-metal-compute" --mock "$bin"  # Phase 1 logical SPIR-V fixtures
"$bin/piano-direct-metal-compute" --compile \
    tooling/metal/direct-a830/kernels/matmul_tiled.metal matmul_tiled 8 8 1
```

`--compile` also accepts `.metallib`, raw `.air` and logical `.spv` files.
Use `--emit-spirv PATH` to save the module for validation. For AIR, the direct
compiler applies the entry name and local-size specialization from translator
reflection in memory. The emitted SPIR-V retains its original specialization
constants. Offline MSL compilation calls `xcrun metal` and `xcrun metallib`.
Precompiled libraries run with the staged artifacts alone.

## Reading A830 register and instruction counts

Direct programs the merged register file. In the pinned ir3 compiler,
`collect_reg_info` counts eight half components or four full components
per full register. The separate half footprint stays zero even for
instructions that use `hr`. Keep these footprints intact for PM4.
The allocator also has room to spread live ranges within one occupancy
tier. A footprint of 48 does not imply 192 simultaneously live floats.

Run a standalone compile with `IR3_SHADER_DEBUG=disasm` to see the actual
operands, preamble and maximum waves. Look at the source operands of
`add.f` and `mul.f` as well as explicit `mad.f16` instructions. Comparison
results and conversions can use half registers even in an FP32 kernel.
The compiler reports preamble instructions separately from the main
program. Wait flags and estimated stalls are static scheduling data.

The AIR profile advertises FP16 with independent rounding, signed zero,
infinity, NaN and denormal controls. Only AIR half operations eligible
for the translator's controlled path use this capability. The Apple
reference test runs the same half texture kernel over all 65,536 input
encodings. It checks non-NaN results bit for bit and NaNs by class.
The SPIR-V and ISA tests separately check that the operations stay narrow.

## Upstream ir3 backports

`build.sh` applies `mesa-build.patch` and then every `mesa-ir3/*.patch` in
file-name order to the pinned Mesa. Each file in `mesa-ir3/` is one upstream
MIT Mesa commit, rebased three-way onto the pin plus `mesa-build.patch`. Its
`From` line and `cherry picked from` trailer give the upstream object ID. On
the pin they change the same lines as upstream, including next to the linear
jump worklist in `ir3_legalize.c`.

| Files | Upstream | Effect |
| --- | --- | --- |
| 0001 | `a4a7807c0c5a` | When `opt_jumps` deletes a fallthrough jump, its `(ss)`/`(sy)` move to the other branch or a NOP. A barrier's forced wait therefore survives. |
| 0002–0006 | `046f0aea54fa` `923686d15f18` `5d986098594c` `dad0b94da602` `6a25f45fb35a` | Legalization uses the shared SS/SY producer predicates. Local atomics and real `resinfo`/`resbase` results are SS. A non-ALU uGPR write alone is not. The validator rejects a producer in both classes. |
| 0007–0008 | `175382d00f43` `71b1ea636178` | Conversion folding checks each use against the original opcode and requires a single destination size. |
| 0009–0010 | `df84ca3e695f` `3fb7bed416d3` | Readers follow replaced PHIs. Late algebraic lowering runs to a fixed point. |
| 0011 | `d1ceff6dccc9` | `icsel_eqz` joins the narrow-input lowering switch. The pin lacks `bitz`/`bitnz`, so only that case is added. |
| 0012 | `df4ac9017f82` | `merge_sets_interfere` keeps one dominance stack per merge set. Allocation is unchanged. Large PHI sets compile faster. |
| 0013–0020 | `2790a65528c4` … `9e285a37f995` | The scheduler's address register (`a0.x`/`a1.x`) series and its printing. |

Before applying the series, the build restores every file named by any
patch, and any file an earlier series named, from the pinned revision. It
gives the restored files a new mtime so Ninja rebuilds their objects when a
patch is removed. The patch identity and the patched `src/freedreno/ir3`
sources are part of `PIANO_DIRECT_BUILD_TAG` and hence the shader cache key.

A render pipeline key names each library (one per stage and per linked function) by
length and SHA-256. The Metal layer passes the digest that the parsed library already
holds (`content_hash`), so a key reads and copies no library byte. A caller of
the C interface without a parsed library leaves the field null, and the engine hashes the bytes
in place; the key is the same. `direct-render-pipeline-key-library` bounds memory and time
against a 9 MB library.

`piano-direct-ir3-tests` compiles the `kernels/ir3-*.comp` fixtures and checks
the decoded program. Four checks fail without the series: a barrier before a
loop or at a loop latch must keep `(ss)(sy)` up to the first non-NOP. A
16-bit `xor` with byte and 32-bit uses must reach the wide use through
`cov.u16u32`. A 16-bit sum with unsigned and signed widenings must stay a
16-bit `add`. A fifth case checks that compares of an 8-bit value read a
widened register.

## Storage and tile optimizations

Direct compute enables 8-bit and 16-bit integer arithmetic and buffer
access. The translator can place byte and halfword arrays at the same
binding as a slot's word array. Physical buffers only have a word view,
so Direct tries descriptor placement for partial writes that would use
word atomics. It keeps the new placement only for slots with narrow views.
Negative windows and pointers that require physical addressing stay physical.

For these AIR views, NIR uses the exact bound byte length, including the
tail after the last whole word. A load that straddles the end returns zero
and a store that straddles it writes nothing. Stores use `stg.u8` or
`stg.u16`. Eligible read-only halfwords use the R16_UINT ISAM path. A
read-only byte uses a containing word from ISAM and extracts its byte
when the dispatch proves an aligned view of complete words. Short,
partial-word, unaligned, or aliasing byte views use exact global loads.
Read-only AIR byte loads can use a checked address select and a result
mask so independent streaming loads can issue together.

The `air-writable-storage` host test assembles `tests/narrow_storage.ll`,
checks PM4 view lengths and inspects the cached, streaming, and mixed
ISA variants. It replays the copy's lowered NIR on the CPU to check
adjacent lanes, exact tails and range fallbacks. With
`PIANO_TEST_NO_DISASSEMBLY=1` it runs the packet and pipeline checks.

Before Direct lowers storage, `air_reads.h` recognizes contiguous ordinary
word reads behind one whole-vector byte bound. It requires the same buffer
and the same masked index for every component. The normal Direct bounds
check covers the combined access. A scalar ISAM read can reuse the AIR
proof when its fallback is word zero in a view with a complete first
word. Streaming loads keep their own checks.

After lowering, `air_adjacent.h` joins consecutive constant dwords on
one immutable descriptor in a single block. It records the complete prefix
required by every run in the whole-grid variant. The dispatch selector,
packet validator and R16_UINT descriptor packer all check that prefix.
Short views use the existing checked fallback. Partial masks and grid
partitions acquire no additional prefix requirements. Three consecutive packed bytes
can reuse the two existing endpoint words, including their zero fallback.
The compiler compares the assembled candidate with the original and
keeps the original on a register, occupancy, scratch or size regression.

In the same pass, `air_adjacent.h` also joins two to four consecutive
read-only dwords in one basic block that share an immutable descriptor, a
runtime base SSA value and consecutive constant byte offsets when a single
monotone, wrap-free window guard (or an enclosing `then` branch guard)
proves the entire joined span lies within that slot's byte limit. Each
joined run is emitted at the lowest offset before the earliest load in the
run, updates `isam_prefix_words[slot]` for the zero-offset fallback and
preserves masked results. Runs with holes, intervening branches,
non-monotone guards, differing per-site predicates, mismatched bases or
windows that straddle the proven limit stay scalar. `DirectShaderCache`
uses `format_version` 11 to invalidate older entries.

For a nested branch with a constant vector table, a packed reduction
or matching taps in both arms, `air_packed.h` can issue a guarded word
read ahead of the entry test. This overlaps the fetch with independent
work even when the output bounds check is short. Only proven integer
address inputs, immutable storage lengths and cached first words move
with it. The selected byte address still falls back to word zero on
failure. Stores and result masks stay under their original predicates.

After lowering, adjacent global dwords with the same checked base can
use a single two-, three- or four-component operation. The vectorizer
checks alignment, offsets, ordering and intervening accesses. Per-slot
root lengths fit in 32 bits. This bound does not apply to merged resident
ranges. For saturated values the compiler also drops impossible positive
infinity comparisons and shares common arithmetic across branches while
pinning guarded reads.

For a clipped two-dimensional copy with a single immutable source and
one store, `dense_copy.h` checks both rectangles at execution time only
when a full tile provides at least one wave of four-word transfers.
Smaller tiles keep the scalar path without paying for these tests.
The fast path requires unit column strides, 16-byte aligned addresses
and pitches, complete X groups and a nonoverlapping row layout. Both
last-row products must fit the unsigned 16-by-16 multiplication proof,
and each view must contain every word through the final row. The first
quarter of the workgroup copies adjacent groups of four words with
linear lane order. A Y clip handles incomplete final groups. Other
layouts keep the original scalar checks. Aliases and unsupported ISAM
views still select a streaming variant at dispatch.

Repeated masked reads of the same constant vector in an immutable ISAM
view share a separately bounds-checked load. Each original result select
stays in place. After scalarization, a guarded component can reuse a
dominating result with the same condition, slot, offset, width, channel
and zero fallback. To lift a read out of a one-sided branch, the compiler
rechecks the current address against the view's own length. A packed byte
below the word-truncated length lies in a complete word. Only integer
address operations, immutable length reads, descriptors and these proven
loads move. Large groups of lifted reads discourage loop unrolling to
limit register pressure.

`air_packed.h` shares byte indices that differ only in the order of
two modular additions. It also factors a table-based displacement out of
a row and column calculation. Bounds and result masks stay in place.
A lone guarded word can issue before the entry branch when its parameter
and fallback both refer to complete words in immutable cached views.
The conversion pass uses the finite range of NIR
`fmin(fmax(x, +0), limit)` with a finite nonnegative limit below 2^32.
It removes a redundant wider clamp and NaN test on that bounded result.
Both original range endpoints and the float-to-uint conversion remain.
When the enclosing branch already selects a zero offset and the bounds
fallback is also zero, CSE can share the immutable first word. The
original result mask and the independent nonzero path stay intact.
For packed addresses, subtracting a masked subset of the low word's set
bits clears exactly those bits without borrowing from the high word.

In loop-free arithmetic branches with repeated first-word parameters,
global value numbering can share calculations across branches. Storage
reads stay pinned during this pass, with their original access flags
restored afterwards. Only fixed driver metadata reads may move.

On compact linear tiles, `tile_liveness.h` follows inactive feedback
through ALU operations and phis. It stops at a proven mask and rejects
unmasked observations, including transfers to another lane. Loop-carried
values lose any guard that can change on the backedge. After simplifying
shared bounds the compiler reruns vectorization on adjacent shared loads.
`ushort.h` keeps explicitly truncated shifts and sums in 16 bits and
zero extends the result before use.

## Metal SIMD group matrix products

For a row or column read that replaces up to three low lane bits with
constants, Direct selects from constant XOR shuffles of the original
32-bit value. This avoids ir3's loop over distinct relative lane offsets.
The high bits keep each read inside its Metal SIMD group. Reads only
share results inside a basic block. Dynamic lane expressions retain the
standard lowering. The multiply and accumulation order is unchanged.

The host suite checks the lowered NIR for both halves of a wave and
disassembles an AIR matrix product. Apple Metal runs two independent
products against a CPU reference. The c179 bundle harness also runs
`mps-super-resolution`, a 192×192 convolution, ReLU and 2× resize, through
MPSGraph and the simulated Direct transport.

## MPS matrix multiply replacement

The two MetalPerformanceShaders FP32 products, `NDArrayMatrixMultiplyNNA14` and
`NDArrayMatrixMultiplyNNA14_EdgeCase`, run on a register-blocked A830 kernel
(`gemm_a830.h`) instead of the translated simdgroup-matrix shader, whatever
application calls them. Only a compile that carries the Metal function name
(`AirSource::metal_entry`, passed through `compile_native`) is considered, and
`piano_gemm_recognize` must then prove from the translated NIR that it is the
same product: buffers 26/28/29 read and 27 written only, FP32 `fmul`/`fadd`/`ffma`
with no constant that could be an alpha or bias and no read of C, parameter
words limited to M, N, K, the three row strides and the three batch strides,
A and B addressed as `batch*wg.z + ld*(tile*wg.axis + index) + k` with k
bounded by K and the other index by M or N (so k is the contiguous axis of
both operands, the NT layout every observed pipeline has), C as
`batch*wg.z + ldC*(tileM*wg.y + m) + tileN*wg.x + n`, tiles of 16 to 128 on 128
or 256 threads. M, N, K, the strides and the batch offsets come from the
runtime parameter block, so ragged shapes and padded strides take the same
code; cells outside M x N are never written. The multiply accumulates
`acc = mad(a[m,k], b[n,k], acc)` in increasing k from zero (each tile stages 16
k values through shared memory, zero-filled past M, N and K), which is the
straightforward K-ordered sum: against a double product the error stays
within K * 2^-24 * sum|a*b|. Anything not proved (a transposed A, the NN
layout of B, alpha/beta, half operands, other tiles) keeps the translated
shader; `PIANO_DIRECT_MPS_GEMM=0` does the same for A/B runs and is part of the
native cache key. `PIANO_DIRECT_TRACE=1` prints one line per MPS compile saying
replaced or why not. The NN layout needs a pad2 mpsprobe trace first (see the
TODO in `gemm_a830.h`).

The host suite interprets the emitted NIR over whole dispatch grids against a
CPU reference (`gemm_a830_tests.c`: 1x1x1 to 257-row and K = 1280 shapes, padded
strides, batches, threadgroup race and out-of-bounds checks) and disassembles
the clean-room `mps_gemm_abi.metal` fixture (`isam_tests.cpp gemm`: no
shuffles, no global fences, wide shared reads, isam reads, and negative
controls that must stay on the translated shader).

## Cooperative tile loops

After specialization, `tile_loops.h` recognizes a zero-based unit counter
whose backedge is tested against a positive constant. A truncated increment
must still reach that constant. The pass temporarily exposes the range to
Mesa's array shrinking and unsigned upper-bound analysis. This lets ir3
keep small private tiles in addressable registers. A shared offset with
an unknown or excessive upper bound keeps its original check.

In a lockstep loop, individual lanes can stop before the group exits.
`tile_predicates.h` proves a counter range only on the active branch.
The continuation predicate must test the value committed on that
backedge. Inactive lanes and the workgroup vote retain their original
semantics.

A header vote with an empty initial mask and an immediate zero exit
cannot reach its latch. Folding the result retains the clear and joins.
On linear ballot tiles, the compiler also tracks a partition into live
and completed lanes. When the live set can only shrink, its complement
accumulates exactly the retiring lanes and the only exit requires an
empty live set, the final completed mask equals the starting mask.

`widen_coop_tile_fill` in `tile_loops.h` handles a Metal SIMD group that copies
tiles into shared memory while the other groups wait at the threadgroup barrier.
The rank and stride come from `simd_prefix_exclusive_sum(1u)` and `simd_sum(1u)`,
so ir3 sees getone loops, a global fence per column step and a store guard it
cannot fold. It runs only on a static one-dimensional workgroup of at most 128
threads and a multiple of the 64-lane wave. The entry branch must be uniform
within each group, the fill the region's only effect (shared stores of a
power-of-two column width; read-only loads) and a workgroup barrier must follow
it. The compiler evaluates the collectives for the known entering lanes, checks
that every column is written once, that every (row, column) cell is one dword
of the allocation and that the tiles of one region never meet. Only then
does every thread take column `t % W` and rows `t / W` stepping by `T / W`; the
bounds test, the subgroup barriers and the entry branch go. Loads behind a
guard may become selects only when they are descriptor reads. Any other shape
(lane-dependent addresses, shared loads, live-out values, a missing barrier, an
unprovable cover, ragged trip counts) stays as written.

`tile_induction.h` narrows a zero-extended counter only if each update
checks the counter itself and the largest successful increment still
fits in 32 bits. It also recognizes fixed-trip child loops whose parent
has just voted to continue with the child's starting mask. The child
therefore has at least one active lane. All active lanes count to the
same limit, so a uniform counter determines the workgroup OR. Publishing
that bit directly requires a prior shared workgroup join along all entry
and latch paths with no intervening shared effects. A join after the
publication remains. A potentially empty group keeps its vote.

After forwarding record addresses, adjacent payload and flag reads can
share a vector load. A fixed subset of cleared lane bits can contribute
a constant LDL displacement. The pass checks every original lane address,
the full vector extent and the signed 13-bit immediate range. It never
changes a shared store's displacement.

`private_slots.h` handles flat private arrays that contain byte offsets
into the same array. It forwards a dominating constant only after checking
every possible indirect store against the offset slots used in the proof.
For arrays with a bounded indexed prefix, it can instead split off words
accessed only at constant indices so Mesa can promote them to SSA.

Direct removes shared barriers inside an initial cooperative fill only
when every lane and iteration owns distinct in-range words, there are no
shared reads and all lanes still meet at the following workgroup barrier.
On Gen8, the shared-only fence is `fence.r.w`. The `.g` in `bar.g` identifies
the workgroup rendezvous. A separate transformation groups eight iterations
of small two-read loops, preserving the original accumulation chain.

`tile_exchanges.h` checks each invocation of a fixed one-dimensional group
with linear dispatch. In a straight-line series of shared exchanges, it
maps each word to its unique writer. A scan or integer butterfly confined
to each group of 32 lanes can use constant shuffles. The first and last
workgroup barriers and the final shared write stay in place. For guarded
stores the pass checks disjointness across all possible writers, even
those whose predicates might be false. Mixed fences and atomic votes
remain intact.

When a five-step inclusive scan and five-step butterfly add the same
boolean input, the compiler can count bits in each 32-lane half of a
64-lane ballot. The scan counts through the current lane. A separate
16-lane count preserves the last shared store. The proof checks every
lane enable and peer at each step. The native Metal counts test compares
both recurrences and the mask arithmetic with CPU counts.

A workgroup continuation vote can combine one boolean per wave. With
two full waves and other live shared data, each wave publishes its bit
at `temp + 4 * (linear_id / wave_size)`. After the first shared join,
both waves load the same two words, OR them and publish the result.
The last join protects the slots from reuse on the next iteration.

Keep the entire temporary address in the NIR offset source. ir3 copies
`store_shared` BASE directly into the signed 13-bit STL displacement.
Its offset pass limits new folds to 4095 but cannot repair an oversized
BASE supplied by a lowering pass. For example, a BASE of 10752 encodes
as +2560 while the matching register-addressed load still reads 10752.
`tile-loop-bounds` checks the encoding limit and both waves' addresses.

After vote lowering, two shared-only workgroup joins can collapse into
one along a unique forward path containing only arithmetic, constants,
phis and a possible loop exit. A merge, backedge, memory access or
subgroup operation stops this search.

For eligible read-only scalar inputs, the full byte-range check selects a
safe address before the load and zeroes an invalid result. ISAM uses the
first word of the view. Short views fall back to streaming reads. The
branchless streaming path uses the immutable null record in the AIR root
table. Stores and atomics keep their control-flow guards.

Run `--test` for `tile-loop-bounds` and `isam_codegen_and_pm4`. To inspect
both variants, prefix the matmul compile command above with
`PIANO_DIRECT_SHADER_CACHE=0 IR3_SHADER_DEBUG=disasm`. Check for a single
workgroup barrier after the fill, both global reads before the first result
wait and two shared reads per multiply-add. The c179 `mps-matrix` and
`mps-convolution` cases check retirement without scratch. The separate
`scratch` case still requires private memory and verifies reuse.
The c179 cases `mps-edge` and `mps-depthwise` check irregular matrix
dimensions and padded depthwise convolutions. Each runs system Metal
in its own process against an exact CPU reference, then checks Direct
dispatch, retirement and private allocation through the mock.

## Sampling XR10 client surfaces

The c179 Direct device keeps `supportsExtendedXR10Formats` off for SDR
presentation. A client can still supply a linear `BGR10_XR` (554, `w30r` or
`&w3r`) or `BGRA10_XR` (552, `w40a` or `&w4a`) surface. The Metal view
selects the layout. IOSurface imports retain the original plane offset,
pitch and backing. Neither XR10 format is a render target or storage output.

The packed view uses B10G10R10A2 UNORM and forces opaque alpha. The wide
view uses RGBA16 UNORM with red and blue exchanged and the 10-bit codes
left-shifted by six. NIR converts filtered UNORM values back to XR using
`(u * scale - 384) / 510`, with scale 1023 or 65535/64 respectively.
RGB stays extended. Wide alpha is saturated to [0, 1]. The single-fetch
path matches linear interpolation for alpha codes 384 through 894. When
a filter mixes out-of-range alpha codes with in-range ones, Apple can
clamp before interpolation and Direct clamps after it.

Draws specialize the linked vertex and fragment programs by the classes
of the texture slots they use. Variants share the original translated
SPIR-V and keep separate native cache records. Compute dispatches carry
the classes in their specialized descriptor flags. No conversion texture
or per-seed copy is needed. The `xr10` render fixture compares M5 Metal
output with modeled Gen8 fetches and constant-folded production NIR.
The mock validates the compiled shader bindings and PM4 submission.

## Persistent shader cache

Direct keeps pipeline limits, AIR translations and native variants in a per-engine
LRU. Base render records contain both translated stages and the linked native
variants. On Darwin, each cache defaults to 64 MiB in memory and up to 4096
entries or 256 MiB under the user's system cache directory in
`com.unixnu.piano.direct-a830/{compute,render}`. Set
`PIANO_DIRECT_SHADER_CACHE_DIR` or `PIANO_DIRECT_RENDER_CACHE_DIR` before
creating an engine to choose a different directory. New directories use mode
0700. Unavailable or unsafe locations and `PIANO_DIRECT_SHADER_CACHE=0` leave
only the memory cache active. Mesa shader overrides, bisection and compiler
debugging bypass artifact storage and lookup. Keys include a digest of the staged compiler
sources, Mesa revision, the ordered patch series and the patched ir3 sources,
AIR archive, ABI headers and target settings. A changed backport therefore
never reuses an artifact from an earlier compiler.

The Direct exit summary counts artifact lookups in `cache_hits` and
`cache_misses`. A single pipeline can use multiple records for limits, translation,
native code and storage fallbacks. After an arm64 host test build, run
`python3 tooling/metal/direct-a830/cache/benchmark.py arm64` for five cold,
process-restart and memory trials. It times the real compiler and mock BO
uploads using the built fixtures and two generated branching SPIR-V modules.

Direct tracks `MTLResidencySet` membership and measures its footprint at each
commit. Membership queries include pending additions and report removals after
commit. Queues retain attached sets and each submitted command buffer keeps its
declared sets and a snapshot of the queue's attachments through retirement.
`requestResidency` and `endResidency` leave the pinned sysmem and BO mappings alone.

`MTLBinaryArchive` records Direct shader-cache keys for render pipelines and for
the compute pipeline information available before dispatch. Direct specializes
compute binaries for the threadgroup sizes supplied at dispatch. Standalone
visible or intersection functions return an `NSError` because Direct compiles
them as part of linked pipelines. `serializeToURL:` writes the keys as a local
cache manifest. With `MTLPipelineOptionFailOnBinaryArchiveMiss`, pipeline creation
requires both a listed key for the exact compile inputs and a usable cache
artifact. Restarts can reuse archives while the matching shader cache entries
remain available. A stale entry or an older function-only manifest reports an
error. Pipeline creation without the miss option can compile on demand.

Nonoverlapping copies of two or more dwords use CP_MEMCPY packets of at most
1 MiB. CP_MEMCPY reads its source through the ROQ, so a copy whose source an
earlier packet of the same IB wrote is preceded by `CP_WAIT_MEM_WRITES`,
`CP_WAIT_FOR_IDLE` and `CP_WAIT_FOR_ME`.
Directional copies preserve overlap ordering. The encoder still requires
dword-aligned copy addresses and lengths.

## Silicon qualification and A/B benchmark

Keep the signed arm64e executable, `libpiano_a830_direct.dylib` and the benchmark
`.metallib` files in one directory. The runner's Mach-O search path is relative
to the executable. The build uses a standard ad-hoc signature without a
sandbox or hardened runtime entitlement. The PianoA830 publishing code grants
the native plugin open type, and launch policy is supplied by the target
system. A test system can use its existing
`mac-amfi-launch-permissive=1` configuration.

```sh
./piano-direct-metal-compute --native --silicon-verify --bench
./piano-metal-baseline . 4096
```

Automatic selection uses the local `NativeAdrenoGpu` service, open type
`0x54147` (ABI v5), when it exists and the mock when it is absent. `--native` requires
the service. The native verification requires all four CPU comparisons and
unchanged client fault/suspend counters and global recovery count across the
run. Mock output reports PM4 and fence verification. Quantitative GPU
throughput and numerical qualification are hardware results.

The direct and baseline runners use the same libraries, grids, buffers and
sliding-window wall-clock timings. The vector-add arm reports dispatches per
second and host-observed p50/p95/p99 latency at depths 1, 2 and 4. The MatMul
arm counts two operations per multiply-add, and the Vector Triad arm counts
two input floats and one output float per element. Direct reports its
observable unretired queue peak, Busy replies and the slab cache hit rate over
8,192 allocation/release cycles. Native queue admission can limit the peak
below the requested depth. `--iterations N` changes the vector-add sample
count. MatMul and Triad use 64 and 128 dispatches per timed run.

The direct runner also reports eight-dispatch batches at depth two. Each
dispatch reads the same inputs and writes a distinct output within its batch.
`dispatch_per_sec` counts kernels, `submits` counts timed command buffers, and
the latency percentiles cover each complete command buffer. The mock reports
host submission timing. Native mode measures GPU work and verifies every
output against the CPU reference.

Run the baseline as a separate process with the normal NativeAdrenoMetal
plugin route enabled for that executable. It selects an Adreno Metal device
and requires the Turnip dylib in its loaded images. The baseline peak counts
the command buffers outstanding to its host caller. On a Mac,
`--allow-system-metal` allows a smoke test with Apple Metal and labels its
rows `system-metal`.

## Arguments and BO lifetime

- Metal buffers use up to 31 `[[buffer(N)]]` slots. AIR names the root-table
  address in its push data. NIR lowers that load to the CS argument UBO and
  retains 64-bit physical loads and stores with the translator's bounds
  checks. Each root supplies the slot's actual `BoMap` GPU VA and byte
  length. The resident search covers the dispatch's retained buffer ranges,
  and out-of-bounds accesses use a dedicated per-slot sink.
- Logical set-0 SPIR-V uses one UBO vec4 per referenced binding, with the low
  and high IOVA words, byte length and zero reserved word. NIR lowers accesses
  to bounds-checked global loads, stores and atomics. Explicit Metal
  device-buffer atomics also use global atomics.
- The IOKit transport reads the per-connection VA aperture and BO limits.
  The allocator reuses 256-byte-aligned slices and dedicated BOs. Buffer bind
  offsets are 4-byte aligned and lengths are in bytes. Each job retains its
  resources through its fence and cache writeback.
- `allocate_heap` reserves one BO with a page-aligned base. A placement
  `Heap::new_buffer(offset, length)` exposes a bounded CPU view and a 64-bit
  GPU address equal to the base plus offset. Views retain the backing slot and
  overlapping views alias. Offsets must be aligned to four bytes.
- `compile_air` and `new_pipeline` accept optional function constants by
  index or name. Supply the `MTLDataType` ordinal and packed component bytes,
  such as six bytes for `ushort3`. A missing constant stays undefined for
  `is_function_constant_defined`.
- `set_bytes` copies each inline value to a slab slice when the encoder records
  it. The dispatch retains that slice, so a later bind can replace the slot
  immediately. Metal `constant` pointers use the buffer ABI. The engine uploads
  a reflected embedded constant blob once per pipeline and passes its GPU
  address through the AIR parameter UBO.
- `import_host_buffer` accepts a nonempty byte range. Only the backing
  `BoImport` and VA reservation round out to 4 KiB GPU pages. The GPU buffer
  retains the byte offset and `contents()` returns the original address and
  length. Coherent mappings synchronize with barriers. Noncoherent imports
  sharing partial 64-byte lines use private pages and copy only logical bytes
  at ownership transitions. Linear images with unencodable address bits also
  use private pages. Keep the caller mapping alive and synchronize CPU access
  with fences. Independently staged aliases require separate ownership intervals.
  A read-only import maps GPU read permission and rejects a writable shader
  binding. The driver unmaps the IOVA when `BoFree` retires the BO.
- The engine specializes reflected dynamic threadgroup lengths in 16-byte
  increments, including static shared memory in the 32 KiB A830 limit. It
  caches the ir3 variants and programs their shared-memory size in PM4.
  `dispatch_threads` specializes smaller workgroups for each remainder region
  and passes the original grid through AIR's `DispatchRegion` field. The
  regions execute inside one command buffer and share its fence. `dispatch_indirect` reads
  the three GPU workgroup-count words at a 4-byte-aligned buffer offset and
  copies them to the driver-parameter UBO when the shader reads them.
- Linear single-mip 2D sampled and storage textures use `fdl6_layout_image`
  and Gen8 bindless descriptors. Supported formats are RGBA8Unorm,
  BGRA8Unorm, R32Float, RGBA16Float, RGBA32Float, R32Uint, R32Sint,
  R16Float, R16Uint, RG16Float and RGBA8Uint. XR10 inputs also support
  sampling and reads as described above.
  `row_bytes()` gives the CPU pitch. Imported textures use the supplied
  pitch and host pages. Compute samplers support nearest and linear filtering
  and clamp-to-edge, repeat, mirror-repeat and clamp-to-zero addressing.
  Inline MSL constexpr samplers supply their descriptors without a host slot.

Direct Metal texture views retain the parent and share its allocation, including
buffer and IOSurface imports. A 2D or 2D-array view keeps the selected mips'
physical offsets, pitches and layer stride. Its compatible pixel format and
channel swizzle feed the A830 compute texture descriptor. Render attachments
and blits use the same view-relative subresources, and the graphics sampler
can bind a single linear subresource through its explicit pitch and offset.
Graphics sampling of swizzled views and general mip and slice ranges requires
passing the view layout through the render binding.

CPU copies into or out of memory that the client chose (an IOSurface, a no-copy
buffer, an app pointer) are classified in `MappedCopy.hpp`: `copy_ordinary` is
libc `memcpy` where both sides are ordinary, `copy_from_mapped` / `copy_to_mapped`
align the one side that may be Device memory (the other goes through `memcpy`),
`copy_mapped` handles both sides, and `fill_mapped` fills a Device mapping. A
single struct is read with `load_mapped`, and `copy_mapped_data` replaces
`[NSData dataWithBytes:length:]`. That includes the bytes and arrays an app
passes to an encoder or the device. CoreAnimation asks for real-time drawables,
which this CPU maps as Device memory, and there an unaligned access faults. The
`mapped-copy`, `mapped-copy-exhaustive` (every alignment offset and length up to
256 bytes plus a 1 MiB throughput floor), `direct-render-mapped-surface` and
`client-bytes` tests use a cache-inhibited IOSurface, which is Device memory on
the host as well.

An encoder snapshots bindings when it records a dispatch. Commit emits one
Gen8 indirect buffer for the recorded commands. The preamble waits for the
cache invalidate before programming SP state. The tail flushes and writes
the timestamp. By default dispatches wait for GPU idle before replacing CS registers,
constants or bindless state. A dispatch that binds descriptor tables writes
`SP_CS_BINDLESS_INVALIDATE(1)` after the bases and before any prefetch.
The Gen8 `SP_UPDATE_CNTL` register has no bindless fields, and a reused
table address can refer to different descriptors on the next submission.
By default overlapping ranges with a writer also get a UCHE clean/invalidate.
A single dispatch uses the preallocated ring slot and one SubmitJob.

Each render chunk submits its executable indirect buffers and names the buffer
objects they can reach in the pin table of the one ABI v6 Method 23 record
(`SubmitJob`), with the chunk's transient charge in its header. Chunking follows the queried connection pin ceiling, up to
16,384 objects, and the executable IB limits. One submit can carry up to 128
executable IBs. Each IB must fit the 20-bit PM4 length and its backing buffer.

The Method 23 access manifest tracks surface writes for display fences. It
holds up to 60 tagged entries. The renderer records writes first and
fills any remaining entries with reads. `NativeAdrenoManifestFlagComplete`
clears if a write does not fit, and the kernel then applies ring-wide surface
accounting for that fence. Manifest capacity leaves the render chunk intact.

With `submits=1` armed, each `submit` line of the runtime trace carries
`manifest=<entries>/<accesses>` for that record, and `manifest_complete=0` when
a write did not fit. `oversize_draw_mutants.py` lists the source mutants of
these rules and `test_oversize_draw_mutants.sh BUILD` builds the render test
against every one of them and requires each to fail `oversize-draw`.

### Dispatch footprints and grid specialization

For each analyzed buffer slot, the compiler records a byte interval
`[begin, end)` relative to the bound view. It combines all accesses,
including all reachable select arms, every vector component and gaps between
strided elements. Physical AIR reads and writes must match the root entry,
sink, alignment and word displacement. A size query alone needs the
descriptor but does not read the buffer.

The selected variant carries a bounded expression graph. The driver
evaluates it using direct grid dimensions, the same AIR push words it
uploads, and private encoder copies of inline bytes. A checked AIR word
can supply a scalar only when the complete word fits the matching
immutable view. A write through any copy of an inline token permanently
disqualifies that allocation as a source of values. The driver checks all
bindings before sampling a token. It never samples ordinary Metal buffers
or indirect arguments for this proof.

A lane guard can bound a coordinate when the access uses the exact
tested SSA channel. Signed comparisons require a nonnegative lower
bound as well. Masked-off vector channels give no constraint. A live
tile recurrence must start in range and preserve its bound on every
backedge. Strides and offsets from inline vectors require the entire
load to fit. Repeated guarded constant reads that include byte zero
share one prefix in the graph. For a root store guarded by both a
minimum length and the matching last legal offset, the evaluator
intersects the tile endpoint with that last offset before rounding down
and adding the component displacement. A failed check targets the sink.
A uniform difference is usable only if its entire range avoids underflow.

Every arithmetic step must stay in the nonnegative signed 32-bit range.
Unknown inputs, exhausted analysis budgets, unproven pointer arithmetic,
atomic accesses, indirect grids and out-of-view results retain the whole
view. Hazard tracking shifts the GPU and host ranges together. Descriptor
bounds, same-launch alias selection, resource retention, host publication
and UCHE mapping history still use the original views.

Unrolling a bounded reduction can expose adjacent shared-memory reads after
ir3 has finished its normal vectorization pass. The compiler looks for these
reads again after unrolling. It joins at most four contiguous, word-aligned
32-bit components with no access flags. Strided reads remain separate and
the arithmetic order and synchronization points stay intact.

By default tile exchanges keep the five-word (20-byte) record stride.
Set `PIANO_DIRECT_PACK_TILE_PAYLOAD=1` before process startup to try
four-word records. Only the exact value `1` enables packing. The native
cache distinguishes both modes for whole grids, slabs and storage fallbacks.
The grid partition setting is independent.

In a uniform tile exchange, a validity flag can be folded into a writer
when every payload read selects its original bits or zero using that flag.
The compiler checks every shared access and both workgroup joins before
packing the records. The last two words may then be reused between exchanges
for a two-wave vote. The proof precedes elimination of address checks.

For complete waves in a fixed one-dimensional group, the compiler can
prove a shared offset limit by evaluating every lane under linear dispatch.
A loop-carried offset also needs a checked additive step and a bounded
trip count. When a tile has separate interior and edge paths, the compiler
can share an ordered sequence of equivalent exports. It compares values,
store destinations, nested predicates and read paths. Each export keeps
its individual edge condition, and the shared computation runs only for
lanes that previously took at least one path.

Before common subexpression elimination, `tile_exports.h` compares a
large interior export against the concatenation of its guarded edges.
It checks the complete control flow, operands, phi predecessors and
memory effects on a clone. If the shared allocation leaves room for only
one resident workgroup, the compiler keeps the edges in order and ORs
the interior predicate into each edge guard. This shares the bodies
without introducing an index, input selects or backedges. Setting
`PIANO_DIRECT_FOLD_TILE_EXPORTS=1` before startup opts large nested
single-group bodies into one counted loop with straight-line components.
Only the exact value `1` enables this. The native cache (v9) keys this
option independently of payload packing. With folding off, an ISAM prefix
can still promote a single-resident export from over the instruction
cache limit to within it. Such an export retains its pre-promotion
dispatch drain. Its instruction length and binary remain those of the
selected shorter program. For multiple resident groups,
when each edge differs only in available inputs, a counted loop selects
those inputs and runs the original body
for the interior or the corresponding active edge. A second closed
sequence of guarded components can become an inner loop. A failed
match discards the clone.

The compiler can fold a duplicated remainder nest into the last iteration
of a workgroup loop. The workgroup vote selects the final inputs. Matching
checks instructions, effects, control flow and phi edges before moving
the exit past the common body. Each iteration retains its original joins.

For large indexed private arrays, the compiler can reuse storage across
disjoint top-level regions. A whole loop counts as one region. A bounded
prefix uses indexed registers and the remaining words occupy separate
per-lane columns of shared memory. The original array index selects each
access. The compiler checks the shared capacity before splitting and
accounts for the additional bytes when budgeting shader constants.

By default the driver compiles and launches the whole grid once per region.
Set `PIANO_DIRECT_GRID_PARTITION=1` before starting a process to test a
prefix and a final slab for oversized kernels with a last-workgroup comparison.
Only `1` enables this optimization. With `0` or an unset variable the driver
also skips both slab cache lookups, including on the global storage fallback.
Splitting a two-group axis divides the grid in half and requires a second
program bind and dispatch. The driver uses the slabs only if both fit the
instruction cache without private scratch and share the original argument
layout. Both see the full logical grid in the driver UBO. The last slab
reconstructs the original workgroup ID. A singleton axis skips the prefix.
Both packets belong to one hazard record and one fence. Indirect launches
retain the whole program. The native cache stores separate binaries for
each specialization and version 7 metadata for intervals, the partition axis and required ISAM prefixes.

### A830 intra-IB compute barriers

UCHE retention (`turnip`) is the shipped default. Set
`PIANO_DIRECT_UCHE_BARRIER=full` before starting the process to restore the
original framing. The first batch reads the option once. An unset variable
and every unrecognized value select the default
(`PIANO_DIRECT_DEFAULT_UCHE_TURNIP` in `direct_defaults.h`).
For a controlled comparison use the same signed binary in separate processes
with `PIANO_DIRECT_COMPUTE_DEPTH=2 PIANO_DIRECT_MAX_DISPATCHES=128` on both
sides. Change only the barrier option.

| Boundary | `full` | `turnip` |
| --- | --- | --- |
| Independent, eligible for enabled pipelining | No wait | No wait |
| State-only direct rebind | WFI, ME | WFI |
| Direct shader dependency or explicit compute barrier | Clean, invalidate UCHE, WFI, ME | WFI, invalidate CCHE, WFI |
| Same dependency with a pending storage image write | Same full sequence | Clean, WFI, invalidate CCHE, WFI |
| Blit boundary | Full sequence | Full sequence |
| Noninitial indirect launch | Full on dependency or driver copy, otherwise WFI; ME before the launch | Clean, invalidate UCHE, WFI; ME before the launch |

WFI and ME denote `CP_WAIT_FOR_IDLE` and `CP_WAIT_FOR_ME`. Pinned Mesa
`cecc0e96` treats shader storage, sampled and uniform reads as potential
CCHE reads. In `tu6_emit_flushes` the first WFI orders the register-like
`CP_CCHE_INVALIDATE`. The second implements the compute stage wait from
`tu_flush_for_stage`. Both stay in the stream. No separate CCHE invalidate
is needed with `CACHE_INVALIDATE7`. Treat every `PIANO_DIRECT_TEX_WRITE`
as potentially compressed for the A830 UBWC quirk, including borrowed
descriptors. Carry this condition through independent launches. A conflicting
no-copy alias through a different IOVA forces the full sequence even across
intervening CCHE barriers.

Indirect arguments are CP reads, and A8XX reads them without waiting for an
earlier WFI (Turnip `tu_flush_for_stage`), so every indirect launch, the first
one after the preamble included, has `CP_WAIT_FOR_ME` as the packet right
before `CP_EXEC_CS_INDIRECT`, as every indirect draw has before its draw
packet. Clean previous shader writes before a driver-UBO copy, then order the three copies with `CP_WAIT_MEM_WRITES`,
`CACHE_INVALIDATE7` and WFI before loading the UBO. The first launch still
calls the common preamble. Every IB still ends with `CACHE_FLUSH7` and the
timestamp clean. With compute tracing enabled, the host mock emits
`mock-pm4` per accepted primary IB. Its dwords include the preamble call
and tail, exclude nested bodies and retention NOPs, and count the timestamp
separately from plain cleans. A host decode verifies packet ordering only.
Check numerical output and performance on A830 before enabling by default.

The compiler supports 32-bit integer atomics and the unsigned 64-bit global
operations exercised by the logical SPIR-V fixtures. Signed 64-bit min/max,
texture arrays and mip chains, depth samplers, image atomics and GPU-authored
indirect commands remain outside this ABI. The c179 Direct device stores
CPU-encoded indirect commands in a Metal buffer and retains their resources.
At execution the worker reads the selected range after earlier work retires,
replays compute commands through ordinary dispatch, and drains the compute
window before a command marked with `setBarrier`. Blit copies and resets run
in command order. Optimization is a hint. The render replay helper returns
ordered draw blocks for the render encoder to issue. The ordered BR compute stream reuses
one private scratch reservation per layout. A growing reservation leaves its
old storage pinned through the last submitted fence that references it.

## Direct Metal scheduling and diagnostics

The c179 Direct worker merges compute passes, limits chunks to 64 logical
dispatches and submits up to four chunks before waiting for the tail. These
are the shipped defaults: a plain launch gets the measured Geekbench Metal
compute profile with no environment. The table below, including the Direct
compute row, lives in `direct_defaults.h` (the compute row in
`NativeAdrenoDirectShared.h`, which is copied alone into the Mesa and stage
trees), each with its evidence. Every option below stays as an override. The
following process options are independent unless kernel isolation is requested.

| Shipped default | Value | Override |
| --- | --- | --- |
| Direct compute in the hybrid Turnip frontend | on, except in `WindowServer` | `PIANO_METAL_DIRECT_COMPUTE=0` or boot arg `PIANO_METAL_DIRECT_COMPUTE=0` off; `=1` on (also for `WindowServer`) |
| UCHE barrier | `turnip` | `PIANO_DIRECT_UCHE_BARRIER=full\|turnip` |
| Pipelined dispatches | on | `PIANO_DIRECT_PIPELINE_DISPATCHES=0` |
| Pipelined passes | on (needs pipelined dispatches and merged passes) | `PIANO_DIRECT_PIPELINE_PASSES=0` |
| Compute depth | 4 | `PIANO_DIRECT_COMPUTE_DEPTH=1..6` |
| Dispatches per chunk | 64 | `PIANO_DIRECT_MAX_DISPATCHES=1..256` |
| Dispatches per single-encoder chunk | 64 | `PIANO_DIRECT_MAX_ENCODER_DISPATCHES=1..320` |
| Direct device (render frontend) | on, except WindowServer | `PIANO_METAL_DIRECT_RENDER=0\|1` (env or boot arg) |
| RT ray queries | on, except WindowServer (needs the device's ray-tracing fuse) | `PIANO_METAL_DIRECT_RT=0\|1` (env or boot arg) |

The Direct device and RT ship on (owner 12-15, Direct-first; GB7.1 Metal
9249 on the Direct device vs 4712 for a plain launch on the hybrid's Vulkan
device): in the hybrid bundle every process except WindowServer opens the
Direct device; unsupported encoder operations become Metal command-buffer
errors. `PIANO_METAL_DIRECT=1` also selects the Direct device,
`PIANO_METAL_DIRECT=0` still disables Direct entirely. The pure bundle
(`-DPIANO_NO_VULKAN_ICD`) opens the Direct device everywhere. Still off:
command joins and grid partition.
The compositor keeps compute off by default until its own drag A/B: its
vibrancy blur and CoreImage compute move only after that. Run
`direct-defaults` (suite `piano-direct-a830`) to check the table.

| Option | Effect |
| --- | --- |
| `PIANO_DIRECT_MAX_DISPATCHES=N` | Set the ordinary chunk limit from 1 through 256. Remainder regions can add physical launches. |
| `PIANO_DIRECT_MAX_ENCODER_DISPATCHES=N` | Override that limit for one compute encoder without blits when pass merging is enabled and command joins are off. Accepts 1 through 320. Defaults to the explicit ordinary limit or 64 when both are unset. |
| `PIANO_DIRECT_MERGE_PASSES=0` | Split at encoder and explicit barrier boundaries. The default (1) keeps the selected barriers inside the IB. |
| `PIANO_DIRECT_COMPUTE_DEPTH=1` | Wait after each chunk. At the default (4), adjacent committed single-IB compute buffers on the same queue can also pair. A Busy response retires the oldest accepted work before retry. |
| `PIANO_DIRECT_PIPELINE_DISPATCHES=0` | Set 0 to keep the idle and ME waits between independent direct launches; the default (1) skips them. Both shaders must fit in instruction cache and use neither scratch nor ray queries. Dependencies, indirect work, blits and isolation keep their selected barriers. Trace records include `dependency` and `pipelined`. |
| `PIANO_DIRECT_ISOLATE_KERNELS=name1,name2` | Cut before and after each listed AIR entry. A nonempty list forces depth one and disables merging for the process. |
| `PIANO_DIRECT_INLINE_POOL=0` | Give every inline copy a render encoder makes (`setVertexBytes:`, `setFragmentBytes:`) a buffer object of its own again, as before 12-19: four kernel calls on the encoding thread and three at completion for each. The default keeps the copies in standing slabs (`tooling/metal/c179/README.md`, "Inline bytes on the Direct device"). |
| `PIANO_METAL_DIRECT_STATS=1` | Report cumulative compute counts and timings at exit when the engine lock is available. Failed blocking waits also print the outstanding launch candidates, tagged by kernel fence and IB. |
| `PIANO_DIRECT_TRACE_COMPUTE=1` | Log pipeline masks, launch shapes, IB totals and retirement prefixes. This can materially perturb timing. |
| `PIANO_DIRECT_DUMP_ISA=DIR` | Dump each compiled ir3 compute variant to `DIR/<key>.isa` (ir3 disassembly), `DIR/<key>.stats` (ir3 stats, options and optional passes) and append one row to `DIR/index.tsv`. Unset = zero cost. |
| `PIANO_DIRECT_RD_DUMP=DIR` | Dump each Direct compute submit to `DIR/<pid>-<n>.rd` in Mesa's gzip freedreno `.rd` format (`cffdump` / `rddecompiler` compatible). Bounded by `PIANO_DIRECT_RD_DUMP_MAX_MB` (default `512`). Unset = zero cost. |

Missing Direct selectors are logged once per process for each `(class, selector)` pair, with the process, class and selector names, both to `stderr` and to default-level `os_log` under subsystem `com.unixnu.piano.direct`, category `missing`. Object forwarding still returns zero. An `MTLDevice` or `MTLDeviceSPI` protocol method without a donor implementation but with a superclass implementation gets an ARM64 logging trampoline that tail-calls the original superclass IMP with its return value and ABI unchanged. The first-hit set is thread-safe and does not allocate on later hits; `PIANO_METAL_DIRECT_STATS=1` reports its size as `missing_selectors` in the existing Direct exit line.

Waits remain mandatory before CPU-visible completion and other host work.
Every retired tag must match. An indeterminate submission or failed drain
keeps its owners alive and stops the connection. Imported slices are published
on first GPU use while outstanding. Only GPU-written slices need acquisition
after a verified prefix. Texture and auxiliary dependencies remain conservative.

Use `python3 tooling/metal/direct-a830/analyze-compute.py LOG --tag N` for a
CSV summary and the launches of IB N on stderr. Tags are engine-local. Use one
process and engine per log. The workload column follows Geekbench's stdout
markers, so capture stdout unbuffered and combine it with stderr. Static masks
describe compiled base pipelines. Dynamic masks include specialization and
alias fallback. The `pipelined` column counts encoded launches that skipped
the idle and ME waits. Older logs lack this field and contribute zero.
The byte columns count logical import ranges published and acquired, including
coherent mappings. They cannot establish cache-line traffic or DRAM bandwidth.
Trace waits count successful retirement calls even when they cover multiple
IBs. The exit profile also counts failed waits. Its microsecond fields measure
host wall time inside cache calls, Submit (including Busy attempts) and
WaitFence. They exclude scheduling and compilation, and can overlap GPU work.
The longest wait tag belongs to the last IB in its retirement prefix.
With both diagnostics enabled, `timed_waits` and `wait_ns` cover successful
prefix waits. The analyzer prints the prefix ending at the requested tag.
A prefix duration cannot identify one shader's execution time. The
`dependencies` count excludes first launches. Its `explicit_barriers`
subset includes boundaries requested by the encoder or a preceding blit.
Logs missing the new fields contribute zero to these columns.

## Hardware timing for Direct compute

Set `PIANO_DIRECT_GPU_TIMING` before process startup. Unset, `0`, and
unrecognized values use the ordinary IB, allocation and fence paths.
The two diagnostic modes operate on validated primary compute IBs,
including inline blit calls and both physical launches of a split grid.

* `1` preserves the inter-dispatch waits and overlap. It measures the
  group from its first launch to the next idle boundary. Each launch
  contributes to the launch and issue counts. A group is charged once
  to the last shader. Every participant in a multi-launch group counts
  toward `pipelined_group_launches`. A row with zero measured groups
  has no independent duration. Mean, lower median and maximum use the
  measured groups, which can include multiple shader keys.
* `2` also waits for idle immediately after every direct and indirect
  launch. Use this mode for isolated launch-to-completion intervals.
  It serializes the workload and changes overlap and cache behavior.

On A830 the 19.2 MHz CP counter starts at dword register `0x08e7`.
The 64-bit read uses two dwords and the 64B bit. See the pinned Mesa
`a6xx.xml`, `adreno_pm4.xml` and `tu_query_pool.cc` counter barrier.
A read waits for ME. Only an idle boundary followed by the Gen8
`CP_BARRIER(1)` makes it a completion measurement. Both modes start
after BR thread selection, inline the shared preamble, bracket its waits,
time each EXEC and cache packet, and drain the final group and cache
writeback. A CP memory-write wait precedes return to the kernel fence.
Neither mode is suitable for scoring.

The engine consumes only the contiguous prefix of verified retirements.
Up to 24 MiB of mapped samples hold 3,145,728 counter reads. Smaller
apertures or BO limits reduce capacity. A whole IB that would exceed
sample or packet capacity ends recording. That IB and all later work
use regular commands. The report lists skipped and invalid IBs.

At exit the Metal singleton or standalone engine prints the top 30
shader binaries to stderr. Set `PIANO_DIRECT_GPU_TIMING_OUT` to a
writable path for the same summary with all rows as TSV. Use a separate
file per process and engine. The key is the 64-bit variant key shared
with `PIANO_DIRECT_DUMP_ISA` and `PIANO_DIRECT_RD_DUMP` (first 64 bits
of the SHA-256 over the compile inputs and local workgroup size) plus
the reported resource fields. Times include packet
and timestamp overhead. The inter-IB gap includes kernel framing and
other work between samples. It cannot prove that other queues were idle.
Shader drain and issue times are components of the shader interval.
Cache time includes CCHE and cache-event issue plus idle waits directly
following cache operations without active shaders. Asynchronous clean
work can overlap a group drain in mode 1. Preamble and other state setup
also contribute to the wall span.

## ISA and command-stream capture hooks

Set these environment variables before process startup; leaving them unset
keeps both hooks off the compile and submission hot paths at zero cost:

* `PIANO_DIRECT_DUMP_ISA=DIR`: for every ir3 compute variant compiled in
  `compiler.c`, bypasses native shader-cache hits and writes:
  - `DIR/<key>.isa` — ir3's own `ir3_shader_disasm` output (matching
    Turnip's `IR3_SHADER_DEBUG=disasm`, including UBO/const layout and
    instruction stats footer).
  - `DIR/<key>.stats` — key/value shader stats (instruction, nop, `(ss)`,
    `(sy)`, stall, full/half register, `max_waves`, `constlen`,
    `branchstack`, local size, UBO/const dwords, ir3 options and Direct
    optional passes in effect).
  - `DIR/index.tsv` — one TSV row per variant (`key`, `label`, `local`,
    and the stats columns).
  `<key>` is the 16-hex-digit deterministic hash of the compile input
  (SPIR-V, entry, AIR ABI/specializations, ISAM mask, grid partition and
  local size), matching the `shader_hash` column of
  `PIANO_DIRECT_GPU_TIMING_OUT` and the `keys=` list in `.rd` submit
  markers so all three captures join directly.
* `PIANO_DIRECT_RD_DUMP=DIR`: writes each Direct compute submit to
  `DIR/<pid>-<n>.rd` using the Mesa-adapted gzip freedreno `.rd` writer
  (`DirectRdDump.{h,c}`, emitting `RD_CHIP_ID`, `RD_CMD`, `RD_TEST`
  submit marker with `<key>`s, non-overlapping `RD_GPUADDR` +
  `RD_BUFFER_CONTENTS` for every BO referenced by the IB, and
  `RD_CMDSTREAM_ADDR` per primary and retention IB). As with Turnip full
  captures, this waits for earlier submits before reading GPU-written data.
  A timeout skips the snapshot. Borrowed GPU-only views without a CPU
  mapping have an address record only. `PIANO_DIRECT_RD_DUMP_MAX_MB` bounds total on-disk
  output per process (default `512` MiB) and stops cleanly at the cap
  without leaving partial `.rd` files.

Both hooks resolve relative paths on first use. Use directories without
parent components or symlinks. Captures can contain application data.

Run `capture-hooks` (suite `piano-direct-a830`) to verify both hooks,
the size cap, warm-cache key joining, and unset-env zero overhead; set
`PIANO_DIRECT_CFFDUMP=/path/to/cffdump` to also run Mesa's `cffdump` on
each mock `.rd` file.

The host suite tests PM4, rollover, capped storage, grouping and output
with simulated ticks. To run the optional native code size checks, set
`PIANO_DIRECT_TEST_CAPTURE_DIR` to the local 1,944-call fixture directory.
The four-digit numbered `.input` files use two length-prefixed header
fields (chip, mask, grid part and reserved as four uint32 values, then
a uint64 trap) followed by the AIR translation cache payload. These
private compiler inputs are kept outside version control.

## NativeAdrenoMetal handoff

`NBDirectComputeEngine` exposes the in-memory pipeline and encoder API.
The frontend selects it by default (every process except `WindowServer`; `PIANO_METAL_DIRECT_COMPUTE=0` turns it off). A standalone
device lets the engine open and close its IOKit connection. A hybrid device
reserves an exclusive subrange of the IOVA aperture at device open (VA-only,
zero physical memory) and defers `create_if_enabled` until the first compute or
RT use so render/blit-only processes never allocate Direct BOs or scan the
Direct shader cache. The owner keeps the
connection and partition alive through teardown of all direct resources.
On an ambiguous transport failure the engine quarantines its mappings. The
owner should release that partition after closing the failed connection.

| Frontend entry point | Direct action |
| --- | --- |
| Device initialization | Use `create_if_enabled()` for a standalone device, or pass the legacy connection and its reserved `IovaWindow`. |
| Buffer creation | Wrap `new_buffer(length)`, placement views from `new_heap(length)`, or `import_host_buffer(bytes, length)` and use `contents()` for CPU access. |
| Texture creation | Wrap `new_texture_2d` or `import_texture_2d` and use `row_bytes()` for CPU copies. |
| Acceleration structures | Check `supports_raytracing()` and call `build_scene` to build resident BLAS and TLAS objects. |
| Compute pipeline | Call `new_pipeline(air, entry, threads, constants)` for specialized AIR or pass validated logical SPIR-V. Publish the resulting workgroup size and execution width. |
| Compute encoder | Bind buffers, inline bytes, acceleration structures, threadgroup lengths, textures and samplers, then record threadgroups, threads or an indirect dispatch. |
| Commit and completion | Use `commit()` and `wait()`. One fence covers every dispatch in the encoder. A validation failure leaves the batch unsubmitted. |

## Geekbench 7.1 compute fixtures

`kernels/gb71_compute.metal` contains original representative kernels for
the 11 Metal GPU subtests. Meson runs each shape through the Gen8 PM4 mock
and Apple Metal. The mock checks translated shaders, bindings, dispatch
dimensions, dependency barriers and fence retirement. The Apple tests
compare output buffers and textures with CPU references. The fixture
library is included in the signed release staging directory.

## Direct A830 ray tracing

`Engine::supports_raytracing()` and `NBDirectComputeEngine::supports_raytracing()`
read the device ABI's raytracing fuse flag. The direct compiler translates Metal
intersectors through SPIR-V ray queries and Mesa's NIR traversal pass. The
reflected acceleration-structure slot supplies a 64-bit header IOVA. Traversal
loads that header's root-node IOVA for Wave64 `OPC_RAY_INTERSECTION`.

`rt::build_scene` builds triangle and AABB BLASes and a single-level TLAS with a
CPU reference encoder. It uses the pinned Mesa hardware record definitions.
`AccelerationStructure::bind(slot)` supplies an `Engine` dispatch binding.
`NBDirectComputeCommandEncoder::set_acceleration_structure` records the typed
binding in the same slot table as `set_buffer` and `set_bytes`. Scene
geometry, instance records, and parent links share one BO, which the engine
retains with the dispatch through its fence. AABB leaves are encoded and checked
on the host. The shipped intersector kernels exercise triangle hits.

`trace_to_texture` in `intersector.metallib` uses `set_bytes` camera uniforms,
a triangle TLAS, and an RGBA32Float output texture in one `dispatch_threads`
call. The 19 × 11 grid exercises the two edge regions and corner region.
The mock checks the camera snapshot, resident TLAS, image descriptor and PM4
for every region. The Apple reference executes the same kernel and checks
each pixel against analytical ray-triangle results.

The release build signs the dylib and all three runners and stages them with
the metallib fixtures under `out/direct-a830/stage-arm64e/`. The arm64 build
stages the corresponding files in its `arm64/` subdirectory.

For the Step 3.6.23 handoff, relink both bundles against that arm64e build
and keep the signed, stripped `@loader_path` dylib from the Pure bundle
beside the bundles. Use that same dylib for the standalone tools. Copy
`piano-direct-metal-compute`, `piano-direct-metal-rt`, `piano-metal-baseline`
and the top-level `*.metallib` files from the fresh arm64e build into the
standalone directory. Generate relative `SHA256SUMS` manifests for both
directories. Supply the two directories as `bundle_stage` and `bench_stage`
to `tooling/release/stage-step36p16.py --step 23 --step22 STEP22_KIT`.
The producer checks that the standalone tools and both plugins share their
Direct code and BVH kernels. The driver and kernels must agree on the
single-leaf plan, which omits Morton sorting and uses primitive ID zero.

```sh
rt=out/direct-a830/stage-arm64e
"$rt/piano-direct-metal-rt" --mock --silicon-verify --bench --iterations 64
DIRECT_A830_SANITIZE=address tooling/metal/direct-a830/build.sh --test
DIRECT_A830_ARCH=arm64 DIRECT_A830_SANITIZE=address tooling/metal/direct-a830/build.sh --test
```

Mock verification validates the BVH bytes, PM4, retained IOVAs and fences.
On A830 hardware, `./piano-direct-metal-rt --native --silicon-verify --bench`
checks triangle distance, barycentrics, primitive IDs, instance IDs, masks
and the world-to-object transform. It runs a four-bounce path-tracing kernel
and reports rays per second, MRays/s and host-observed p50/p95/p99 dispatch
latency after verifying that fault, suspend and recovery counters stayed
unchanged.

## System-metallib batch inventory

`tools/direct-batch-compile.c` inventories the functions of an Apple system
metallib. Kernels use `piano_direct_translate_linked_air` and
`piano_direct_compile_air_spirv` with a 32x1x1 threadgroup, chip
`PIANO_GPU_CHIP_ID`, uche trap 0 and the A830 ray-tracing flag. Each vertex
and fragment function uses `gfx_translate_stage_air` and
`gfx_compile_native_stage` under the neutral single-sample profile. The
driver supplies zeros of the declared type to each indexed function constant, except
constant 125 (`MPSMaxBatchSize`), which receives 1: the MPS texture-slot indices derive
from it, and a zero batch size collapses every slot onto index 0, where the live write
arg and a live sample then collide. Apps always pass a batch size >= 1. Visible
function-table entries are recorded as SKIP. Each compile runs in a forked
child with a 10 s timeout. The TSV records the function's stage, result,
failing layer and error or, on success, the ir3 size and registers.
`tools/run-direct-batch-compile.sh` builds the host tools when missing, runs
SkyLight, QuartzCore, CoreImage and MPS in
that order and writes `results/<name>.tsv` plus `results/all.tsv`; archives
the AIR front end refuses (GPU binaries only) are recorded per file as SKIP.
