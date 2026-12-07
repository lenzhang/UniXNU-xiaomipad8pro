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
encoder supplies their bindings. `scripts/build-desktop-probes.sh` builds
`icb-check`, which verifies ordered submissions on hostsim and the selected
pixels on hardware.

The [legacy migration audit](legacy-bridge-audit.tsv) tracks source
coverage against the 116 byte-pinned patches and records outstanding
comparisons. The candidate uses the translator pin in `pins.txt` and the
original release remains available for side-by-side qualification.
