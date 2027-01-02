# k27 patches for native piano

k27 = the k27 tree: xnu-12377.121.6 + the baseline series 0001-0052 (XNU 27.0.1, first brought up under a hypervisor). These
patches on top support booting the same kernel natively on piano at EL1. The table lists each patch's activation policy.

One tracked patch is not in the daily kernel series: [HELD](HELD) names it with the reason (no daily kernel was ever
built from 0073). The standalone driver and the legacy 27.3 relink apply it with the series and take it out
again last; `PIANO_K27_HELD_PATCHES=1` keeps it in the kernel.

The 27.3 line applies [`patches/k27-full-volume`](../k27-full-volume) after this folder: 0001 mounts Preboot before launchd and gives
launchd `DYLD_SHARED_CACHE_DIR`; 0002 makes AMFI's answer to launchd's dyld, and to nobody else's, allow that one variable, so the system
need not be Apple-internal (`lp-sip0` is 3, W-530). A device tree without the internal bit needs a kernel with 0002: its first use logs
`k27: launchd's dyld policy`. Host test: `tooling/k27/test-launchd-cache-dir.py`.

| Patch | What |
| --- | --- |
| 0053 | One kernel for the VM and the HLOS: the PSCI conduit comes from the ADT's `/psci` method; `XNU_VM_GUEST=0` (K27_VARIANT=native) only changes the fallback to SMC |
| 0054 | SM8750 MPIDRs: Affinity2 in the reset handler's and `ml_get_cpu_number`'s CPU lookups (prime cores 0x10000/0x10100) |
| 0055 | `pstore-console=<phys>`: the console mirrored into a RAM mailbox that survives a reset (11 copies; 0175 has the layout and the reader; the host's `tooling/native/xnu-log.py` does not decode 0175's layout yet) |
| 0056 | `piano-reset-after=<s>`: PSCI reset after N seconds, the Gunyah watchdog (32 s bite) as the backstop |
| 0057 | `piano-reset-to=bootloader`: the PMIC SDAM restart reason (SPMI arbiter v7, SID 0 byte 0x48 = 2) set at boot, so every reset lands in ABL fastboot |
| 0058 | pstore-console header stored 11 times too ("DBGR": signature, then {start, size} pairs; 27 of them since 0175): one decayed bit of the single size word had cut the log's tail |
| 0059 | On `!BSD` (IOBSD matching not finished after 30 s), every busy IOService with its clients and their state goes to the console: who holds the root up |
| 0060 | `piano-rtc=1` (`piano-rtc-offset=N`): the calendar starts from the PMIC RTC (PMK8550 RTC_RW, SID 0 PPID 0x061, read through the SPMI observer channel) plus the offset, else the SDAM offset cell 0x72; read only, `PEGetUTCTimeOfDay` asks it when ArmDTPlatform answers 0 (`docs/drivers/rtc.md`). Adds `osfmk/arm64/piano_rtc.h` = `package/PianoPower/PmicRtc.h`. Amended 2026-12-09: the SDAM cell is read until two reads in a row agree (`piano_rtc_read_offset`, at most 8, a failed read restarting the agreement; the single read tore and the boot calendar was 18-23 h behind until NTP), and a cell that never agrees or a sum outside [2026-01-01, 2100-01-01) takes the ADT's `piano-clock-floor` (`piano_rtc_pick`); host-tested in `package/PianoPower/tests/power_host.cpp` (`tooling/k27/build-native-piano-power.sh`). Amended 2026-12-09 (round 2): with `piano-rtc=1` a `STARTUP(EARLY_BOOT)` hook registers the RTC as ArmDTPlatform's board clock (`armdt_platform_clock_register(piano_rtc_clock_read, NULL)`, read only), because the platform never answered 0: its `getGMTTimeOfDay` answered the version-string build date less a day (16 h behind) and the `*secs == 0` hook never fired; the boot calendar is now count + SDAM cell, with the `piano-rtc:` lines from the first call |

| 0061 | `piano-cpuidle=N`: cpu_idle's WFI becomes a PSCI CPU_SUSPEND vote when the next timer leaves its min-residency (1 ret, 2 + cluster cl5, 3 + CPU subsystem ss3; OS-initiated mode for the domain states, last-man bookkeeping; ss3 only with the LLCC island slice reserved), exit-latency holds (`piano_cpuidle_latency_hold`), per-CPU counters (`machdep.piano_cpuidle`, a console summary every 60 s with the AOP's RPMh sleep counters), a PSCI/RSC/RPMh/LLCC probe (`piano-pm-probe=1`). Adds `osfmk/arm64/piano_pm.c`, `piano_pm.h` and `piano_pm_policy.h` = `tooling/k27/piano-pm/piano_pm_policy.h` (host-tested: `tooling/k27/test-piano-pm.sh`) (`docs/power.md` §2). PSCI VERSION/FEATURES (SMC32) are sign-extended since 2026-11-12 (NOT_SUPPORTED -1, not 4294967295; the index lines of 0062-0064 follow) |
| 0062 | `piano-sleep=1`: macOS's system sleep as suspend-to-idle: IOCPUSleepKernel parks the other CPUs in PSCI states, freezes them, and the boot CPU idles polling the wake sources (power key, cover, keyboard, USB-C, a timer); mach_absolute_time stops across it, the calendar is advanced; full wake with the reason claimed; the Gunyah watchdog across the whole path; the ADT's sleep-disabled overridden only with the argument; `piano-sleep-test` for unattended cycles (`docs/power.md` §3). `machdep.piano_sleep` is `CTLFLAG_KERN` since 2026-11-12 (kexts read it with `kernel_sysctlbyname`; the kernels built before answer them EPERM, `docs/policy.md` §2.4; 0063's context line follows) |
| 0063 | `piano-boot-guard=SECS`: the installed system's boot guarded. At EARLY_BOOT the restart reason bootloader and the Gunyah watchdog held (32 s bite), pinged every 10 s by a thread call that also checks every CPU still takes interrupts (a nop IPI each; one quiet for two ticks: PSCI reset); at SECS healthy when the exec of `piano-boot-guard-exec` (launchd) was seen: the reason back to normal, the pings go on, so a later hang restarts macOS; else a reset into ABL fastboot. Off with `piano-reset-after` (0056 keeps both); `piano-reset-to=bootloader` keeps the reason. The watchdog gets one owner (`piano_watchdog_hold/release/ping`; 0056, the guard and 0062 are holders, so 0062's wake window no longer turns it off under the guard). Tests `piano-boot-guard-ping=0`, `piano-boot-guard-test=hang-at=N`; `machdep.piano_boot_guard`. Adds `osfmk/arm64/piano_guard_policy.h` = `tooling/k27/piano-guard/piano_guard_policy.h` (host-tested: `tooling/k27/test-piano-guard.sh`) (`docs/boot-guard.md`) |
| 0064 | `piano-llcc-island-live=1`: ss3 (idle level 3, `piano-sleep-state=3`) decided on the LLCC ISLAND1 words (ATTR0 0x26841300, ATTR1 0x26841308, broadcast base, read only) read at each ss3 decision and each suspend's entry, not once at boot, so a slice PianoA830 programs later counts without `piano-llcc-island-ok=1`. `piano-sleep-cancel=1`: a driver cancels the suspend in progress from its kOff or PreSleep (`piano_s2idle_cancel`, or IOPMrootDomain's `"piano-sleep-cancel"` platform function with no link dependency; the window from `willNotifyPowerChildren` to the freeze): nothing is suspended, a normal wake with the reason `piano.cancelled`; `piano-sleep-cancel-test=N` for the test. Adds `osfmk/arm64/piano_s2idle_policy.h` = `tooling/k27/piano-pm/piano_s2idle_policy.h` (host-tested: `tooling/k27/test-piano-pm.sh`) (`docs/power.md` §3.6, §3.7) |
| 0065 | A failed contiguous kernel allocation gives its pages back ungobbled (no boot argument: a fix). `kmem_alloc_contig_guard()` takes the pages (`cpm_allocate()`, gobbled, counted as wired) before `kmem_find_space()`; when that fails (a full kmem range, or a size above `vm_map_kernel_max_simple_mappable_size()`, 2 GiB less a page) the error path freed them still gobbled: phantom wired pages (17:27, 8 GiB: active + inactive + free + wired 1.6 GiB above the RAM) and, once an IOPL wired one with `vm_object_iopl_wire_empty()`, the 13 GiB boot's `vm_resident.c:6226 Assertion failed: !mem->vmp_gobbled` (`vm_page_unwire` from `vm_page_do_delayed_work`). Now ungobbled with both counts fixed, and a size the map refuses is refused before the contiguous search (`docs/bringup-debugging.md` §6). Compile-checked with the native kernel's recipe for `vm_kern.o` |
| 0066 | `piano-boot-args`: the arguments beyond DarwinBoot's 1023 bytes in the ADT. Right after `SecureDTInit()` in `PE_init_platform(FALSE)` (before the tunables and any kext) the line's `piano-boot-args=NAME` selects `/chosen/piano-boot-args-NAME` (`=0` none; no selector `/chosen/piano-boot-args`), whose string goes after a copy of the line in a 4096-byte buffer next to `const_boot_args`; `PE_boot_args()` returns the copy, so every `PE_parse_boot_argn()` sees both. Inert without the property and the selector. One console line (`piano-boot-args: /chosen/NAME (P bytes): T bytes appended, boot-args M bytes (line L)`); `kern.bootargs` stays 1024 bytes, cut after the last whole argument; the stackshot keeps DarwinBoot's line. Adds `pexpert/arm/piano_bootargs_policy.h` = `tooling/k27/piano-bootargs/piano_bootargs_policy.h` (host-tested: `tooling/k27/test-piano-bootargs.sh`); the tools: `tooling/adt/boot_args.py` (`docs/bringup-debugging.md` §5.2). In the 27.3 line's kernel `kernel-k273-0066-s0001-native.macho` |
| 0067 | `cs-native4k-skip=1` (owner decision 2026-11-14; default 0) skips the native 4K code-signing pre-hash: a 16 KiB-page signature keeps its own checks (code directory, cdhash, trust cache) and is published without the 4 KiB table, and `cs_validate_hash` accepts its 4 KiB pages unhashed (NX for the page crossing codeLimit, as the hashed path), so those files' page contents are not checked against their signatures; one line `code-signature pre-hash skipped (cs-native4k-skip=1): N files, M MiB not hashed (P 4 KiB pages ...)` `cs-native4k-skip-report` seconds (120) after the first skip; it wins over the threads. `cs-native4k-threads=N`: the native 4K code-signing pre-hash (`cs_native4k_prepare`, `XNU_NATIVE_CS_HASH_CACHE`: on 4 KiB pages a 16 KiB-page signature is authenticated when it is added, the whole signed range read and SHA-256ed per 16 KiB block and again per 4 KiB page) in parallel and in large reads: the caller and N-1 kernel threads (1..16, at most the CPUs) claim chunks of `cs-native4k-read-kib` (default 1024) and read each with one `vn_rdwr` per buffer, verify every block and fill its 4 KiB slots; the first error stops everyone and is returned; nothing is published before every helper has finished without error (the one-thread pass's table and refusals). A helper without memory does not take part. Default (threads 1, no read size): the original loop. `cs-native4k-log=MiB`: a console line per signature of at least that size (`cs_native4k: NAME: K KiB (B blocks) in T ms, N threads, R KiB reads: ok 0; total ...`); counters `cs_native4k_prepare_count/_bytes/_ns`. Why: 27.3's dyld cache (87 LZBITMAP-compressed files, 6.9 GB of content) kept launchd in this loop ~37 s (`docs/boot-time.md` §9). Adds `bsd/kern/cs_native4k_policy.h` = `tooling/k27/cs-native4k/cs_native4k_policy.h` (the work split and the skip's accept rule; host-tested with real threads, ASan/UBSan and TSan: `tooling/k27/test-cs-native4k.sh`). Applied to the 27.3 tree's clone by `tooling/k273/prepare-k27-tree.sh` (patches past `K27_TREE_TOP`, 0066); kernel `kernel-k273-0067-s0001-native.macho` |
| 0068 | `piano-halt-trace=1` (default 0): `piano-halt: ...` console markers on the halt/restart path, to name what holds every restart into the 30 s `Halt/Restart Timed Out @IOPlatformExpert.cpp:884`: PEHaltRestart's entry and handlePlatformHaltRestart's return, each phase with its uptime, NVRAM sync, every priority client handler before and after, notifySystemShutdown's return, the halt/restart platform actions (count, each return, the end), the PM quiesce (quiescePowerTree's result, every quiesce-blocking IOPM request attached and retired with target and type, the request's retirement, the callback), the platform's haltRestart (class, `PE_halt_restart`, return), the PSCI SYSTEM_RESET/OFF call and its result if it returns; at the timeout `panicWithShutdownLog` (the phase that did not end) instead of the bare panic (`docs/halt.md`; `tooling/native/halt-trace-verdict.py`). Kernel `kernel-k273-0068-s0001-native.macho` |
| 0069 | `piano-psci-halt` (default **1**; `piano-psci-halt=0` off, the course before): ArmDTPlatform has no `haltRestart` and nothing sets `PE_halt_restart`, so every `PEHaltRestart(kPERestartCPU/kPEHaltCPU)` got -1 (PianoDwc3's reset then waited out the 30 s timer and panicked). At EARLY_BOOT, natively and only when unset, `PE_halt_restart` becomes PSCI `SYSTEM_RESET` for a restart and `SYSTEM_OFF` for a power-off, through `piano_psci_reset`'s conduit; the PMIC restart reason untouched; other types -1 as before. `machdep.piano_psci_halt` switches it at run time. The restart word: marked at `PEHaltRestart`'s entry and by `machdep.piano_restart_started=1` (PianoDwc3's reset writes it before its reason); once marked the boot guard's health decision does not write the restart reason (a `reset fastboot` at 170 s once lost its reason to the 180 s decision). Adds `osfmk/arm64/piano_halt_policy.h` = `tooling/k27/piano-halt/piano_halt_policy.h` (host-tested: `tooling/k27/test-piano-halt.sh`) (`docs/halt.md`, `docs/boot-guard.md` §3). Kernel `kernel-k273-0069-s0001-native.macho`. Amended 2026-11-30 (c15): `machdep.piano_restart_started`'s OID carries `CTLFLAG_KERN` — without it PianoDwc3's in-kernel `kernel_sysctlbyname` pre-mark failed with EPERM on every reset (`reset: no machdep.piano_restart_started (1)`); the user-space permissions unchanged, as on 0082/0086's kext-reached OIDs |
| 0070 | `cs-native4k-skip` accepts only the blobs it published (review M4 of 2026-11-14): the skip marks the blob it publishes without a table (`csb_native4k_hash_count = (vm_size_t)-1`, the table NULL / 0) and `cs_validate_hash` accepts unhashed only a marked blob; any other table-less native-4K blob is refused (tainted) as without 0067. With `cs-native4k-skip=0` (the default) nothing changes (`docs/boot-time.md` §9). Kernel `kernel-k273-0070-s0001-native.macho` |
| 0074 | Read-only union views of `/private/var/ngpu/app-library` before launchd, with `sheng-gpu-addon=1` and only when the source exists: our startup jobs in the App cryptex's `System/Library`, and the GPU plug-in in the OS cryptex's `System/Library/Frameworks` ([startup-jobs.md](../../docs/startup-jobs.md#the-graphics-drivers-place-the-os-cryptex-w-581)). Files without the link `FrameworksInOS/<name>.bundle` keep the plug-in in the App cryptex. |
| 0075 | User VA 47-bit (`piano-uva47`, default **1**; `piano-uva47=0` = the course before, for an A/B on one image): with `ARM_PARAMETERIZED_PMAP` (BCM2837.h) every user pmap (task, shared region, commpage) takes `pmap_pt_attr_4k_u47` (4 KiB, root level 0, 4 levels, valid mask from `T0SZ_HW` 17: 2^47, commpage nested at L1) and TTBR0 is its root (0010's one-entry L0 shim only for a level-1 root); the kernel pmap keeps the native 39-bit level-1 attribute; `pmap_user_va_bits` from the attribute; `MACH_VM_MAX_ADDRESS` 0x7FFFFE000000, `VM_USER_STRIP_MASK` and `machdep.virtual_address_size` from `T0SZ_HW` (47). `=0`: the native attribute, the shim and `arm64_pmap_max_offset_default` 0x7FFE000000 (y12k's 512 GiB). One console line `piano-uva47: user VA 47 bits (T0SZ 17, L0 root)` / `... 39 bits (piano-uva47=0)`. Why: Chrome's V8 sandbox (1 TiB + guards) and its WebGPU shared pages (LT-B8). Adds `osfmk/arm/pmap/pmap_uva47_policy.h` = `tooling/k27/piano-uva47/pmap_uva47_policy.h` (host-tested: `tooling/k27/test-uva47.sh`, an independent ARMv8 4 KiB walker; the built kernel: `tooling/k27/check-uva47-kc.py`; on the tablet: `tooling/native/vaprobe.c`). Applies on 0070 + 0074 (and 0071). Kernel `kernel-k273-0075-native.macho` |
| 0076 | Read-only `kern.piano_bootargs` on arm64 exports the full `PE_boot_args()`, including the 0066 ADT tail. The USB shell, USB network address, rotation and brightness sync helpers use it with a legacy fallback. Host tests run through [test-piano-bootargs.sh](../../tooling/k27/test-piano-bootargs.sh); the built kernel (or, with `--kc`, its collection): [check-piano-bootargs-kc.py](../../tooling/k27/check-piano-bootargs-kc.py) (`--baseline` on a 0075 kernel is the known negative). Applies on 0070 + 0074 + 0075. Kernel `kernel-k273-0076-native.macho` |
| 0077 | Selects Normal write-combining only for explicit WC mappings of validated R1 GPU reservations with `piano-gpu-tier=1` or `=2`. The reservations stay outside XNU-managed DRAM. The boot default is 0. The 27.3 preparer requires `PIANO_K27_GPU_TIER_WC=1` and uses its own clone by default. Building the CI kernel through `K27_TREE_TOP=0077` also selects the patch explicitly. [Host policy test](../../tooling/k27/test-piano-gpu-wc.py). **Retired on the unified memory line (0130-0137):** a run counts only below the window, and the probed window starts at the DDR base 0x880000000, so no run is selected with or without `piano-gpu-tier` ([host test](../../tooling/k27/test-k27-memory-kernel.py)); the patch stays in the series until the `-wc` variant and the tier readers go with the driver pools |
| [0120](0120-k27-host-vm-stats-newer-revision.patch) | HOST_VM_INFO64 returns the largest supported revision that fits. A 104-word macOS 27.3 request gets 62 words. Larger capacities still work and trigger the byte-count diagnostic on fresh samples. [Source](NOTICE-full-vmstats-1227.md) |
| 0121 | `piano-pmap-remove-batch=1` caps a remove batch at 128 leaf entries without crossing an L2 twig or the requested end. |
| 0122 | `piano-vm-pageout-balance=1` uses the macOS 27/36 divisors and skips the jetsam file-cache override. The compressor space and free-memory safeguards still apply. **Retired by 0197:** without `CONFIG_JETSAM` XNU has that balance itself, and the argument is gone. |
| 0123 | `piano-vm-4k-free-limits=1` scales the base reserve, minimum and target caps to 6800, 14000 and 16000 pages on runtime 4 KiB macOS. The argument is gone since 0199: the caps follow the page size. |
| 0124 | `piano-vm-idle-compress=1` starts a throttled 4 KiB worker on systems above 4 GiB with the compressor active and swap inactive. It checks pressure, hibernation and compressor headroom and exposes read-only counters. |
| 0125 | `piano-icache-pipt=1` selects regional invalidation only when every logical CPU advertises PIPT with a compatible line size. The required and eligible masks are read-only. |
| 0126 | `piano-cache-ccidx=1` reads the 64-bit CCSIDR layout only on CPUs advertising FEAT_CCIDX. The boot CPU reports activation through `vm.piano_ccidx_used`. |
| 0127 | `piano-vm-clean-warn=1` warns a self-reporting process at 80% of its inactive limit during active-state deferral, then once per additional 5% growth. An inactive limit write resets the watermark. |
| 0128 | `piano-vm-nested-noop=1` preserves a sealed user submap if the ordinary preflight passes and a plain R/RX request matches the existing protection. COPY and max-protection changes use the regular path. |
| 0129 | `piano-vm-idle-pressure-warn=1` sends a pressure warning to subscribed system processes at their inactive limit on entry to the stuck aging band. Delivery runs after the process-list unlock and leaves the current demotion schedule in place. |
| [0130](0130-k27-vm-window-memory-excluded-ranges.patch) | A memory window with holes (UniXNU `window-memory-excluded-ranges` as [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) rebases it on this same series; 0131-0134 follow, [NOTICE](NOTICE.md)). `/chosen/darwinboot-memory-excluded` (pairs) names ranges inside the window `[gPhysBase, gPhysBase + mem_size)` that are not memory the kernel may use (firmware keeps them). A page of one keeps its entry in the linear page array and never reaches the free list (it stays busy and on no queue), has no physical aperture mapping, is not taken by the boot allocator, and does not count: `max_mem`, `sane_size`, `vm.pages` and `pmap_valid_page()` leave the ranges out; `vm.pages_excluded` is their number of entries. The loader keeps `MAX(span / 64, 32 MiB)` behind the kernel free of them, and boot allocations that would reach one are a panic (both named). Console: `pmap: excluded memory 0x...`..0x... (N KB)` per range; `pmap_startup() N page entries, E of them excluded memory, U unused`. Without the property the kernel behaves as before. One memory line, one boot: the window comes from the boot loader's probe, no row per unit |
| [0131](0131-k27-vm-window-outside-memory-adoption.patch) | DRAM below the window becomes VM memory (UniXNU `window-outside-memory-adoption`, same rebase). `/chosen/darwinboot-memory-outside` (pairs) lists free runs below `gPhysBase` and inside the DRAM the device tree names; `/chosen/darwinboot-memory-outside-kept` what a driver still owns inside them. `memory-outside=0` leaves the memory alone. At EARLY_BOOT each whole page of what remains is mapped in the physical aperture and read once (`ml_memory_probe`): unless the read is refused (a synchronous external abort, which the platform error handler turns into that answer for the probing CPU only), it becomes an ordinary VM page, and `max_mem`, `mem_actual`, `sane_size` and `hw.memsize` grow by the bytes adopted. The span of the runs must lie below the window and be at most 4 GiB long (else nothing is adopted); its aperture addresses are taken below the kernel's static region. Console: `outside [0x...,0x...): N adopted, M refused` per run, then `memory outside the span: N pages adopted, M refused`. Without the property the kernel behaves as before |
| [0132](0132-k27-vm-retain-split-outside-memory-ranges-from-the-loader.patch) | 0131 keeps 128 outside runs from the loader instead of 16 (UniXNU 0a78e874) |
| [0133](0133-k27-vm-probe-every-page-in-outside-memory.patch) | 0131 probes every page of an outside run: a refused page is left alone and the rest of the run is still adopted (UniXNU 0282fdd9) |
| [0134](0134-k27-arm64-ddr-banks-reserved-holes-outside-pages.patch) | DDR banks, holes and adopted pages (onepluspad-2pro-macos' own patch). `/chosen/darwinboot-dram-banks` (pairs) makes `is_dram_addr()` bank-aware; `isphysmem()` and `phystokv_range()` know excluded ranges and adopted pages; `pmap_has_managed_page()` asks each side (an excluded page is not managed, an adopted one is); an outside table that fills is a panic instead of a silent drop; a refused probe counts only when the faulting instruction and address are the probe's own; `pmap_valid_page()` refuses an excluded page. DEVELOPMENT and DEBUG kernels: `memory-verify-high=PA` writes and reads back, twice, the first VM page the allocator hands out below the window and the first at or above PA (`VM allocation write/read passed: outside` / `...: new high`) |
| [0135](0135-k27-bootstrap-tables-29gib-64-pages.patch) | The bootstrap table pool (k27-baseline 0051's 48 pages) becomes 64 pages (256 KiB). start.s maps the kernel's mach header to the window's end twice (V=P and KVA) with one L2 page per GiB and one more for the header's offset inside its 1 GiB region, from a pool whose last page is the TTBR0 level-0 table: `3 + 2 * (GiB + 1)` pages for a window of GiB GiB. 48 held 21 GiB whatever the offset; the 24 GB unit's window (22 GiB from 0x880000000) takes 49 at worst and would have stopped in start.s before its first message. 64 hold 29 GiB whatever the offset. No boot argument; the pool is no longer a fact of a unit's size. [Host test](../../tooling/k27/test-k27-memory-kernel.py) |
| [0136](0136-k27-memory-kpi-managed-page-and-vm-pressure-calls.patch) | The memory KPI for the drivers (`osfmk/arm64/piano_vm_kpi.h`; the drivers' copy of the ABI is `package/include/PianoRam.h`). `piano_ram_page_managed(ppnum)` answers with `pmap_valid_page()`: a page of the probed window that is not an excluded range, or an adopted page of the DRAM outside it; firmware memory, carve-outs and refused pages answer false. `piano_vm_pressure_register(fn, ref)` takes at most 8 handlers; `piano_vm_pressure_unregister()` waits for a call in flight. The kernel notes a level change in `vm_pressure_response()` (`PIANO_VM_PRESSURE_LEVEL_CHANGE`) and a wiring fault about to wait for pages in the two shortage sites of `vm_fault.c` (`PIANO_VM_PRESSURE_WIRED_SHORTAGE`): each note is an atomic update and one wakeup, as the wakeups next to it. One thread of its own (`piano_vm_pressure`) calls the handlers in registration order, one at a time, with no VM lock held, with the level now (0 normal .. 3 critical); a handler may unwire memory and sleep, but must not wait for a lock a thread wiring memory may hold. No boot argument, and nothing is called until a driver registers. Read-only: `machdep.piano_vm_pressure_{level,handlers,changes,shortages,passes,calls}` and `machdep.piano_ram_{excluded_pages,outside_pages,outside_refused}` (what 0130 and 0131 told the VM, without the console). [Host test](../../tooling/k27/test-k27-memory-kernel.py) |
| [0137](0137-k27-memory-budgets-shares-of-managed-memory.patch) | The two memory budgets that were absolute numbers on the 16 GB unit become shares of `max_mem` (`osfmk/vm/piano_vm_budget.h`, plain C): k27 0124's idle compressor target and cap (3200 and 1024 MiB) and the compressor pool's in-kernel default, which was XNU's own ladder (16x down to 2x of `max_mem`) while the installed line pins 6 GiB with `vm_compression_limit=1572864`. The reference is the 16g window, 13308 MiB: `max_mem * 3200 / 13308` and `max_mem * 1024 / 13308`, and until k27 0146 made the pool the memory managed also the pool `max_mem * 6144 / 13308`, never below 2 GiB (0.46, which is 6 GiB to the byte only when the window is the reference's: the 16g unit's own 3,631,101 pages gave 6,866,520,039 B); a `vm_compression_limit` boot argument still pins the pool. Managed memory in MiB, then target / cap / pool: 5116 (today's 8g row) 1230 / 393 / 2361; 7264 (8 GB probed) 1746 / 558 / 3353; 11360 (12 GB) 2731 / 874 / 5244; 13308 (16g today) 3200 / 1024 / 6144, the regression identity; 15456 (16 GB probed) 3716 / 1189 / 7135; 23648 (24 GB) 5686 / 1819 / 10917. `piano-vm-budget` (default **1**; `=0` the idle compressor's numbers before this patch; the pool is `max_mem` under either value since 0146). [Host test at 8/12/16/24 GB](../../tooling/k27/test-piano-vm-budget.py) |
| [0139](0139-k27-memory-ledger-and-synchronous-reclaim.patch) | The memory ledger and the synchronous reclaim (the system memory policy, POLICY-system-memory.md 2.4 and 2.6, row L1+R1; the drivers' copy of the row is `package/include/PianoMem.h`). A handler registered by `piano_vm_pressure_register_bytes(fn, ref, cls)` returns the bytes it released; `piano_vm_pressure_register` and `_register_class` keep the ABI of 0136 (a handler that returns nothing counts 0) and the table takes 16 handlers (8). `piano_vm_pressure_reclaim(below_class, want_bytes)` runs the classes below the caller's own once, on the caller's thread, and stops when `want_bytes` are freed: one pass runs at a time on whichever thread holds the table's turn, the pass holds the table's lock only to read a slot and to end its turn (never across a call), a handler takes its own locks by try-lock only, and a call from inside a handler is refused and counted. `machdep.piano_mem` prints one row per driver that registers one (`piano_mem_ledger_register`): `client= reserved-va= backed= active= parked= volatile= held= tables= contiguous= peak-active= refused-iova= refused-memory= reclaimed= top=pid:bytes`; the row is the driver's own memory, filled from its counters, and the kernel copies it whole under the lock. `machdep.piano_vm_pressure_{reclaims,refused,freed}`. [Host test](../../tooling/k27/test-k27-memory-kernel.py) and `package/include/tests/vm_pressure_host.cpp` |
| [0142](0142-k27-relink-the-static-kernel-at-the-bottom-of-the-kernel-window.patch) | The static kernel links at the bottom of the kernel window, `0xffffffe001004000` (VM_MIN_KERNEL_ADDRESS + 16 MiB + 0x4000, the same offset in its 2 MiB block as the -64 GiB link `0xfffffff007004000` before it): the kernel image, the DRAM aperture and the outside-memory aperture (0131) lie below the low globals and the kmem window is `[LOW_GLOBAL_BASE + 8 MiB, VREGION1)`, ~47 GiB whatever the RAM. Fixes the 23.1 GB pad2 L0 panic in `kmem_range_init` (`hole 0x216768000 < size 0x55555554e41cc000`; REA-kmem-range-23g). `makedefs/MakeInc.def` small-memory defaults (the daily build passes the same address from `tooling/kernel/native-make.sh`; `tooling/kc/kc_layout.py` `LINK_BASE`); `pmap_virtual_region` splits region 3 around region 0 (region 4 below it); the outside aperture goes 4 GiB above the static region; the low globals' L1 entry gets its L2 page; panic `arm_vm_init: kernel image and physical aperture reach ..., above the kernel heap base` past a ~59 GiB aperture. Heap base and packed-pointer bases unchanged. Every change keys on the layout, so a -64 GiB kernel behaves as before. [Host check](../../tooling/k27/kmem-window-check.c) ([runner](../../tooling/k27/test-kmem-window-check.py)): before reproduces the panic's claim bit for bit, after +23.4 GiB free at 23.1 GB at every physmap slide. Not run on a tablet yet |
| [0143](0143-k27-print-the-kept-inherited-DMA-pairs-and-piano-inherited-dma.patch) | The loader's inherited-DMA outcome on the console (read only, no boot argument): `ml_adopt_outside_memory` first prints one `outside kept [0x..,0x..): inherited DMA` line per pair of `/chosen/darwinboot-memory-outside-kept` and one `piano-inherited-dma: <count|unknown|absent|malformed> N (0x..); outside kept: N pair(s), 0x.. bytes` line (the Final count DarwinBoot 0006 writes after ExitBootServices; 0xffffffff = unknown, the DXE heap then stays out), so one boot shows whether the DXE heap could be adopted. Host test: `tooling/kernel/test-outside-kept-print.py` (compiles the function out of the patch, pins both lines; `--kernel` checks a built kernel). Not run on a tablet yet |
| [0144](0144-k27-print-why-the-inherited-DMA-reads-answered-piano-inherited-dma-why.patch) | Why the loader's inherited-DMA reads answered as they did, on the console (read only, no boot argument): right after 0143's lines `ml_adopt_outside_memory` decodes `/chosen/piano-inherited-dma-why` (8 u32 DarwinBoot 0006 writes after its Final read when the ADT carries the zeroed 32-byte placeholder; firmware `InheritedDma.h` `ExtraRamWhyEncode`): `piano-inherited-dma-why: before <count|unknown> N <reason> <controller>; final ... a 0x.. b 0x..` (the first gate that answered -1 and the two register words that decided it, e.g. `device-running dwc3` with DCTL/DSTS and a `RUN_STOP/CSFTRST/DEVCTRLHLT` line), `stop <stopped|not stopped>, ufs <verdict> (N pauses), usb <verdict> (N pauses)`, `pil gate 0x.. (mpss, adsp, dma, adopted), finalize N; adsp before .., hand-off ..` and the raw `words`; or one line `absent` / `malformed N bytes` / `not written (0x..)` / `no /chosen`. The names are the firmware's. Host test: `tooling/kernel/test-outside-kept-print.py` (pins every line, checks the name tables against DarwinBoot 0006 number by number and decodes the records the firmware test encodes; `--kernel` checks a built kernel). Not run on a tablet yet |
| [0145](0145-k27-piano-boot-guard-retry-an-installed-boot-retries-a-guard-reset.patch) | An installed boot retries a guard reset before it parks: `piano-boot-guard-retry=N` (default 2, clamped to the pre-XNU 0x4A guard's MAX_FAILS; 0: off, today's course) and `data-persist=2` (every installed ESP macos entry; every RAM image is 0) gate it, the count of consecutive guard resets lives in PMIC SDAM `0x7100[0x4B]` (0x00 clean, `0x50 \| count` ours, anything else foreign and never written, read and written under 0097's SPMI bus word). A stuck CPU, a no-milestone verdict and the `hang-at` test (before the CPUs stop: no XNU code runs at the bite) print `piano-boot-guard: reset 1 of 2, reason normal, next boot: macOS` and write count + reason normal while the count is below N; from the (N+1)-th reset on, a foreign cell, a write that fails and a restart that began (0069's word) park with their own lines, so the park stays USB-recoverable. The healthy decision clears the cell (`retry count cleared`); `machdep.piano_boot_guard` gains `retry N/prev, resets prev`; a whole-system hang, a bite with the reason still bootloader and a panic never come through the retry. Design and the tablet gate: `docs/boot-guard.md` "The installed boot's retry". Host test: `tooling/k27/test-piano-guard.sh` (the retry policy under `-Werror` and the sanitizers, and 0063 + this patch give the host header byte for byte). Not run on a tablet yet |
| [0141](0141-k27-piano-boot-guard-dumps-what-every-CPU-was-doing-before-the-hung-CPU-reset.patch) | The boot guard's hung-CPU dump (diagnostic only, no boot argument, on with the CPU check): every CPU keeps a 64-byte heartbeat record (`osfmk/arm64/piano_guard_dump.h`), written by that CPU alone from `cpu_signal_handler_internal` (the IPI it took: time, interrupted PC and PSTATE, thread, idle thread or not, ICC_PMR/RPR/IGRPEN1) and around the idle entry (`cpu_idle`, `piano_idle_do`: level, PSCI power_state, inside or not). When the guard declares a CPU hung it prints, after the existing line and before the PSCI reset, a block of `piano-boot-guard: dump:` lines: a head, three lines per CPU, each under 200 characters (the hung one marked HUNG), the 0140 gate (level, in force y/n), ipi_sent/ipi_taken, and the SPMI word of the kexts (owner tag, holder thread and CPU, same hold as the tick before; read only). Nothing calls into another CPU. The lines go through `printf`, so `console_write` mirrors them at once into the pstore RAM mailbox (0055) that `read-xnu-mailbox` reads. Host test: `tooling/kernel/test-boot-guard-hung-dump.py`; format and mailbox in `docs/boot-guard.md` "The hung-CPU dump". Not run on a tablet yet |
| [0140](0140-k27-piano-cpuidle-psci-states-only-after-smp-bring-up.patch) | Historical CPU readiness check. 0189 removes the timer and the all-CPU precondition. Keep 0140 in sequence for the intervening patches. |
| [0146](0146-k27-vm-compressor-pool-stock-ladder.patch) | **Now the least the pool may be: 0198 has XNU's own ladder back and fits it to the kernel VA.** The compressor pool's in-kernel default is the memory managed itself: the one pool rule of `osfmk/vm/piano_vm_budget.h`, `piano_vm_compressor_pool_default(max_mem)` returns `max_mem` (plain C), at k27 0137's call site in `vm_compressor_set_size()`, whatever `piano-vm-budget` (the call is no longer under the switch). It is the pool XNU gives a kernel that is not for OSX. A segment is 69,632 bytes of kernel map for the copies of 16 pages of 4 KiB, so the pool holds every page of the unit but one in seventeen as ratio-1 copies and cannot run short before memory itself does: pad1 (14,872,989,696 B managed) 213,594 segments, pad2 (24,741,318,656 B) 355,315, both inside the 22-bit `s_cseg` (the E3 climb of 2026-12-10 took 242,435 and met k27 0137's 164,040). The pool is one kmem claim at init: 13.85 GiB on pad1 (18.85 with the stock freezer reserve of 5 GiB of configured swap) and 23.04 GiB on pad2, inside the kernel map's window of at most 47.99 GiB after 0142 with the zones (12 GiB) and kmem_io (1 GiB) beside it, which leaves 16.14 and 11.94 GiB (k27 0137's pool left 23.59 and 24.35); on the 8/12/16/24 GB table 29.99 GiB are left at the 5116 MiB row and 11.89 GiB at the 23648 MiB row. XNU's own OSX ladder (4x of `max_mem` on both pads: 854,376 and 1,421,261 segments) claims 60.4 and 92.2 GiB and would stop the kernel at `kmem_range_init` on every unit of the table, so the ladder is gone from `vm_compressor_set_size()` and `piano-vm-budget=0` cannot select it. `vm_compression_limit=N` (pages) still pins the pool to `N * 4096` bytes, whatever `piano-vm-budget`: the A/B control on one image; `piano-vm-budget=0` keeps only the idle compressor's fixed budgets, and the pool stays `max_mem`. Host test: `CompressorClaimTests` of [test-piano-swap.py](../../tooling/k27/test-piano-swap.py). Not run on a tablet yet |
| [0078](0078-k27-arm64-nojop-dwarf-unwind.patch) | Disables all four address PAC keys at EL0 for NOJOP threads to fix DWARF exception unwinding on FPAC CPUs. The four AArch64 EL0 vectors restore the enables before authenticating kernel pointers. The fix uses patch 0045's compile-time guard and is active once included in the kernel. [Host test](../../tooling/k27/test-arm64-nojop-unwind.py) |
| [0079](0079-k27-data-systemdata-root-data-volume-flag.patch) | `k27-data-systemdata` (default **1**; `=0` the course before): after the owner Data mount passes stage 4, `native_owner_data_prepare` calls `vfs_setmntsystemdata()`, so `/System/Volumes/Data` reports `MNT_EXT_ROOT_DATA_VOL` (`f_flags_ext` 0x1) as a Mac's Data volume does. Without it LaunchServices records the Data volume's bundles by `/System/Volumes/Data/...` and launches them by that path. Nothing on disk changes; `native_owner_data_systemdata` and one console line `k27: data systemdata N, f_flags_ext 0xX` record it. [Host test](../../tooling/k27/test-k27-data-systemdata.py) |
| [0080](0080-k27-boot-guard-orderly-reboot-restart-reason-normal.patch) | `piano-boot-guard-orderly` (default **1**; `=0` the course before): `reboot_kernel()`, the reboot(2) path of every orderly restart or power-off from macOS, sets the restart reason normal while the 0063 guard is still armed, once the milestone's exec was seen, unless `RB_PANIC`, `piano-reset-to=bootloader` or a restart has begun (0069's word: PianoDwc3's `reset fastboot` keeps bootloader). The restart is then marked begun. Before, a macOS restart in the guard's first SECS seconds landed in ABL fastboot (`docs/boot-guard.md` §8). Adds `osfmk/arm64/piano_orderly_policy.h` = `tooling/k27/piano-halt/piano_orderly_policy.h` (host-tested: `tooling/k27/test-piano-halt.sh`) |
| [0081](0081-k27-root-volgroups-paired-boot-volume-capability.patch) | `k27-root-volgroups` (default **1**; `=0` the course before): once 0079 has marked the owner Data mount, `getvolattrlist()` reports `VOL_CAP_FMT_VOL_GROUPS` in `ATTR_VOL_CAPABILITIES` for the root mount and for the Data mount, as APFS does for a Mac's boot volume group. CarbonCore's `IsPairedBootVolume()` reads exactly that bit of `/`; only then the Data volume's device is folded into the root's, the volume URL of `/Applications/X.app` is `/`, and LaunchServices records the bundle on the root volume by `/Applications/X.app`. `vfs_getattr()` is untouched, so the kernel's volfs root lookups and `bsdmgroot_bootable()` see the file system's answer. Nothing on disk changes. [Host test](../../tooling/k27/test-k27-root-volgroups.py) |
| [0082](0082-k27-piano-sleep-max-next-one-shot-timer-wake.patch) | `machdep.piano_sleep_max_next` (root-writable int, default 0 = none): a one-shot timer wake for the next suspend. Root writes S (10..600) and the next suspend attempt takes S as 0062's timer (wake reason `timer`) in place of `piano-sleep-max`, for that attempt only, whatever its outcome (woken, aborted, cancelled); 0 clears it; an arm no suspend took within 600 s is dropped; out of bounds EINVAL, without `piano-sleep=1` ENOTSUP. Unset, every suspend has `piano-sleep-max`'s timer and `machdep.piano_sleep` its format as before. Why: the installed profile has `piano-sleep-max=0` and no RTC alarm path, so no unattended sleep test could run on it (`docs/power.md` §3.3, §5). Adds `osfmk/arm64/piano_sleep_next_policy.h` = `tooling/k27/piano-pm/piano_sleep_next_policy.h` (host-tested: `tooling/k27/test-piano-pm.sh`; the boot argument's paths unchanged, on a read-only source through 0080: `tooling/k27/test-piano-sleep-next.py <xnu>`). Written against the 27.3 line's k27 tree through 0080 (the installed kernel's source, 0062/0064 as built on 2026-11-12); no file in common with 0081, applied after it. First numbered 0081 on `claude/sleep-next`, renumbered in combined6. Kernel `kernel-k273-0082-s0003-opt-native.macho` (0079-0082) |
| [0083](0083-k27-volgrp-ids-paired-boot-volumes-share-one-file-id-space.patch) | `k27-volgrp-ids` (default **3**; `=0` the course before, `=1` without the Data root's id): once 0079 marked the owner Data mount and while 0081 is on, the paired boot volumes share one file id space, as the System and Data volumes of an APFS volume group do on a Mac (measured: a System object reports inode + `0x0FFFFFFF00000000`, `/` reports 2, the Data root `0x0FFFFFFF00000002`, and fsgetpath, `/.vol` and openbyid find an object of either volume through the fsid of either). `vnode_getattr()` reports `va_fileid`/`va_linkid`/`va_parentid` of root union objects above the base; getattrlistbulk of a root union directory takes XNU's generic course and getdirentries64 rewrites `d_ino`; `VFS_VGET()` takes a reported id back for its mount; `vnode_getfromid()`, the `/.vol` lookup and `vfs_getbyid()` resolve group-wide (above the base the root union, 2 is `/`, any other id the Data mount). Why: with 0081 CoreServices resolved a root file's id through the Data volume and named an unrelated Data file (the id of `/System/Applications/Calculator.app` gave a bookmark path under `/Users`; `open -a Calculator` failed after a re-register). 0081's tunable loses its `static`. Nothing on disk changes. Adds `bsd/vfs/k27_volgrp_ids.h` = `tooling/k27/volgrp-ids/k27_volgrp_ids.h` (host-tested: `tooling/k27/test-k27-volgrp-ids.sh`; the kernel side on a read-only source through 0082, with the kernel's compile recipes: `tooling/k27/test-k27-volgrp-ids.py <xnu> --recipes <obj>/bsd/DEVELOPMENT`). Kernel `kernel-k273-0083-s0003-opt-native.macho` (0079-0083) |
| [0085](0085-k27-volfs-the-volfs-paths-of-macos-for-every-file-id.patch) | `k27-volfs` (default **1**; `=0` the course before): `/.vol/<fsid>/<id>` paths, as on a Mac. The bcm2837 config the kernel is built from left `config_volfs` out (macOS's `MASTER.arm64.MacOSX` has it), so namei never translated such a path and every one failed with ENOENT, for every id through every fsid (also 2 and plain Data ids), while `fsgetpath` of the same ids answered; 0083's group-wide course in `vfs_getrealpath_with_vp()` was never compiled. Spotlight, FileProvider, CloudDocs, CloudKit and DiskManagement build such paths. Adds `config_volfs` to `FILESYS_BASE`; namei's cross check (the translated path must name the vnode the id named) takes the root union's directory for the OS layer's directory of the same path (`k27_volgrp_volfs_same`, directories only): a directory both layers have is one directory to a lookup, while a child only the OS layer has reports the OS layer's directory as its parent id. `fsgetpath`, `openbyid_np`, `vfs_getbyid()` unchanged. Nothing on disk changes. [Host test](../../tooling/k27/test-k27-volfs.py) on a read-only source through 0083, with the 0085 kernel's recipes (`--recipes <obj>/bsd/DEVELOPMENT`, which must define `CONFIG_VOLFS`). 0084 is the its-mcq line's ArmCpu patch (patches/k27-armcpu); this one was numbered after it. Kernel `kernel-k273-0085-s0003-opt-native.macho` (0079-0083, 0085) |
| [0086](0086-k27-piano-sleep-rpmh-the-drv2-sleep-wake-sets-and-ss3.patch) | `piano-sleep-rpmh` (default **0**: nothing of it runs; `=1` on; `=2` also replaces a set found armed): the APPS RSC's DRV2 sleep / wake sets, written by the kernel at a suspend's freeze, and `ss3` from the boot CPU only after that. 0062's suspend never powers the CPU subsystem down and nothing wrote the SLEEP / WAKE TCSes, so every ACTIVE vote stayed in force through a sleep and the AOP's `aosd` / `cxsd` / `ddr` counters never moved. A driver registers {address, value asleep, value after the wake} during its kOff or PreSleep for the suspend in progress (`piano_rpmh_sleep_vote()`, or IOPMrootDomain's `callPlatformFunction("piano-rpmh-sleep-vote", false, owner, address, asleep, awake)`; at most 32 entries, one owner per address, the table empty again at the next sleep). After the freeze the boot CPU checks the gate (`piano-sleep-state=3`, OS-initiated mode, `piano-llcc-island-live=1` and the island reading reserved then, DRV2 version 3 with TCS 0-6, hardware solver off, no ACTIVE TCS busy, no set armed by someone else), writes sleep TCS 3-4 and wake TCS 5-6 (every write read back, the wake set armed first), wakes one parked CPU of every other cluster once more so that it asks for its cluster's state again (a CPU that was DENIED `cl5` while the others parked would never ask again), and its loop asks `ss3`; the parked CPUs ask `cl5` at most. Any doubt: nothing written, `cl5`, one console line after the wake. Both sets are disarmed right after every wake. No driver registers an entry yet, so the sets are empty (stage 1: `ss3`, its timer wake and the watchdog with every vote in place). `machdep.piano_rpmh_tcs` (root, read only): DRV2's TCSes with every armed or addressed command, the table, the last flush, the AOP's DDR statistics; `machdep.piano_sleep` gains the table size, flushes, refusals by reason and the `ss3` counters; `piano-sleep-wdt-test=N` leaves suspend N without watchdog pings. Adds `osfmk/arm64/piano_rpmh_sleep_policy.h` = `tooling/k27/piano-pm/piano_rpmh_sleep_policy.h` (host-tested on a model of DRV2's registers: `tooling/k27/test-piano-pm.sh`; where the flush and the disarm sit in the suspend, on a read-only source through 0085: `tooling/k27/test-piano-rpmh-sleep.py <xnu>`). Written against the 27.3 line's tree through 0085 (0062 / 0064 as built on 2026-11-12). Not run on a tablet yet. Kernel `kernel-k273-0086-s0003-opt-native.macho` (0079-0083, 0085, 0086) |
| [0087](0087-k27-piano-sleep-rpmh-the-wake-set-asks-for-a-response.patch) | `piano-sleep-rpmh` (0086), the command words of the two sets: the sleep set's commands are written without a response (MSGID 0x10008), the wake set's with the response required (0x10108), as Linux's rpmh-rsc writes them (`send_single`: "Wake sets are always complete and sleep sets are not"; the bus voter's default `tcs_wait` puts the response on a wake set's commit commands too), so the RSC ends the CPU subsystem's wake only once the AOP has taken the wake set's votes (inferred from Linux's choice) before anything runs on a DDR that the sleep set let go to self-refresh. 0086 wrote 0x10008 into both: no difference while the sets were empty (stage 1); stage 2 registers the DDR's bus votes (PianoA830 `piano-gpu-sleep-ddr=1`, `docs/power.md` §3.8). Only `osfmk/arm64/piano_rpmh_sleep_policy.h` changes (= `tooling/k27/piano-pm/piano_rpmh_sleep_policy.h` after 0086 and 0087; `tooling/k27/test-piano-pm.sh`). Not run on a tablet yet. Kernel `kernel-k273-0087-s0003-opt-native.macho` (0079-0083, 0085-0087) |
| [0088](0088-k27-piano-sleep-sched-scheduled-wakes-dark-wake-and-the-battery-shutdown.patch) | `piano-sleep-sched` (default **0**: nothing changes): macOS's scheduled wakes as the suspend's timer, the dark wake they ask for, and the battery's orderly shutdown. A table of scheduled wakes, one slot per kind (AutoWake / Maintenance / SleepService calendar in UTC seconds, WakeRelativeToSleep in seconds after the next suspend's entry, the platform's battery check every N s while asleep), filled through IOPMrootDomain's `callPlatformFunction("piano-sleep-sched", false, kind, value)` by PianoPolicy's PM settings controller and PianoPower; at each suspend's entry the earliest armed wake becomes 0062's loop timer when it comes strictly before 0062 / 0082's (absolute time, no 600 s cap; stale calendar times dropped, fired ones used up, the relative one used up by the next suspend). That wake is reason `rtc`: IOPMrootDomain's wake branch sets the wake reason `rtc`, claims it and publishes the WakeType of the setting that armed it through `kPowerEventPublishWakeType` without `requestUserActive`, so Maintenance and SleepService stay dark wakes (CPU + Network) and the stock dark wake sleeps again; WakeRelativeToSleep is an Alarm (full unless `darkwake` has 0x100, as stock). `machdep.piano_sleep_sched` (table, counters), `machdep.piano_sleep_sched_test` (root: a Maintenance wake S s from now, -S SleepService, through `setMaintenanceWakeCalendar`); `machdep.piano_sleep` counts `rtc`. `callPlatformFunction("piano-critical-shutdown", false, who, why, grace)`: `kIOPMMessageRequestSystemShutdown` (powerd), then after the grace (60 s) and only if no shutdown has begun `reboot_kernel(RB_HALT)` (0069's power off); (NULL, NULL) cancels in the grace. Adds `osfmk/arm64/piano_sleep_sched_policy.h` = `tooling/k27/piano-pm/piano_sleep_sched_policy.h` (host-tested: `tooling/k27/test-piano-pm.sh`; the wake branch, the stock dark-wake / re-sleep mechanisms and the shutdown path on a read-only source through 0086: `tooling/k27/test-piano-sleep-sched.py <xnu>`). Written against the 27.3 line's tree through 0086; applies unchanged on either 0087 of 2026-11-29 (rpmh wake-set response, gpu-tier region0). Not run on a tablet yet. Kernel `kernel-k273-0088-s0003-opt-native.macho` (0079-0083, 0085, 0086, 0088) |
| [0089](0089-k27-gpu-tier-region0-normal-write-combining.patch) | On top of 0077 (same switch: `piano-gpu-tier=1` or `=2`, default 0): the region0 GPU records of an S3 FD (bank 0, use 1, inside PianoExtraRam.h's stage-3 GPU spans `fd-kernel` 0xa7000000..0xb8000000, `dxe-gpu` 0xc7400000..0xd4e00000, `dxe-tail` 0xd5200000..0xd7e00000) get the same Normal WC for explicit WC mappings as region1, up to 16 runs. A region0 GPU record that does not fit drops the region0 runs only (PianoA830 closes its pool 2 the same way); a bad region1 record still turns everything off. With the 0002 FD (no region0 GPU records) the kernel behaves as 0077. Boot line `piano-gpu-tier-wc: region0 GPU runs N (k27 0089)` after 0077's. [Host policy test](../../tooling/k27/test-piano-gpu-wc.py) (applies 0089 to 0077's header and checks it against PianoA830's pool 2 at stage 3); `package/include/tests/region0_allow_check.py` keeps its table equal to the header's GPU rows. Kernel `kernel-k273-c13-0089-s0003-opt-native.macho` (0079-0083, 0085-0088, 0077, 0089). Not run on a tablet yet. Retired with 0077 on the unified memory line (0130-0137): its region0 runs lie inside the probed window too, so it selects nothing there |
| [0090](0090-k27-native-sandbox-grant-list.patch) | `NativeSandboxGrantProcess` becomes a comma list of process names (the UniXNU-sheng form): `native_sandbox_grant` passes when the caller's `proc_selfname` equals one member exactly (no prefix match; a property without a comma behaves as the single name did). One hook, all three of its verdict sites (`is_io_service_open_extended`'s MACF check and the entitlement/sandbox stand-ins). Why: wifip2pd's `Apple80211BindToInterfaceWithService` must `IOServiceOpen` the `PianoWifi80211Uc` that only airportd was granted, so its bind failed and its `kIOMessageSystemWillSleep` callback never acknowledged (`Delays to Sleep notifications: [wifip2pd timed out(30000 ms)]` on every sleep); PianoWifi's `applyInterfaceBinding` sets the property to `airportd,wifip2pd` on the controller and the interface (the private evidence notes). Kernel `kernel-k273-c15-0090-opt-native.macho` (0079-0083, 0085-0088, 0077, 0089, 0090). Not run on a tablet yet |
| [0091](0091-k27-user-placements-16k-aligned.patch) | Replaced by 0216, which takes its code out again. `piano-user-align16` (default **1**; `=0` the course before): every placement the kernel is free to choose in a 64-bit arm64 user map starts on a 16 KiB boundary, as on a Mac — the completion of 0047, which covers only `mmap`. The mask (0x3fff) is ORed in `vm_map_locate_space_anywhere`, the one place every non-fixed placement goes through: `vm_map_enter`'s ANYWHERE branch (so `mach_vm_allocate`, `mach_vm_map`/`mach_vm_allocate_kernel`'s mask 0, `vm_map_enter_mem_object`, and mmap again) plus the anywhere callers outside `vm_map_enter` (`mach_vm_remap` ANYWHERE, Mach OOL copyout). `vm_map_store_find_space_random` (JIT random-address policy) passes the mask through now — it dropped it. The loader's ASLR slides round to 16 KiB steps in `load_machfile` (a PIE's segments map FIXED at vmaddr + slide, so the slide decides the image base; arm64 macOS binaries are 16 KiB-linked). Fixed requests keep their address, the kernel map, shared-region submaps (FOURK by design, FIXED base, dyld's own slide) and the commpage are untouched; `hw.pagesize` stays 4096. The hole scans consume the ≤16 KiB alignment slack from the surrounding hole without enlarging the entry; the guard-object path sizes slots/chunks from the mask already (`vmgo_size_to_granule(MAX(mask + 1, size))` — the one place the allocation size effectively rounds up to 16 KiB). Why: V8's `FlagList::FreezeFlags` CHECKs `&v8_flags % 16384 == 0` → the dyld-mapped framework base must be 16 KiB-aligned; Edge/VS Code/Spotify helpers die on 3 of 4 slides (the private evidence notes, option (a)). Boot line `vm: user placements 16 KiB-aligned (piano-user-align16=1)` after "VM bootstrap done". Kernel `kernel-k273-c15b-0091-opt-native.macho` (…, 0090, 0091). Not run on a tablet yet |
| [0093](0093-k27-exec-let-plugin-hosts-run-keys-off-with-native-PAC.patch) | Adopted from `onepluspad-2pro-macos` `local/0100` (yzddmr6's own patch, 2026-12-01, APSL-2.0; Droid-VM PR #2 lineage): arm64e plugin hosts (the `disable-library-validation` and automator-plugin entitlements, and the shells and script interpreters in `HardeningExceptions.plist`) run with their user keys off on BCM2837 too. Baseline 0009 wrapped the `IMGPF_3P_PLUGINS` override in `#if !defined(BCM2837)` and made `ml_non_arm64e_user_jop_pid()` return 1 because a keys-off thread could not run without per-process key switching; patch 0078 made keys-off run with all four address keys off at EL0 (their `droidvm/pr2-nojop-all-pac-keys-off` is the same change and does not apply on top of ours). The guard is dropped, `ml_non_arm64e_user_jop_pid()` returns 0 again — nothing is signed for a keys-off process ("the user keys are not in use") — and `ml_default_jop_pid()` stays 1 for arm64e processes. Why: an arm64 plugin in such a host (a zsh module, a Python extension, an Audio Unit) passes unsigned function pointers and frames to the arm64e host, which authenticates them; SM8750's FPAC faults on the unsigned pointer — the same PAC failure that killed the plain arm64 apps' unwinding before 0078 (the private evidence notes). No boot argument; rollback is the previous kernel. Host-verified: `git am` and byte-identical reverse on a scratch copy of the read-only c15d tree through 0092. Not run on a tablet yet |
| [0094](0094-k27-native-sandbox-grant-all.patch) | `native_sandbox_grant` honours the service's `NativeSandboxGrantAll` boolean: a service that set it (the Adreno830 accelerator, from its `NativeAdrenoSandboxGrantAll` setting — `Adreno830Start.cpp:435` `accelerator->setProperty("NativeSandboxGrantAll", kOSBooleanTrue)`, so the kernel property is `NativeSandboxGrantAll`, the C++ constant is `NativeAdrenoSandboxGrantAll`) grants every process's open of that one service in place of the sandbox's verdict, with no name in any list; the comma list (`NativeSandboxGrantProcess`, "airportd,wifip2pd" and the macOS grant list) and every service without the boolean keep the caller's own verdict. One hook, all three of its verdict sites (`is_io_service_open_extended`'s MACF check and the entitlement/sandbox stand-ins). Why: a sandboxed client whose name is not in the list (talagentd's `IOServiceOpen(AGXAccelerator, 0x4147)` for its Vulkan probe) is refused `kIOReturnNotPrivileged` (0xe00002bd) and fails `VK_ERROR_INITIALIZATION_FAILED`; the grant-all covers every sandboxed Metal client with one mechanism, zero per-app entries (the private evidence notes). The driver's own open rules are untouched: only `NativeAdrenoPluginOpenType` (0x4147) and the handoff type are served, the hang/slot guards still refuse, and which processes run the plugin stays the plugin's `NativeAdrenoMetal.clients`. Host-verified: `git apply --check`, `git am` and byte-identical reverse on a scratch copy of the tree through 0090 (0091-0093 touch no line of IOUserClient.cpp). Not run on a tablet yet |
| [0095](0095-k27-no-global-library-validation.patch) | No global library validation, as in stock macOS: the native kernel builds the iOS-derived `MASTER.arm64.bcm2837`, whose `MACH_BASE` carried `config_library_validation` (`CONFIG_ENFORCE_LIBRARY_VALIDATION`, absent from `MASTER.arm64.MacOSX`), so `cs_library_val_enable` was statically 1, `cs_require_lv()` was 1 for every process and AMFI's `F_CHECK_LV` refused an ad-hoc app's own ad-hoc dylib ("mapping process and mapped file (non-platform) have different Team IDs", AMFI comparing its ad-hoc sentinels; GravityMark, 2026-12-04). The tag is dropped there; the global starts at 0, the `vm.cs_library_validation` sysctl (RD) and the `cs_library_val_enable` boot-arg exist again (both were compiled out, so no boot-arg could fix the old kernel). Per-process `CS_REQUIRE_LV` (hardened runtime, platform binaries) still enforces; no CSR/AMFI change. [Host test](../../tooling/k27/test-k27-no-global-lv.py) |

Patch [0148](0148-k27-piano-arm-isa-report-and-simd-access.patch) qualifies optional FP and Advanced SIMD features on the
BCM2837 guest target with its effective ID registers and EL0 access control. The shared crypto commpage bit requires
AES, PMULL, SHA1 and SHA256. Boot with `piano-arm-isa-report=1` to capture each CPU's guest ID registers and CPACR.
Run `python3 tooling/k27/test-piano-arm-isa.py <xnu-source>` against a staged checkout with 0148 applied.

Patch [0152](0152-k27-advsimd-sysctl-aliases.patch) adds two read-only names on BCM2837.
`hw.optional.AdvSIMD` and `hw.optional.AdvSIMD_HPFPCvt` share the validated integers behind
`hw.optional.arm.AdvSIMD` and `hw.optional.arm.AdvSIMD_HPFPCvt`. Some dispatchers check the
flat conversion name before querying DotProd and BF16. Conversion alone does not imply FP16 arithmetic.
The patch leaves the commpage and the feature decoder unchanged. Run
`python3 tooling/k27/test-piano-arm-isa.py <staged-xnu> --aliases` to exercise the registrations
with synthetic ID fields and FP access settings. The GB observer captures both spellings.

Run `python3 tooling/k27/test-arm64-nojop-unwind.py <xnu-source>` against a read-only XNU source tree with 0045 applied,
before 0078. The test applies 0078 to a scratch copy of `locore.s` and checks the exception vectors and return path.
The 27.3 preparer includes 0078 in the k27 tail with either WC setting. For the standalone 27.0.1 build, select
`K27_TREE_TOP=0078 PIANO_K27_GPU_TIER_WC=1` to build through both 0077 and 0078.

Run `python3 tooling/k27/test-k27-data-systemdata.py <xnu-source> [--recipe <obj>/bsd/DEVELOPMENT/kern_exec.o.json]` against a
read-only XNU source through 0078. It applies 0079 to a scratch copy of `kern_exec.c`, checks where the flag is set, and with
`--recipe` compiles the copy with the kernel's own flags. The 27.3 preparer includes 0079 in the k27 tail.

Run `python3 tooling/k27/test-k27-root-volgroups.py <xnu-source> [--recipe <obj>/bsd/DEVELOPMENT/vfs_attrlist.o.json]` against a
read-only XNU source through 0080. It applies 0081 to a scratch copy of `vfs_attrlist.c`, runs the policy function on the host
over every case, checks that only the user-visible capabilities fix-up changes, and with `--recipe` compiles the copy with the
kernel's own flags. 0081 needs 0079 (`native_owner_data_systemdata`).

Run `python3 tooling/k27/test-k27-no-global-lv.py <xnu-source> [--recipe <obj>/bsd/DEVELOPMENT/kern_cs.o.json]` against a
read-only XNU source through 0094. It applies 0095 to scratch copies, expands the bcm2837 config's tags before and after
(the option goes, nothing else changes; stock MacOSX never had it) and with `--recipe` compiles `kern_cs.c` with and without
the option: only the second carries the `cs_library_validation` sysctl and the `cs_library_val_enable` boot-arg strings.

Build: `K27_VARIANT=native "$PIANO_K27_TREE/build-k27-piano.sh"` in the k27 tree with these patches applied to its `out/k27/xnu`
(see `docs/bringup-debugging.md` §4).

Kernel levels: `tooling/k27/build-native-image.sh` and the kexts' import checks link against `kernel-k27-0059-native.macho` unless
`K27_KERNEL` names another, so the default build kernel stops at 0059; 0060-0065 are opt-in by kernel (`K27_KERNEL=<kernel-k27-00NN-native.macho>`)
and then each by its own boot argument (`docs/power.md` §6).

## The probed window (0130-0139)

One kernel for 8, 12, 16 and 24 GB: nothing below is a fact of a unit's size, and without the loader's new properties every path is the course before.

| What | Where |
| --- | --- |
| `/chosen/darwinboot-memory-excluded` (pairs) | 0130: ranges inside the window that are not memory; `vm.pages_excluded`, `machdep.piano_ram_excluded_pages` |
| `/chosen/darwinboot-memory-outside` and `-kept` (pairs) | 0131: free DRAM below the window to adopt, and what a driver keeps in it; `memory-outside=0` leaves it alone; `machdep.piano_ram_outside_pages`, `..._refused` |
| `/chosen/darwinboot-dram-banks` (pairs) | 0134: `is_dram_addr()` per bank. 0138: zero-size slots are padding; a list with no bank left (an FD before 0006 leaves the universal ADT's 256-byte placeholder all zero) or one no plan wrote (a bank that wraps or overlaps) is no list, and `dram-base`/`dram-size` decide as before the list existed. Taken as sixteen empty banks no address was DRAM and the WC mappings of ordinary memory became Device-GRE ([host test](../../tooling/k27/test-k27-memory-kernel.py), the reader over the real placeholder) |
| The KPI | 0136: `piano_ram_page_managed(ppnum)`, `piano_vm_pressure_register(fn, ref)`, `piano_vm_pressure_unregister(fn, ref)` |
| The synchronous reclaim | 0139: `piano_vm_pressure_register_bytes(fn, ref, cls)`, `piano_vm_pressure_reclaim(below_class, want_bytes)`; `machdep.piano_vm_pressure_reclaims`, `..._refused`, `..._freed` |
| The ledger | 0139: `machdep.piano_mem`, one row per driver (`piano_mem_ledger_register`), the columns of POLICY-system-memory.md 2.4 |
| The budgets | 0137: `piano-vm-budget=1`, shares of `max_mem` |
| Console | `pmap: excluded memory 0x...`..0x... (N KB)` per range; `pmap_startup() N page entries, E of them excluded memory, U unused`; `outside [0x...,0x...): N adopted, M refused` per run; `memory outside the span: N pages adopted, M refused` |

What a boot has to show (a DEVELOPMENT kernel, `memory-verify-high=PA` adds `VM allocation write/read passed: outside`): the console lines above; `sysctl hw.memsize` grown by the adopted bytes; `vm.pages_excluded` and `machdep.piano_ram_outside_pages` nonzero on a probed loader image and zero on an old one; `machdep.piano_vm_pressure_level` following `sudo memory_pressure -l warn`, with `..._changes` counting; and 8 of 8 CPUs.

Patch [0149](0149-k27-piano-perflevel2-and-cpufamily.patch) reports the SM8750's two Oryon clusters as two performance levels, and the CPU family on them, to
userspace only. `piano-oryon-perflevels` (default **1**; `=0` the course before): `hw.nperflevels` is 2 and `hw.perflevelN.*` answers by die cluster — level 0 die
cluster 1 (the two Prime CPUs: 2 up and in all, `cpusperl2` 2, the name `Performance`), level 1 die cluster 0 (the six Perf CPUs: 6, `cpusperl2` 6, `Efficiency`) —
both with the cache geometry of the scheduler's one type (k27 0100 gives every CPU type P; `l2cachesize` 12582912). The scheduler is not touched: both clusters stay
`PSET_AMP_P`, eight-core eligibility and k27 0147's Prime-first choice as before. The OIDs outside `hw.perflevelN.*` keep the kernel's own level count (one type), so
their cache geometry stays type P's and never reaches the cache of a type no CPU filled; `hw.cachelinesize` reads the boot CPU's line, as on Apple SoCs;
`hw.cacheconfig` and `hw.cachesize` do not change. Only k27 0100's topology with eight CPUs, six in die cluster 0 and two in die cluster 1, is reported so; any other
shape keeps the kernel's own answer. `piano-cpufamily=<n>` (on Oryon only, MIDR implementor 0x51): `hw.cpufamily` and the commpage's family word are `n`, any
32-bit value (0: `CPUFAMILY_UNKNOWN`, the stock answer and k27 0092's); without the argument `CPUFAMILY_ARM_BLIZZARD_AVALANCHE` (0xda33d83d, the M2: P and E cores).
k27 0092 kept UNKNOWN because of libBNNS's Apple AMX kernels; 27.3's cache has none (SME2 took its place) and selects every SME kernel on the commpage capability
bits or on `hw.optional.arm.FEAT_SME*`, never on the family. Those stay honest whatever the family: the commpage bits `kHasFeatSME`, `kHasFeatSME2` and
`kHasFeatSME2p1` and their `FEAT_SME*` flags are cleared unless the kernel enabled that SME version (`arm_sme_version()`; BCM2837 has none). The decisions are plain C
in `osfmk/arm64/piano_perflevel_policy.h` = `tooling/k27/piano-perflevel/piano_perflevel_policy.h`. Host test
`python3 tooling/k27/test-piano-perflevel.py [<xnu-source>]`: without a checkout the policy and the functions the patch adds, compiled out of the patch; with the
staged checkout the tree's real `sysctl_hw_generic` (every `hw.*` OID it answers), CPU counters, `cpuid_get_cpufamily` and `commpage_init_cpu_capabilities`; each under
ASan/UBSan too, and 16 broken copies of the code that must fail. Not built into a kernel and not run on a tablet yet.

## Oryon Prime spill experiment

[0151](0151-k27-piano-oryon-prime-pull.patch) adds
`piano-oryon-prime-pull=1` (default **0**) for the all-P AMP topology with
Prime-first enabled. No boot profile enables it. CPU 7 remains the default
tie preference. A free, recommended, non-avoided CPU 6 wins when 7 is busy
in both 0147 and 0151. A stale negative hint can skip the remote check in
0147. With pull enabled, an unbound default or foreground worker checks
the Prime mask under the Prime lock even after a negative hint.

When a Prime becomes idle, it can ask one running base CPU to reconsider
before quantum expiry. A worker that was still queued can request a local
recheck when it goes on core after an unblock. The base pset lock protects
the candidate and request masks. The target checks its own eligibility and
the ordinary locked chooser makes the final decision. An idle hint reserves
no CPU. No direct queue transfer, periodic timer or reverse pull is added.
The extra lock traffic, wakeups and migrations need hardware qualification.

[0153](0153-k27-piano-oryon-prime-stats.patch) exposes the effective
pull predicate as read-only `machdep.piano_oryon_prime_pull`. Read
`machdep.piano_oryon_prime_stats` for the boot values of stats, pull and
Prime-first. Boot separate diagnostic controls with `piano-oryon-prime-stats=1`
(default **0**) and pull 0 or 1. Counters are cumulative, system-wide,
sampled independently and grouped by the CPU executing each hook.

| Field | Event |
|---|---|
| negative | A remote negative Prime hint verified under lock with pull enabled |
| recovered | A verified negative probe found an eligible idle Prime under lock |
| base / prime | An eligible default or foreground worker (since 0181 also a fixed-priority user thread) went on core on d0 / d1 |
| idle | At a base dispatch an unlocked d1 hint indicated an available Prime |
| ipi | A Prime issued a remote reconsideration request after dropping the lock |
| local | A base CPU requested a local AST on dispatch |
| review | Pending-request avoid checks returning true, possibly several per request |

The pull-off control measures base, prime and idle. Compare deltas with
switch traces for actual migrations and residency. A recovered hint can
reflect a change while acquiring the lock. Sample outside score runs.

Run `python3 tooling/k27/test-piano-prime-pull.py /path/to/staged/xnu`
against a local tree with 0150 or later. The test stages temporary copies,
replays 0150, 0151, 0153, 0180 and 0181 with optimizations and ASan/UBSan, then checks mutants.
The simulated 55 µs join orders events. Injected stale reads are adversarial
inputs. Neither establishes a device timing or the cause of a particular run.

For a separate diagnostic run, [record parent endpoints](../../tooling/benchmarks/README.md#oryon-burst-placement-first-writes-and-time-traps)
with `--piano --trace-parent`. Correlate TIDs with scheduler switches,
`MACH_SCHED_THREAD_SWITCH` (join handoff), `MACH_SCHED_CHOOSE_PROCESSOR`
and `MACH_MOVED`. With choose-processor tracing enabled (`sched_debug` bit
0x2), both switch settings emit `MACH_AMP_DEBUG` on a Prime probe. Arguments
one and two are thread ID and bucket. Argument three packs the idle,
dispatching and running CPU masks into successive bytes from the low byte.
Argument four packs recommended and migration masks the same way.
All ones in both mask arguments means the chooser skipped the remote lock
after a negative hint. A worker's first sample alone cannot establish what
was idle during placement. Keep the 0150 control and wake guard unchanged.

### Piano Mach clock conversions

[0154](0154-k27-piano-timebase-conversions.patch) specializes baseline 0042's
reduced 5/4 ratio as `counter + (counter >> 2)`. It retains the ordering,
sleep-base retry, generic ratios and stock commpage behavior. It also uses
the full tick frequency to convert the subsecond remainder to microseconds.
Keep [24 MHz with the stock system](../../docs/k27-userland-args.md#mach-time-on-piano).
The kernel still handles the time trap. Measure any latency change separately
from the PerfMax options.

[0161](0161-k27-piano-hotpath-strip.patch) trims BCM2837
DEVELOPMENT diagnostics. Run the clock, epoch, SVC and mutation fixtures
against a staged tree. For a linked collection, pass `tooling/kc/k0161-fileset-features.json`
alongside the Step 3.6.26 manifest to `check-fileset-features.py`.

Build new native kexts with the matching 0161 kernel recipes. Older
[kext SDKs](../../tooling/k27/kext-sdk.md) carry their own signed-overflow
instrumentation. Five private compatibility callbacks let those objects
link and return on overflow without trapping. They are local section
symbols, so an export-list comparison alone cannot verify them.

```sh
python3 tooling/k27/test-piano-timebase.py "$XNU"
python3 tooling/k27/test-piano-cpu-mutations.py "$XNU"
```

[0172](0172-k27-el0-timebase-fasttrap.patch) services the two Mach clock SVCs
from BCM2837's EL0 synchronous entry while retaining the installed 24 MHz
timebase. It uses the kernel's virtual counter and checks the sleep offsets
around each sample. Pending ASTs, active exception tracing, timebase
validation and other ratios run through the ordinary exception handler.
Run `python3 tooling/k27/test-piano-timebase-fasttrap.py "$XNU"` to assemble
the staged vector and exercise clock and tracing cases on the host. Build
`tooling/k27/piano-timebase-probe.c` for the installed system to measure
both clocks and compare same-boot offset intervals with synchronous
exception tracing active and inactive.

### PFZ and EL0 speculation restrictions

[0163](0163-k27-piano-pfz-commpage-and-specres.patch) enables the ARM text
commpage for BCM2837 DEVELOPMENT. Its three entry points implement FIFO
enqueue, FIFO dequeue and a TPIDR_EL0 update. The PFZ preserves the low 20
CPU and cluster bits.

`piano-specres=1` is the default. Commpage bit 44 and the public SPECRES
sysctls wait for every CPU to report the feature and read back SCTLR_EL1
bit 10. A failed restore withdraws the feature until reboot. Use
`piano-specres=0` if the hypervisor intercepts the EL0 operations.
`piano-arm-isa-report=1` logs each CPU's initial EnRCTX and the boot
CPU's pointer authentication fields. The shared ABI keeps PAuth and
PACIMP clear because it also serves keys-off tasks.

Run the patch checks without arguments. Add a staged source tree for the
register model and a standalone kernel for the linked instruction audit.

```sh
python3 tooling/k27/test-piano-pfz-specres.py "$XNU" --kernel "$KERNEL"
```

### CPU hot paths (0164-0168)

[0164](0164-k27-piano-user-ssbs-default.patch) starts user threads with
PSTATE.SSBS=1 when ID_AA64PFR1_EL1 reports FEAT_SSBS. SM8750 reports
FEAT_SSBS2 on all eight CPUs. Real Macs and Linux do the same. The kernel
keeps SSBS as before. `machdep.piano_user_ssbs` (default 1) applies to
threads created afterwards, so one boot can A/B a benchmark.

[0165](0165-k27-piano-inner-shareable-normal-memory.patch) maps normal
cacheable memory and the table walks Inner Shareable, as Linux does on
this SoC. Write-combined, uncached and device mappings do not change.

[0166](0166-k27-piano-native-global-shared-region-tlb.patch) keeps
shared-region TLB entries global in the native kernel (`XNU_VM_GUEST=0`),
as on a real Mac. Gunyah gives the primary VM's vCPUs one physical CPU
each. The crosvm guest keeps baseline 0050's non-global entries.
16-bit ASIDs stay on in every build. The WFI path counts idle entries
only with `pc-sample=N`.

[0167](0167-k27-piano-development-config-strip.patch) finishes 0161's
DEVELOPMENT trim. It drops iokitstats, iotracking, memory
microstackshots and importance tracing, and skips precise user/kernel
time as RELEASE does. `python3 tooling/k27/test-piano-cpuperf.py "$XNU"`
checks a staged tree for all four.

[0168](0168-k27-piano-oryon-kernel-task-base.patch) sends kernel_task
threads to the base (gold) pset first, as stock `sched_amp` keeps them off
the P cluster. 0147 had mapped their fixed-priority bucket to the two Prime
CPUs, so driver workloops and thread calls took cpu7 from a blocked
single-thread worker. They still spill to an idle Prime CPU when base is
busy. `machdep.piano_oryon_kernel_base` (default 1) gives a one-boot A/B;
`tooling/k27/test-piano-oryon-prime-first.sh` covers it.

### Real-time memory (0176)

[0176](0176-k27-piano-rt-normal-non-cacheable.patch) maps real-time DRAM (`VM_WIMG_RT`, IOSurface
cache mode `0x700`: every `CAMetalLayer` drawable) as Normal non-cacheable memory, MAIR byte 0x44,
the attribute of write-combining memory. It was Device-GRE, where any unaligned access is an
alignment fault, so an app could die in an ordinary `memcpy` over its own drawable. Apple's 27.3
kernel gives both modes one path too. Memory outside DRAM, `VM_WIMG_IO` and the posted modes keep
their Device types.

The board still defines neither `HAS_UCNORMAL_MEM` nor `HAS_FEAT_XS`. The first also sets
`hw.optional.ucnormal_mem`, which switches WindowServer's surfaces from `0x400` to `0x700`; PianoDpu
cleans every flip of a surface that is not `0x400`. The second selects MAIR encodings that are
reserved on SM8750 (`ID_AA64ISAR1_EL1.XS` is 0). The patch asserts the resulting byte.

```sh
python3 tooling/k27/test-piano-rt-cache-attr.py                  # the staged source, on the host
python3 tooling/k27/test-piano-rt-cache-attr.py --kernel KERNEL  # a linked kernel: MAIR_EL1 and wimg_to_pte
```

### VM fault census

[0157](0157-k27-piano-vmfault-census.patch) starts with
`piano-vmfault-census=0`. A runtime toggle needs a load and a branch at
each hook. The disabled path skips CPU lookup, preemption changes, counter
updates and page-table sampling. Run the timed workload with counting off.
Use a separate diagnostic run for system-wide observations.

```sh
sudo sysctl -w machdep.piano_vmfault_census=2
sudo sysctl -w machdep.piano_vmfault_census=1
# Run the workload here.
sudo sysctl -w machdep.piano_vmfault_census=0
sysctl -n machdep.piano_vmfault_census_stats
```

Writing 2 stops and clears the counters. Writing 1 resumes and 0 freezes.
Each CPU owns one aligned 128-byte row. Relaxed reads can straddle events
and an in-flight writer may overlap a control change. Freeze before reset
and compare snapshots from the same boot.

| Field | Event |
| --- | --- |
| `enter` | Calls to `vm_fault_enter`. The inline zero-fill path bypasses this function. |
| `zero_fill`, `anon_cow` | Zero-fill decisions on both paths and copies from an internal source object. |
| `pager` | Page-in or compressor swap-in classifications reaching the I/O throttle site. |
| `obj_upgrade`, `obj_retry` | Object upgrade attempts and failed upgrades or failed copy-object try-locks. |
| `obj_sleep`, `page_sleep` | Object waits including pager throttle, and busy or cleaning page waits on the fault paths. |
| `pmap_enter`, `pmap_upgrade`, `pmap_contention` | Calls to `pmap_enter_options_addr`, shared-to-exclusive attempts and failed upgrades. |
| `pmap_retry` | Transaction restarts after a lost upgrade, PV allocation or PTE race, plus outer retries on shortage or abort. |

These events can overlap. They measure neither wait duration nor the number
of distinct user faults. For each aligned 64 KiB window the sampler looks
only when slot 15 receives a new internal mapping from an empty leaf. This
favors ascending access. Removal and remapping can yield another sample.
`incomplete` covers absent or unmanaged leaves, `discontiguous` includes
misaligned physical bases, and `mixed` covers descriptor or page attribute
mismatches. `eligible` counts the remaining 16-leaf snapshots. A snapshot
does not prove common VM object ownership or stability. No PTE is changed.

Run `python3 tooling/k27/test-piano-vmfault-census.py` for the control,
row isolation and window fixtures in optimized and ASan/UBSan builds.

### 64 KiB zero-fill watermarks

[0169](0169-k27-piano-mthp64k-16gb-watermark.patch) lets `piano_grab_run()`
claim 16 pages when the remaining free count would cover both
`vm_page_free_min` and `vm_page_free_reserved`. Under the free queue lock,
it checks the count before subtracting the larger watermark. Waiters take
priority only below `vm_page_free_target`. Either refusal increments
`pressure` once and leaves the run queued for a later attempt.

With a minimum of 14,000 pages, a reserve of 7,312 (0199; 6,928 before it) and a target of
16,000, a count of 14,016 permits a run without waiters. At 16,000
the run can proceed even with waiters. The thresholds follow XNU on
all memory sizes. Patch 0123's scaling and the default mode stay unchanged.

Run `python3 tooling/k27/test-piano-mthp64k.py "$XNU"` on the staged
tree through 0169. The [host fixture](../../tooling/k27/piano-contpte/README.md#k-0169-production-path)
checks both waiter states, unsigned boundaries and queue accounting.

### The runtime dev trust cache (0170)

[0170](0170-k27-piano-dev-trustcache-runtime-cdhash-list.patch) makes the project's own
re-signed dev build of the `NativeAdrenoMetal` bundle or tools a platform binary at run time,
without an ESP trust cache rebuild and a reboot. The boot caches are
`SECURITY_READ_ONLY_LATE` and come from the device tree only at boot, and the runtime-load
path needs an Apple-signed img4 manifest plus `com.apple.private.pmap.load-trust-cache` (the
only unsigned-module path is BridgeOS-only and panics here), so a rebuilt bundle's cdhash
could previously enter the cache only through the ESP. After the trust-cache runtime's own
query misses, `xnu_query_trust_cache` consults a root-only, append-only, at-most-64 cdhash
table (`bsd/kern/piano_dev_trustcache.c`, the policy header
`bsd/kern/piano_dev_trustcache_policy.h` = `tooling/k27/piano-dev-trustcache/piano_dev_trustcache_policy.h`)
and answers a hit with a fabricated static-cache token: a version-2 module in the shape of
the ESP's Piano release module (SHA-256, flags 0, constraint category 0, type `kTCTypeStatic`),
so every AMFI accessor answers as it does for a boot-cache entry and a fresh copy of the file
— a fresh vnode — gets the platform-binary verdict at its first `F_ADDFILESIGS`. Ships ON:
no boot argument, no enable switch. The bounds are the safeguards: writes only from uid 0
(EPERM otherwise), at most 64 entries, one console line per add and one per refusal, and no
removal path at all (append-only until reboot, so blobs mapped before an add keep their
verdicts and can never regress). Validation protects memory and bounds only: exactly 40 hex
chars, hex chars only, a duplicate refused without consuming a slot, a full table refused;
no OS-build-ID checks, no allowlists. It is a development-certificate equivalent on the
owner's own device, not a general code-signing bypass: the in-kernel signature validation and
AMFI's own code-directory hash comparison still run in front of the table.

```sh
sudo sysctl -w machdep.piano_dev_trustcache_add=<40-hex cdhash of the re-signed copy>
sysctl -n machdep.piano_dev_trustcache        # read-only: the count and the list
```

The add prints `piano-dev-trustcache: add N/64 cdhash <40hex> hash_type sha256 (via pid P
uid 0)`; every refusal gets its own line (not root, length, the non-hex character's offset,
duplicate, full table). `bash tooling/k27/test-piano-dev-trustcache.sh` runs the table under
`-Werror`, ASan and UBSan: the hex parse (length, bad chars, upper/lower case), the duplicate
and full-table refusals, lookup hit and miss, the add racing the lookup across threads under
the lock, the pinned console lines and the read-only rendering, and the patch's byte-for-byte
policy header. The tablet loop (RAM boot, no boot-arg) is
[docs/building.md](../../docs/building.md#the-dev-trust-cache-without-an-esp-rebuild).

### The generation of a VM object's cache attributes (0174)

[0174](0174-k27-piano-wimg-generation.patch) gives `struct vm_object` a 64-bit `wimg_generation`, so that a driver
which depends on the cache attributes of the memory it has wired can ask whether the VM changed one since it looked.
PianoDpu read the attribute of every page of a surface at each flip; now it reads them once for each generation.
[docs/drivers/dpu-m2-analysis.md](../../docs/drivers/dpu-m2-analysis.md#one-walk-for-each-generation-k27-0174) has the
driver's side.

- The field is 0 until a device wires pages of the object (the end of `vm_object_iopl_request`). An object no device uses
  pays one load per change. The kernel object, whose lock is only held shared there, is never armed.
- Every writer holds the object's lock exclusive and brackets its change: `vm_object_wimg_update_begin` stores 0 before the
  first attribute changes, `vm_object_wimg_update_end` stores a new value after the last. The writers are
  `vm_object_change_wimg_mode`, `vm_object_set_pmap_cache_attr` (the batch of a UPL), `vm_page_insert_internal` and
  `vm_page_remove`.
- The value speaks for the pages of a UPL only while they are in the UPL's object and in no other. Two kinds of object
  therefore never have one. `vm_object_transpose` moves the wired pages of two objects, and `upl_transpose` repoints only the
  two UPLs it is given: both objects go back to 0 and are not armed again. The private pages of a device pager's object are
  another object's. Nothing else moves a wired page; the test below checks it in the source.
- The values come from one counter of the kernel and are never used twice: an object made at the address of a freed one starts
  at 0 and gets a value no other object had.
- `piano_memory_wimg_generation(memory)` (`piano_vm_kpi.h`; the drivers' copy is in `package/include/PianoRam.h`) gives the
  value of a prepared `IOMemoryDescriptor` without a lock. With several objects behind the descriptor it is the largest of
  theirs. 0 is no answer. `getWimgGeneration` of the descriptor classes is not virtual: no vtable changes.
- `pmap_set_cache_attributes` called by a driver, and `IOSetProcessorCacheMode`, do not count. Neither does a change made by
  mapping the pages' physical addresses through a descriptor of several physical ranges, which gives them a second object.

`python3 tooling/k27/test-piano-wimg-generation.py "$XNU"` cuts the patched functions out of a staged tree and runs them over a
model of the objects, the attribute table and the caches, with PianoDpu's `DpuClean.h` on top (also `--sanitize
address,undefined` and `--sanitize thread`). It takes each step of the protocol away in turn, and fails when a new writer of a page
attribute, a new way to move a wired page or a new second name for a page appears in the kernel or in our kexts.

### The panic record (0175)

[0175](0175-k27-piano-panic-record.patch) makes a panic readable on the next boot. It replaces 0071's record and 0098's reader. A
reset clears 10 to 70 % of the one bits of the retained RAM (482 recorded mailboxes, median 47 %) and sets 1 in 128 of the
zeros. The old votes, a strict majority of 11 copies, were built for 4 %.

- On entry to panic the kernel writes the panic string and the console's last lines, 4 KiB together. When the panic log is
  complete it writes the first 12 KiB of it. A second panic before that puts its own string there.
- Both are stored 124 times, over the last three copies of the console ring and the 64 KiB behind it. Each copy carries 128 known bits.
  The reader learns from them how many ones survived and sets the vote's threshold. A CRC tells intact from damaged text.
- The ring's header has a boot mark, so the record of an older boot is named as such. The boot that reads the record clears it.
- `machdep.piano_last_console_tail` (root) returns the record and the console's last lines. The console names the panic.
- `machdep.piano_panic_test=1` (root) panics, only in a boot with `piano-panic-test=1`. RAM images only.

The layout is `osfmk/console/piano_panic_record.h` = `tooling/k27/piano-panic-record/piano_panic_record.h`.
`bash tooling/k27/test-piano-panic-record.sh` runs it against a model of the RAM, plain and with ASan and UBSan, and compares
the patch's copy of the header. The steps after a panic are in
[docs/bringup-debugging.md](../../docs/bringup-debugging.md#after-a-panic).

### The waits of user threads (0177)

[0177](0177-k27-piano-print-waits.patch) adds `piano_print_waits(name, emit, ctx)` (`osfmk/arm64/piano_waits.h`; the drivers'
copy is `package/include/PianoWaits.h`), which PianoDwc3's USB console runs for `waits [name]`. When user space stalls with the
kernel alive and idle (W-165), it names what each user thread waits for: one line per folded group of a process's threads,
then a summary.

    waits: xpcproxy[163] x1 state=W wait=370880 event=h:0x5513c8 kind=port_recv/port on=opendirectoryd[150]/thread:2011 cont=- bt=t+0x1a2b0,...
    waits: procs=181 threads=742 blocked=731 runnable=3 longest=logd[111] 370950

- `state` is `thread->state` (R run, W wait, U uninterruptible, S suspended, T terminating), `wait` the ms since the thread was
  switched off (blocked) or made runnable, `event` the wait event (`t+` an offset from the kernel text base, `h:` a heap
  address permuted as stackshot does), `kind` the block hint and the wait queue's type, `on` the task that receives the port
  waited on (`self` for the thread's own task) or the thread a turnstile chain ends at (a mutex, a ulock, a sync IPC's
  server); `proc[pid]/reply:NAME` is a sync RPC on a special reply port whose chain is empty, named by the server pid the
  port keeps (`?/reply` before the server took the send-once right), `cont` the continuation, `bt` up to 8 kernel return addresses. Identical threads of a process fold (parked
  workqueue threads also when their events differ: `event=*`). `longest=` leaves idle waits out (parked workers, receives on a
  port set or on the thread's own port; a special reply port's RPC is never idle). A task without a process prints `?`.
- It runs live, from the console's thread: one process per round in pid order; `tasks_threads_lock` and the task's lock by
  try-lock only (1 s, then `busy`; 20 ms, then `task lock busy`); every pointer they do not pin (wait queue, turnstile, port,
  space, an inheritor thread) copied by `ml_nofault_copy`; frames only inside the thread's own kernel stack; nothing
  allocated; lines sent with no lock held; at most 1200 lines and 160 KiB, then one `more` line (past the cap each line not
  sent polls the console, so Ctrl-C still stops the walk). The table of the XNU
  functions it follows (stackshot's wait-owner and thread snapshot, the kdp port and turnstile owner helpers,
  `machine_trace_thread64`) and the argument for each structure are at the top of `piano_waits.c`. Stackshot itself is not
  used: for all processes it allocates its final buffer, and its owner helpers need the other CPUs stopped.
- `bash tooling/k27/test-piano-waits.sh` compiles the pure part (`piano_waits_core.h`: the frame walk's bounds, the fold, the
  lines, the caps, Ctrl-C past the cap, the special reply owner, names of tasks without a process) against a model, plain and with ASan and UBSan (20000 fuzzed stacks: no read outside the stack), checks the
  patch's copies of both headers byte for byte, and that the reference table names the lines of its functions.

### Interrupts by line (0178)

[0178](0178-k27-armcpu-irq-lines.patch) adds `machdep.armcpu_irq_lines` (root), the text of ArmCpu's `armcpu_irq_lines_format`
([ArmCpu patch 0012](../armcpu/0012-irq-line-counters.patch)). It counts always. Two reads one second apart name the line that holds a
core.

    cpu0 spi=356123456 timer=512345 ipi=90210 none=12
    irq 336 n=355900000 storms=31 deaf=0 next_ms=1280 off=guard

- `cpuN`: SPIs, timer interrupts and IPIs taken, and `none`, entries that found no interrupt.
- `irq N`: `n` interrupts of the INTID, `storms` of it, `deaf` windows at storm speed while the guard had it off, `next_ms` the next
  pause, `off` who has the line off (`driver`, `guard`, both, or `-`). The guard is in
  [docs/power-irq.md](../../docs/power-irq.md#25-the-storm-guard).
- `unhandled`: SPIs without a handler, with the last INTID.

### The time a core gets to stop (0179)

[0179](0179-k27-piano-debug-ack-one-second.patch) raises the default of XNU's `debug-ack` timeout from 10 ms to 1 s. A stackshot stops
every core and panics (`Debugger synch pending on cpu N`) when one does not answer in that time; a core inside a hypervisor call or a
long interrupt may need longer. macOS takes stackshots by itself for hang and spin reports. The wait ends with the last answer, so
only a late core makes it longer than before.

- 1 s is far from the boot guard's 32 s bite. While a core is late the others stand still: sound can drop out, a USB or Wi-Fi peer
  sees a pause, a frame is late.
- A core that keeps interrupts off for more than 1 s still panics. In a panic the wait delays the record by up to 1 s.
- `ml-timeout-debug-ack=0` is not the same: the resume then waits without a limit.
- Tablet test, not run yet: a RAM boot, 200 stackshots at rest and 200 under load. Until it has passed, no stackshot, `spindump` or
  `sample` on a tablet.

### Idle from launchd (0189)

[0189](0189-k27-full-idle-1227.patch) replaces the 0140 readiness poll and 0182 prime exception.
After `vm_init_before_launchd()`, 0183's shared mode request precedes ordinary idle and system sleep.
The daily level is 1 on both clusters with power-down off. CPU affinity selects the Piano DT timings.
Only PSCI INVALID_PARAMETERS disables the requested level on that CPU. See [power.md](../../docs/power.md) §2.

### The first cluster stays in WFI (0196)

[0196](0196-k27-piano-first-cluster-stays-in-wfi.patch) keeps cpu0-5 out of every PSCI state, awake and in system sleep. All
CPUs lost in `ret` so far were in that cluster; the last one panicked the first system sleep of 2026-12-27 (`did not come back
from the park`). cpu6-7 keep 0189's daily level 1. Contained, cause not proven. Host-tested by `tooling/k27/test-piano-suspend.py`
(the series to 0208: 23 scenarios, CX up). Tablet tests are pending.

### The GIC sleeps around a CPU_SUSPEND (0209): candidate, RAM boot first

[0209](0209-k27-piano-gic-sleeps-around-cpu-suspend.patch) does Linux's steps around every CPU_SUSPEND (the CPU interface's
group off, `GICR_WAKER.ProcessorSleep` set, both undone after it, only with `GICD_CTLR.DS` set) and gives cpu0-5 `ret` back.
Not proven to be why cpu3 and cpu5 were lost. Host-tested with `tooling/k27/piano-pm/test-piano-gic-suspend.py`; the suspend
model (`tooling/k27/test-piano-suspend.py`) passes 23 of 23 with 0196 and 0209 and has CX off for 119997 of 120198 ms. If it
passes on the tablet, `docs/power.md` §2.2 and the regress row `cpuidle-8-cpus-idle` change with it; until then they describe 0196.

### A cover closed during the sleep (0186)

[0186](0186-k27-piano-cover-closed-in-sleep-wakes-on-opening.patch) changes 0062's wake sources. A cover closed at entry
qualifies immediately. If the tablet falls asleep with the cover open, the Hall line must read closed for at least one
second by the architected counter, even during a burst of interrupts. Two open readings then wake the tablet. A closed or
unreadable sample disables keyboard wake for that suspend. No new boot argument or switch. See [power.md](../../docs/power.md)
§3.3 and [NOTICE](NOTICE.md) for attribution. Host-tested with `tooling/k27/test-piano-pm.sh`. Tablet tests are pending.

### Encrypted swap, its budget and the compressor's sizing (0197 to 0200)

From yzddmr6/onepluspad-2pro-macos ([full-swap-1227.UPSTREAM](full-swap-1227.UPSTREAM)); [docs/swap.md](../../docs/swap.md)
has the whole path. No new boot argument.

- [0197](0197-k27-macos-vm-options-encrypted-swap.patch): `VM_BASE` of `MASTER.arm64.bcm2837` is the one of `arm64.MacOSX`.
  `ENCRYPTED_SWAP` comes in: the segments went to the swap files in plaintext. `CONFIG_JETSAM`, `CONFIG_FREEZE`,
  `CONFIG_VPS_DYNAMIC_PRIO`, `CONFIG_PHANTOM_CACHE`, `CONFIG_SECLUDED_MEMORY`, `CHECK_CS_VALIDATION_BITMAP` and
  `CONFIG_MAP_RANGES` go. **The options change kernel structures: build the kext SDK and every native kext again from
  this kernel.**
- [0198](0198-k27-macos-swap-budget-kva-compressor.patch): 100 swap files of 1 GiB, not 5. The compressor's claim is half of the
  kernel VA the other claims leave, never less than the memory managed: 16.78 GiB (258,665 segments) on the 16 GB unit,
  23.04 GiB (355,315) on the 24 GB unit.
- [0199](0199-k27-free-reserve-4k-parity.patch): `COMPRESSOR_FREE_RESERVED_LIMIT` is 512 pages of 4 KiB, 2 MiB as on a Mac.
- [0200](0200-k27-footprint-suspend-debug-only.patch): `vm.footprint_suspend` and `vm.footprint_suspend_allowed` only in DEBUG
  kernels.

[Host test](../../tooling/k27/test-piano-swap.py): 20 tests on the kernel's own code. Not run on a tablet yet.

### A system sleep that can reach CX off, and wakes that survive it (0205 to 0208)

These need each other in this order, and the drivers of the same date: with these patches alone a USB, UFS or PCIe clock left on in a
sleep stalls the SoC until its watchdog. No boot argument and no switch. See [power.md](../../docs/power.md) §3.8 and
[NOTICE-full-suspend-1227](NOTICE-full-suspend-1227.md) for attribution. Host-tested with `tooling/k27/test-piano-suspend.py` and
`tooling/k27/test-piano-rtc-set.py`. Tablet tests are pending. With 0196 alone in the series cpu0 waits in WFI in a system sleep too, so `ss3` is
not asked for and CX stays up: the wakes, the cancel and the clock are what these patches give. 0209 gave cpu0-5 `ret` back, 0214 took it away
again, 0228 gives it back in system sleep (host model: CX off).

- [0205](0205-k27-piano-rpmh-one-owner-sleep-and-wake-sets.patch): the kernel owns every vote the CPUs' side sends to RPMh and writes
  the sleep and wake sets at each suspend. It removes the table and the argument of 0086 and 0087.
- [0206](0206-k27-piano-sleep-wake-sources-through-the-pdc.patch): the power key, volume-down, the charger, the cover, the keyboard and the
  RTC alarm are interrupts that outlive CX; the alarm also feeds the watchdog. The suspend's record is kept in the PMIC.
- [0207](0207-k27-piano-sleep-cancel-without-an-argument.patch): a driver's cancel of the sleep needs no argument.
- [0208](0208-k27-piano-rtc-keeps-a-time-that-was-set.patch): a time that is set is written to the RTC's offset cell and is there at the
  next boot.

### Prime cores for fixed-priority user threads (0180, 0181)

[0181](0181-k27-piano-prime-pull-fixed-priority.patch) lets the pull of 0151 fetch user threads with a fixed priority
of 31 or more, and fetch the highest priority first. WindowServer's main thread (79) is one: it woke with both Prime CPUs
busy, started on a base CPU and stayed there, because a freed Prime CPU fetched time-share threads only. A pull still needs
an idle Prime CPU and displaces nobody. Real-time, bound, affinity and kernel_task threads stay out. It has no switch of its
own and is active wherever 0151 is (`piano-oryon-prime-pull=1`). Later patches do not depend on it: delete the file to drop it.

[0180](0180-k27-piano-ws-main-cpu-time.patch) adds the read-only `machdep.piano_ws_main_us`: eight numbers, the microseconds
WindowServer's main thread ran on cpu0 to cpu7 since boot. The Prime share is (cpu6 + cpu7) / all of them, between two reads.
Time in interrupts counts, so a busy interrupt line on cpu0 shows up in the first number. The counter needs the same boot
argument. `tooling/k27/test-piano-prime-pull.py` covers both patches.

### Application startup and shared-cache reads (0190, 0191)

[0190](0190-k27-full-launch-1227-development.patch) keeps the DEVELOPMENT
driver interfaces and extended panic log while dropping Mach and IOKit
assertions and XNU power-on tests. DEBUG retains its checks.

[0191](0191-k27-full-launch-1227-shared-cache.patch) lets the pager cluster
missing 4 KiB neighbours within the same 16 KiB slide page. It returns
interruption and busy results after releasing the slide buffer.
Run `nice -n 19 python3 -B tooling/k27/tests/full_launch_1227.py --baseline "$K27_BASELINE_DIR"`
with the pinned DroidVM patch directory.

### Real-time work intervals and personas (0201, 0202)

macOS's libsystem calls kernel operations that Apple's published source leaves out. 0201 and 0202 add two of them; the work-interval
privilege (0193) and the compositor groups (0194) are already in the series. They have no boot argument and are on by default.
[NOTICE-full-work-1227.md](NOTICE-full-work-1227.md) has the attribution.

- [0201](0201-k27-work-interval-instance-start-update-finish.patch): `work_interval_ctl` operations 6, 7 and 8 start, update and
  finish one instance of a work interval, which is how an audio workgroup marks each buffer. They used to fail with `ENOTSUP`. The
  caller must be the process that created the interval. The performance controller gets the times if it registered for them
  (callbacks version 7); otherwise the instance number stays 0 and libsystem skips the update and the finish.
- [0202](0202-k27-persona-pidinfo-by-audit-token.patch): persona operation 10 returns the persona of the process that an audit token
  names. It used to fail with `ENOSYS`. A token of a process that has exited, or of an earlier program in the same process, gives
  `ESRCH`. Only root can ask about another process, as with the lookup by process ID.

Host tests: `tooling/k27/test-k27-work-interval.py`, `test-k27-persona-token.py` and `test-k27-clutch-ageout.py` (the 0194 arithmetic)
take an XNU tree (`--parent` shows the failures without the patches, `--mutants` tries broken variants); `test-work-interval-upstream.sh`
needs none. Tablet tests are pending.
### Restart into Fastboot once (0203)

[0203](0203-k27-piano-orderly-fastboot.patch) adds `machdep.piano_next_fastboot` (root, default 0). `piano-power-settings`
sets it for Piano Monitor's "Restart to Fastboot"; the next orderly restart writes ABL's restart reason (0057) and claims the
restart (0069), as the console's `reset fastboot` does. The boot menu's default system does not change. A power-off, a thermal
shutdown or a panic drops the request. `tooling/k27/test-piano-orderly-fastboot.py` runs the patch's own lines on the host.


### The system cache's slices from early boot (0204)

[0204](0204-k27-piano-system-cache-slices.patch) programs the LLCC once, at the end of `STARTUP_SUB_EARLY_BOOT` and so before any kext: ISLAND1 (12) gets
its reserved ways and stays inactive; CPUSS (1), GPU (9), GPUHTW (11), MMUHWT (18) and WRCACHE (31) are configured and activated. It
writes through the broadcast-OR window only; the broadcast-AND window aborts on Piano and is never touched. CPUSS has no write SCID,
measured on this board. No boot argument or switch. The table and its order are `tooling/k27/piano-pm/piano_llcc_slices.h`, which the
patch adds byte for byte. Host-tested with `tooling/k27/test-piano-pm.sh`. See [gpu.md](../../docs/drivers/gpu.md) "The system cache"
and [NOTICE](NOTICE.md). Tablet tests are pending.

### Natural alignment for large anonymous reservations (0210)

[0210](0210-k27-naturally-align-large-prot-none-anon-mmap.patch) naturally aligns non-fixed 64-bit anonymous `PROT_NONE` mappings of at least
256 MiB on 4 KiB `!ARM_LARGE_MEMORY` arm64 kernels. The alignment is the largest power-of-two divisor of the mapping size, capped at 128 GiB;
on `KERN_NO_SPACE` it halves in bounded steps back to the existing `anywhere_mask`, preserving the stock fallback rather than introducing a false
`ENOMEM`. `MAP_FIXED`, 32-bit mappings, other protections and file-backed mappings are unchanged. This lets Chromium/Electron/V8/Oilpan reserve
aligned cages directly instead of over-reserving and trimming within the 448 GiB 39-bit user VA. The alignment is always on;
`debug.piano_mmap_large_align_hits` counts aligned placements. The MIT source and attribution are in [NOTICE](NOTICE.md).
`tooling/k27/test-k27-mmap-align.sh` runs seven host-model groups under ASan/UBSan and requires the unpatched control to fail its alignment check.
The patch is host-tested only; no kernel build or tablet run has been done.

### Virtual member function pointers on upstream clang (0211)

[0211](0211-k27-osmemberfunctioncast-resolve-virtual-thunks.patch) repairs `OSMemberFunctionCast` of a virtual function when the kernel is
built by upstream clang, which lacks `__builtin_load_member_function_pointer`. `OSMetaClassBase::_ptmf2ptf` now recognises the compiler's
shared arm64e vfpthunk (with or without BTI and its xpacd check, and at any vtable slot offset), loads the authenticated vtable entry of
`self` and resigns it as a function pointer, so `IOServicePM`'s `powerChangeDone` override check and `IOWorkLoop`'s `checkForWork`
comparison see the per-object function as on an Apple-clang kernel. Apple clang still uses the builtin and its code is unchanged. 0211
drops droidvm 0015's `IOWorkLoop` workaround (all non-passive event sources active). `tooling/k27/test-k27-osmemberfunctioncast.py`
compiles `tooling/k27/osmemberfunctioncast/test_osmfc_host.cpp` with Apple clang and upstream clang for arm64e (with and without BTI) and
runs the override, deep-vtable and non-virtual cases; the upstream unpatched control reports the shared thunk. Host-tested only; no
kernel build or tablet run has been done. The attribution is in [NOTICE](NOTICE.md).

### The boot progress meter's handoff (0212)

[0212](0212-k27-boot-progress-meter-latches-at-the-read-value.patch) makes the kernel progress meter (`vc_progressmeter`) stop at
the value a userland reader took from `kern.progressmeter`. Installer Progress and loginwindow read the sysctl once as their
starting percentage (`LoginProgress -[startingPercentage]`: `value * 100 / 1024`) and scale their stages over the remainder;
the time-driven kernel meter used to keep advancing to WindowServer's first frame, so pad1 Boot 1 (W-257) stepped back from
27 % to 7 % at kernel +5 s. The first read while the kernel meter runs latches the value (`vc_progressmeter_handoff`), the task
stops rescheduling there, and a later user-meter write is clamped to `max(handed_off, value)`. The policy is
`osfmk/console/piano_progress_handoff.h` = `tooling/k27/piano-pm/piano_progress_handoff.h`, host-tested with
`tooling/k27/test-piano-pm.sh`. Host-only; no tablet run.

### Platform error panics name the fault (0213)

[0213](0213-k27-platform-error-panic-names-pc-esr-far.patch) names `pc`, `lr`, `esr` and `far` in
`arm64_implementation_specific_error`'s panic string (osfmk/arm64/sleh.c), the fallback `arm64_platform_error` takes for
an unhandled platform error. A synchronous external abort on a kernel load/store (2026-12-28, 11,924 ms boot) used to
panic with only "Unhandled implementation specific error", so the 0175 record lost the faulting instruction and address.
The next one shows them in the console and `machdep.piano_last_console_tail`. Kernel build only; no tablet run.

### The first cluster stays in WFI again (0214)

[0214](0214-k27-piano-first-cluster-stays-in-wfi-again.patch) takes cpu0-5 out of `ret` again, which 0209 had given back. On pad1
(2026-12-28, 0209 in the kernel, `GICD_CTLR 0xd0`: DS set) cpu3 did not come back from the park after a 12 s sleep, so 0209 is not
the cure for 0196's fault. cpu6-7 keep `ret` with 0209's steps. Contained, cause not proven; more power in a sleep than with `ret`.
Host-tested with `tooling/k27/piano-pm/test-piano-first-cluster-wfi.py`. 0228 ends it for system sleep.

### 16 KiB pages for 64-bit processes (0215 to 0223)

Apple's source gives every 64-bit process a map of 16 KiB pages on a 4 KiB kernel too; the baseline had changed that to 4 KiB, and 0091
aligned the placements. A program with 16 KiB built in at one place and the page size read at another still failed (Bun 1.5). The
kernel's own pages, its page tables and the pmap stay at 4 KiB. No argument turns this off: `piano-user-align16` went with 0091's code.

| Patch | What |
| --- | --- |
| [0215](0215-k27-a-fault-locks-one-kernel-page.patch) | A fault locks the kernel page it maps, not 16 KiB from there, which could reach into the next guarded slot and kill the process |
| [0216](0216-k27-64-bit-processes-have-16-KiB-pages.patch) | Apple's code again for the map, the shared region and the page size in the commpage. Takes 0091 out, but for the alignment mask of a random address |
| [0217](0217-k27-madvise-and-mincore-in-the-callers-pages.patch) | `madvise` rounds to the kernel's pages (malloc gives back 4 KiB pieces), `mincore` answers a byte per page of the process |
| [0218](0218-k27-user-space-sees-one-page-size.patch) | `vm_kernel_page_size`, `vm.pagesize` and every count of pages that leaves the kernel are in 16 KiB pages: `vm_stat`, `vm.page*`, the memory status snapshot, region calls |
| [0219](0219-k27-user-mappings-end-on-a-user-page.patch) | An object grows with zeros to the end of the last page a program maps of it; before, a touch there was a panic. IOKit's pageable buffers of any size can be mapped |
| [0220](0220-k27-zeros-after-a-files-end-in-the-last-user-page.patch) | The kernel pages behind a file's end in the last page of a mapping read as zeros, not SIGBUS |
| [0221](0221-k27-copies-between-maps-keep-to-each-maps-pages.patch) | Out-of-line memory is trimmed to the pages of the map that takes it; before, each copy into the kernel leaked address space |
| [0222](0222-k27-contiguous-device-memory-is-mapped-to-its-own-end.patch) | A contiguous physical range is mapped to its own end, not to the end of the program's page: up to 12 KiB of someone else's memory lay between. A touch behind the range is a memory error |
| [0223](0223-k27-16-KiB-page-signatures-hashed-on-six-threads.patch) | `cs-native4k-threads` is 6 by default (0067). `cs-native4k-skip=1`, which the installed line has, still skips the hashing |

Beside the others in the series: 0210 only widens the alignment and takes its page size from the map; 0158 to 0169 (64 KiB zero fill) keep
their 4 KiB faults, as 0215 leaves the locked range of a fault what it was; 0204 and 0214 share no code with these.

What a process keeps in units of the kernel's page: `kern.memorystatus_*pages`, `kern.vm_page_free_*`, `vm.pages_grabbed*`,
`vm.vm_page_background_*` and all of `machdep.piano_*`.

A kext that maps memory into a process must give it pieces that start on 16 KiB; a smaller last piece is fine. PianoAne's private edge
pages were 4 KiB and are 16 KiB now.

`tooling/k27/test-k27-user-pages.py` runs the patched functions on the host, each against a control without the patch, and
`tests/full_vmstats.py` the host statistics. The full kernel builds. No tablet run: the first one is a `fastboot boot`, since this changes
every process from launchd on. Sources: [NOTICE-16k-pages-1228.md](NOTICE-16k-pages-1228.md).

### RPMh proxy votes (0224)

[0224](0224-k27-rpmh-proxy-votes.patch) keeps the SoCCP rail floors in effect across kernel and direct GPU writes.
Use it with the matching PianoA830 driver. Both writers retain the underlying vote across late completions so a release
restores the latest level. `tooling/k27/test-piano-suspend.py` exercises both writers under each idle policy.

### Every CPU down in a system sleep (0227 to 0230): RAM boot first

With 0214 no sleep ever asked for the CPU subsystem's system state, and the APPS RSC replays its sleep set nowhere else: CX, the AOSS and
DDR stayed up all night, whatever the drivers had given back. 0227 to 0229 ran on tablet 1 (2027-01-01): `ss3` is entered and left in
every sleep, the longest 470 s. CX stayed up for the CDSP alone, which PianoCdsp shut down before each sleep (`docs/drivers/cdsp.md`):
with `piano-cdsp=0` CX was off for 94.3 % and DDR for 95.6 % of a sleep of 300 s. 0230 as it is here has not run on a tablet.

- [0227](0227-k27-cpus-start-one-at-a-time.patch): XNU waits for each CPU it starts before it starts the next. Two at once can leave one
  without its wake from CPU_SUSPEND (found by onepluspad-2pro-macos on this SoC; it fits cpu3 and cpu5 here, not proven).
  `tooling/k27/piano-pm/test-piano-cpus-one-at-a-time.py`.
- [0228](0228-k27-piano-sleep-every-cpu-down-and-what-bars-the-system-state.patch): cpu0-5 use CPU_SUSPEND in system sleep, WFI while awake;
  the first one of each CPU is made at boot, and a boot that lost one there makes the next use none; a device that is still on keeps the
  system state out; `machdep.piano_sleep` names what was up. Needs the PianoDpu of the same date (`piano-dpu-cold` 1), or every sleep ends at `cl5` with `display!`.
  `tooling/k27/test-piano-suspend.py`, `tooling/k27/piano-pm/test-piano-first-cluster-wfi.py`. See [power.md](../../docs/power.md) §3.5, §3.8.
- [0229](0229-k27-an-unattended-trial-returns-to-the-installed-system.patch): two words for the image of a trial with nobody at the tablet, nothing without them.
  `piano-reset-to=system` (with `piano-reset-after=N`) makes every reset start the installed system; `piano-sleep-shallow=N` keeps the
  first N sleeps at `cl5`.
- [0230](0230-k27-what-of-ours-stays-voted-in-a-system-sleep.patch): the line `own:` of `machdep.piano_rpmh_tcs` (our clock votes, and
  which votes of ours stand asleep); an alarm whose second went by while it was written is set again;
  `machdep.piano_sleep_max_next` up to 3600 s; with `piano-sleep-shallow=N` a lost sleep does not bar `ss3` from the next boot. `tooling/k27/test-piano-suspend.py`.

### Shorter ways through the kernel (0231 to 0237)

What [teyuu5757/Surface-X2-Hackintosh](https://github.com/teyuu5757/Surface-X2-Hackintosh) at `069e8fd` does in the kernel and this one
did not, measured against its patches one by one in [kernel-paths.md](../../docs/kernel-paths.md). No switches. None of them changes
which idle state a CPU takes, or when. Not run on a tablet yet. Host test: `tooling/k27/test-k27-surface-paths.py`; rows and a stress test
for the tablet: [`tooling/benchmarks/smallwork`](../../tooling/benchmarks/smallwork/README.md).

- [0231](0231-k27-an-idle-cpu-keeps-its-caches.patch): no clean of the data cache by set and way at each idle, and a large range for a
  device is cleaned by address. The set/way loop read the geometry in the wrong format and never reached the other cluster.
- [0232](0232-k27-a-wait-of-a-few-microseconds-is-no-sleep.patch): `delay()` and `IODelay()` of up to 10 us stay on the CPU. Before, each
  one put the thread to sleep, because nobody tells this kernel the latency of an idle CPU.
- [0233](0233-k27-parent-and-child-copy-pages-without-sleeping.patch): after a fork, a thread that meets the other process copying the same
  page looks again for 16 to 32 us before it sleeps. Needs 0232.
- [0234](0234-k27-the-time-accounts-without-atomic-instructions.patch): the sequence lock of the time accounts has one writer and needs no
  atomic instruction. Its reader gets the load fence that Apple's source lacks.
- [0235](0235-k27-the-other-cpus-are-told-only-what-they-need.patch): no TLB broadcast for a range without an entry, for a page that only
  becomes writable, and no barrier for a page that had no entry. The header has the argument from the ARM ARM.

Two more are our own (W-456): the kernel's 4 KiB pages under the programs' 16 KiB ones make more steps of the same work. Host test with the
kernel's own code and controls: `tooling/k27/test-k27-fault-cost.py`. Row for the tablet: `newmem.sh` in `smallwork`, before and after.

- [0236](0236-k27-a-sequential-write-fills-the-programs-page.patch): a write fault that goes on from the kernel page before it fills the
  program's whole 16 KiB page. New memory took four faults where a Mac takes one. Plain private memory only, and never when memory is short.
  Its first form never filled anything on the tablet: it asked the pager of memory that has none yet.
- [0237](0237-k27-nest-the-shared-region-a-table-at-a-time.patch): a new address space takes the shared region's 2 MiB entries table by
  table. Before, each entry was up to three walks from the root.

### A wake by Bluetooth (0238)

- [0238](0238-k27-the-bluetooth-controller-ends-a-system-sleep.patch): while PianoBluetooth says that the controller sleeps with its power
  on, a falling edge of gpio27 (RX of UART14, PDC pin 84, INTID 592) ends the suspend with the reason `bluetooth`, as the stock system's
  `hs_uart_wakeup` does. A dark wake; input of a keyboard or a mouse makes it a full one. PianoBluetooth asks by
  `callPlatformFunction("piano-sleep-bluetooth")`: under a kernel without it the driver cuts the controller's power as before. Host test:
  `tooling/k27/test-piano-suspend.py`. Not run on a tablet yet.

### A sleep soon after a wake (0239)

- [0239](0239-k27-a-sleep-soon-after-a-wake-keeps-its-watchdog-fed.patch): a sleep that begins just as the watch over the last wake ends
  (240 s after it) had no alarm for the watchdog's feeds. Where `piano-boot-guard` or `piano-reset-after` keeps the watchdog on, the
  tablet was reset 32 s later. The watchdog's owner is asked now, and the watch ends before the sleep takes its own hold. From
  yzddmr6/onepluspad-2pro-macos `294ca6c0`. Host test: `tooling/k27/test-piano-suspend.py`, scenario `wake-watch`. Not run on a tablet yet.

### Faults of the base that the sister projects repaired (0241 to 0248)

W-654 compared every fix of the OnePlus Pad 2 Pro and the OPPO Pad Mini projects since 2026-12-27 with this tree. These faults were
here too. Host test with the kernel's own code and controls: `tooling/k27/test-k27-upstream-0102.py`. Not run on a tablet yet.

- [0241](0241-k27-a-programs-signed-pointer-is-checked-without-a-trap.patch): a wrong signed pointer of a program ends that program. On a CPU with FPAC it stopped the whole tablet. OnePlus `8f4911fb`.
- [0242](0242-k27-what-a-program-writes-past-a-mapped-files-end-is-clean-once-synced.patch): what a program writes between a mapped file's end and the end of its own 16 KiB page is clean once synced; each sync failed
  on it before. Pages further out are refused as they were. OnePlus `7382ae60`; test in `test-k27-user-pages.py`.
- [0243](0243-k27-a-compressed-file-that-could-not-be-read-is-asked-again.patch): a failed read of a compressed file's flags or header is done again, up to four times, and never kept. Before, the file was
  empty for everybody until its vnode went. `sysctl kern.decmpfs_failed_looks` counts the failures. OPPO pull request 522, open there.
- [0245](0245-k27-a-question-who-holds-a-queue-names-no-owner.patch): libdispatch's question who holds a queue changes nothing in the kernel. 0156 noted a tentative owner, for which no thread was
  asked for any more. OPPO's patch 0054, origin OnePlus `529fb4024`.
- [0246](0246-k27-the-switches-of-the-kernels-own-tests-only-with-debug.patch): the sysctls of Apple's own kernel tests that every program could write are built with `DEBUG` only. OnePlus `1582f39d`.
- [0247](0247-k27-the-clusters-are-counted-on-a-cpu-without-sme.patch): `dispatch_apply()` by cluster gets its answer on a CPU without SME; libdispatch ended the program before. OnePlus `2c4f1b11`.
- [0248](0248-k27-a-service-port-connection-is-checked-not-announced.patch): the security policies can refuse when a program connects to a service, as in macOS 27. The sources declare that
  hook without a result, and the type is part of a pointer's signature: with Apple's EndpointSecurity extension loaded, the first connection stopped the kernel. `tooling/kc/check-mac-hooks.py`
  compares the type of every hook of every extension; this was the only one that differed in 26C5035r and 26C91. OnePlus `6544300d`, `fb47694a`.

### VideoToolbox finds our plug-in in every sandbox (0249)

- [0249](0249-k27-videotoolbox-finds-our-plug-in-in-every-sandbox.patch): a read-only union view of `/Library/Video/Plug-Ins` over `/System/Library/Video/Plug-Ins` before launchd, mounted by 0074's
  function with `sheng-gpu-addon=1`, only when `PianoVideoEncoders.bundle` is installed. Screen Sharing's `avconferenced` may not read the first folder, so its HEVC 4:4:4 never reached
  Apple's software decoder (`W-668`, [video.md](../../docs/drivers/video.md) section 22). Host test: `tooling/k27/test-video-plugins-view.py`. Not run on a tablet yet.
