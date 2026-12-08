NAM2 part 8 with the part-fold fix (nested nam2-r4a branch `claude/nam2-p8-partfold`, runtime 2604,
`PART_BYTES` 2 MiB). Each part past an execution's first used to push its first command at
`IndirectBase`, the high word of the 8-byte pair whose low word is the sequence index (0 in the push
bytes); the Adreno 830 dereferenced that pair: FAR = part << 32 (0x8dd00000000 at 2,269 a part,
0x46e00000000 at 1,134). Every part now pushes 0 there; a command-owned buffer of more than one part
over a GPU-written range is refused (Capacity). `scripts/test-icb-hostsim.sh` holds the pair to 0 for
every execution (fails on the part-8 bundle with exactly those two addresses). Built with:

    NAM2_BUILD_NAME=host-candidate-p8partfold NAM2_GL_COMPILER_SOURCE=<abs>/tooling/metal/nam-ssbo-range/host/glcoreir/nam-gl-compiler.mm \
      ./build-nam2.sh --with-system-turnip <part-8 bundle's libvulkan_freedreno.dylib (4bfd3ee2)>
    NAM2_BUILD_NAME=p8partfold-arm64 NAM2_GL_COMPILER_SOURCE=<same> bash ../part6/build-arm64.sh   # lavapipe lane

then `run-p8partfold-host.sh`, `run-p8partfold-lavapipe.sh` (host gates) and `archive-p8partfold.py`
(tar + identities); all run from build/translator-rebase/.
