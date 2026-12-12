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

## Verified host builds

Both lanes produced XNU tree `eceae78a0469589127b58d9b40a9226cb6200f7f`.
Reversing 0151 in either index restored the 0150 tree
`44314dee9c6cb70b0d2a58d40ce4fc4ab8174ca3`.

| Lane | Final kernel SHA-256 | Host test collection SHA-256 |
|---|---|---|
| beta1 | `a35c98bf85b74acf76b3c2f8638b42325a8893ca3bfa0388c3d612d9c5aceb8f` | `cade71dd3474f75157c368c4db3dfc868727657ed94e35525f0df4417eae8a1b` |
| 26c60 | `d0a0a8b426d1b1f2a666ddcdb2b3a15cd7b8658b1ffb14644d03b724548f25d6` | `4238bcb21f154b77a5a9cb7afce5dd49ab17185a363d2fbfe2cc8925f6a86f70` |

Each host collection linked 31 native kexts and one codeless bundle.
A repeat link resolved all 43,981 lookups across 1,586 distinct names
and matched the first collection and native symbol map. Each passed the
five checks in `tooling/kc/step36p24-fileset-features.json` using
`tooling/kc/check-fileset-features.py`. These checks cover section
ownership and branch targets. The standalone audit also read the
four-byte `piano-oryon-prime-pull` default of zero and checked the
`_piano_cpuidle_enter` instructions against 0150.

The collection hashes identify unsigned host tests. Device behavior
remains untested by this build.
