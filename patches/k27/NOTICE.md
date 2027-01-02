# k27 third-party patch notices

These k27 deltas adapt the listed revisions of [UniXNU](https://github.com/UniXNU/UniXNU).
Existing XNU source retains its Apple Public Source License headers. Files
introduced by an upstream patch retain their file-level license notices.

Patch 0101 adapts the idle CPU selector and validates SM8750 affinities from UniXNU-sheng `875bfbd3879d6118604339f5394d71c5fa52e22d`, `patches/xnu-12377/sheng-edge-prime-cpu.patch` (BSD-2-Clause-Patent).

Patches 0130-0134 import the discontiguous-physical-memory set that [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) runs on the same SoC and the same XNU (xnu-12377.121.6, the same droidvm and k27 baseline series): each diff is unchanged, its author and date are kept, and the source revisions are listed below. The first, second, fourth and fifth are rponeawa's contributions to UniXNU/UniXNU under BSD-2-Clause-Patent (their XNU-derived code is APSL-2.0, as this series); the third is that repository's own patch (BSD-2-Clause-Patent; XNU-derived code APSL-2.0).

Patches 0164 and 0165 adapt [sqlsec/Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh) `7ad4c76`, `patches/xnu-x1e/0032-x1e-user-ssbs-default.patch` and `patches/xnu-x1e/0034-x1e-inner-shareable-normal-memory.patch`. That project is MIT licensed (Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors); those two XNU patches are APSL-2.0, as this series.

Patch 0210 and `tooling/k27/test-k27-mmap-align.c` adapt PR #124 at `5b9550c9cf16b5802c860c9fe8bde666c0acac55`,
`patches/xnu-x1e/0047-x1e-large-anon-mmap-natural-align.patch` and `tools/stage1-kc/test_x1e_mmap_align.c`.
They retain the project's MIT licence and Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors;
the patch has a `.license` sidecar and the host model has SPDX headers. The k27 names, file-backed exclusion and
overflow regression cases are Piano's additions.

Patch 0211 adapts [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)
`5c7882b42bf1229ce285d9f3b685d128a2216b25`, `kernel/patches/xnu-12377.121.6/local/libkern-resolve-virtual-thunks-in-OSMetaClassBase-_ptmf2ptf.patch`
(APSL-2.0, as this series; Copyright (c) 2026 yzddmr6 and contributors). The instruction match covers clang 21/23 with
BTI and deeper vtable offsets; the host test is `tooling/k27/osmemberfunctioncast/test_osmfc_host.cpp` with
`tooling/k27/test-k27-osmemberfunctioncast.py` (GPL-2.0-or-later). The patch has a `.license` sidecar.

Patch 0140 uses launchd ordering from yzddmr6/onepluspad-2pro-macos `afa79040fdaec9a2fbef19bb718f8410ef0c78a8`, `kernel/patches/xnu-12377.121.6/local/arm64-suspend-CPUs-only-once-every-CPU-is-up.patch` (APSL-2.0). Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. Piano uses its own VM checkpoint and readiness policy.

Patch 0189 adapts the launchd start and pending-wake verdict from yzddmr6/onepluspad-2pro-macos
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` under APSL-2.0. Copyright (c) 2026 yzddMr6 and contributors.
All rights reserved. [Source paths, revisions and test](NOTICE-full-idle-1227.md). This supersedes the readiness
policy in 0140 and the per-cluster level exception in 0182.

Patch 0186 adapts [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) `fde0d6e4c4d823eb2d64a14861ae45dbe18c915d`, `kernel/patches/xnu-12377.121.6/local/arm64-wake-when-a-cover-that-closed-during-sleep-opens.patch` (APSL-2.0, as this series): the arm step keeps whether the cover reads closed, and a cover that closes later counts too. Its interrupt part is not taken.

Patches 0197 to 0200 import from [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) (APSL-2.0, as this series; Copyright (c) 2026 yzddMr6 and contributors), `kernel/patches/xnu-12377.121.6/local/`: 0197 `config-adopt-macos-vm-options-and-encrypted-swap.patch` of `129356f7989673dd9fb6b5dd8068536587d4580c`; 0198 `vm-restore-macos-swap-budget-and-kva-bounded-compressor.patch` of `25bd3709ea3b059f11671b68b1bc1d6c13299927` and `39b76e8100ca1d1ad2550c09a141299c766e3121`, with Piano's floor; 0199 `vm-scale-compressor-free-reserved-limit-4k-parity.patch` of `62ecd36f740fd610535bebbc7d6dd2e15dec9c8c`, after `ea05de26ac7b14c9d0ed3940ce61e9c1f7581666`; 0200 `vm-build-the-footprint_suspend-sysctls-only-in-DEBUG-kernels.patch` of `d2bca96fff687ab6875790f2ed3b8900afb0db9e`. See `full-swap-1227.UPSTREAM`.

Patches 0205 to 0208 adapt [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (APSL-2.0, as this series; the new headers `piano_rpmh.h`, `piano_pdc.h` and `piano_ipcc.h` keep their own notice). [NOTICE-full-suspend-1227.md](NOTICE-full-suspend-1227.md) lists every source commit and path. Copyright (c) 2026 yzddmr6 and contributors. All rights reserved.

Copyright (c) 2026, UniXNU contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

## Source revisions

- 0120 [Host VM statistics](NOTICE-full-vmstats-1227.md) follows yzddmr6/onepluspad-2pro-macos (APSL-2.0). It replaces the former UniXNU `c5e492463fcd11ed65cd4cc6800e219af85ab94b` warning cap.
- 0121 Bound pmap removal batches. UniXNU [`1a28bc3`](https://github.com/UniXNU/UniXNU/commit/1a28bc300f918c8cc6888cd72e825bb2d6be659b).
- 0122 Use macOS pageout balance under jetsam. UniXNU [`5c6e178`](https://github.com/UniXNU/UniXNU/commit/5c6e17802241096708dcceb6781320294b479750).
- 0123 Scale macOS free-page caps for 4 KiB pages. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd), [`9f99f14`](https://github.com/UniXNU/UniXNU/commit/9f99f1450f8afa37ba3beab0c02a8b3b21628b64).
- 0124 Add a bounded in-core idle compressor. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd), [`9f99f14`](https://github.com/UniXNU/UniXNU/commit/9f99f1450f8afa37ba3beab0c02a8b3b21628b64).
- 0125 Qualify the PIPT I-cache fast path on every CPU. UniXNU [`06e5e42`](https://github.com/UniXNU/UniXNU/commit/06e5e42eb704cb53c72668173b0d83ea636bb691).
- 0126 Decode architectural CCIDX cache geometry. UniXNU [`1a28bc3`](https://github.com/UniXNU/UniXNU/commit/1a28bc300f918c8cc6888cd72e825bb2d6be659b).
- 0127 Warn on clean transitions before the inactive memory limit. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd).
- 0128 Keep sealed submaps nested on plain protection no-ops. UniXNU [`400dbbb`](https://github.com/UniXNU/UniXNU/commit/400dbbb5c94d4e2c3df11916c88f4f1029a8bbcd).
- 0129 Warn system processes entering the stuck aging band. UniXNU [`06e5e42`](https://github.com/UniXNU/UniXNU/commit/06e5e42eb704cb53c72668173b0d83ea636bb691).
- 0130 A memory window with excluded ranges. [onepluspad-2pro-macos `0824648`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/08246480dbe0814dc4caf16e157fcc8b06a7b502), `kernel/patches/xnu-12377.121.6/local/feat-macos-memory-window-kernel-policy-and-GPU-stack-work-fo.patch`: the rebase of UniXNU [`8542980d`](https://github.com/UniXNU/UniXNU/commit/8542980d02b4d2cc5c32ee3542de1760b2562aac), `profiles/os/macos-27.3-26C5035r/patches/xnu-12377/window-memory-excluded-ranges.patch`.
- 0131 DRAM outside the kernel's window becomes VM memory. [onepluspad-2pro-macos `0824648`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/08246480dbe0814dc4caf16e157fcc8b06a7b502), `kernel/patches/xnu-12377.121.6/local/feat-macos-DRAM-outside-the-kernel-s-window-becomes-VM-memor.patch`: the rebase of UniXNU [`8542980d`](https://github.com/UniXNU/UniXNU/commit/8542980d02b4d2cc5c32ee3542de1760b2562aac), `profiles/os/macos-27.3-26C5035r/patches/xnu-12377/window-outside-memory-adoption.patch`.
- 0132 Retain split outside-memory ranges from the loader (16 to 128 runs). [onepluspad-2pro-macos `0824648`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/08246480dbe0814dc4caf16e157fcc8b06a7b502), `kernel/patches/xnu-12377.121.6/local/fix-retain-split-outside-memory-ranges-from-the-loader.patch`: UniXNU [`0a78e874`](https://github.com/UniXNU/UniXNU/commit/0a78e874bd41308621b15c78d1adb6ba9c0213bd).
- 0133 Probe every page in loader-listed outside memory. [onepluspad-2pro-macos `0824648`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/08246480dbe0814dc4caf16e157fcc8b06a7b502), `kernel/patches/xnu-12377.121.6/local/vm-probe-every-page-in-loader-listed-outside-memory.patch`: UniXNU [`0282fdd9`](https://github.com/UniXNU/UniXNU/commit/0282fdd9322527e8ceb39e68151504b3a59a8e47).
- 0134 Distinguish DDR banks, reserved holes and allocated outside pages. [onepluspad-2pro-macos `0824648`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/08246480dbe0814dc4caf16e157fcc8b06a7b502), `kernel/patches/xnu-12377.121.6/local/arm64-distinguish-DDR-banks-reserved-holes-and-allocated-out.patch` (the repository's own patch of 2026-11-26).
- 0156 AppleDouble. Only `config_appledouble` from `yzddmr6/onepluspad-2pro-macos` `bb625f3ca7d6757addf1d1fbf52e2f51b949ccaf`, `kernel/patches/xnu-12377.121.6/local/config-take-the-rest-of-the-options-a-Mac-s-kernel-has.patch` (APSL-2.0, Copyright (c) 2026 yzddmr6 and contributors).
- 0164 Start EL0 threads with PSTATE.SSBS=1. sqlsec/Snapdragon-Hackintosh [`7ad4c76`](https://github.com/sqlsec/Snapdragon-Hackintosh/commit/7ad4c767de76f00c24f1a2bb7c5a42847626f017), `patches/xnu-x1e/0032-x1e-user-ssbs-default.patch`.
- 0165 Map normal memory Inner Shareable. sqlsec/Snapdragon-Hackintosh [`7ad4c76`](https://github.com/sqlsec/Snapdragon-Hackintosh/commit/7ad4c767de76f00c24f1a2bb7c5a42847626f017), `patches/xnu-x1e/0034-x1e-inner-shareable-normal-memory.patch`.
- 0172 Fast EL0 Mach time traps. Adapted from snwct's [yzddmr6/onepluspad-2pro-macos `397ba248`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/397ba248a5d08c67629e6df9cad98dafbc975bf2), `kernel/patches/xnu-12377.121.6/local/arm64-el0-timebase-fasttrap.patch` (APSL-2.0).
  The corresponding host model in `tooling/k27/timebase-fasttrap-host.c` is from the same commit (BSD-2-Clause-Patent).
- 0179 One second for a core to stop for a stackshot. The case is yzddmr6/onepluspad-2pro-macos `a494f515` (boot argument `ml-timeout-debug-ack=0`); the changed default is our own.
- 0204 The system cache's slices from early boot. yzddmr6/onepluspad-2pro-macos `13545f410eb7035822f2293e47d4bcba614d79aa` (the CPUs' slices), `e85bb83839f373b80b831a8229f9edf766ffb91d` (the GPU's) and `10d369a6541d133ee72262ae66ddccda498ff5d8` (ISLAND1's views), read at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `kernel/patches/xnu-12377.121.6/local/`, APSL-2.0, 2026 yzddmr6. Piano's changes are in the header of `osfmk/arm64/piano_llcc_slices.h` and in [NOTICE-full-cache-1227.md](NOTICE-full-cache-1227.md).
- 0210 Naturally align large anonymous `PROT_NONE` mappings. sqlsec/Snapdragon-Hackintosh PR #124 at [`5b9550c`](https://github.com/sqlsec/Snapdragon-Hackintosh/commit/5b9550c9cf16b5802c860c9fe8bde666c0acac55), `patches/xnu-x1e/0047-x1e-large-anon-mmap-natural-align.patch` and `tools/stage1-kc/test_x1e_mmap_align.c` (MIT, 2026 sqlsec and the Snapdragon Hackintosh contributors).
- 0211 Resolve virtual member function thunks in `OSMemberFunctionCast`. yzddmr6/onepluspad-2pro-macos [`5c7882b`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/5c7882b42bf1229ce285d9f3b685d128a2216b25), `kernel/patches/xnu-12377.121.6/local/libkern-resolve-virtual-thunks-in-OSMetaClassBase-_ptmf2ptf.patch` (APSL-2.0, 2026 yzddmr6 and contributors).
- 0215 to 0221 and 0223, 16 KiB pages for 64-bit processes. yzddmr6/onepluspad-2pro-macos `6b9e2943`, `f30a19bc`, `039621fc`, `79329200`, `8b334281`, `8b97e744` and `e6a31a8b` (APSL-2.0, 2026 yzddmr6 and contributors). One row per file in [NOTICE-16k-pages-1228.md](NOTICE-16k-pages-1228.md).
- 0227 The CPUs start one at a time. yzddmr6/onepluspad-2pro-macos [`d6047ce`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/d6047cebe0b1a6c67625f7049b8ea8469be66189), `patches/local/arm64-start-the-CPUs-one-at-a-time.patch` (APSL-2.0, 2026 yzddmr6 and contributors); the comment is ours.
- 0231 to 0235, shorter ways through the kernel. teyuu5757/Surface-X2-Hackintosh [`069e8fd`](https://github.com/teyuu5757/Surface-X2-Hackintosh/commit/069e8fd2950f99d469ee5ac67f26ace2b77c15e0), `kernel/patches/surface-desktop/` (APSL-2.0, 2026-2027 teyuu5757 and the Surface X2 Hackintosh contributors). The comments are ours.
  - 0231: `0012-a-processor-that-waits-keeps-its-cache.patch`.
  - 0232: `0033-a-wait-of-a-few-microseconds-is-no-sleep.patch`.
  - 0233: `0034-parent-and-child-copy-pages-without-sleeping.patch`; a page in the laundry is excluded as well.
  - 0234: `0027-the-accounts-of-time-without-atomic-instructions.patch`; the reader's fence is ours.
  - 0235: `0024-the-other-cores-are-told-only-what-they-need.patch`; changed for entries that already have the rights and for contiguous runs.
  - The merge of the kernel's files at the link (`tooling/kernel/native-make.sh`) follows its `kernel/build-xnu-x1e.sh` (two linker options, no text taken).
- 0240 The cache is written back when many pages stop being cacheable. yzddmr6/onepluspad-2pro-macos [`9245ff50`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/9245ff50d5b63890fdcf7eff389dc01bf01b9d99), `vm-write-the-cache-back-when-many-pages-stop-being-cacheable.patch`, with [`a07175ce`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/a07175ce5915b5e4757230933160bcc228da6faa) (one pair of barriers for 64 pages). APSL-2.0, 2026 yzddmr6 and contributors.
- 0241 A program's signed pointer is checked without a trap. yzddmr6/onepluspad-2pro-macos [`8f4911fb`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/8f4911fbf1dc81de8ded04777ffabff7de4f35bb), `arm64-check-a-program-s-signed-pointers-without-trapping.patch`. APSL-2.0, 2026 yzddmr6 and contributors.
- 0242 What a program writes past a mapped file's end is clean once synced. yzddmr6/onepluspad-2pro-macos [`7382ae60`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/7382ae606027326489fbb870d8b1f0056b5e12bf), the change to its patch of 16 KiB pages for programs; `tooling/k27/user-pages/test_page_ends.c` as of that commit (BSD-2-Clause-Patent). APSL-2.0, 2026 yzddmr6 and contributors.
- 0243 A compressed file that could not be read is asked again. GuangYiDing/OPPO-Pad-Mini-macOS-Release [pull request 522](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/522) (APSL-2.0, 2026-2027 GuangYiDing and contributors), open when it was read; the comments are ours.
- 0244 External power ends the low battery condition. yzddmr6/onepluspad-2pro-macos [`fb8f5aa1`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/fb8f5aa1b41fcd0dc588c422f5bfd74ee7369a8f), `pmrd-external-power-ends-the-low-battery-condition.patch`. APSL-2.0, 2026 yzddmr6 and contributors.
- 0245 A question who holds a queue names no owner. GuangYiDing/OPPO-Pad-Mini-macOS-Release [pull request 282](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/282), its patch 0054 (APSL-2.0, 2026-2027 GuangYiDing and contributors), origin yzddmr6/onepluspad-2pro-macos `529fb4024`. Takes out the part of 0156 for `bsd/kern/kern_event.c`.
- 0246 The switches of the kernel's own tests only with DEBUG. yzddmr6/onepluspad-2pro-macos [`1582f39d`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/1582f39d5762bfa54a86dcb3a6276072b23d79f2), `sysctl-build-test-switches-anybody-can-write-only-for-DEBUG.patch`; its part for `vm.footprint_suspend` was 0200 here. APSL-2.0, 2026 yzddmr6 and contributors.
- 0247 The clusters are counted on a CPU without SME. yzddmr6/onepluspad-2pro-macos [`2c4f1b11`](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/2c4f1b1198178f973528427fc39d313d0c183fc2), `pthread-say-how-many-clusters-there-are-on-a-CPU-without-SME.patch`. APSL-2.0, 2026 yzddmr6 and contributors.

yzddmr6/onepluspad-2pro-macos at 8ba1bacd308cd8c9f370867ffa0f331450a854c4

* `9b2322938c7506d9e78bb9fc5c4ef1160293f4bc` and `0956dd10b5876157e260d8e8125748e267a17bc2` — `kernel/patches/xnu-12377.121.6/local/arm64-keep-the-panic-string-and-the-console-before-it-across.patch` and its `.license` → `patches/k27/0192-k27-n63-panic-calls.patch` and its `.license` (APSL-2.0, Copyright 2026 yzddmr6). Keep the checked frame walk and unslid addresses in Piano's existing BEGIN slot. `tests/kernel/test_panic_record.c` → `tooling/k27/piano-panic-record/test_full_log_calls.py` (BSD-2-Clause-Patent). Exercise the caller and truncation cases at Piano's record size.
