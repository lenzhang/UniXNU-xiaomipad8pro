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
They apply beneath `translator/` in the NAM2 source tree. The import for
this series is `5aa03bd7f7`, based on the adapter import `b77ab31d7`.
The R1 recipe and other files come from the NAM2 R1 lineage ending at
`b905b1b82`. The R1 candidate's runtime and semantics versions are 2599
and 2427, respectively.
