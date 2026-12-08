# Metal translator host migration

`pins.txt` records the upstream base, the locally rebased fork tip, and the
adapter and Mesa inputs. The fork tip is local until integrated in the fork.

In a metal2vulkan checkout, start a branch at the `translator` commit in
`pins.txt`, then run `git am /path/to/translator-rebase/fork/*.patch` in
filename order. The resulting tree includes the runtime source digest and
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

Apply `nam2-r4a/*.patch` in filename order on the R1-side checkpoint
`4f7d10dbf5`. Patches 0001–0023 carry the reflected argument encoder and the
R4a frontend. Patches 0024 onward carry the R3 inherited indexed ICB port,
the bounded caller-image cache, the compiler routes, and the compact tables.

From the candidate checkout, set `NAM2_GL_COMPILER_SOURCE` to the absolute
path to `tooling/metal/nam-ssbo-range/host/glcoreir/nam-gl-compiler.mm` in
Piano. Run `./build-nam2.sh --turnip` to build the arm64e frontend and Turnip
with the arm64 GL compiler companion in the same bundle. Use
`--with-system-turnip PATH` to link with the checked R4a ICD. The macOS
compiler path uses MTLCompilerService over XPC and accepts
`NATIVE_METAL_INPROC_COMPILER=1` for the explicit comparison.

The runtime uses the upstream plain, indexed and patch record prefix.
The extended header carries the refusal count. Inherited indexed buffers use
five masked topology streams, executed per command in order. The render
encoder supplies their bindings. A GPU-held range selects records into
scratch and supplies a reset record at each excluded index. Each topology
call executes one sequence. `scripts/build-desktop-probes.sh` builds the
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
The parts are still recorded one execute a stream, so a buffer of inherited
indexed commands costs five executes a command over its whole capacity, whatever
the range holds: that count, not the region, bounds such a frame now.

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
