# Step 3.6.25 standalone kernels

Build both arm64e `DEVELOPMENT_ARM64_BCM2837` lanes from
`7d0448346a21b89c8e33c6cee207a42174acff12`. Use the matching mac17j
payload and `K273_PINS` from `tooling/repro` for each lane.

| Lane | Build | Pins | Final kernel SHA-256 |
|---|---|---|---|
| beta1 | 26C5035r | `pins.json` | `eec76d562043443ce6ed294eae13d6d31b1ab649400498210deef576b9072a17` |
| 26c60 | 26C60 | `pins-26c60.json` | `4658f393e6d0a6031a888077dbb25fd412787aa30d6d6b253c5925092b99ab41` |

Use a separate empty `K27_BUILD_ROOT` per lane. With the pinned inputs
and the Step 3.6.24 warning flags in `K27_BUILD_WARNING_FLAGS`, run

```sh
K27_TREE_TOP=66 PIANO_K27_GPU_TIER_WC=1 PIANO_K27_ARMDT_OPTIONS=1 \
  K27_BUILD_WERROR=1 python3 tooling/kernel/build-kernel.py --line k273
```

The ordered plan has 49 baseline patches and 100 repository patches
(3 k27-baseline, 83 k27, 4 k273, 9 ArmCpu and 1 ArmDTPlatform).
The driver applies 0073 for context and reverts it last, leaving 99
active repository patches. The patched XNU tree is
`9f4d48ffe4f8d946192020c36c9e42b026061bc9`. Both builds compiled and
force-loaded a fresh `libArmCpu.a` through 0009 with SHA-256
`d8cbb436ced4c94b27bf37a8e3ea1d12d9b69051616ae4763e091e89dacb44a6`.

Each final `mach.development.bcm2837` is 20,812,184 bytes. Verify it
with `shasum -a 256 -c SHA256SUMS` in the staging directory. The original
`kernel.build-record.json` records the digest of the larger
`mach.development.bcm2837.unstripped.noctf` intermediate in `kernel.sha256`.
