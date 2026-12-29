# Metal translator host migration

`pins.txt` records the upstream base, the locally rebased fork tip, and the
adapter and Mesa inputs. The fork tip is local until integrated in the fork.

The tree holds the two fork patches the Direct line applies, 0010 and 0011.
Fork patches 0001 to 0009 and the `nam2-r1` and `nam2-r4a` series are in git
history. [HISTORY.md](HISTORY.md) has the command that restores them into a
directory `$OLD`, which the steps below use.

In a metal2vulkan checkout, start a branch at the `translator` commit in
`pins.txt`, then run
`git am "$OLD"/tooling/metal/translator-rebase/fork/*.patch` in filename
order. The resulting tree includes the runtime source digest and
the golden hashes for semantics 2426. Git commit IDs depend on the
committer and timestamps.

Use the existing NAM reference recipe while the candidate is being
qualified. The candidate fork can be tested with the pinned toolchain
and commands in metal2vulkan's CONTRIBUTING.md.

## NAM2 R1

The `nam2-r1` patches carry the adapter's 15 runtime bridge patches, the
coherent uncached Shared-memory fallback, and the NAM2 version and tables.
Start at the adapter import `b77ab31d7` and import the metal2vulkan tree
under `translator/` after applying fork patches 0001 through 0007. The
resulting NAM2 import is `5aa03bd7f7`. Apply NAM2 patches 0001 through 0023
in order.
The R1 recipe and other files come from the NAM2 R1 lineage ending at
`b905b1b82`. After adding those files, apply 0024 to update the host floor
probe. The R1 candidate's runtime and semantics versions are 2599 and 2427,
respectively.

The final patches carry zero-control-point patch reflection, the iOS command
handler QoS, and the compact descriptor floor's profile and golden hashes.

## NAM2 R4a candidate

Apply `"$OLD"/tooling/metal/translator-rebase/nam2-r4a/*.patch` in filename
order on the R1-side checkpoint `4f7d10dbf5`. Patches 0001–0023 carry the
reflected argument encoder and the R4a frontend. Patches 0024 onward carry
the R3 inherited indexed ICB port, the bounded caller-image cache, the
compiler routes, and the compact tables.

From the candidate checkout, set `NAM2_GL_COMPILER_SOURCE` to the absolute
path to `tooling/metal/nam-ssbo-range/host/glcoreir/nam-gl-compiler.mm` in
Piano. Run `./build-nam2.sh --turnip` to build the arm64e frontend and Turnip
with the arm64 GL compiler companion in the same bundle. Use
`--with-system-turnip PATH` to link with the checked R4a ICD. The macOS
compiler path uses MTLCompilerService over XPC and accepts
`NATIVE_METAL_INPROC_COMPILER=1` for the explicit comparison.

The runtime uses the upstream plain, indexed and patch record prefix.
The extended header carries the refusal count. Inherited indexed buffers use
five masked topology streams, executed per part in command order. The render
encoder supplies their bindings. A GPU-held range selects its records densely
into scratch and counts them, and each part runs by that count through every
topology stream (Part 8). `scripts/build-desktop-probes.sh` builds the
`icb-check` pixel probe. With the A830 host peer built, run
`scripts/test-icb-hostsim.sh "$NAM" "$ICD"` to check the submitted record
order, scratch stream and sequence counts.

Run `bash "$KIT/run-glcoreir.sh" fixtures` with the NAM, Turnip, and
`nam-gl-compiler` together under `$KIT/nam` and the captures under
`$KIT/gl-fixtures`. The script opens that NAM with `NAM_TEST_BINARY`,
`NAM_TEST_ICD`, and a fresh `NAM_TEST_CACHE`. The `legacy` and `core`
window modes use `libgminject.dylib` and the `GMI_*` variables.

For `oop-compiler-check` without stress or transport options, require exit
status 0 and the line `PASS: oop compiler host`. The probe checks the
`MTLLibraryErrorDomain` domain and `MTLLibraryErrorCompileFailure` code
before printing the syntax diagnostic. Older probes print `refusal:` with
the compiler diagnostic. The current probe also prints
`PASS: MTLLibraryErrorDomain / MTLLibraryErrorCompileFailure`.

Part 4 ports the bounded local texture-table lowering from NAM2 R3b. The
regression fixture exercises an indexed texture field beside a sampler and
scalar data and checks that an overlapping load still refuses. Its successful
translation is recorded across all 15 committed profiles. The probe archive
includes both slices of `libgminject.dylib` and the sealed GL fixtures under
`gl-fixtures/`. Extract the bundle and probe archives and place the three
bundle executables together under the probe kit's `nam/` directory.

## Part 5 metallib census

The Part 5 patches let AIR metadata describe the whole array used to store a
packed vector and lower the scalar and vector bfloat-to-bool conversions.
The authored fixtures are in the engine inventory and golden tables for all
15 profiles.

The [host sweep tools](sweep/) measure per-function translation with the
A830 host peer and the R4a ICD. The worker compiles under the NAM
runtime's profile and links each stage alone. It uses default function
constants and requires `spirv-val` for both target environments. The
inventory preserves each discovered path, the selected version and the
SHA-256 of each input. The worker's output records typed first outcomes
and elapsed compilation and validation time.

```sh
sweep=tooling/metal/translator-rebase/sweep
"$sweep/build-worker.sh" "$NAM2_SOURCE/translator" "$SWEEP_BUILD"
python3 "$sweep/corpus.py" "$CORPUS" --system "$READONLY_273_ROOT" \
    --cache273 "$DECODED_273_CACHE" --scratch-list "$CAPTURE_PATHS"
python3 "$sweep/run.py" "$CORPUS" "$OUTPUT" \
    --worker "$SWEEP_BUILD/target/release/nam-metallib-sweep" --icd "$ICD" --shim "$HOST_SHIM"
python3 "$sweep/summarize.py" "$CORPUS" "$BASELINE" "$RESULTS" --after "$OUTPUT"
```

Mount each system or cryptex image read-only and pass its root with
`--system` in overlay order. Use the same corpus file for both sweeps.
Keep the OS libraries, captures and sweep results in local build storage.
The Part 5 delivery retains the signed bundle and probe kit layout,
including both injector slices and the fixture checksums.

## Part 7 bounded preprocess region

An execution over a range a buffer holds records every part of the buffer's
capacity, since only the GPU reads the range. GravityMark's indirect command
buffer inherits its buffers, so a part is a command through five topology
streams, about 5 KiB of preprocess each on Turnip: 559,240 parts asked 2731 MiB
of preprocess at once, past the driver's 1024 MiB per-object limit, on each of
its seven executions a frame. Patches 0070 to 0074 bound the region at the pool's
64 MiB (`Indirect::slots` parts) and run the parts in chunks into the same slots,
with the preprocess barrier the reuse owes before each chunk past the first. The
render pass objects carry the dependency of the subpass on itself in those
scopes. No host read of the range: the device reads it at execution.

The host test `a_gravitymark_execution_bounds_its_region_and_chunks_its_parts`
checks both shapes; the `icb-check` probe runs a 30,000-command buffer whose
parts outnumber the slots, and `scripts/test-icb-hostsim.sh` reads its stream.
The parts were still recorded one execute a stream, so a buffer of inherited
indexed commands cost five executes a command over its whole capacity, whatever
the range held: Part 8 closes that count.

## Part 8 inherited executions scale with their parts

An inherited indexed buffer over a GPU-held range copies every record, a part a
command through five topology streams: GravityMark's 559,240 commands recorded
2,796,200 generated-command calls an execution, seven a frame, and Turnip's
command streams for them filled the 4 GiB client window (pad1, part 7). Patches
0075 to 0081 compact the range's records on the GPU: `SelectInheritedDraws`
writes them densely, in command order, and their count, and the count kernel
writes each part's count from it in the same interruption of the rendering. A
part holds the most commands whose preprocess one stream answers at or under
2 MiB, as a command-owned buffer's does (2,269 on the R4a Turnip), and the
recording loop runs each part through the five streams by its count: GravityMark
records 1,235 calls an execution (8,645 a frame) where a part a command recorded
2,796,200, and the selection kernel writes the range's 144-byte records alone.
The parts still cover the capacity, since only the GPU reads the range, and the
scratch block holds the capacity's records.

The host test takes the shape at 1 KiB a sequence (2,048 commands a part, 274
parts through six slots, 1,370 calls); the `icb-check` probe's buffer returns to
300,000 commands with every thousandth command a triangle of a colour by its
thousand, and five GPU-written ranges (the scene's two commands, one across
parts, one from inside a part, one clamped past the commands, an empty one) read
their pixels back on lavapipe; `scripts/test-icb-hostsim.sh` counts 133 parts of
2,269 through five streams a leg on the host peer, 665 calls where a part a
command's 1.5 million exhausted the command stream.

The mask slots keep command order only for a buffer of one topology, as
GravityMark's is: the five streams run each part's records grouped by stream, so
a part that mixes topologies draws every triangle before every strip where Metal
keeps order (lavapipe showed the probe's strip and triangle so). The selection
kernel counts each pair of adjacent selected records of different topologies
into the buffer's header and `IndirectCommandBuffer::gpu_mixed_topologies` reads
it back; the runtime's README records the gap. The probe's four-command scene
is triangles, two records of one part in command order, with a third leg mixing
a strip and a triangle for the gap; the lavapipe lane's `icb-inherited` leg runs
the part-6 probe rebuilt with that pixel.

## Part 6 archive loading and shader census

NAM uses the translator's selected metallib range for regular function
lookup and the frontend's Core Image stitching path. The loader reads an AIR
slice's named Mach-O section and can also load a portable executable metallib
whose AIR and linkage agree across every GPU slice. Specialized archive
aliases keep their public names and select the original AIR entry. The
native GPU binaries and index-only archives still require portable shader
input to translate.

Rerun the Part 5 manifest against both workers and compare each existing
stage by its library hash and function index. The comparison also records
exports made visible by the newly loadable libraries. The corpus hashes,
signed bundle, probe archives and logs stay under local build storage.

The [legacy migration audit](legacy-bridge-audit.tsv) tracks source
coverage against the 116 byte-pinned patches and records outstanding
comparisons. The candidate uses the translator pin in `pins.txt`. Use the
original release for side-by-side qualification.

## Direct compute half precision

Direct advertises ShaderFloat16, round-to-nearest-even, denormal preservation
and signed zero, infinity and NaN preservation in `direct-a830/air/air.rs`.
With those controls the pinned translator's `lower/arith/ops.rs` uses
`f16_binary` for AIR half add, subtract and multiply. It narrows the held
operands, executes a half instruction and widens the result. Keep the
negative-zero addend of the non-contracting half product. This preserves
the sign of a zero product. The controlled AIR test checks the modes and
the actual SPIR-V result types.

`OpQuantizeToF16` has a separate contract. Direct's `native_half.h` checks
the unrounded magnitude before flushing tiny results to signed zero.
Only proven half operands can move through a rounding boundary. A
binary32 consumer of the same value keeps the original precision.
The NIR tests check rounding and the decoded `ir3-native-half` test
checks both widths in a single program.
