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

## NAM2 R4a source replay

Apply the `nam2-r4a` patches on the R1-side checkpoint `4f7d10dbf5`. They
carry the generic reflected argument-encoder port followed by the original
R4a 0001–0022 series. This checkpoint can compile
the Rust bridge and run the typed GL AIR tests. The Objective-C++ frontend
requires the R3 inherited-buffer ICB entry points, including the feature
answer `nmb_device_supports_icb`, for a linked R4a bundle.
