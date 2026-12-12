# Step 3.6.24 standalone kernel inputs

The two `DEVELOPMENT_ARM64_BCM2837` lanes use the same source. To reproduce
the 0150 recipe, export `b5625b8bdb69809585b4174518f5c52028cec37c` with
`git archive` into an empty build directory. Add just
`patches/k27/0151-k27-piano-oryon-prime-pull.patch` from
`e91c9edc52954da9f460ae1cf76f9c4250dec916` (SHA-256
`3620329b594c706b3b24a8719c264dc236f81c3818a3fcb534a74138c65a7192`).
Running the latter revision directly would also include ArmCpu 0009 and
change the native kext compiler wrapper.

Run `tooling/kernel/build-kernel.py --line k273` with the 0150 lane's
pinned inputs, WC and ArmDT options enabled, tree top 66, Werror and the
same warning flags. Use the mac17j payload with `pins.json` for beta1 and
`pins-26c60.json` for 26c60. Each lane has its own build root.

The ordered plan includes 49 upstream patches and 98 repository patches
(3 k27-baseline, 82 k27, 4 k273, 8 ArmCpu and 1 ArmDTPlatform). The driver
applies 0073 for context and removes its additions last. This leaves 97
active repository patches, including 81 in k27. Count held entries only
once when checking the two copies of the plan in each receipt.

Stage the final `mach.development.bcm2837` and the unmodified build record.
The record's `kernel.sha256` covers the intermediate
`.unstripped.noctf` file. Use `SHA256SUMS` for the staged executable.
