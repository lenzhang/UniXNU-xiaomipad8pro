# patches/k273: the 27.3 line's kernel patches

Applied by `tooling/k273/prepare-k27-tree.sh` to the xnu source of the 27.3 line's k27 tree clone (`out/k273/k27-tree/out/k27/xnu`),
on top of the k27 tree's series (xnu-12377 + 0001-0052 + `patches/k27` 0053-...). The configured k27 tree is never changed.

| Patch | What | Source |
|---|---|---|
| 0001-darwin26-syscalls.patch | The Darwin 26 system calls the k27 tree leaves as `nosys` (SIGSYS): pipe2 (148), dup3 (149), fchflagsat (214), getumask (215), aio_readv/aio_writev (246/247, ENOTSUP), fsctlat (249), guarded_ftruncate_np (352) | UniXNU `patches/xnu-12377/darwin26-syscalls.patch` at UniXNU 6ae5f831 (2026-11-09), unchanged; BSD-2-Clause-Patent (UniXNU contributors). It is in the series of UniXNU's macos-27.3-26C5035r profile, which runs this userland on xnu-12377. |
| 0002-k273-pipe2-retval-abi.patch | Return both pipe2 descriptors in the syscall return slots so 26C5035r libsystem_kernel can store them in the caller's array. | Piano |
| 0003-k273-pipe2-clofork.patch | Report `FD_CLOFORK` from `fcntl(F_GETFD)` when the descriptor already has `FP_CLOFORK`, as set by `pipe2(O_CLOFORK)`. | Piano |
| 0004-amfi-launch-constraint-data.patch | Supply the exec, caller platform and XPC launcher facts read by the AMFI of 26C60, 26C62 and 26C91, and export their getters. Capture the original caller before exec or spawn changes the process image. The launcher is xpcproxy, or launchd as process 1. | Piano; the process 1 rule and the exports from yzddmr6/onepluspad-2pro-macos `1fc9d07aac36b02e5de04624e9c4199b12de6b16` (APSL-2.0) |
| 0005-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch | `fcntl(F_SETFD)` and `F_DUPFD_CLOFORK` set and clear close-on-fork (a kqueue or a guarded descriptor keeps it), `fsctlat` honours `FSOPT_RESOLVE_BENEATH`, `fchflagsat` refuses `AT_UNIQUE`. Host check: `tooling/k273/test-fd-abi.py`; on the running kernel: `tooling/native/piano-abi-probe`. | yzddmr6/onepluspad-2pro-macos `d46d254b727d1f60556d5a55ee6577eb9ec80753` (APSL-2.0; `NOTICE-full-abi-1227.md`) |
| 0006-vm-copyout-shared-region-bounds-on-check-np-enomem.patch | Copy out packed shared-region bounds `(sr_base << 17) | ((sr_size >> 30) & 0x1ffff)` on 64-bit `shared_region_check_np` `ENOMEM` as Darwin 26 XNU does, so `26C91` `dyld` does not unpack uninitialised stack bytes after `libignition` runs on `Preboot`. | Piano (APSL-2.0) |

The Beta 1 collection's original keep set linked without the other UniXNU Darwin 26 KPI patches. The AMFI of the RC (26C60) and of
the releases after it (26C62, 26C91) adds live references to three existing Apple getters. The compatibility patch keeps the original launch type as the first byte and supplies
the three additional bytes from the exec path without changing the MAC hook or how its return value is handled.
`tooling/k273/test-launch-constraint-data.py` runs the patch's code against consumers of both layouts.
