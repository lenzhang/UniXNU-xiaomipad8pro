NAM2 part 8 with the push-reader fix (nested nam2-r4a branch `claude/nam2-p8-pushreader`, runtime 2605,
`PART_BYTES` 2 MiB, system Turnip df99ad09 = R4a + `inputs/turnip/0091`).

The tablet's fault at the qword the runtime pushes at bytes 8-15 (FAR part << 32, then 0 with the base
pushed 0; FSYNR0 0x80010 = a UCHE write) is Turnip's DGC preprocess shader storing its trampoline at
`tu_dgc_args.trampoline_addr` (bytes 8-15 of its push constants). On A7XX+ those push constants load
from SP_SHARED_CONSTANT_GFX, which the graphics CONST draw state group also writes, and the CP runs the
groups pending since the last draw when it reaches CP_EXEC_CS. A part that drew nothing (past a
GPU-written range) left its CONST group pending, so the next part's in-pass preprocess read the
application's push block as its arguments. Turnip 0091 disables the draw state groups (input attachment
groups excepted) before the in-pass preprocess dispatch. The part-fold value change is reverted
(each part pushes its first command again).

`scripts/test-icb-drawstate.sh` runs icb-check on the host peer with Turnip's RD dump and fails any
CP_EXEC_CS that runs with a group pending: 3,336 of 3,366 on ICD 4bfd3ee2, 0 on df99ad09.

    NAM2_BUILD_NAME=host-candidate-p8pushreader NAM2_GL_COMPILER_SOURCE=<abs>/tooling/metal/nam-ssbo-range/host/glcoreir/nam-gl-compiler.mm \
      ./build-nam2.sh --with-system-turnip build/turnip-pushreader/libvulkan_freedreno.dylib
    # the ICD: scripts/build-turnip-r4a.sh build/turnip-pushreader build/turnip-pushreader/libvulkan_freedreno.dylib
    NAM2_BUILD_NAME=p8pushreader-arm64 NAM2_GL_COMPILER_SOURCE=<same> bash ../part6/build-arm64.sh   # lavapipe lane

then `run-p8pushreader-host.sh` (the part-8 gates plus icb-drawstate), `run-p8pushreader-lavapipe.sh` and
`archive-p8pushreader.py` (tar + identities); all run from build/translator-rebase/.
