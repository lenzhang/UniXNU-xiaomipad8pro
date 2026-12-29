### 16 KiB pages for 64-bit processes (patches 0215 to 0223)

Repository: [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), read at the commits below. The patches
are APSL-2.0 (their `.patch.license` files), the tests BSD-2-Clause-Patent (their SPDX lines), Copyright (c) 2026 yzddmr6 and contributors.
Upstream paths of patches are under `kernel/patches/xnu-12377.121.6/local/`, Piano's under `patches/k27/`.

| Commit | Upstream path | Piano destination | Adaptation |
|---|---|---|---|
| `6b9e2943e3e7c56597d4931ef2dc99e86286291d` | `vm-lock-one-kernel-page-for-a-fault-in-a-map-of-larger-pages.patch` | `0215-k27-a-fault-locks-one-kernel-page.patch` | none |
| `6b9e2943e3e7c56597d4931ef2dc99e86286291d` | `vm-give-64-bit-processes-16-KiB-pages-again.patch` | `0216-k27-64-bit-processes-have-16-KiB-pages.patch` | takes out Piano's 0091 where upstream dropped its patch of the same purpose |
| `f30a19bc8f3868e3255f3e7c4ebf0ea50399281f` | `vm-keep-madvise-and-mincore-to-the-pages-their-callers-mean.patch` | `0217-k27-madvise-and-mincore-in-the-callers-pages.patch` | none |
| `039621fca2bc845db9735f733b89abdfd73b65b6` | `vm-show-user-space-one-page-size.patch` | `0218-k27-user-space-sees-one-page-size.patch` | converts five more counts of `bsd/kern/kern_sysctl.c` |
| `793292009758e120afe383320135e4160eef5475` | `vm-end-what-programs-map-on-a-page-of-theirs.patch` | `0219-k27-user-mappings-end-on-a-user-page.patch` | none |
| `8b3342810664c52aa95842d0475a821d13060b6f` | `ubc-read-zeros-after-a-file-s-end-in-the-process-s-last-page.patch` | `0220-k27-zeros-after-a-files-end-in-the-last-user-page.patch` | none |
| `8b97e7445787fa50753fddcfe4c07615040c7dd6` | `vm-keep-copies-between-maps-to-the-pages-of-each.patch` | `0221-k27-copies-between-maps-keep-to-each-maps-pages.patch` | none |
| `e6a31a8b9c05978945b5fa5eb74e79c1ba1416cf` | `tools/build` (`cs-native4k-threads=6` on the kernel's line; no code taken) | `0223-k27-16-KiB-page-signatures-hashed-on-six-threads.patch` | six threads are the kernel's default, no argument |
| `6b9e2943e3e7c56597d4931ef2dc99e86286291d` | `tests/kernel/test_fault_range.c` | `tooling/k27/user-pages/test_fault_range.c` | none |
| `8b97e7445787fa50753fddcfe4c07615040c7dd6` | `tests/kernel/test_page_ends.c` | `tooling/k27/user-pages/test_page_ends.c` | none |

Piano's own: 0222, `tooling/k27/test-k27-user-pages.py` and `tooling/k27/user-pages/test_user_calls.c`.

Read, nothing taken: `8d044f3712f5473a63eb397c92a821021cd3c4bc` (`firmware/ufs-loader/Transport.{c,h}`: 1 MiB in one command of that
repository's own UEFI driver for UFS). Piano's firmware loads through the vendor's UFSDxe, and DarwinBoot asks for a file in one read.
