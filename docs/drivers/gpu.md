# GPU: Adreno 830 (PianoA830 = Adreno830 + piano's board glue; Metal side = AdrenoMetal plugin + Turnip on ABI v2)

## Daily status (2026-11-27)

- **Installed v13.1y12q.** Adreno 830 runs WindowServer and Metal apps with the Android-aligned 14-level frequency curve
  up to **1100 MHz** and the default docked skin-temperature table. The daily configuration uses **4 KiB paged GPU memory**
  capped at **7168 MiB**, with no fixed pool, and **64 client windows of 4 GiB** in a 256 GiB aperture, with a 1 GiB per-object
  limit. The November 26 installed v13.1y12l check recorded no GPU open refusals or page faults and passed **30/30** graded
  ImageIO, Core Image on Metal, MetalKit texture and Quick Look paths, including the 4032-pixel JPEG and HEIC cases.
  [Support status](../STATUS.md) · [Docked table default](../../package/PianoA830/board/PianoA830.cpp) · [November 26 Metal results](../results-2026-11-26.md#core-image-and-metal)
- **Sustained Metal 3D on installed v13.1y12q, November 27.** The ten-minute Goal 12 run on `inst-y12q-obs4` completed
  **35,985 frames at 59.98 fps**. The GPU sustained **967–1050 MHz** with **zero recoveries or faults**. Drawable
  `presentedTime` was unavailable (`presented=0`), so FPS measures Metal completions.
  [Full benchmark and SSH wrapper outcome](../results-2026-11-27.md#sustained-metal-3d-installed-v131y12q)
- **Chrome on installed v13.1y12q, November 27.** With no GPU, WebGPU or sandbox flags, **6/6 WebGPU contexts** opened on
  `qualcomm` / `adreno-8xx` with `fallback_adapter = false`, correct compute results and exact pixel readback. **WebGL 2 reached
  37.89 fps** at 3200 × 1738 through ANGLE Metal. All 17 Chrome processes reported secure V8 sandbox mode.
  [November 27 Chrome results](../results-2026-11-27.md#chrome)
- **Extra RAM.** The daily system uses a 13 GiB memory window (13310 MiB). The November 26 RAM EFI audit released **0 MiB**
  and awaits owner verification. Qualification of the extra-RAM GPU tier and driver pools is still pending.
  [November 26 memory results](../results-2026-11-26.md#memory) · [EFI audit](../results-2026-11-26.md#efi-memory-battery-and-video) · [Extra-RAM GPU tier](ram-extra.md)

Chrome on RAM boots remains pending.
[November 27 results](../results-2026-11-27.md) · [Support status](../STATUS.md)

## Hang recovery and render-server replacement

A hang costs the queue it happened in. The kernel holds submissions, takes a snapshot, stops the GPU and then decides. The job the CP stood in is given up, and with it what that queue still had in line. Every other queue goes on, those of the same program included: jobs that were on a ring run again and the rest stays in line, each with the fence it was given. A discarded fence passes and answers `NativeAdrenoAbiFenceDiscarded`. Blame needs a sign that a shader ran. Without one (a lost doorbell, a failed GMU) nobody loses a job, unless the CP stands in the same job at the next recovery too. A program that hangs the GPU three times, each within 60 s of the last, loses all its jobs and gets no more, except WindowServer. A closed program's job ends like any other; when only such jobs are left and one does not end, the kernel restarts the GPU for it. No number of recoveries takes the GPU offline. A restart that fails does, until a program leaves or opens the device. After onepluspad-2pro-macos `4cd6dacb`.

A fenced write of a 64-bit GPU register goes out as two halves. Since W-654 the AHB fence status is read after each half, not once after both: a dropped low half was overwritten by the status of the high one. After onepluspad-2pro-macos `ff75edc1`.

The installed GPU context bank is polled every 5 ms while work is outstanding. Its SCTLR terminates faulting accesses and allows later ones to proceed while the fault is pending. The driver clears FSR and explicitly terminates a stalled request through RESUME. A faulted read can supply invalid data and a faulted write is dropped. The fence can still retire, and the termination spends no recovery budget. The watchdog handles a job that stops making progress. The per-boot read-back in `machdep.piano_gpu_state` includes `smmu_faults`, `faults_terminated`, `recoveries` and `lost_events`.

| Comparison | Qualcomm KGSL | Linux msm | PianoA830 |
|---|---|---|---|
| Same — fault attribution and snapshot | Records a context fault, snapshots and applies the guilty-context policy. [adreno_hwsched.c:2180–2205](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L2180-L2205) | Looks up the stalled submit and increments its queue fault count. [msm_gpu.c:511–550](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/msm_gpu.c#L511-L550) | Captures BR/BV and SMMU state. A hang ends the queue's jobs, not the connection. |
| Same — preserve innocent work | Retires completed or invalid-context commands and resubmits eligible commands. [adreno_hwsched.c:1828–1865](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L1828-L1865) | Advances the hung ring by one fence, retires the culprit and resubmits the remainder. An unusable VM supplies zero commands. [msm_gpu.c:599–641](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/msm_gpu.c#L599-L641) | Puts every other queue's jobs back in line, with their fences. |
| Different — reset and throttle | Can request a context soft reset, throttle faults, or cold-boot the GMU and replay. [adreno_hwsched.c:2083–2094, 2303–2320](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L2303-L2320) · [adreno_gen8_hwsched.c:1584–1632](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_gen8_hwsched.c#L1584-L1632) | a6xx_recover performs the hardware reset under the worker's retirement/replay sequence. [a6xx_gpu.c:1635–1684](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/adreno/a6xx_gpu.c#L1635-L1684) | Forces off and restarts the GMU/CP. The third hang of one program, each within 60 s of the last, bars that program. |
| Missing — firmware attribution and compositor slots | Gen8 can obtain context IDs from the firmware fault packet. [adreno_hwsched.c:2246–2268](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L2246-L2268) | DRM uses submit queues and VM references. [msm_gpu.c:531–556](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/msm_gpu.c#L531-L556) | Takes the owner from the job on the ring the CP stood in. WindowServer's reserved slot is local policy. Reopen retries releaseAll on closed connections under the registry lock before a replacement can acquire slot 0. |

Before the first recovery, opens and closes follow the kext12 slot policy. The first render-server open takes slot 0 and its mailbox. After a clean close the same PID can immediately acquire both again. A persistent slot-0 orphan gets one zero-timeout teardown attempt and a busy result. Only an orphan that participated in a completed reset can extend the replacement wait. The render open/close console records identify the connection and slot, sleeps, teardown status and producer/mailbox grants. Physical panel publication separately requires NativeGopDisplay to verify the DPU mode during framebuffer startup.

The watchdog looks every 250 ms and calls a hang after 500 ms in which no job of a ring advanced and the shader cores were idle. The service thread asks a long job on its own to make room for a moment. A shader that keeps the cores busy is waited for, however long another program's switch waits for it: from outside, one that ends in 8 s looks like one that never does. Only the GPU's own hang detector (RBBM, `A830FaultHang`) ends the second kind. The latest `GPU recovery event` in `machdep.piano_gpu_recovery` includes the outcome, cause, reason, culprit PID and name, captured fault address, elapsed microseconds, innocent submits replayed and orphans freed during reopen. The unified log emits up to eight such lines per minute. An unknown address means neither captured context bank reported a fault. An unknown owner means the driver could not attribute the event.

## Mirroring (W-663)

2027-01-03; host-tested, not yet run on a tablet. For every mirrored display (AirPlay, a program's virtual display, USB-C) WindowServer makes the picture with one scaled copy of the desktop's surface. It asks IOSurfaceAccelerator, and that asks the
IOKit service `AppleM2ScalerCSCDriver`. Without the service `IOSurfaceAcceleratorCreate` gives no object, WindowServer ends on that, and the
desktop session ends with it. A copy that is refused or fails only leaves the picture as it was.

- **The service** (`board/PianoA830Mirror.cpp`) has that name and the one selector that is used (1, a request of 0x1b0 bytes, 26C91). Only
  WindowServer can open it. A request names its surfaces by ID, looked up in WindowServer's own list, and is checked field by field. What is
  taken: plain and lossless `BGRA`, `l10r`, `w30r` and `RGhA`, any scale, the black border around a picture of another shape. Anything
  else is refused with a reason in the log.
- **Apple's class of the same name** stays out of the collection: `ARMPlatformStandIn` stands in for its kext and has the three symbols
  IOMobileGraphicsFamily takes from it (`ScalerStandIn.cpp`).
- **The copy** (`adreno830/A830Mirror.h`) is a job of the 2D engine, as Turnip's `vkCmdBlitImage` makes one. It is in line before the request
  returns: behind the frame that draws the desktop, and before whoever reads the picture next. A thread of the service waits for the end
  and then signals the events and the callback.
- **Its place in line** is the desktop's ring, behind the compositor's jobs. The source is only read, so the next frame of the desktop
  waits for nothing but the copy's own time on the ring, about 1 ms at 3200 x 2136 (inferred from the engine's fill rate, not measured).
- **Memory**: the surfaces stay imported while they are mirrored, and go one second after the last copy.
- **The panel stays on direct scan-out.** The display leases the desktop's surface only when nobody else has its pages mapped
  (`NativeAdrenoVm::beginDisplayLease`). It now allows one more mapping: the mirror's own, read only, of the same descriptor. Any other
  second mapping ends the lease as before.
- **Sleep, a hang, a lost GPU**: the copies are an ordinary client's jobs (`NativeAdrenoOwnClient.h`), under the name `mirror`. A job the
  recovery gives up ends with an error in its callback. A surface that its owner lets go is kept until its job is over.
- **The rotated desktop** reaches the service as an upright picture: WindowServer asks for no turn.

To look: `ioreg -rc AppleM2ScalerCSCDriver` has `Copied`, `Failed` and `Refused`. The reasons are in the kernel's log as `PianoA830: mirror`.

## Host audit for OWNER-GOAL-GPU-1650 (2026-11-28)

The daily profile keeps `piano-gpu=2 piano-gpu-daily=1 piano-gpu-r3b=1`. Its `piano-gpu-user-vm=1` is retired (IMPL-WP5, 2026-12-08): the kext no longer reads the argument and prints no `gpu bo backing: user fallback` line.
The audit exercised three wire workers. The docked thermal table, qualification limits and external ceiling slots retain their existing settings.

| Path | Finding and repair |
| --- | --- |
| Command ring and fences | The submit lock serializes client context selection, job references and WPTR publication. The ring reserves a gap and publishes both spans of a wrapped write before ringing the doorbell. On 32-bit rollover the ring now advances from `0xffffffff` to 1. Fence 0 is reserved by ABI v2. Wait validation, retry, fault attribution, replay and retirement accounting handle that transition. The display reads the current hardware completion word, since an old cached observation can compare as newer after half a counter cycle. |
| Client VM and teardown | PianoA830 uses one GPU SMMU context in CB0 with ASID 1. Each connection gets a VA window, a queue range and a CP context token. Pageable named-entry backing for user BOs was selected by `piano-gpu-user-vm=1` (retired, IMPL-WP5: no reader). A job holds its BOs until CP retirement or confirmed reset. Retirement now clears the matching BO fence watermark so a long-idle BO remains releasable. An interrupted close can leave a core and its window with the orphan reaper until the last fence retires. Unmap publishes the removed leaves, invalidates by page or ASID and waits for TLBSYNC before freeing backing. A separate trim invalidates the ASID and syncs before recycling unlinked tables. Runtime map, unmap and trim hold CX access across those transactions. Full CX collapse restores the SMMU contexts and routes before GMU restart. |
| Wire workers | Close publishes cancellation before taking the connection lock and wakes fence sleepers. An allocation stops claiming new parts on cancellation or the first prepare failure. It joins every prepare already started, completes the successfully wired parts, then releases the descriptors. Failure to prove release keeps the affected backing quarantined. |
| Watchdog, GMU and DCVS | Recovery closes admission, drains host register and table access, checks force-off and GX-off proof, initializes HFI, and resets the CP ring before replay. A timed-out register or table operation, failed force-off, failed HFI init or failed ring reset leaves the device lost and preserves backing whose safety is uncertain. A successful daily recovery starts at the qualification low vote, carries the acknowledged GMU vote into DCVS, and can replay innocent jobs with their original fences. Existing restart and external thermal ceilings still bound the next vote. |

The sanitizer fixtures exercise four concurrent client cores through 120 submission bursts, ring and fence rollover, a simulated
abrupt close with a pending job, delayed teardown, TLB sync and VA reuse. The recovery fixture triggers the watchdog on
either side of rollover and checks a capped restart, innocent-client replay and fresh work after recovery. The wire fixture blocks
all three workers, cancels a client during prepare, injects an allocation failure in another batch and accounts for every descriptor.

The full PianoA830 runner and targeted reruns validated 60 Adreno checks in each configuration (upstream and macOS) with
ASan/UBSan and warnings treated as errors. All nine board suites and both macOS policy checks passed. The ABI v2 host handshake
passed, and the SM8750 power test caught all 26 injected mutations. The arm64e kext built and linked against the macOS 27.3
mac17j collection with 505 kernel imports and four family imports resolved, and zero problem slots in the 272-slot IOAccelerator
vtable check. The runner records four known input differences per configuration. The register comparison needs the unpublished
Mesa export, and three upstream firmware tests expect 13T firmware. The build verified all four Piano firmware pins. The optional
upstream kernel archive check needs its own UniXNU build tree.

### Metal and Turnip bridge

| Path | Host audit |
| --- | --- |
| IOKit ABI v2 | The direct and NTNL transports now reject successful replies of the wrong size. ABI v2 still uses a 3,104-byte Submit and a 64-bit wire fence constrained to nonzero 32-bit values. The layout tests check field offsets, sizes, selector lengths and independent capability bits. The IOKit handshake submits 256 commands, retires them at depth three and rejects a 416-byte v1 Submit. |
| Fences and reset | Darwin publishes a resolved sync and its fence atomically. An empty submit inherits the queue's full unsigned fence, including values above `0x7fffffff`. Wait-any returns device loss on a failed fence and polls each sync once per pass. Pending submission waits check the device-loss latch between short condition waits. The software CP test exercises multi-frame fence reuse, a pending empty submit, and a wait that observes an injected reset status. |
| BOs and IOSurfaces | The frontend locks and retains the IOSurface per import attempt, holds active texture generations through completion, and drops idle cache retains outside the import lock. Turnip defers release until the fence retires and keeps the IOVA reserved when BO cleanup is uncertain. A short successful CPU view now unmaps before the lease is returned. Connection loss during allocation, import or map propagates as device loss without capacity retries. Frontend drawable callbacks present only after a successful command; refusal still releases owners and delivers the command error. |
| WindowServer and WebGPU | The software-CP plugin test exercises render, compute, blit and IOSurface churn in desktop and smaller client windows. The family and cache fixtures cover the browser image allowlist and the sandboxed cache fallback. Host tests exercise these paths through the plugin and kernel ABI. Live WindowServer, Chrome and Safari behavior remains part of the image gate. |
| Frame times | The display probe reports distinct positive presentations, nearest-rank percentiles, histogram, estimated missed slots and stalls. The sustain grader derives each ten-second completion window from callback times, carries the gap across window boundaries and reports drawable cadence separately. The saved PianoGpuBench CSV can be regraded without its mixed GPU-end/completion fallback or duplicate presentation timestamps. |

[Userspace build and tests](gpu-userspace.md#metal-bridge-host-audit) · [Frame-time probe](../tools/frametime.md) · [Sustained 3D grader](../tools/metal-sustain.md)

## Fix-image gate

**HOLD under OWNER-1037.** The bridge audit used host-only fixtures and incremental relinks. The available Rust bridge archive
still embeds compile-time source paths, so the updated staging gate requires a path-remapped archive and a fresh bundle check.
Hardware qualification needs matched control and fix-image evidence:

- Capture at least 60 seconds of distinct positive drawable timestamps at 60 Hz. Apply the [frame-time gate](../tools/frametime.md#proposed-goal-12-gate)
  to p50, p95, p99, maximum interval and missed slots. Keep both scanout links and the in-run DPU new-surface cadence as corroboration.
- Capture the undisturbed ten-minute textured Metal 3D run with frame CSV, console markers, verified process exit, and before/after
  GPU recovery counters. Keep completion and presentation cadence visible and require zero unexpected hangs, resets, SMMU faults or
  fence stalls. The historical 30 fps sustain floor alone cannot establish steady 60 Hz presentation.
- In a separate mixed-load run, compare WindowServer, Chrome and Safari WebGPU while Metal 3D is active. Reopen browser or Metal
  clients and check that mappings, wired bytes and orphan slots return to baseline. Test deliberate timeout recovery separately,
  require a fresh client to complete work, and verify GPU and bus votes against active thermal ceilings through sleep/wake.

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time.

Status 2026-11-11: `package/PianoA830` is in the native kext list (`configs/k27-native-kexts.txt`), inert unless `piano-gpu=N`.
Late on 2026-11-11, built and host-tested, not run: the GPU's part of a system suspend (`piano-gpu-suspend=1`), one ceiling slot per caller (§8). The system cache slices are the kernel's since k27 0204.
On the tablet: the read-only survey (piano-gpu=1, 07:12), S1..S10 all ok on the first full run (`GPU RUN 160M`, 44-53 C), and with
the NativeAdrenoMetal plugin (Turnip on ABI v2) in the seed **the macOS login screen composited by WindowServer on the A830**
(camera, about 3.5 min into the boot).

### 1. Purpose and gate

GPU-composited macOS desktop (WindowServer/Core Animation on Metal) on the real A830 instead of the VM's virtio tunnel. Gates
**M5** (plan §5). Until then WindowServer composites in software into the GOP framebuffer (display.md, soft-metal.md).

### 2. Hardware facts

| Item | Value | Source | State |
|---|---|---|---|
| GPU | A830, Gen8, chip id `0x44050001` | boot DT `compatible = "qcom,adreno-44050001"`; survey | verified |
| SoC | SMEM socinfo **639**, feature code 2 (13T: 618) | survey S0; boot DT `qcom,msm-id 0x100027f`; stock DT lists 618/639 | verified |
| Speed bin | fuse `0x221c8138` bits 8:0 = **0xe8** = KGSL bin 2 (14 levels to 1100 MHz) | survey S0 | verified |
| Windows | GPU `0x3d00000+0x40000` (boot DT: +0x6d000), RSCC `0x3d50000`, CX_DBGC `0x3d61000`, CX_MISC `0x3d9e000`, GMU `0x3d37000+0x68000` (KGSL base; boot DT `gmu@3d6c000+0x32000` inside), GMU AO `0x3d40000`, GPU_CC `0x3d90000+0x9800`, GCC `0x100000`, SMMU `0x3da0000+0x40000` | `package/PianoA830/board/PianoGpuInputs.h` | verified (DTs) |
| Interrupts (INTID) | GPU 332, cx_host 112, GMU hfi 336 / gmu 337, SMMU global 706 + CB 710..713 (25 banks), SCM wait queue 994 | same | verified (DTs); unused: polled |
| Streams | GPU SID 0, LPAC SID 1, GMU SID 5 | boot DT iommus | verified |
| Reserved | cmd-db `0x81c60000+0x20000`, SMEM `0x81d00000+0x200000`, ZAP `0x9b09a000+0x2000` (all no-map) | boot DT | verified; ZAP readable before PAS (survey) |
| RPMh | apps RSC DRV-2 `0x16520000`, v3, NTCS 8, NCMD 16, TCS 0..2 idle at hand-over | survey | verified |
| Power state at hand-over | GCC GPU_CFG_AHB on (0x88000003), GPLL0 locked, GPU votes clear; GPU_CC: CX GDSC collapsed (CX_GDSCR 0x0222f801), PLL0 off (L 0x440000), GMU/HUB RCGs off, AHB/CX_GMU/SMMU-vote branches off | survey | verified: GPU fully off, as the 13T's cold state |
| Firmware | `gen80000_gmu.bin` (= 13T), `_sqe.fw`, `_aqe.fw` (piano builds), piano-signed `gen80000_zap.mbn`; pins in `board/piano-gpu-firmware.json` | stock vendor_a/odm_a copies | verified (S0 "FW ok") |

### 3. Ubuntu as the specification

Linux `drm/msm` (a8xx), KGSL and `clk/qcom` (GPL-2.0) are read as specification only; nothing is copied. Adreno830's `A830Regs.h` and
the generated `A830HwInit.h` are register facts as upstream ships them. piano's two device trees are the board input (§7).

### 4. UniXNU template to build on

**Adreno830** 1a13210 (MIT), the 13T's whole A830 kernel driver (S0-S10 and a GPU desktop under iPadOS on the same SoC and Gunyah),
with **ArmSmmu4K** 3ba9245 (the revision it was tested with) and **AdrenoPM4**; board glue derived from **UniXNU-Pagani_SM8750**
25b1109 (`PaganiGpuBoard.cpp`, the inputs generator, the firmware embed); the macOS accelerator from the VM-era GPU
kext. Provenance, hashes and every changed file: `package/PianoA830/UPSTREAM`.

macOS-27 deltas (compiled only with `-DADRENO830_MACOS`; host tests build both ways):
- S9 without the iPadOS-only staged `IOAcceleratorES`: `native_adreno_publish` registers `NativeAdrenoGpuPublished`, the kext's
  `AGXAccelerator : IOAccelerator` personality matches it (MetalPluginName `NativeAdrenoMetal`, MetalPluginClassName
  `NativeAdrenoMetalDevice`, the VM's contract). The personality also carries `IOGLBundleName AppleMetalOpenGLRenderer` /
  `IOGLESBundleName AppleMetalGLRenderer` (the 70dd32ea re-land, K15 VLC / K18 IINA: 27.3's libGFXShared skips accelerators
  without `IOGLBundleName`, so without it CGL has zero renderers and every `vo=gpu`/`caopengllayer` client stalls; the named
  bundles are Apple's own, gated on our device by frontend 0015's caller-scoped Apple7 answer).
  `piano-gpu-gl=0` (compiled default 1, args-governed-defaults.txt) removes both keys again in `AGXAccelerator::start` — the
  A/B switch if a CGL client trips the renderer's next gate (`gldCreateContext`); the VM path publishes the same pair in
  `kMetalPrepare`, guarded the same way.
- WindowServer is the render server (the six "backboardd" sites, as Adreno740 7487f72); macOS client lists (`NativeAdrenoPublish.h`).
- `AGXAccelerator` (and the VM path's accelerator) publishes `gpu-core-count` = 6, the property Apple's accelerators carry and
  `gpuCoreCount` answers from: the A830 has six shader processors (Mesa's `num_ccu`, two in each of three slices).
- `NativeAdrenoGpuPublished` is an `AppleARMIODevice` of the type "sgx", and `AGXAccelerator` carries `vendor-id` and `model` itself:
  [how Unreal Engine finds the GPU](#how-unreal-engine-finds-the-gpu-w-648-2027-01-02).
- The 128 KiB cmd-db snapshot and the 128 KiB BO-pool extent table on the heap (the KC's largest native `__DATA` gap is ~166 KiB).
- k27 KPIs: none missing for this code (`check-kext-imports.py`: 0 unresolved); `armcpu_spi_attach/count` bind the kernel's exports
  — the k27 kernel defines both (docs/power-irq.md §2.1) and `build-native-piano-a830.sh` passes `coalesce-weak.py --externalize`
  for them, since with one weak definition per symbol the native linker would bind `kArmCpu` to A830Irq.cpp's own refusing stubs
  (the fence line INTID 332 never attached, every stage polled). `armcpu_spi_mask` has no default in the driver: a kernel without it fails the import
  check. With it 332, 336, 337 and 112 are off at the interrupt controller while the GPU sleeps or recovers (docs/power-irq.md §2.1).
- Weak definitions: the KC's native linker has no weak coalescing (each object would keep its own `adreno830_profile_value`, the
  publish shell its no-op `adreno830_dcvs_submit`); `tooling/k27/coalesce-weak.py` gives the objects ld's semantics (17 symbols).
- The BootProgress hooks are the kext's: the status rows, stage results and the register trace go through a line ring that a
  logger thread prints with IOLog (the driver calls them with interrupts off; printing there hung the first S1 run).

### 5. IOKit family / ABI

`PianoA830 : IOService` publishes the AGXAccelerator user client with open type
`0x64147` and **ABI v6**. Direct selectors and the NTNL tunnel use the same records
from `package/PianoA830/adreno830/NativeAdrenoABI.h`. The driver logs an ABI
mismatch when a GPU client opens with the obsolete type. Turnip and the kernel
are built and staged as a pair. The offline handshake runs in
`tooling/k27/check-a830-abi-host.py`.

| Selector | Request and behavior |
|---|---|
| 16 BoImport | A 24-byte address, size and IOSurfaceID. The ID names the surface whose pages are imported (0: ordinary memory); a CPU lock of that surface then waits for the jobs that write it. An ID the calling task cannot see refuses the import. |
| 17 SetPriority | An 8-byte foreground/background pair. The ring executes jobs in order. |
| 18 Note | A 128-byte pass or pipeline record with up to 30 words. |
| 20 GetSurfaceGen | An 8-byte BO handle and 8-byte reply with the conservative write epoch for a mapped import. |
| 21 BoSetPurgeable | Sets the purgeable state of an eligible owned BO. |
| 22 GetTransientInfo | No input; a 24-byte reply with the ring-wide overlap budget, the ring-wide in-flight transient charge, the connection's job slots and the memory pressure. |
| 23 SubmitJob | One variable-length record: a 48-byte header, up to 128 executable IBs (24 bytes each), up to 60 tagged access entries for surface-write fences (24 bytes each) and up to the queried pin ceiling (16,384) of 64-bit BO handles, at most 135,632 bytes. The header carries the job's transient charge against the overlap budget. A record of up to 4,088 bytes travels in band; a larger one out of line. The kernel copies each part once. |
| 26 ComputeHold | Optional, outside the ABI version (a kernel without it answers `kIOReturnUnsupported`). An 8-byte `{mhz_or_level, hold_ms}` and no reply: the connection holds the GPU at a clock floor, awake and with GX powered, for at most 10 s per call. See "GPU compute hold" below. |

`sysctl machdep.piano_adreno_submit_retry` (read-only) counts the kernel's Busy and retry answers to submissions since boot, one per
answer, by reason: `transient` (the shared transient budget is over), `ring` (no ring room), `slot` (no job slot for the range),
`power` (a power transition), `recovery` (a halt, a pending or just-finished recovery), `lease` (a display lease in the way), `gate`
(the GPU dispatcher chose another request). It then shows the ring-wide transient state: `transient_bytes` now, `transient_peak` since
boot, `limit` (the budget at the pressure now) and `pressure` (0 Normal, 1 Warning, 2 Urgent, 3 Critical; Critical gives a limit of 0). Host test: `test_submit`.

`sysctl machdep.piano_adreno_submit_spans` (read-only, an instrument for the 91→92 submit-to-wake cost) shows the CPU time of seven
kernel sections since boot, `name=calls/ns/items` each: `prepare` (the whole job preparation, Ring lock dropped), `hold` (the pin
holdJob loop inside it; items = pins held), `relock` (submit retaking the Ring lock after it), `release` (the waiter's per-pin
retireJobAfterCompletion with the Ring lock dropped; items = pins), `release_relock` (the waiter retaking the Ring lock), `charge`
(the W-097 retirement charge) and `surface` (the user client's surface fence-table and CPU-lock record per submission; items =
surfaces). Mean per call = ns / calls. Host tests: `test_submit`, `test_surfacesync`.

`sysctl machdep.piano_adreno_submit_entry` (read-only) counts what reaches the SubmitJob entry since boot: `inband` and `ool`
records (IOKit sends a structure input over 4,096 bytes out of line; the entry takes it from the structure-input descriptor), `ool_max`
(the largest out-of-line record in bytes), then every non-success answer by its site: `selector` (no such method), `ool_size`,
`ool_method` and `ool_read` (an out-of-line input that is not one readable SubmitJob record), `shape` (scalars on selector 23, in
band or out of line alike, as the deleted table entry refused them, or a reply buffer of the wrong size; an async wake port is
admitted, as it was), `record` (a record whose size does not match its counts, a count past its bound, or bytes that could
not be read), `no_memory`, `closed` (the connection is closing or lost), `busy` (Busy or retry; reasons in `submit_retry`) and
`refused` (any other refusal by submit). Each refusal also prints `gpu entry refused: ...` (the first per process, reason and status,
then at the 10th, 100th, ... with the count). Host tests: `test_entry`, `test_p1vm`, the submit/close fixture.

### 6. Boot args

| Argument | Default | Effect |
|---|---|---|
| `piano-gpu=N` | 0 | 0 off (nothing mapped or published); 1 read-only survey around the driver's S0; 2 staged bring-up S1..S10, polled |
| `piano-gpu-survey=<bits>` | 0x7f at N=1, 0 at N=2 | 1 inputs/firmware, 2 GCC, 4 GPU_CC, 8 SMMU, 0x10 GMU/RSCC/CX_MISC, 0x20 DRV-2, 0x40 ZAP region, 0x80 GX GDSC (opt-in) |
| `piano-gpu-delay=<s>` | 0 | the survey/bring-up thread starts that late (ladder images: 20, after the root) |
| `piano-gpu-stop=N` | none | stop after S_N (N=1 forces 0) |
| `piano-gpu-trace=0/1/2/3` | 1 at N=2 | the register trace: every access and SMC before it is made; 0 off, 1 runs counted, 2 verbatim, both printed by the logger thread from a ring (with `-v` it can lag the driver by the whole bring-up); 3 runs counted and printed synchronously by the thread making the access, before it, with each line's uptime, plus a heartbeat line every second ([../forensics-2026-11-11.md](../forensics-2026-11-11.md)); slow with `-v` (tens of seconds for S1..S10) |
| `piano-gpu-mailbox-poll=1` | 0 | the render server's mailbox server polls as before 2026-11-12 (1 ms for a second after a request, else 16 ms: about 1000 wakeups a second while WindowServer draws). Default: a look every 1000 ms once the requests come with the mailbox's doorbell (8 rung, at most one in 64 not; line `gpu mailbox: the render server rings the doorbell: ...`), polled as before otherwise or when they stop ringing (`gpu mailbox: requests without the doorbell: polled again ...`); `board/PianoGpuIdle.h`, host test `test_gpu_idle` |
| `piano-gpu-mailbox-dark-ms=<ms>` | 250 | the mailbox server's wait while the display is off (NativeGopDisplay's `piano-display-power`, followed through its messages: `package/include/PianoDisplayFollow.h`) and no request came for a second; 0 keeps the lit wait; at most 1000; the display's power-on wakes the server at once |
| `piano-gpu-status=0..3` | 2 at N=2 | status rows (2: the diagnostic page) |
| other `piano-gpu-*`, `piano-screenoff`, `piano-diag` | driver's | Adreno830's `pagani-*` knobs renamed (README of `package/PianoA830/adreno830`), e.g. `piano-gpu-profile`, `piano-gpu-dcvs-max` |
| `piano-screenoff=2` (driver's, bit 1) | 0 | the DCVS screen rule: the GPU slumbers (CX kept; with bit 3 the full collapse) once the display has been off and the GPU quiet for 1 s. Since 2026-11-12 the board feeds the rule's word (`pagani_screen_state`: bit 0 off, the changes above it) from NativeGopDisplay's display power, so the rule can act natively; without the bit nothing reads it (default unchanged). Proposed default after a run: 2 (`docs/power.md` "Idle wakeups by driver") |
| `piano-gpu-tier` | retired | Removed with the GPU tier (IMPL-WP3): region1 is inside the probed window and the low DRAM is adopted, so no slab pool is left. The kext no longer reads the token; the kernel's inert WC runs (k27 0077/0089) still do until WP8 removes them. See [RAM16G R1, retired](ram-extra.md). |
| `piano-gpu-pool=<MiB>` | a quarter of the RAM, 512..2048 (2048 on piano: XNU reports 8192 MiB, about 13300 MiB with the 13 GiB window; S0 takes at most 2048, but XNU maps no block of 2 GiB, so S3 starts at 1024: `NativeAdrenoContiguousMaxBytes`) | the write-combined BO pool S3 reserves (halved until it succeeds, 64..2048); §8, "The BO pool" |
| `piano-gpu-va` | retired | Removed on 2026-12-23 (W-091) with the fixed connection table it chose. The GPU's address space is as large as its SMMU's stage-1 input (48 bits, read from the SMMU) and is cut into places, one per connection, made on demand: see [Connections](#connections-places-in-the-gpus-address-space). ioreg `NativeAdrenoGpu` keeps `NativeAdrenoClientSlots`, `NativeAdrenoClientVaEndMiB`, `NativeAdrenoClientWindowMiB`, `NativeAdrenoClientObjectMiB`, `NativeAdrenoClientInputBits` |
| `piano-gpu-metal-opens=<n>` | 0 (no limit) | connections ever granted to the plugin |
| `piano-gpu-idle=0/1/2` | 1 | 0 for legacy DCVS behavior. 1 uses the DCVS floor (222 MHz with the Android preset), a 250 ms idle window, and skips the automatic submission boost. Finger contact can pre-wake the GPU. 2 also enables host DDR idle votes and optional P1 full slumber. |
| `piano-gpu-idle-active-min=0/1` | 0 | With the guarded daily fullopp KGSL governor, a 222 MHz demand floor, and idle mode 1, vote 160 MHz after at least 80 ms quiet with no holders or work in flight. Submission admission restores the floor allowed by the existing ceilings and waits for the GMU ACK before dispatch. |
| `piano-gpu-idle-ms=<ms>` | 1000 | quiet (nothing submitted, in flight or held) this long: the idle votes and the slumber of level 2; 100..60000 |
| `piano-gpu-idle-slumber=0/1` | 1 | with level 2, P1's full slumber too (0: the votes alone); `piano-gpu-slumber` given wins |
| `piano-gpu-idle-ddr=<level>` | the scanout's (5 on piano) | the host DDR bus level of the display's floor: the lowest level holding twice the boot framebuffer's 120 Hz read rate (3.28 GB/s at 3200x2136); 5 = 6.67 GB/s |
| `piano-gpu-idle-rails=<vlvl>` | 0x140 | the shared host CX/MX floor in every idle mode (RPMh vlvl; 0x140 NOM_L1), applied in S10 after the GMU starts. The vote only lowers the bring-up request. Zero keeps the bring-up request. |
| `piano-gpu-idle-votes=0\|1\|2\|3` | 0 | Mode 1 only. Bit 0 reapplies the shared rail floor after `piano-gpu-idle-ms` of quiet. Bit 1 votes host DDR down to the display's floor and restores its baseline on the next submission. `machdep.piano_gpu_idle_votes` accepts root writes. `machdep.piano_gpu_idle_votes_state` includes the acknowledged host votes and DDR follow state: `ddr_kbps` the peak, `avg_kbps` the average, `gpu_avg_kbps` the GPU's part of it, `ddr_retry=1` a write to be sent again. `need_rails_top` stays zero. |
| `piano-gpu-idle-p1=0\|1\|<ms>` | 5000 | Level 1 only. Lit default 5000 ms, or the explicit `piano-gpu-idle-ms` if supplied. Dark idle bit 1 keeps its 100 ms timeout. Set 0 to disable lit slumber, 1 to follow `piano-gpu-idle-ms`, or 100..60000 for an explicit timeout. With nothing submitted, in flight or held, the GPU enters full slumber via S1..S10 (OOB handshake, GPU interrupts masked, lowest idle, RSCC TCS idle, PREPARE_SLUMBER with no vote, CX idle, RSCC sleep, GBIF halt, GMU and CX_MISC interrupts masked, the RCGs parked on XO, the CX GDSC collapsed, the APPS gfx/gmxc votes taken back). A finger contact, submission, VM map/free or GPU-time read wakes it: gfx/gmxc voted, CX up (CFG_GDSCR POWER_UP_COMPLETE), a look at whether GPU_CC and the GMU's TCM kept their state, then the SMMU, the CX timer and the GMU firmware restored when CX lost it, and the bring-up the recovery runs (gmuStart with the RSC wake, CP, secure resume). A failed entry or wake: the recovery, then no slumber for the boot. IFPC runs underneath it on every GMU start ([Idle power](#idle-power-ifpc-and-clock-gating)). Run-time switch `machdep.piano_gpu_idle_p1` (root; EINVAL for other values, EBUSY outside level 1 and on the strict R3b line); `machdep.piano_gpu_idle_p1_state` reads `mode ms phase entries aborts failures wakes blocked last_wake_us max_wake_us last_entry_us slept_ms gx_off gx_on gated332 gated336 gated337 gated112 line_errors` (gx_*: GFX_PWR_CLK_STATUS after each entry; gated*: interrupts of that line taken while the GPU was asleep or recovering, at most the few already on their way when the line went off; line_errors: the controller refused to switch 336 or 337). Lines: `idle -> slumber ...`, `wake after N ms asleep ... the wake took X ms`, the minute summary. The full collapse as the daily slumber is host-tested 2026-12-27, not run on the tablet; before it the slumber kept CX |
| `piano-gpu-ddr-floor=<level>` | the boot level (11) | the driver's S5 floor; given, level 2's S10 drop is skipped and the idle votes lower the DDR only while idle |
| `piano-gpu-suspend=0/1` | 0 | the GPU's part of a system suspend (§8, "System suspend"): kOff powers it down (the full slumber), PreSleep lowers its host votes, PostResume puts them back, kOn wakes it; only with `piano-gpu=2`, joined once the GPU runs |
| `piano-gpu-suspend-idle-ms=<ms>` | 500 | how long kOff waits for the GPU to be quiet (50..2000); not quiet: the suspend goes on without the GPU's share |
| `piano-gpu-suspend-rails=<vlvl>` | 0 | host CX/MX while suspended (RPMh vlvl, never above what is held, at least NOM_L1 while the panel scans); 0: the votes gone (CX-collapse configuration, only once UFS/USB/PCIe are down in their own kOff) |
| `piano-gpu-suspend-wake=0/1` | 1 | kOn wakes the GPU at once (0: the first submission wakes it) |
| `piano-gpu-suspend-fail-test=N` | 0 | a test's switch: suspend N counts as a failed slumber entry without touching the GPU (no gate, no wait, no slumber; no GPU suspend for the rest of the boot, as after a real failure): the cancel's proof (`docs/power.md` §6 test C2) |
| `piano-gpu-suspend-wake-ms=<ms>` | 100 | the first-frame bound the wake is reported against (1..10000) |
| `piano-gpu-suspend-display-ms=<ms>` | 300 | how long PreSleep waits for PianoDpu's panel sleep to finish (0..2000) |
| `piano-metal-report=0/1/2` | 1 | the plugin's abort reporter: off / the desktop's system processes / every process that loads the plugin (userspace, read through kern.bootargs) |
| `native-gop-display-gpu-fence=0/1` | 1 | NativeGopDisplay waits for the GPU's fence before a swap's copy (§8) |

The logger wakes for queued lines and pending row deadlines. Synchronous bring-up trace keeps its heartbeat.

#### Knob table

PianoA830 takes its column from PianoThermal's power-state report. It starts in `battery-auto` and also accepts reports from older
PianoThermal builds. The Low Power ceiling and the pack-temperature ladder use the report's power and thermal fields.

| Row | ac-strong | ac-weak | battery-high | battery-auto | low-power | battery-low |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `idle_votes` | 3 | 3 | 3 | 3 | 3 | 3 |

- `machdep.piano_gpu_knob_table` reads all rows followed by `knob_state=<state>`. Root writes space-separated `name=value` or
  `name=v0,v1,v2,v3,v4,v5` rows. A single value fills the row. `idle_votes` clamps to 0–3. Malformed input leaves the
  table intact and logs one line.
- A successful write to `machdep.piano_gpu_idle_votes` overrides the row in every state. `machdep.piano_gpu_knob_auto` reads the override count. Root writes `1` to clear the overrides.
- `piano-knob-idle_votes` accepts one or six boot values and takes precedence over the single-value `piano-gpu-idle-votes`.

#### Connections: places in the GPU's address space

Every open of the accelerator is a connection, and every connection has a place: its own window of the one GPU address space, and its
own submit range. Until 2026-12-23 the driver had a table of 64 of them, some kept back for named processes: an idle desktop held 42,
and a walk through System Settings was refused 29 times (W-091). Now (`NativeAdrenoPlaces.h`, `NativeAdrenoPlaceRegistry.h`):

- **The limit is the hardware's**: the stage-1 input size of the GPU's SMMU, 48 bits on SM8750 (IDR2.UBS; the TCR's T0SZ follows it).
  That is 6552 places: WindowServer's 63.5 GiB at 448 GiB, and 6551 windows of 40 GiB for everyone else. Place *n* follows from *n*,
  so no table of windows exists. The first 12 lie below 512 GiB; a session with more connections uses the places above it. WindowServer
  imports every window of every app into its own space, so its window is several times what the memory budget lets it hold: memory runs
  out before addresses do, and fragmentation cannot refuse an import. An app's window follows the same rule since 2026-12-30: it holds
  the memory budget at least twice (17.25 GiB with 24 GB). Before, it was 10 GiB, the size of the retired per-process memory cap, and a
  process that imported a 14.5 GiB model file in 4 GiB pieces was refused for addresses with the budget not half used. An object may be as large as its window, 4 GiB less a page at most.
- **The lowest free place is taken first**, and no process has a reserve. The registry grows by 64 places when they are all taken, and
  a connection's object tables grow with its objects (16384 at most, as before; they were allocated whole at every open).
- **Jobs in flight belong to the ring**, not to a place. A connection's first job takes any free slot of a pool (one of them is
  WindowServer's); a submit that finds none free waits inside the call.
- **At the limit** an open answers `kIOReturnNoResources`, and the driver's log gets `open refused: <process>[pid] -> ...: every place
  of the GPU address space is taken` (the first ones of a process, then every tenfold).
- **The tables have a budget** (`NativeAdrenoTableBudget.h`, W-091 review): what the driver wires for its own bookkeeping of
  connections is charged before it is allocated and given back when it is freed: per connection its user client, core box and lock
  (8,984 bytes), its object table (312 bytes an entry, 256 a block), handle index and CPU view table; and the registry with the per-place
  and per-name tables. The budget is 1/64 of `max_mem`, 256 MiB with 16 GiB. A refusal answers `kIOReturnNoResources` (an open: mount
  failure 5; a BO: the `Objects` refusal), counts in `tables-refused`, and logs `tables: <process>[pid] refused <n> bytes: <used> of
  <limit> KiB in use, <count> refusals` (the first, then at most one every 10 s). A full connection (16384 objects) holds about 5.9 MB,
  one with up to 256 objects about 98 KB, an empty one 9.5 KB; all 6552 places' own tables 10 MB. So with 16 GiB the budget ends
  before the places do: about 2,700 connections with objects, or 45 full ones. A BoAlloc or BoImport that fails takes no table entry:
  its entry goes back where it came from (before, each failed import took a new one, up to the whole 5 MB table).
- **The memory has a budget** (`NativeAdrenoGpuBudget.h`): what connections hold for the GPU, their own buffers and the IOSurfaces they
  import, is charged before it is wired. The limit is 75 % of the RAM, never less than 2 GiB below it (so 12 GiB of 16), at least 4 GiB,
  and with more than 16 GiB all of it but 4 GiB (19 GiB of 24: what the rest of the system needs does not grow with the memory, and a
  quarter of 24 GB kept a 14.5 GiB model from fitting beside the desktop, W-393). Root may set another limit until the next boot:
  `sysctl machdep.piano_gpu_memory_limit_mib=<MiB>`, from 4096 up to 2 GiB below the memory; a limit below what is held takes nothing
  back and refuses the next charges. The last 1.5 GiB of the limit are the render server's, so that apps cannot take what the desktop needs to show them. An IOSurface is charged
  once, however many connections import it. A refusal answers `kIOReturnNoResources`, which Turnip treats as it does an exhausted pool; before
  the caller hears it, the driver parks idle connections' memory and tries once more, for a BoAlloc and for a BoImport. Parked memory is
  not charged; it is charged again when its owner's next job or map takes it back, past the limit if need be, because the owner was
  promised it.
- **A sleeping GPU keeps its sleep when memory is freed**: with the SMMU powered down an unmap clears the tables and leaves the
  translation caches to the next job, which invalidates them before it runs (`NativeAdrenoVm::settle`). While a reset owns the SMMU a
  free is refused and changes nothing, as before.
- **An address nobody mapped reads zeros**: the lowest addresses, where a shader's null buffer points, have one zero page mapped read-only.
- **Read it** (any user): `sysctl machdep.piano_gpu_places` answers `live= orphans= peak= refused= limit= backed= input-bits=
  window-MiB= tables-KiB= tables-limit-KiB= tables-peak-KiB= tables-refused= memory-MiB= memory-limit-MiB= memory-peak-MiB=
  memory-refused=`; the `tables` figures are the tables budget's (also the GPU row's `tables` column of `machdep.piano_mem`), the
  `memory` figures the memory budget's. An orphan is a closed connection whose jobs still drain; it keeps its place and its charge
  until they have.
- **Host tests**: `test_places` (500 connections in random order, every place and one more, clients that die with a job in the CP,
  failed imports and allocations in a loop, connections up to a lowered table budget and one more, threads under ThreadSanitizer), `test_vamap`, `test_gpuinput48`, `test_gpuvm` (the memory budget, unmaps of a sleeping GPU, and 20000
  random steps of apps that make, share, use and free windows while the fence sequence wraps and memory runs out). **Not yet run on the
  tablet**: the four-level walk (T0SZ 16), addresses above 2^39, the memory budget and WindowServer's 63.5 GiB window.

### 7. Kernel archive / component

Native kext `com.unixnu.driver.PianoA830` (`tooling/k27/kext/PianoA830.json`, objects `@OUT@/native-kexts/PianoA830/objects.json`).
Build: `tooling/k27/build-native-piano-a830.sh`: (1) `gen-piano-gpu-inputs.py --check` (board inputs from `out/inputs/piano-boot.dtb`,
dtc'd to `out/native-kexts/PianoA830/inputs/piano-boot.dts`, plus the stock DT's recorded KGSL policy, cross-checked; `--compare` with
the 13T's header: only digests, SoC 639 and bin 1's length differ); (2) `stage-piano-gpu-firmware.py` (pins checked, copies in the
ignored `out/native-kexts/PianoA830/firmware`, `.incbin` from there; firmware is never committed); (3) `run-a830-host-tests.py`
(45 upstream and 44 macOS pass with `test_a830idle` and `test_a830suspend`, then the board's `test_gpu_ceiling`; known: `test_sha256` SQE/AQE/ZAP against the 13T's built-in pin table, `test_a830regs` runs its layout/value checks with
its Mesa comparison skipped (upstream's unpublished `docs/inputs`), `test_userclient` asserts iPadOS names in the macOS pass, which has its own list check); (4) objects, coalescing,
import check. The installed-profile release proof covers GPU fault and performance checks.

### 8. Hardware test plan and results

1. **piano-gpu=1** (survey, read only; first tablet step). Look for, in order: `inputs:`, four `firmware ... = pin`, `board: SMEM socinfo
   id`, `adreno830_start: 0; stage 0 ... state 4` (stopped after S0), `S0 facts`, `GCC:`, `GPU_CC:` summary, SMMU/GMU lines or their
   `skipped` lines, `DRV-2`, the ZAP line, `survey done`. **Result 2026-11-11 07:12: as §2; no hang; S0 ok in 7 ms (row0 `GPU S0 INPUTS
   STOP ok 7ms p1`).**
2. **piano-gpu=2 ladder** (`piano-gpu-stop=1` → 9, then none), one RAM boot each, console live or from the pstore mailbox. Each stage
   prints `t g<S> <NAME> begin` and `end ok|stop|fail <ior> s<step> r<reason> <reg>=<value>`; the last `t` line before a hang names the
   register or SMC. S1 = DRV-2 MX/CX votes, GCC/GPU_CC power-up, CX_AHB timeouts; S2 SCM GPU_INIT_REGS + CN0/DDR votes; S3 SMMU CB0/CB2 +
   512 MiB BO pool; S4 GMU memory; S5 GMU cold boot + HFI; S6 CP; S7 ZAP (PAS 13); S8 fence self-test; S9 publish; S10 DCVS (`GPU RUN`).
   First run 07:20: hung after `t g start` — the trace hook printed with interrupts off; fixed (line ring + logger thread).
3. Then a Metal probe (plan step 5) with WindowServer kept on software, then WindowServer on Metal.
Fails safe: RAM boot, `piano-reset-after`, no partition is written; without `piano-gpu` nothing happens.

**The console mailbox after the login run (07:50, "no XNU log (signature 0x10054044)") was not overwritten.** XNU's DRAM is only
0x8c0000000-0xc00000000 (dts/piano.dts), so no kernel or GPU allocation can have a physical address in cvp@9cb00000, and PianoA830
maps nothing near it (MMIO, cmd-db, SMEM, ZAP at 0x9b09a000). The signature 0x10054044 is "DBGR" 0x52474244 with five 1-bits cleared
and no 0-bit set: DRAM retention decay across the reset (heavier after a hot run: the GPU at 56-57 C before the reset), which the
single-copy signature word and the reader's thresholds did not survive; the ring itself is printable log text in all 11 copies, no
foreign block. `tooling/native/xnu-log.py` now accepts a signature that only lost bits, and takes the vote threshold from the
1-population's own peak for the ring and the 11 header copies: the dump decodes (5653 lines, to "piano-reset-after: 300 s reached").
Guards in PianoA830 all the same: the logger watches the mailbox's signature word once a second ("CONSOLE MAILBOX OVERWRITTEN ..."
if it changes while XNU runs, when nothing decays), and after the bring-up and 60 s later `piano_a830_smmu_routes` logs where every
GPU-side stream ID 0..15 goes, flagging any that reaches memory untranslated (an S2CR bypass, a bank with SCTLR.M = 0, or no entry
with sCR0.USFCFG = 0): the only way the GPU could write memory XNU does not own, since every client window lies below 0x8c0000000.

**The display's fence rule.** WindowServer swaps a frame when its command buffer is scheduled, not when the A830 finished it, and
IOMFB's IOSurface fences do not see the A830's work. `native_adreno_fences(submitted, retired)` (NativeAdrenoPublish.cpp, lock-free)
gives the newest fence handed out and the newest the CP wrote. NativeGopDisplay finds PianoA830's registered service by class and asks
it with `callPlatformFunction("native-adreno-fences")` (no link dependency either way: the KC resolves a native kext's imports only
from natives linked before it): a swap records the newest fence handed out when it is programmed, and its copy waits until the GPU
retired it; since 2026-11-12 a frame the GPU has not finished is never copied (the previous one stays; after the hang guard,
`native-gop-display-gpu-fence-ms`, 1000 ms, the swap completes and the ticks retry), and a swap completes only once its copy is done
(native-gop-display.md §5a; before: at most 50 ms, then copied anyway); `native-gop-display-gpu-fence=0` turns it off. Its 10 s line
reports the waits.

**The per-surface fence.** NativeGopDisplay acquires the producing fence for an eligible ordinary internal flip. Submits with complete
write manifests (`SubmitJob`, ABI v6 method 23) record the ring's 64-bit issued sequence by physical page, including the BO base and first page
of the write. An incomplete or absent manifest raises a watermark for writes whose pages are unknown. Recovery raises the same
watermark through the last issued sequence. The driver publishes each write record before exposing the issued sequence to PROGRAM.

NativeGopDisplay queries the first physical page with `native-adreno-surface-fences-v2` and rechecks after waiting. It prepares the
surface around each page lookup, because the query can come before the flip or the copy has wired a new surface, and XNU panics on
a physical lookup in unwired memory. A miss, an unavailable query or a refused prepare uses the PROGRAM watermark. A later recorded writer of the page can extend the wait. A later opaque submit can
hide an earlier unknown writer, so the display covers through PROGRAM and any recorded page writer. The table keeps a page's newest writer
only, and jobs of different rings end in any order, so the fence counts as retired once every job up to it is over, on every ring. A
short frame behind another program's long job is drawn early and flips after that job. The CP's 32-bit fence word
still drives wakeups. Completion for these acquires uses the full sequence. Direct leases keep their producer proof.

The table holds 256 sets of 8 pages on the heap (64 of 4 in static data until 2026-12-30). An evicted page is a miss: its flip waits for
the PROGRAM watermark, so for other programs' work too. Sequences only grow, so a page is never raised by what its set lost. Only the
display asks this table; a program's own `WaitFence` does not. The `evictions` of the `surface fence:` line counts pages and `records`
counts submits, up to 128 pages each: their quotient is no rate, `queries` against `matched` is what the display sees.

In the `waitsplit:` line `notice_sum_us` and `notice_max_us` are the time from a completion to the return of the `WaitFence` that slept for
it. Until 2026-12-30 the only stamp was the retire pass's, a thread call after the wakeup: a caller that returned before it was measured from
the previous completion, and a wait that timed out counted too, so older readings hold GPU run time. The interrupt now stamps before it
wakes anybody, and only a fence that passed counts. The retire worker leaves that stamp alone. A watchdog wake or a
successful poll supplies the notice when the interrupt is missing. This is an estimate because a later completion before
the waiter returns can shorten the reported interval.

A fence passes when a recovery gives its job up, too. The query then answers `NativeAdrenoAbiFenceDiscarded`, for the page's writer or for a
later job without a complete manifest (after a recovery that is the last one issued). The display asks again after its wait and before a
direct lease, refuses the frame and keeps the one on the panel until the next swap.

The display reports picks, misses, kept PROGRAM fences and the flip-time early, advanced and unknown counts. The early count
records a prevented latch with a pending pre-PROGRAM writer. Advanced counts confirmed surface acquires while PROGRAM was still
pending. Acquire counters report flips and time spent waiting by source, plus global fallbacks. The GPU busy row reports table
records, queries, raises, evictions and recoveries. Host coverage includes `test_userclient --surface-fence`,
`gop_surface_fence_host.cpp` and `test_gop_surface_fence.py`.

**CPU locks of imported surfaces (2026-12-22).** `NativeAdrenoSurfaceSync` attaches one IOSurface device cache per imported surface, the
mechanism the system's own GPU driver uses. Submit raises the surface's fences and makes the cache current. `IOSurfaceLock` in any
process then waits for the fence it finds: a read lock for the last write, a write lock for the last use. No signal ends the wait, a
job replayed after a recovery is waited for again, and a discarded job or a lost device releases it at once. Slow work is waited for
as long as it takes: the wait's clock restarts whenever a fence passes, the command processor moves (`A830Fence::progress`, the hang
watchdog's own measure) or a reset begins or ends. After 5 s without any of these one line names the surface, the job and the process
that submitted it; after 10 s the lock is given to the caller with a second line. Direct therefore reports a command buffer as
scheduled at its last Submit, also when it renders into an IOSurface. A staged or non-coherent import is drained first, because the
CPU still has to finish its pixels. `sysctl machdep.piano_surface_sync` shows the imports, locks and waits since boot. Host test:
`test_surfacesync`. Tablet probe: `DirectMetal/probes/iosurface-sched-lock`. Not yet proved on the tablet.

**The surface's seed (2026-12-30).** `IOSurfaceGetSeed` is how Core Animation and an app's camera preview learn that a picture
changed. On the system device (measured, M5 Pro, macOS 27.2.1) it moves by one for each command buffer that writes the surface, by a
render pass, a copy or a compute job, and never for a read. Making our device cache current raises the seed, and submit did that only
when it was not current already, so a second GPU write with no CPU lock in between left the seed where it was. Submit now does it once
for each job that names a write of the surface (`NativeAdrenoSurfaceUse::Writes`). The connection counts a cache once per job even
when several planes share it and another connection has already published a newer fence. A writable import that an incomplete
manifest only pins (`MayWrite`) keeps CPU locks waiting. It moves the seed only when the cache needs to become current again,
for example after a CPU lock. The compute engine names its shaders' stores in
`accesses` for that (DirectMetal, `engine.cpp`). Host tests: `test_surfacesync` and the bundle host's `dm-255`.

**Pictures per process (2026-12-27).** `sysctl machdep.piano_gpu_frames` counts, since boot and always on, what each process draws for
the render server and what becomes of it (`NativeAdrenoFrameLedger.h` has the rules): `pictures` begun, `read` by a render server job at
least once, `replaced` before any read, `freed`, `reread`, and the queue meter's GPU time per process (`gpu_us`; time shared by
completions of several processes seen at once is `mixed_us`, its jobs are `untimed`). An `s` line gives the same per shared surface. A
picture is a run of writes to one surface; a new one begins with the first write after the render server read it, or after the process
wrote another shared surface in between. Read is not shown: the display's own latches are in its flip ring, `admitted` counts the swaps
per lane. Not seen: a surface the display scans out without the render server, what a CPU drew, and the surfaces of a job without a
complete manifest (`unlisted`). A held surface costs about a dozen instructions of a Submit and no lock. Host tests: `test_frameledger`,
`test_surfacesync`, `test_a830fence`; `tests/mutate_frameledger.py`, and `tests/check_frameledger_cost.py` for the instructions of a
Submit. Not yet read on the tablet.

**Presenting on finish (2026-12-22).** Core Animation presents a `CAMetalDrawable` by a shared event of the same mechanism. Where the
display presents on finish (WindowServer's `IOMFBDisplay::presents_metal_layer_on_finish`, handed to the process in its image queue),
every new drawable carries an `IOSurfaceSharedEvent`; `present` calls `IOSurfaceSignalEvent` for it and presents from its listener. The
control function accepts the event, returns at once and signals it when the last write so far is over (also after a loss or a stall): an
event that is never signalled is a frame that never appears. After an error `present` goes on at once, before the GPU finished, and logs
`IOSurfaceSignalEvent err=`. The device caches are keyed to the `AGXAccelerator`, so `IOSurfaceGetRegistryID` of a written surface equals
`MTLDevice.registryID`. Counters `events` and `events_waited` of the same sysctl.

**The session's GPU events (2026-11-11).** Besides the status rows (since then at most every 10 s once the GPU runs, at once when row
0's state, fault or hang count changes) and the minute's meter line, the publish shell prints `PianoA830: gpu ...` lines whatever
`piano-gpu-trace` says, the first time and then every 10th, 100th, ...: `call failed: <proc>[pid] slot N <ABI method> -> 0x...`, `open
refused: ... <why>`, `recovery: culprit ...`, `hang snapshot 1/3..3/3`, `recovery done`, `DEVICE LOST`, `page fault at 0x...: <proc>'s
window`, and `clients N (peak P, ...)` with every live connection's slot, process and MiB when they change (at most every 10 s). What
each means, and what the first desktop session must show: [gpu-userspace.md](gpu-userspace.md), "Desktop readiness, 2026-11-11".

**Default-on.** PianoA830 is listed (inert). `PIANO_GPU=2 tooling/k27/build-native-image.sh` adds `piano-gpu=2
piano-gpu-delay=${PIANO_GPU_DELAY:-20}`; make that the default once the plugin is staged in the default seed (and NativeSoftGpu stays
out): an accelerator without its MetalPluginName bundle would put WindowServer back into the crash loop of the VM-era stub. The
bring-up took about 1.1 s with the 512 MiB pool (S3's reservation 1.0 s of it; the 1536 MiB default, three times the pages, is to be
measured), so `piano-gpu-delay=0` would publish the accelerator before
WindowServer starts; try it once before making it the default. DCVS: keep the annibale default (at most 342 MHz, 160 MHz held from
70 C until below 60 C): the login run sat at 342 MHz and 56-57 C with no cooling and no charging control (PianoPower is read-only so
far), and until `piano-gpu-idle=2` has passed its A/B (below) the GPU never slumbers (P0) while host CX/MX stay at their top
votes and DDR at level 11. Raise it (`piano-gpu-dcvs-max=607 piano-gpu-maxlevel=7`) only after a 10-minute desktop soak with the
temperatures logged; slumber (`piano-gpu-slumber=2`, or level 2's full slumber) is untested on piano.

**GPU idle power (2026-11-11).** What the driver held all day before: P0 (no slumber); on every frame after 64 ms of quiet the
DCVS's wake boost to the ceiling for 50 ms (the login screen, ~10 frames a second of 2.5 ms of work, spent 47 % of its time at
342 MHz); the DCVS thread awake every 16 ms whether anything ran or not; and host votes on apps DRV-2 that nothing lowers: CX and
MX at the top of their cmd-db tables, DDR at bus level 11 (18.6 GB/s, the table's top) with ACV. They are the HLOS's only votes for
those resources (UFS, the display and the CPU have none of their own here; PianoAdsp votes lcx/lmx, PianoWifi and PianoKeyboard
regulators), so the DDR ran at its top frequency and CX/MX at their top voltage all day, in the installed profile too.
`piano-gpu-idle` (`adreno830/A830Idle.h`, the board's `adreno830_board_idle`):

- **1 (default): the DCVS floor.** No wake boost: an isolated frame runs at the floor (2.5 ms of 342 MHz work is about 5 ms at
  160 MHz, inside a 120 Hz frame); a sustained load still climbs through the governor's up rules (≥ 90 % busy: two levels; demand
  above the level: demand x 1.1) within a window or two. While the governor idles at the floor its window is 250 ms, not 16 ms; the
  first submission wakes the thread and the windows are 16 ms again. Mode 1 waits five seconds before full slumber by default.
  When the first accepted finger lands on the lit panel (Direct Touch or Virtual Trackpad mode) or cover trackpad, or the cover
  sends relative mouse motion/wheel/button reports, the input driver signals the DCVS thread before HID
  delivery. The thread wakes a slumbering GPU and requests a 607 MHz floor for 120 ms under the existing ceilings. What the user
  does after that renews the floor, at most once per 64 ms (`package/include/PianoContactBoost.h`): a finger that has moved 0.3 mm
  since it last counted, a lift, another finger, a trackpad button, or relative mouse motion/wheel/click. So a drag after a pause and a long scroll keep it, whatever
  share of a frame the GPU works, and a finger that rests asks for nothing. Scripted touches (`machdep.piano_touch_inject`) count
  as real ones; a cancel does not. The `piano-gpu-boost` boot argument and `machdep.piano_gpu_boost` control this hint. The
  display-off check uses the panel state even when dark idle bit 1 is clear; a panel that has published no state counts as lit.
  The down rule (demand under 85 % of the next level down for 4 windows, 6 after a step up) was checked against a mostly idle desktop: host-tested, the login
  screen's frames (a third of a 16 ms window at 160 MHz), an isolated frame and a light 120 Hz desktop (64 % busy at 160 MHz,
  demand 137 MHz) all stay at 160 MHz; with the design's boost every frame of the login screen went above it.
- **2: also the votes and the slumber.** (a) At S10 the boot DDR vote falls to the display's floor for the rest of the boot
  (`gpu idle: the boot DDR vote went to the display's floor, level 5 (6671 MB/s); the GMU votes the GPU's own`): the GMU votes
  each GPU level's bandwidth itself (its table from the DT's opp-peak-kBps), so the host vote only has to carry the scanout. (b)
  After `piano-gpu-idle-ms` with nothing submitted, in flight or held, a chosen host DDR vote above the display's floor falls to that
  floor. The DCVS thread restores DDR on the next submission. In every mode the host CX/MX floor is applied at S10. The GMU votes
  its own CX at LOW_SVS/SVS and the GPU's GX/MX and DDR through its RSC. Every host vote takes the DRV-2 owner word
  (`sm8750_rpmh_drv2_owner`). (c) With `piano-gpu-idle-slumber=1` A830PowerState's
  P1 full slumber after the same quiet time: PREPARE_SLUMBER, RSCC sleep (the GMU's votes drop through its RSC's sleep set), GBIF
  halt, CX power-off; a submission wakes it (acquire, a few ms).
  Fail-safe: a failed vote puts back what went down and ends the idle votes for the boot; a failed slumber entry or wake goes
  through the recovery as before and ends P1 for the boot (`A830PowerStats::slumberBlocked`), so a slumber that does not work
  costs one recovery, not three.

The floors, from the Ubuntu port (facts only: [ubuntu-history/kernel.md](../ubuntu-history/kernel.md) §2.7, §3.4, and its
`sm8750.dtsi`/piano DT): the boot framebuffer's display path votes 3.28 GB/s average and 4.26 GB/s peak (3200x2136 at 120 Hz with the
2310-line vertical total) and the DPU at least 0.8 GB/s: level 5 (6.67 GB/s) is above all three. The same DT holds MMCX at NOM_L1
for the boot framebuffer (the MDP at 575 MHz), and on SM8750 MMCX has CX as its parent domain, so Linux keeps CX at NOM_L1 while the
panel is lit; UFS at HS-G5 (403 MHz), USB and PCIe Gen3 need NOM; this driver never votes MMCX. The other facts of that history,
checked against this driver: the boot bandwidth vote must go once the GMU votes bandwidth or DDR stays at top speed (K:97567648b85d:
level 2's S10 drop); the MX dependency index of each GX level comes from the GPU's own OPP levels (K:cbb3f4900bb4: A830Votes takes
the first mx level at or above each level's vlvl from the boot DT's table); GMXC is never at retention while GX is on
(K:925bbbba6eca: the GX vote's secondary is the first gmxc level at or above the GFX corner, 50 at 160 MHz; level 0 "off" only with
GX off); the HFI interrupt clears only its fault bits (K:891bc63f703a: 336's top half clears bits 1, 2, 15 and 23, never MSGQ or
the OOB acks) and the GMU's interrupts are masked before its boot (K:ce9c0ed98aab: the annibale profile, piano's, masks both and
polls); the GMU firmware's init wait is 100 ms (K:d86e3f7b2204: `A830_T_FW_INIT_US`). Linux slumbers this GPU 66 ms after its last
work and runs IFPC (hysteresis 0x1680). Piano negotiates IFPC with the same hysteresis on every GMU start and keeps P1 at 1000 ms
(see [Idle power: IFPC and clock gating](#idle-power-ifpc-and-clock-gating)).

What the lines say (all `PianoA830: gpu ...` through the line ring, the first 8 of each kind and then every 10th, 100th, ...):
`idle: piano-gpu-idle=2 (slumber 1, after 1000 ms); idle DDR level 5 (6671 MB/s; 3200x2136 scanout 3280 MB/s at 120 Hz), rails vlvl
0x140` at S8 (the power state's binding); `idle: votes down after 1000 ms quiet (#n): DDR level L (M MB/s), CX 0x140 MX 0x140` and `idle: votes up after N ms
down (#n): ...`; `idle -> slumber after 1000 ms quiet (#n, entry U us); votes CX x MX y DDR level z (M MB/s)`; `wake after N ms asleep
(#n): the wake took X.XXX ms (what the first submission waited)`: the first-frame latency after idle; once a minute with anything in
it `idle last 60 s: votes down D, up U, down P % of the time; slumbers S, wakes W, longest wake X.XXX ms`. Trouble: `idle: a host
vote failed (rpmh R, #n): no idle votes for this boot`, `idle: a slumber or wake failed (step S, E, F failures): no slumber for this
boot` (with the `gpu recovery` lines before it), `the boot DDR vote could not drop`. What level 2 could break, and its lever: a
display that flickers or tears at DDR level 5 (no underrun counter is wired on piano: watch the panel and the thumbnails;
`piano-gpu-idle-ddr=6` or `piano-gpu-ddr-floor=11`); UFS errors (`NativeUfs` lines) with the rails at NOM_L1
(`piano-gpu-idle-rails=0`); CPU-heavy work under a still screen with the DDR at 6.67 GB/s (no CPU DDR governor here;
`piano-gpu-ddr-floor=11` keeps the boot vote and lowers it only while the GPU idles); a first frame after a slumber a few ms late
(the wake line).

**The A/B power test** (PianoPower's `[Ns] battery: V mV, I mA (discharging), ...` line every 30 s; the same brightness, a still
wallpaper, charger unplugged, nothing touched after the login):

```sh
for idle in 0 2; do
  PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 exec-log=1 stderr-log=1 piano-gpu-idle=$idle" \
    tooling/k27/build-native-image.sh || break
  rm -rf out/ram-gpu-idle$idle && cp -R out/ram out/ram-gpu-idle$idle
done
tooling/native/native-loop.sh out/ram-gpu-idle0/boot-piano-macos-ram-A-bundled.img   # then out/ram-gpu-idle2/...
```

Both images carry the same seed and kernel collection; only the boot line differs. Per run: log in, leave the desktop alone, average
the `battery:` current from minute 3 to minute 10 after the login (14 lines), note `row0`'s temperature and, for level 2, the minute
summaries and the longest wake. IFPC has no switch: the control arm of its RAM proof is the kernel line without it.

#### Idle power: IFPC and clock gating

(W-065, 2026-12-23; built and host-tested, not run on the tablet yet.) Before this change GX
stayed powered at the 607 MHz floor about 98 % of a boot: IFPC was never negotiated, the annibale profile held the S5 OOB_GPU until
P1, and the GX clock-gating load was skipped on annibale (pad1 Step 89: P1 slept 2.15 % of 35,155 s, `startup_hwcg_p2s 0x0`,
measured by the 12-23 audit). Now, as Linux and KGSL run this chip (Linux `d9d5ae101`, paths under `drivers/gpu/drm/msm/adreno/`;
KGSL gen8_0_0 = `K`): every GMU start negotiates IFPC (the GMU collapses GX 300 µs after the CP idles, the next doorbell wakes it
through the AHB fence, the CP replays the restore lists), the start's OOB_GPU is released once S8 is done, and the HWCG load runs at
every start and restart on both profiles. There is no switch: the only IFPC-off state is the safety net in `gmuStart`
(`Adreno830Start.cpp:2135`), once per boot, with one console line and `ifpc_fallbacks`: M5 refused or not ACKed
(`PianoA830: IFPC negotiation failed (reason=R), retrying with IFPC disabled`), or a doorbell the GMU did not answer (a fenced WPTR
write still dropped after both 1 ms budgets while IFPC was negotiated: `PianoA830: IFPC exit failed on a doorbell (N dropped WPTR
writes), restarting with IFPC disabled`). P1 (the full slumber) keeps its 1000 ms: a wake with CX kept cost about 11.5 ms typical
(measured, pad1 Step 89; 39-294 ms worst; a wake that also restores CX is not measured on piano yet), more than one 8.33 ms frame at 120 Hz, while an IFPC exit costs about 0.2 ms (K2 probe,
pad2 12-21: 201 µs typical, 4.9-10.2 ms worst). After an idle gap shorter than 1 s the first frame pays an IFPC exit (about 2.4 %
of a frame typical); after a gap longer than 1 s it pays a P1 wake (inferred: about one 120 Hz frame late).

Boot line: `PianoA830: IFPC idle=3 m5=0 hyst_xo=5760 HWCG loads=1 timeouts=0 valid=3 global=0 p2s=0x1` (idle 3 = IFPC; 1 = ACTIVE after a
fallback). `machdep.piano_gpu_ifpc` (read-only, never wakes GX; `A830IfpcStats.h`) is one line:
`status S entries N boots N ifpc_active 0|1 ifpc_negotiated 0|1 ifpc_fallbacks N startup_hwcg_valid V startup_hwcg_global 0xG
startup_hwcg_p2s 0xP hwcg_loads N hwcg_timeouts N gx_off 0|1|2 ifpc_off_ns_min NS ifpc_samples N ifpc_off_samples N submit_wakes N
submit_wake_failures N submit_wake_last_us US submit_wake_max_us US keepalive_timeouts N entries_total_min N exits_min N
residency_ms_min MS off_permille P submit_wake_mean_us US submit_wake_p50_le_us US submit_wake_hist b0,b1,b2,b3,b4,b5,b6`.
`entries` is the GMU's own counter for this GMU boot; `entries_total_min` its growth across GMU boots as the DCVS thread samples it (every DCVS window; on the macOS build, whose
quiet GPU pauses the windows since 95e50cefe, the 1 s status tick instead);
`exits_min` = that less a collapse in progress; `submit_wakes` the exits a submission caused (a doorbell into a collapsed GX whose
write was taken), with their latency in the histogram (bucket upper bounds 100, 250, 500, 1000, 2000, 5000 µs, open last bucket;
`p50_le` is the median bucket's bound, the typical exit latency; `max` the worst); `residency_ms_min` counts only intervals between
two consecutive samples that both saw GX collapsed with the same entry count (a lower bound); `off_permille` is the sampled share. Neither
reference has a residency counter (KGSL sums only the entry count, K `adreno_gen8.c:3564-3576`). Relaxed atomics; the clock is read
only on a doorbell into a collapsed GX, the sampler reuses the DCVS thread's tick timestamp.

The reference, step by step (same / different / missing; every "different" says why it is kept):

| # | Step | Reference (file:line) | Ours (file:line) | Status |
|---|---|---|---|---|
| E1 | Idle level IFPC for this chip | `a8xx_catalog.c:1534,1547` (chip 0x44050001, `ADRENO_QUIRK_IFPC`), `a6xx_gmu.c:2368-2369`; K `adreno_gen8_gmu.c:2162-2172` | `Adreno830Start.cpp:2216` (asked on every start), `:2066` (`setIdleLevel`) | same |
| E2 | Hysteresis 0x1680 (300 µs) | `a6xx_hfi.c:860`; K `adreno_gen8_gmu.c:2083-2087` | `A830Regs.h:1020`, asserted `:1552`; `Adreno830Start.cpp:2080` | same |
| E3 | FEATURE_CTRL {IFPC,1,0x1680}, in the start sequence before CORE_FW_START | `a6xx_hfi.c:862-867`, order `a6xx_hfi.c:1064-1108`; K `adreno_gen8_hfi.c:710-716`, `:790-827` | `A830Hfi.cpp:509-557` (M5 between M3 and M6) | same |
| E4 | M5 refused / no ACK | `a6xx_hfi_start` fails, the GPU does not resume (no fallback) | `Adreno830Start.cpp:2135-2170`: HFI stop, force-off, CM3 reset and GX-off proven, queues rebuilt, one retry at ACTIVE, latched | different, safer: the GPU comes up at ACTIVE (the pre-IFPC state) instead of not at all; an unproven reset stops the start (the queues are firmware DMA memory) |
| E5 | Legacy inter-frame registers | `a6xx_gmu.c:837-839` (a7xx/a8xx skip them) | none written | same |
| E6 | AHB fence range for the doorbell | Linux direct-ring range (low 0x8C0) | `Adreno830Start.cpp:2067` (LINUX range whenever IFPC or annibale) | same |
| E7 | OOB_GPU released after hw_init | `a8xx_gpu.c:846-850` | `Adreno830Start.cpp:2632` (end of S8), `A830PowerState.cpp:563` (after a P1 wake / recovery bring-up), `A830PowerState.cpp:413` | different, safer: released after S8's IRQ wiring and GX self-test instead of before them, so GX cannot collapse under those direct GX reads |
| E8 | Per-submit IFPC markers | `a6xx_gpu.c:526-527` (0x101), `:628-629` (0x100) | `NativeAdrenoRing.cpp:206`, `:270`; `A830Regs.h:337-338` | same |
| E9 | Restore lists the CP replays at exit (77 / 49 pairs, 60 triplets) | `a8xx_catalog.c:130-299`, packing `a8xx_gpu.c:399-473` | `A830HwInit.h:197-360`, `A830Cp.cpp:683-714` | same |
| E10 | ME_INIT restore pointer | `a8xx_gpu.c:497-546` | `A830Cp.cpp:542-590` | same |
| E11 | Slumber waits for the IFPC level with GX off | `a6xx_gmu.c:282-311` | `A830PowerState.cpp` S3 (both GX-off bits required) | same |
| E12 | Runtime slumber timer | `msm_gpu.h:238` 66 ms (`a8xx_catalog.c:1541`) | `A830Idle.h:63`, board `PianoA830.cpp:921`: 1000 ms | different, kept: our P1 wake is 11.5 ms typical (measured) against 0.2 ms for an IFPC exit; IFPC already removes GX power 300 µs after idle, so a 66 ms P1 would add a frame-sized stall to most UI resumes for the small CX-side saving (K2 at 80 ms: about 2 P1 wakes per second, measured) |
| X1 | Doorbell: fenced WPTR write | `a8xx_gpu.c:171-197` → `a6xx_gpu.c:59-101` (write, mb, poll 1 ms, rewrite, 1 ms, -ETIMEDOUT ignored by `a8xx_flush`) | `NativeAdrenoRing.cpp:97-119` (rewrite every 10 µs, 200 tries = 1,990 µs, then the ring is poisoned → recovery) | different, safer: a doorbell the GMU never takes is not lost silently (Linux leaves it to hang detection) |
| X2 | No OOB / KEEPALIVE around a submission | `a8xx_flush` (none) | `NativeAdrenoRing.cpp:121-137` (none) | same (the "hold KEEPALIVE across submission" advice is refuted by this row) |
| X3 | Exit telemetry | none (a rate-limited "delay in fenced register write") | `NativeAdrenoRing.cpp:121-137`, `ringGxCollapsed` `Adreno830Start.cpp:1066` (one CX read per doorbell while IFPC is active) | different, added for the proof: CX-only, never wakes GX |
| X4 | Host work at an IFPC exit | none: the CP replays E9 (`a6xx_gpu.c:2603-2607`; K `adreno_gen8.c:2129-2131`) | none | same |
| X5 | IRQ top half: KEEPALIVE, fence poll, release | `a6xx_gpu.c:1917-1955` | `A830Irq.cpp:176-219` (`voteKeepAlive`, `gxAcquire` / `gxRelease`), top half `:292-355` | same; ours reference-counts overlapping IRQ / worker holds (safer: one user cannot drop another's KEEPALIVE) |
| X6 | Direct GX readers outside the IRQ | `gx_is_on` checks (`a8xx_gpu.c:894`) | `opOobSet` `Adreno830Start.cpp:2908` (OOB under the HFI lock, GX on and fence ALLOW confirmed) | different, safer: a confirmed hold instead of a sample |
| X7 | Doorbell the GMU does not answer | none | `Adreno830Start.cpp:2137-2145` (the next start, the recovery's, and the rest of the boot at ACTIVE) | missing in the reference; added as the safety net (else every later submission is dropped: a recovery loop) |
| H1 | RBBM_CGC_0_PC = 0x702 (A830) | `a8xx_gpu.c:205-206` | `A830Cp.cpp:721` | same |
| H2 | GMU AO CGC MODE / DELAY / HYST | `a8xx_gpu.c:208-213` (0 / 0x110111 / 0x55555) | `A830HwInit.h:178-183` (K's 0x20000 / 0x10111 / 0x5555, K `adreno-gpulist.h:3197-3201`), `A830Cp.cpp:722-723`, `A830Gmu.cpp:658-663` | different (unchanged by this change): the vendor's values for exactly gen8_0_0, on every boot of the installed line |
| H3 | GLOBAL=1, LOAD=1, P2S_TRIG=1, poll TXDONE, GLOBAL=0 | `a8xx_gpu.c:215-228` (10 × 1 µs) | `A830Cp.cpp:717-746` (10 polls design, 3 annibale as K `adreno_gen8.c:1672-1722`) | same sequence; annibale's poll count is K's (K2 measured `p2s 0x1`, 0 timeouts) |
| H4 | P2S timeout | logged, override left on (`a8xx_gpu.c:220-224`) | counted (`hwcg_timeouts`), override left on, the start goes on | same |
| H5 | At every hw_init | `a8xx_gpu.c:840-841` | `A830Cp.cpp:765` (first start and every restart, both profiles) | same (was skipped on annibale: fixed) |
| H6 | CGC_P2S_CNTL 0x40 | `a8xx_catalog.c:39` | `A830HwInit.h:86` | same |
| R1 | Fault IRQ takes KEEPALIVE before reading GX | `a8xx_gpu.c:1107-1130` | `A830Irq.cpp:292-355` (top half under `gxAcquire`), `faultWork` `:465-505` | same |
| R2 | Recovery reads GX only when it is on | `a8xx_recover` `a8xx_gpu.c:880-922` (`gx_is_on`) | `A830Recovery.cpp:341-343`, `:381-383` (scoped OOB hold, else CX-only) | same purpose; ours holds GX for the read (safer than a sample) |
| R3 | Hang detection under IFPC | `a6xx_gpu.c:2459-2466` (no GX read) | `A830Fence.cpp` watchdog (memptrs in memory) | same |
| R4 | Force-off with IFPC | `a6xx_gmu.c:1150-1166` (KEEPALIVE cleared) | `opGmuForceOff` `Adreno830Start.cpp:2814-2822` (IRQ quiesced, workers drained) | same purpose; ours also waits out the workers (safer) |
| R5 | Restart after recovery | resume + hw_init with IFPC again | `gmuStart` with the negotiated level (or ACTIVE once the fallback latched), HWCG again | same, plus the fallback |
| R6 | P1 entry with IFPC | `a6xx_gmu.c:1441-1512` (IRQ off before the stop) | `A830PowerState.cpp:399` (GPU IRQ drained under the GX hold before the GMU stops) | same |
| C1 | IFPC entry counter | `a8xx_gpu.c:679-681` (XOCLK_1 select 4); K reads it only with stats on | `A830Gmu.cpp:650-657`; sampled per DCVS window, or per 1 s status tick while macOS pauses the windows, `A830PowerState.cpp:194` (CX-only, three reads) | same select; sampling is added for the proof |

Userland note (not this change): after an IFPC exit the context registers come back at their reset values (L and K rely on every
command stream re-emitting its state). The W-146 stream-start block (`claude/fix-raster-audit-1223`) leaves one transition-only
register family (1 → 0 in its audit) and 113 never-written families: IFPC should ship with or after that userland.

The host votes are ACTIVE-only on DRV-2 and nothing programs its SLEEP/WAKE sets, so they survive into sleep: the system suspend below
lowers them before the CPUs park and puts them back after. The thermal ceiling PianoThermal asks for at its passive trip
(`callPlatformFunction("piano-gpu-ceiling", kHz)`, [thermal.md](thermal.md) §10.5) is in: `adreno830_dcvs_set_ceiling`, now one
slot per caller (below); macOS Low Power Mode uses the same call with its own slot (PianoPolicy, BACKLOG B5).

**System suspend (2026-11-11, `piano-gpu-suspend=1`, default 0; built and host-tested, not run).** The GPU's part of the power
contract (`../power.md` §4, `package/include/PianoPowerContract.h`), in four steps on the threads the system gives them
(`adreno830/A830Suspend.h`; the IOKit side `board/PianoA830.cpp`):

1. **kOff** (setPowerState on a thread call, acknowledged when done; budget 10 s): A830PowerState's suspend gate shuts (from then on
   a submission waits for the resume instead of waking the GPU, and no touch or screen wake, idle tick or idle vote
   runs), the GPU must be quiet within `piano-gpu-suspend-idle-ms` (no holder, everything retired; a recovery in progress is waited
   out), then P1's full slumber: PREPARE_SLUMBER, the RSCC sleep (the GMU's own GX, CX and DDR votes through the GPU's RSC drop),
   GBIF halt, the GMU interrupts masked, the CX power-off. From a CX-keeping slumber it goes up first and down again with CX; a
   GPU already in its full slumber (`piano-gpu-idle=2`) stays as it is.
2. **The platform sleep action** (`IOPlatformSleepAction`, IOCPUSleepKernel's PreSleep: after every driver of the power tree
   acknowledged its kOff): the host votes, under a host-vote mutex the DCVS thread's idle votes share and the DRV-2 lock: the DDR
   (SH0/MC0/ACV) to the keepalive minimum once the display's scanout stopped, else to the display's floor (level 5); then CX and MX
   to `piano-gpu-suspend-rails` (default 0: hlvl 0, the votes gone), never below NOM_L1 while the panel scans and
   never above what is held. One TCS each, cx first when lowering (`Sm8750RpmhHostRailsSet`).
3. **The platform wake action** (`IOPlatformWakeAction`, PostResume, before any driver's kOn): the rails back as found (mx first),
   then the DDR.
4. **kOn**: the votes again if step 3 did not run or failed (the GPU is never powered up on rails that went to 0), the gate open,
   and with `piano-gpu-suspend-wake=1` the GPU woken at once, so the first frame after the wake waits for nothing; the wake's time
   is reported against `piano-gpu-suspend-wake-ms` (100). `piano-gpu-suspend-wake=0` leaves it asleep and the first submission
   wakes it (the wake line of the idle policy then gives that frame's wait).

Why the votes wait for PreSleep: the GPU's host CX/MX/DDR votes hold those resources for blocks without a vote of their own (UFS, the
display and the CPU), and the power tree's drivers go down in no fixed order. By PreSleep every kOff has run: UFS, USB30 and PCIe0 have
gated their clocks ([power.md](../power.md) §3.8), so the rails may go to 0, the default since 2026-12-27; before that they stopped at NOM_L1. The display's
state comes from the contract (`pianopower::displayScanout`): stopped only when PianoDpu's panel slice (B1e, `piano-dpu-panel=1`)
reports the panel asleep with its timing engines stopped; PreSleep waits up to `piano-gpu-suspend-display-ms` (300) for that slice's
own thread to finish; without PianoDpu's slice the boot framebuffer scans as ABL left it (unknown = running). CN0 stays (the CPU's
config-NoC keepalive). All votes stay ACTIVE-only: what persists through the sleep is these lowered values; SH0/MC0's keepalive
minimum and CN0 go to 0 only through a SLEEP set, which is the kernel's (`../power.md` §3.6).

Failures never leave the GPU half down: busy after the wait (work in flight, a holder, an unfinished recovery) or lost: nothing
changed, the GPU and its votes stay as they were; a failed slumber entry: the recovery takes the GPU (kOff waits up to 3 s for it)
and the GPU takes no part in a suspend for the rest of the boot. In both cases the suspend goes on without the GPU's share (k27
0064's driver cancel, `../power.md` §3.7, is not used here: a GPU left up is a lost saving, not a
state the system must not sleep in). A vote that fails at PreSleep puts back what went
down (the GPU stays down); one that fails at PostResume is tried again at kOn, and if it still fails the GPU stays asleep with its gate
shut (no power-up on missing rails). The service's `piano-gpu-suspend` property counts suspends, refusals, vote failures, wakes and the
longest wake. The GPU joins the power tree only once it runs (`bring-up done`); a sleep before that finds it outside the tree, as
today.

Lines (direct console lines, `PianoA830: gpu suspend ...` / `gpu resume ...`):
```
PianoA830: gpu suspend: piano-gpu-suspend=1: joined the power tree (0): kOff waits up to 500 ms for quiet, then the full slumber; PreSleep: DDR to the keepalive minimum (the display's floor, level 5, while it scans), CX/MX to 0x140 (at least NOM_L1 while the panel scans); PostResume puts them back; kOn wakes the GPU (bound 100 ms)
PianoA830: gpu suspend #1: GPU down in 3.120 ms (quiet after 0 us; full slumber entered; CX GDSC collapsed): submissions wait for the resume
IOPlatformSleepAction -> PianoA830
PianoA830: gpu suspend: votes down in 2210 us (scanout unknown (running)): DDR 6671 -> 6671 MB/s (the display's floor), CX 0x1c0 -> 0x140, MX 0x1c0 -> 0x140
  ... the kernel's suspend lines (power.md §5) ...
IOPlatformWakeAction -> PianoA830
PianoA830: gpu resume: votes back in 1830 us (PostResume): CX 0x1c0 MX 0x1c0, DDR 6671 MB/s
PianoA830: gpu resume #1: GPU awake in 6.512 ms (within the 100 ms bound): the first frame waits for nothing
```
Trouble: `gpu suspend #n: REFUSED: still busy after 500 ms ...`, `REFUSED: the slumber entry failed; the recovery brought it back
after N ms; no GPU suspend for the rest of the boot`, `REFUSED: the GPU is lost`, `CX STILL ON: another voter keeps the GDSC`, `votes
NOT lowered (rpmh R, ...)`, `votes NOT back`, `the WAKE FAILED`, `GPU awake in X ms (OVER the 100 ms bound)`.

**The system cache.** The kernel configures and activates the slices once, at early boot, before any other CPU, driver or DMA master
runs (k27 0204, `tooling/k27/piano-pm/piano_llcc_slices.h`): CPUSS 1, GPU 9, GPUHTW 11, MMUHWT 18 and WRCACHE 31, and ISLAND1 12, whose
reserved ways must hold before CX goes off (`../power.md` §3.6). It writes through the broadcast-OR window and reads that and bank 0:
Gunyah does not give this VM the broadcast-AND window (0x26c00000), whose first load aborted pad2 on 2026-12-14. PianoA830 never writes
the LLCC and maps none of its windows. It tags its traffic: step 9a writes `GBIF_SCACHE_CNTL1` (0x3c02) = `0x09249249` and
`GBIF_SCACHE_CNTL0` (0x3c01) = `0x02492500` (SCID 9) with read-back at every ring start, so also after a slumber and a recovery, and
logs `A830 LLCC GBIF ...`. The board reads ISLAND1's two words once at the start of every GPU boot, read only, and answers with them:
`callPlatformFunction("piano-llcc-island-ready", false, bool *)` on the PianoA830 service, `piano_a830_llcc_island_ready()` for kexts
linked after PianoA830, the contract's `pianopower::llccIslandReady()`, and the CX/MX sleep set. Host tests:
`tooling/k27/piano-pm/test_piano_llcc_slices.c` (a model of the banks, the windows a guest may not touch, a slice that never answers),
`test_a830cp` (the GBIF words, order and read-back), `test_start` (no window in the LLCC's range).

**Who asks the DRAM for how much.** The GPU votes for itself through its GMU. The others say what they need and the sum of the
averages and the highest peak is voted (`platform/sm8750/Sm8750BandwidthVotes.h`): the display its scan-out, storage a peak while
commands are waited for, PCIe and video both. `Adreno830Start.cpp` keeps those needs under the host votes' lock and sends them beside the
GPU's own base; a vote that the RSC did not take stays pending and the DCVS thread sends it again. The CPU clusters' need follows their
clocks (`thermal.md`, "The clusters' memory vote"). [display-ddr-vote.md](display-ddr-vote.md) has the display's numbers.

**Ceiling slots (2026-11-11, `../policy.md` §5.3).** `callPlatformFunction("piano-gpu-ceiling", false, (void *)kHz, (void *)client)`:
one slot per caller, client 0 (param2 null: PianoThermal's passive trip and every caller before the slots), 1 the power profile
(PianoPolicy), 2 and 3 free; kHz 0 clears that caller's slot; the DCVS ceiling is the lowest non-zero slot
(`board/PianoGpuCeiling.h`, `adreno830_dcvs_set_ceiling`), so no caller lifts another's limit and clearing one leaves the others. The
service publishes `piano-gpu-ceiling-clients` = 4; a client past it is refused (kIOReturnBadArgument). A line per change of the
ceiling in force: `gpu ceiling 160 MHz (thermal's; slots thermal 160, power profile 342, 0, 0 MHz; the lowest wins; #n)`, `gpu
ceiling cleared (no slot holds one; #n)`. PianoPolicy is client 1 since 2026-11-12 (it reads `piano-gpu-ceiling-clients` on this service
and, with it, drops its interim arbitration: `../policy.md` §5.3); PianoThermal stays client 0.

**The BO pool (2026-11-11).** The write-combined pool S3 reserves while memory is unfragmented holds the BOs Turnip allocates
(`BoAlloc`; imported IOSurfaces are not in it): a pooled BO is one span of the GPU's table and needs no page attribute change. What
does not fit is, as before, a contiguous attempt and then scattered pages: 3 ms a BO and 90-130 ms a surface-sized one of attribute
changes, one span per 4 KiB page out of the VM's table ranges (262144 then, 524288 since 2026-11-12; int-137 ran out at 65536). The login run used 486 MiB of the 13T board's
512 MiB with 6 clients (WindowServer 446 MiB); the desktop adds 15-25 Metal clients (Dock, Finder, SystemUIServer, ControlCenter,
NotificationCenter, WindowManager, Spotlight, ...) of tens of MiB each and WindowServer's surfaces for them, so most of it would have
been scattered. The default was then an eighth of the RAM; XNU reports 8192 MiB (`max_mem`), so the first desktop ran with 1024 MiB,
used 936 of it and had 701 MiB of own BOs outside it (below). Since 2026-11-12 it is a quarter of the RAM in 256 MiB steps,
512..2048 MiB (`piano_a830_pool_default`, compile-time checked): 2048 MiB on piano (`board: BO pool 2048 MiB (a quarter of the RAM,
512..2048; RAM 8192 MiB)`; S3 halves it until a reservation succeeds, as before; `piano-gpu-pool=<MiB>` wins, 64..2048). The `MEM`
row shows pool and use; S3's time grows with the pool (1.0 s for 512 MiB, 1.8 s for 1024). The 2048 MiB was never granted: XNU's
kernel map refuses one mapping above 2 GiB less a page, and only after `kmem_alloc_contig` has taken the contiguous pages, which
k27 up to 0064 gives back to the free list still gobbled: phantom wired pages (17:27, 8 GiB: 1.6 GiB counted twice) and the 13 GiB
boot's `vm_page_unwire` panic (`docs/bringup-debugging.md` §6, `patches/k27/0065`). Since that boot S3 does not ask for it
(`NativeAdrenoContiguousMaxBytes`, also the bound of a contiguous BO) and starts at 1024 MiB, what every boot got.

**The per-object limit (2026-11-12).** Upstream's BoAlloc and BoImport refuse more than 256 MiB (`NativeAdrenoAbiMaxBoBytesShift`,
Query's `max_bo_bytes`) whatever the client's window, so Metal's 16384x16384 textures (1 GiB at 4 bytes a texel) never reached the
memory. In the macOS build the limit is the connection's GPU window (`NativeAdrenoUserClient::maxObjectBytes`: the render server's 3.5
GiB, a large client's 768 MiB, a small one's 320 MiB; at most 4 GiB less a page, `NativeAdrenoMemoryMaxBytes`, the largest size Turnip
can describe): a larger object could never be mapped. Behind it the real limits: the BO pool (a 1 GiB BO is one extent of it when one
is free; else scattered wired pages, one table range each: 262144 of the VM's 524288 for 1 GiB, so two such BOs would fill the table: `gpu BoMap refused by the VM: table ranges full`), the
pages XNU gives, the window's room. A refused BoAlloc or BoImport now says why after its `call failed` line, as BoMap does: `gpu
BoAlloc refused: 1026 MiB is past this connection's per-object limit of 320 MiB (its GPU window)`, `gpu BoAlloc refused: 1088 MiB:
pool 412 MiB free, largest 96, 512 kept for the render server; then no pages from XNU (0xe00002bd NoMemory)`, `gpu BoImport refused:
26 MiB at 0x...: the task's pages were not pinned (0x... VMError, stage 18)`. Turnip takes the window's limit before any kernel call
(0008), and Metal reports it (`maxBufferLength`): gpu-userspace.md, "Allocation limits and the video wallpaper". Host-checked: a 1 GiB
BO mapped as one span, as 263168 scattered spans and out of a 1536 MiB pool (`check-turnip-a830-host.py`'s macOS runs).

**The first desktop's address space (2026-11-12, run attend4).** The owner logged in on the A830 for the first time: Dock, the menu
bar, Finder, Control Center, WallpaperAerials and VTDecoderXPCService among 24 Metal clients, none refused a slot. After a few minutes
`gpu call failed: WindowServer[146] slot 0 BoMap -> 0xe00002be (NoResources)`, then loginwindow, Dock, Finder and SystemUIServer
went and WindowServer aborted (`exit: pid 146 WindowServer status 0x6`): back to the login window, again and again. Every boot also
had `Installer Progress[102] slot 5 BoMap -> BadArgument` and `MenuBarAgent[203] slot 5 BoMap -> BadArgument`. The last `MEM` row
before it: `pool 1024 used 936 imp 5316 coh 1 vm 1795 sc701 Window:1061+92` (imp: the VM's mapping records; vm: MiB mapped; sc: own
BOs outside the pool; WindowServer 1061 MiB of own BOs and 92 of imports). What the code says:
- **NoResources**: for the render server (no reserve) a BoMap can only run out of the shared VM's mapping records (5316 of 32768:
  not those) or of its table ranges, 262144 of them, one per physically contiguous run. A pooled BO is one range; a scattered BO or an
  import is about one per 4 KiB page: 701 MiB outside the pool plus the imports is about 200 000 ranges, and a 64 MiB Metal heap
  block is 16384 more. Fixed three ways: the table holds 524288 ranges (`NativeAdrenoVmMaxSpans`, 20 MiB of records), the pool is 2
  GiB (above), and the next run says which limit with its figures (below).
- **BadArgument**: the window check (`ovf 2` in the meter line). Turnip opens a probe connection for GetDeviceInfo, keeps its window
  and closes it; the device's own connection can get another slot (both failures were in slot 5) with another window, and every BoMap from the
  probe's window falls outside the device's. Fixed in Turnip (gpu-userspace.md, 0006): the device takes its own connection's window.
  On the host the old Turnip fails exactly so (`kernel BoMap failed: 0xe00002c2`, no device) and 0006 passes (the reslot run).
- **The windows**: WindowServer had 1153 MiB in its 1536 MiB window and iconservicesagent 490 MiB in its 512 MiB large one (Turnip
  refuses an address range on its own side when a window is full: VK_ERROR_OUT_OF_DEVICE_MEMORY, no kernel line), while no small client
  passed 77 MiB of its 448. macOS's 16 GiB table since: slot 0 0x20000000 + 3.5 GiB (up to 4 GiB), slots 1-3 768 MiB from 4 GiB,
  slots 4-31 320 MiB (5 up to 8 GiB, 12 from 8 GiB, 11 from 12 GiB, the last up to 0x3FFFFE000), none across a multiple of 4 GiB.
- **No unmap leak**: freeBo is the one unmap, and Turnip retries a Busy free from its deferred list; the objects followed the clients
  (6 at the login screen, 1950 with 9 clients, 5316 with 24). The new lines below show it per connection.
- **Bounded retirement (2026-12-11)**: a mapped BO of a windowed connection is not freed while a job of that connection is in
  flight, because an indirect reference (a descriptor, a device address) of the job can reach it. A free carries a promise (its
  caller is done with the BO), so the first refused free remembers the newest fence in flight (`Entry::retire_fence`);
  `NativeAdrenoSubmit::retireRangeSince` answers Busy only while a job submitted at or before that fence is outstanding, and the
  retry goes through once the CP passed it although the connection kept submitting. Before, the gate needed the window idle, which
  back-to-back submissions never left: under sustained load every free stayed Busy and each retired BO kept its backing and its
  IOVA. Parking keeps the idle rule: a refused park leaves the BO mapped and its user's, so a later Volatile request or reclaim
  sweep could not be told from a retry, and a job submitted in between may still name the BO. Turnip releases a BO whose purge
  answered Busy (Mesa 0028) instead of caching it, and that free is bounded. No snapshot is taken, and no park made, while a
  Submit of the connection is in progress (`NativeAdrenoUserClient::submitBegin`/`submitEnd`, around the wrapper's whole retry
  loop): the connection's lock is dropped between two tries of a full ring, and the job such a Submit is about to land began
  before a free that ran in between. `test_p1vm` runs 1000 turns each of a free, a purge and the reclaim sweep with two jobs
  always in flight.

The new lines: after a refused BoMap's `call failed` line, why: `gpu BoMap refused by the VM: table ranges full, 16384 needed, 11200
free of 524288 (iova 0x..., 65536 KiB in 16384 ranges)`, `... mapping records full, N of 32768`, `... the render server's reserve,
...`, `gpu BoMap refused: iova 0x... + N KiB ends past this connection's window 0x...-0x...`, `... the request: permissions ...
writeback ... shareability ...`, `... handle 0x... is no live object`; and every 30 s while anything changed, and at the next tick
after a refusal, `gpu va/map: VM 5316/32768 records, 231002/524288 ranges (44.0%), 1795 MiB mapped; pool 936/2048 MiB, 701 MiB
outside it` with `gpu va/map: 0:WindowServer 1153/3584M pk1290 3120o 150kr 1:iconservicesag ...` (mapped MiB / window MiB, the
highest end reached in the window, mapping records, table ranges). Read the trend: ranges climbing toward the capacity, a window's
`pk` near its size, records near 32768.

**The first desktop sessions' wired memory (2026-11-12, desk-dev).** WindowServer aborted twice in five minutes on OutOfMemory(Device)
for small textures: the runtime needed new blocks of 16-49 MiB, and the kernel answered `gpu BoAlloc refused: 49 MiB: pool 168 MiB free,
largest 19; then no pages from XNU (0xe00002bd NoMemory)`: the pool (1024 MiB: the 2048 MiB is never granted, §8 "The BO pool") had room but no
extent that large, and XNU refuses a kernel allocation outright when its wired pages plus the free target would pass `max_mem`
(xnu `vm_page_alloc_list`; `vm_stat`: 5.8 GiB of 8 wired, of which about 1.6 GiB were phantom: the 2048 MiB pool request's
pages, given back gobbled and still counted as wired, `docs/bringup-debugging.md` §6). The GPU's share then: the pool 1024 MiB, 872 MiB of own BOs outside it, about
430 MiB of pinned imports: about 2.3 GiB. Since: a pooled BO may be cut from up to 64 free extents (`NativeAdrenoPoolMaxPieces`,
write-combined pool, not for a one-span request), a new process's failures are counted (and written) apart from an earlier process
of the same name, and Turnip 0009 gives idle caches back and asks every GPU process for its cache when a BoAlloc finds no memory.
Evidence, figures and what is still open: gpu-userspace.md, "Out of device memory on the first desktop sessions".

**The login screen's flicker and white bands (GPU side).** NativeGopDisplay copies WindowServer's frame into the framebuffer after
the GPU's fence of the newest job handed out when the swap was programmed, at most 50 ms; then it copies anyway. In attend4 its 10 s
lines show `6 gave up after 50 ms` in the first window of the login screen and 1-4 in many later ones (7-8 a run, in the 11-11 runs
without the idle levels as well): each such copy takes a frame the GPU has not finished, i.e. cleared but not yet drawn regions, white
bands in a sysmem render pass that draws top to bottom. The ring is in order, so the wait covers every client's earlier work (the
wallpaper's decoder, an app) and the frames run at 160-342 MHz (the annibale ceiling). From the GPU side the fix belongs to the copy:
never show a frame whose fence has not passed (keep the previous one and copy at the next tick, or wait longer), and hand a swap's
surface back to WindowServer only after its copy (a buffer re-rendered while it is being read gives the same bands). Faster frames
help too: GMEM rendering (`piano-tu-debug=none`, gpu-userspace.md) and a higher ceiling once thermals allow. Done on the copy side
(2026-11-12, native-gop-display.md §5a): a job is drawn only once its swap's fence passed (the hang guard is 1000 ms; a job still
unfinished then is left undrawn and the ticks retry: `the GPU had not finished a frame after 1000 ms ...`), and a swap completes only
once its own job is done (`native-gop-display-defer=2`), so a surface goes back to WindowServer only after the copy of the frame that
replaced it.

### 9. Fallback

`piano-gpu` absent: software compositing (soft-metal.md). After S9 the accelerator exists; a failed stage publishes nothing.

### 10. Open questions

1. Does Gunyah on piano keep only ACTLR `0x303` (13T)? (S3 trace + survey after S1.)
2. Does the SCM path (GPU_INIT_REGS, PAS 13 with piano's ZAP) work from XNU at EL1 on piano? (S2, S7.) Every SCM request and the
   ZAP's whole PAS sequence hold the kernel-wide secure-call lock, whose word PianoA830 owns (`../scm-lock.md`, 2026-11-11).
3. DRV-2 sharing: PianoPower (PianoAdsp's lcx/lmx), PianoWifi and PianoKeyboard (regulators) take `sm8750_rpmh_drv2_owner` around
   every vote now, as PianoA830 does (2026-11-11 tree); none of them votes cx/mx or the DDR BCMs. `piano-gpu-idle=2` sends at run
   time (a vote pair per idle period), so the lock matters more than at the boot's few votes; on the tablet, the TCS lines of each
   driver with `piano-gpu-idle=2` and `piano-power>=2` together are still to be seen.
4. Real Metal client count on macOS (32 slots); the 3200x2136 hang seen under virgl.
5. Whether the 50 ms fence wait is ever reached (NativeGopDisplay's 10 s line), and the real frame time on the panel.
6. What the boot chain leaves in the LLCC slices: k27 0204's boot lines `piano-pm: LLCC <name> (SCID n) ...: status A -> B after
   N us` give each slice's state as found and as left (power.md §6 L0).
7. Whether the GPU's lowered votes show in the RPMh counters while suspended (G1-G3): the keepalive BCMs (SH0/MC0 at x = y = 1, CN0)
   persist without a SLEEP set, and UFS/USB/PCIe have no kOff yet, so `cxsd`/`ddr` may stay still until those land.

### 11. Licence note

Adreno830, ArmSmmu4K, AdrenoPM4: MIT (their LICENSE files in `package/PianoA830`). Board glue and tooling: BSD-2-Clause-Patent
(`package/PianoA830/LICENSE`). Linux/KGSL: specification only. Vendor firmware: never in this repository.

#### 607 MHz qualification (R3a)

The exact combination `piano-gpu-maxlevel=7 piano-gpu-dcvs-max=607` selects C5 qualification. It requires profile 1,
speedbin 0 (the 11 public levels), ACD off, HFI 0, host rails 1, boot/floor DDR 11, governor on, minimum 160 and idle 1.
S0 validates and prints every ARC/GX/dependency/CX/BCM row before any high-frequency permit. BX is conditional on a usable
cmd-db resource and uses the rounded GX corner in bits 25:20; absent/dummy BX retains the no-constraint bits.

The mode starts at 160 and stays under 342 until two fresh 5-second msm/quiet rounds and all eight GPU sensors are healthy.
`machdep.piano_gpu_qual607` reads enabled/ready/high/sticky in bits 0..3 and the first exit reason above bit 8. Write 1 once
to request the permit; write 2 once while the acknowledged level exceeds 342 to schedule at the 600-second boundary the discard of the matching ACK of a real queued
runtime id 30. Startup M9 and unrelated ACKs are never injected. The normal soak is 600 seconds, with at most 2 seconds for
the final injection; this absolute permit cannot be renewed. A 2.5-second heartbeat lease also constrains votes and wakes.

Before arming, a hot or invalid sample clears readiness without setting the armed-run fault reason. `R3a TEMP` separately
reports `inhibit`: bit 0 invalid GPU, bit 1 invalid/stale board, bit 2 GPU at70 C, bit 3 board at its limit, bit 4 awaiting
two advancing cool rounds. Board freshness allows at most10 seconds; it is independent of the2.5-second heartbeat lease.
Complete qualification records are available through read-only `machdep.piano_gpu_qual607_log` (`C5LOG-v1`), allocated only
for this mode. Its8192 bounded records include sequence/length framing and explicit overwrite/rejection information;
an overwritten or incomplete capture cannot establish qualification. Console and unified-log delivery are supplementary.

Any sampled GPU temperature at70 C, quiet at40 C, msm at65 C, invalid/stale sensor input, expired permit or runtime vote
failure closes submission and latches a boot ceiling of 342. The driver stops the GMU, verifies CM3 reset, both GX-off/clock
bits, CFG power-down and RSCC completion, restarts M9 at 160/bus2, and reopens only after CP/secure initialization succeeds.
Further errors still receive strict shutdown; exhausting the recovery budget does not skip power-off. Cooling below60 C
can restore 342, and thermal/unknown/external caps can still reduce to 160. The governor and 70/60 hysteresis are unchanged.
Unconfirmed shutdown or an expired 5-second failure deadline triggers independent native PSCI power-off, then reset if it
returns; that emergency deliberately bypasses filesystem/IOKit shutdown. Use only volatile qualification images.

Host negative tests cover conditional BX, 11/14 table layouts, applied-but-discarded/late/short/status ACKs, strict stop and
restart failures, repeat faults, stopped heartbeat, transient hot samples, and sticky thermal/external/park/wake paths.
`gpu-qualification-load.m` moves its own windows without Automation consent. A separate fresh Metal client clears and reads back 196608 pixels in each phase, including after recovery. The offline checker recomputes the actual
tables before permit and adjudicates normal/injected phases. Real high-frequency stability, benefit, temperatures and GUI
recovery remain tablet gates. These operator limits are not OEM skin-safety certification or permission for 734 MHz.

#### User BO fallback without a lifetime kernel mapping (experimental)

> **Retired (IMPL-WP5, 2026-12-08).** The kext no longer reads `piano-gpu-user-vm`; on the on-demand pool no BO keeps a
> reservation ([extra-ram.md](../extra-ram.md)). This section is the record of the experiment as it ran.

`piano-gpu-user-vm=1` selects a prepared, wired named VM object for non-contiguous user BOs that cannot use the shared pool.
Without it, the existing mapped fallback remains the control. Kernel ring, fence, firmware and SMMU objects, explicitly contiguous
requests and the pool keep their existing backing. The new path selects the VM object's CPU cache mode before prepare, uses VM
zero-fill and retains that descriptor for CPU views; CPU leases and GPU fences still block release. This removes fallback-sized
kernel VA use, but still wires physical pages while the BO is live. It is not yet tablet-qualified.

Every failed BoAlloc records its stage, byte request, returned status and pool/fallback totals under the connection lock, in both
modes. A descriptor factory returning null cannot expose its inner XNU status: `inner=not-exported` must not be read as evidence of
KERN_NO_SPACE. Periodic `gpu bo memory` and `gpu bo lifetime` lines separate mapped own bytes, unmapped own bytes and imports, with
allocation/free counters and mapped KVA accounting (pool included). Shared-range occupancy/largest hole remain unavailable.
Host ASan/UBSan coverage exercises zero-fill, descriptor retention/cache choice, GPU maps, CPU leases, pending fences, free,
double free, process-exit teardown, failure cleanup and quarantine. Actual VM/cache/DMA correctness and sustained desktop use
remain tablet gates.

The backing selection is announced on the direct startup IOLog channel, before the asynchronous GPU ring exists. The unchanged
576-byte `Adreno830Status` ABI now counts `retired` at offset 200 from A830Fence's single queue accountant: the wrap-safe number
of newly observed hardware fence seqnos, including completions whose latency stamps aged out, excluding recovery skips and forced
completions. Repeated waits, display queries and IRQ/DCVS observations do not count a completion twice. This counter starts when
the accountant starts and is separate from caller WaitFence timeouts (including polls) and display fence deadlines.

The explicit `piano-gpu-r3b=1` switch selects the bounded R3b-607 engineering thermal contract only with the existing
level-7/607 qualification configuration. One 100 ms eight-channel guard owns the 80 C soft / 75 C continuous-2 s up /
85 C hard policy, with a 250 ms snapshot lease; normal down steps are at least 500 ms apart and stop at a 342 MHz ceiling.
Board msm/quiet limits 62/37 C cap at 342; two fresh 60/35 C rounds release that cap. Hard 65/40 C board limits, invalid
or stale sensors trigger a fresh 160 MHz / bus 2 runtime ACK with submissions temporarily retried and existing work left
in place. An asleep GPU defers the low vote to its next M9. An unconfirmed low vote or a real fault uses checked strict-off
and a fresh 160 MHz M9. Both paths latch the 342 MHz ceiling for the boot. The opt-in `piano-gpu-r3b-exit-test=1`
holds the cool control at 342 MHz and disables high qualification. Root commands 3 and 4 on the existing sysctl
inject one board-hard predicate at low temperature and then drop one matching fresh 160 MHz runtime ACK.
105 C invokes the independent unsafe halt. R3b THERM/LIVE/WORK/EVENT records extend the read-only C5LOG export with guard
peaks, cap changes, cumulative acknowledged residency and queue/service costs. These are experimental parameters,
not a measured skin-temperature bound or daily qualification; other modes retain their existing thermal policy.
The guard sequence counts consecutive VALID TSENS register reads; the hardware exposes no conversion sequence here,
so this is not evidence of an independent ADC conversion per read. DISPLAY period records keep copy/composition costs
separate from WORK queue residence and service costs.

With `piano-gpu-fullopp=1`, `piano-gpu-dcvs-min` takes any MHz up to `piano-gpu-dcvs-max`: the floor is the slowest level of the
curve at or above it (300 gives 342, 607 is a plain floor). The drop to 160 MHz at active idle stays with floors 222 and 342.
On the 607 curve in R3b with exit-test mode off, `piano-gpu-dcvs-min=607` selects the sustained-residency qualification. The request
floor follows the effective guard ceiling, including the initial 342 MHz cap. Its absolute 625-second permit includes
time for the four guarded up-steps and at least 600 seconds of acknowledged level-7 residency when conditions allow.

#### Docked skin table, the binding limit and the Android-curve default (gpu/throttle1, 2026-11-24)

- **Android-curve preset** (`package/include/PianoGpuAndroidPreset.h`): with `piano-gpu` >= 2 and none of the 14 GPU qualification
  arguments on the command line (`piano-gpu-r3b`, `-daily`, `-fullopp`, `-profile`, `-speedbin`, `-dcvs`, `-maxlevel`,
  `-dcvs-max`, `-dcvs-min`, `-acd`, `-hfi`, `-rails`, `-ddr`, `-ddr-floor`) they read as the installed line gives them (R3b daily
  guard, bin-2 curve 342..1100 MHz under active demand and 160 MHz at active idle after 64 ms quiet, ACD). One given argument turns the whole preset off (a test image is never a
  mix); `piano-gpu-android-curve=0` turns it off. PianoPolicy reads the same preset for the GPU maximum Power Saver's 342 MHz acts on.
- **Skin table** (`piano-gpu-skin-table`, default 1; root `machdep.piano_gpu_skin_table`, fullopp only): 1 = docked, one GMU level
  per 2 C band of the virtual skin: 1050 MHz from 35 C (clear < 33), 967 from 45 (< 43), 900 from 47 (< 45), 832 from 49 (< 47), 734
  from 51 (< 49), 607 from 53 (< 51), 525 from 55 (< 53); 0 = Android's normal scene (1050 from 25 C, 734 from 45 C). Both: no usable
  reading and XO >= 78 C cap 734, the die ladder (95 / 90 C), the guard exit (raw 100 C, XO 90 C) and the unsafe exit (105 C).
  **combined8**: while PianoThermal's `machdep.piano_cpufreq_skin_policy` reads 1 (default) the guard uses table 3, the docked
  envelope: 1100 MHz under 46 C, then 1050 / 900 / 734 / 607 / 342 at 46 / 48 / 50 / 53 / 56 C, each left 2 C under its trigger; the
  734 MHz ceiling at 50 C; no reading and the skin fault 734 (`A830R3bThermal.h` `DockedEnvelope`, [gpu-dvfs-thermal.md](gpu-dvfs-thermal.md)).
  With or without a keyboard cover, since 2026-12-08 (owner: the GPU skin policy does not consider handheld use). The handheld envelope,
  table 2 (the same rows 2 C lower), is root's test override `machdep.piano_gpu_skin_profile=1`. The skin table switch
  (`machdep.piano_gpu_skin_table`) decides only with the policy 0 ([thermal.md](thermal.md) §16).
- **Power policy** (`PianoGpuCeiling.h`; PianoThermal reports the state through `piano-gpu-power-state`, read-only
  `machdep.piano_gpu_power_state`): **2 Low Power ceiling** in Low Power on any source: `piano-gpu-lpm-cap` MHz (default 607, the
  lowest level that draws the whole desktop within a 120 Hz refresh; root `machdep.piano_gpu_lpm_cap`, 0 = off or 160..1100) in ceiling slot 3. **0** otherwise,
  whatever the supply and the charge: the GPU's work and the frames the display shows drive the clock (`A830Governor.h`). Until 2026-12-27 external power and High Power held 607 MHz, a 607 MHz input floor held in
  every state, and a battery under 30 % got the Low Power ceiling. The GPU's pack ceiling is the separate pack ladder (`PianoGpuBattery.h`
  `packBands`, the rung in param4 bits 2 and up, ceiling holder 5): 1050 / 900 / 734 / 607 / 342 MHz at 50 / 52 / 54 / 56 / 58 C, each
  left 2 C under; the CPU's hot (48 C) and critical (55 C) caps do not cap the GPU. Every other ceiling (thermal, skin table, knob, slots) wins in every state. The level comes from
  the compositor fence model 1.5 + 6.4 x 222 / MHz ms (7.4 ms heartbeat to flush measured at 222 MHz): 342 is the lowest level that keeps a 60 /s cadence in every latch phase with 1 ms of margin
  (222 MHz: 7.9 of 8.33 ms). Log `power policy: state N (...)` on each change. Host tests: `scenevote`,
  `test_gpu_ceiling`, PianoThermal `thermal_host`. Not yet run on the tablet.
- **Binding limit** (`adreno830/A830Bind.h`): the LV line ends with `bind=` (lpm, thermal, sweep, top, ladder, skin25, skin45, skinband,
  xo, skin-unknown, hard, startup, permit, knob, boostcap), `why=` (`demand` when the governor votes below the cap) and `tab=`; its
  `cap=` is `A830Dcvs::ceiling()` (it could not exceed 7 before). `machdep.piano_gpu_state` (read only, once a second): `at_us lvl mhz
  cap cap_mhz why bind want table band step ext skin_dC skin_ok raw_dC filt_dC xo_dC latched high profile mode prior_band hard_exits
  downs ups floor dcvs_floor` (`floor` is the soft-ladder stop level `machdep.piano_gpu_soft_floor_level`, `dcvs_floor` is the DCVS
  active demand floor level).
#### CP-side timing of a framed submission (machdep.piano_gpu_cp_timing, 2026-12-13)

- **Why.** `machdep.piano_gpu_busy` is GMU powered time: about 25 ms per render-server submission is one span, and the queue
  meter's `q-us` / `rs-us` are the same span seen from the host. Three `CP_ALWAYS_ON_COUNTER` stamps the CP writes inside each
  framed submission's own framing split it (REA-a830-submit-timing-1213). `package/PianoA830/adreno830/A830CpTiming.h`; **on by
  default**: 16 words and no wait, thread switch or fence per framed submission (every packet the framing had keeps its words, its
  thread and its order; kernel and raw submissions are as before).
- **The stamps** (`NativeAdrenoRing::emitPrologue` / `emitFramedFence`, on the BR thread the framing selects there): `start` after
  the prologue's `CP_WAIT_FOR_IDLE`, before the threads and IFPC are set; `end` at the framed fence's BR selection, before the CCU
  invalidates (the user words are issued); `done` after the BR wait on the BV fence (the full-surface `CACHE_CLEAN` writeback),
  before the ring timestamp. Each is `CP_REG_TO_MEM` of the counter pair (header `703e8003`, control `400808e7`: REG `8e7`, CNT 2,
  64B - the direct profiler's packet); a `CP_MEM_WRITE` of the seqno follows as the tag, so a CPU that reads it sees all three, and
  everything stands before the fence's `CACHE_CLEAN|IRQ`. The slots are 64 x 32 bytes at `seqno & 63` in the kernel scratch page
  (`0x302800`, above the S8 self-test's `0x300` bytes); the queue meter's accountant reads one per accounted framed seqno after
  the fence acquire (`A830Fence::cpSample`). `CP_REG_TO_MEM` waits for the microengine, not the shaders: `cp-exec` is issue progress.
- **The line** (five lines, microseconds, over the last 256 framed submissions; mean / p50 / p95 / max): `cp-timing samples seen
  untimed invalid early slow jumps pending mach-per-tick`; `submit-to-start` = the host's stamp (before the WPTR write) to `start`;
  `cp-exec` = `start` -> `end`; `fence-drain` = `end` -> `done` (the user words' residual work, the BV `CACHE_CLEAN`, the BR wait,
  the BR `CACHE_CLEAN`); `signal` = `done` -> the interrupt noticing the fence. The counter is 19.2 MHz with 48 significant bits;
  mach time is this boot's scaled timebase (`mach-per-tick` = 5/4 on the installed k27 line), taken from
  `nanoseconds_to_absolutetime` of one second. The relation `mach = counter + offset` is checked on every completion: the offset
  is the quickest notice seen, so **`submit-to-start` carries that latency and `signal` is what a notice took beyond it** (their
  sum, and `cp-exec` / `fence-drain`, are exact); a completion more than 2 ms from the relation is decided by the next one: `slow`
  = it was a slow interrupt, `jumps` = the counter stopped or was reset (0 and 0 over a 30 s run: the counter ran on with mach
  time). `polled` counts samples a poll noticed (upper bounds), `batched` ones seen behind a newer seqno (no `signal`), `early`
  ones placed before their own stamp, `invalid` ones with a span no submission can have, `untimed` seqnos without stamps (the
  kernel's own work).
- **Read and reset.** `sysctl machdep.piano_gpu_cp_timing` (`none` before the GPU's fence started); root
  `sysctl -w machdep.piano_gpu_cp_timing=reset` starts the window and the counters over (the relation stays).
- **Host tests**: `test_a830cptiming` (packets, slots, the 5/4 - 1/1 - 625/12 conversion, the 48-bit rollover, a slow notice, a
  jump, the window, the line), `test_ring` (the ring's timing cases), `test_a830fence` (the accountant), `test_start` (the S8
  binding), `test_gpu_sysctl`. **Not yet run on the tablet**: read `slow` and `jumps` over 30 s first, then the four spans on the
  CC-anim scene beside `busy_us / submits`.

#### GPU usage for Activity Monitor (W-097, 2026-12-23)

- **Why.** Activity Monitor's GPU %, GPU Time and GPU History read 0 for every process (pad1 Step 89): it reads the GPU through
  SafeEjectGPU, which takes `PerformanceStatistics` / `Device Utilization %` from the accelerator and, per process, the
  `accumulatedGPUTime` / `lastSubmittedTime` of the accelerator's submitter children; PianoA830 published neither and kept no GPU
  time per client. The reader contract (from the 27.3 SafeEjectGPU and Activity Monitor binaries) is in
  `package/PianoA830/adreno830/NativeAdrenoUsage.h`.
- **Per connection** (macOS): `AGXDeviceUserClient` derives from a member-less `IOAccelSubmitter2` (the class name SafeEjectGPU's
  third path takes; not in the 27.3 KC) and publishes `accumulatedGPUTime` (ns, monotonic: the sum of its retired jobs' CP
  `start` -> `done` spans from the timing slots above, as Linux msm's `drm-engine-gpu`) and `lastSubmittedTime` (mach time of its
  last accepted submission, the unit that path reads). A job 63 or more seqnos behind the newest (its slot may be reused), one
  without valid stamps and one a recovery drops add nothing (`NativeAdrenoStatus::untimed`). Read with
  `ioreg -r -c AGXDeviceUserClient -k accumulatedGPUTime` (any user).
- **The accelerator**: `PerformanceStatistics = {"Device Utilization %"}`, the governor's GMU busy (`machdep.piano_gpu_busy`'s
  `busy_us` source) over the reader's own interval (the newest checkpoint at least 0.9 s old; else the governor's last 100 ms).
- **Cost.** Nothing periodic: a reader's read refreshes (at most every 100 ms per entry), in its own thread; no driver lock is held
  across a registry call. Submit adds one mach time and two stores; the retire adds the CP's tag and three stamps and one add.
- **Host tests**: `test_gpuusage` (spans, accounting at retire / wait / waitRange, slot reuse incl. the fence rollover, recovery,
  client death, the utilization arithmetic, the readers' parsing, a 4-thread race; also built with TSan), mutants
  `tests/mutate_gpuusage.py`. **Not yet run on the tablet.**

#### Map TLB, fence wait, GMU interrupts and VM locks against Linux msm (W-025, 2026-12-23)

Reference: `linux-sm8750-piano` HEAD 51d28211803b, `drivers/gpu/drm/msm` and `drivers/iommu/io-pgtable-arm.c`. Ours:
`package/PianoA830/adreno830`. Lines are those of the W-025 branch. **Ref** = read in the reference; **host** = shown by a
host test; **inferred** = not yet seen on the tablet.

| # | Linux (file:line) | Linux does | Ours (file:line) | Verdict |
|---|---|---|---|---|
| 1 | io-pgtable-arm.c:612 (`arm_lpae_map_pages`) | map writes PTEs, `wmb()`, no TLB op | NativeAdrenoVm.cpp:750 (live), :1685 (paged) | **same** now. Before, every map in the annibale profile (the default) did TLBIASID + TLBSYNC (`sync_after_map`, `syncMap`); the design profile already did none. Deleted: a map fills only invalid descriptors, and an SMMU never caches an invalid one (Ref; host: test_vm, test_p1vm, test_a830smmu) |
| 2 | msm_iommu.c:123, :138 (`msm_iommu_pagetable_unmap`) | unmap with a NULL gather, then `iommu_flush_iotlb_all` (TLBIASID of the context) | NativeAdrenoVm.cpp:1783 / :1786 (`unmapPagedTables`) | **same** in the annibale profile (the default): A830Smmu sends every unmap invalidation as TLBIASID + TLBSYNC. The design profile is **narrower**: TLBIVAL by page up to 512 pages, else TLBIASID. In both, one TLBSYNC completes before the pages go back, and nothing is global (no TLBIALL) |
| 3 | (no table trim) | tables freed with the domain | NativeAdrenoVm.cpp:1841 (`trimTables`, 1 Hz) | **ours only**: one TLBIASID + TLBSYNC before emptied table pages are freed. Kept on purpose: the walk caches may hold the unlinked tables (a DMA hazard) |
| 4 | msm_gpu.h:240, msm_gpu.c:698-757 (hangcheck) | 500 ms timer per submit; on expiry `msm_gpu_retire` ("workaround for missing irq") | A830Fence.cpp:12 (500 ms), :330-395 (`watchdogTick`) | **same role**. Every tick compares the completed fence with the one the top half last saw (`irq_seen_`, moved by `signal`). If the fence is past it, an interrupt went missing, even when an earlier job's interrupt came in the same period (review P1-1). The tick then wakes the waiters, kicks retirement and counts `irq_missed` once. It stays armed while a waiter sleeps or a completion waits for retirement. Each tick also kicks retirement, as `msm_gpu_retire` does |
| 5 | msm_drv.c:782 (`dma_fence_wait_timeout`) | one sleep to the deadline, woken by the fence IRQ | A830Fence.cpp:83 (`sleepUntil`) | **same** now. Before, the wait woke every 1 ms with 332 live. Deleted with `machdep.piano_gpu_fence_event` and `piano-gpu-fence-event`. A 1 ms slice remains only while 332 is not attached or is polled (there is no interrupt then) |
| 6 | a6xx_gmu.c:2137, :2486-2487 | requests both GMU IRQs (hfi, gmu) | A830Gmu.cpp:1101 (`attachInterrupts`) | **same** now. Before, annibale skipped 336/337 and polled `pollFatal` in 100 us steps. That skip is deleted, and the run masks open after HFI ready (A830Gmu.cpp:582) |
| 7 | a6xx_gmu.c:38-60 (`a6xx_gmu_irq`), :62-80 (`a6xx_hfi_irq`) | AO: WDOG_BITE, AHB_BUS_ERROR, FENCE_ERR; HFI: CM3_FAULT | A830Gmu.cpp:1219 (`aoIrq`), :1187 (`hfiIrq`) | **same bits**, plus a storm guard (64) that turns a line off and falls back to `pollFatal` |
| 8 | a6xx_hfi.c:111-151 (`a6xx_hfi_wait_for_msg_interrupt`) | polls GMU2HOST_INTR_INFO for MSGQ (100 us steps, 5 ms) | A830Hfi.cpp:375-424, A830Gmu.cpp:1197 (`hfiWait`), :1184 (`hfiSilent`) | **different, better**: MSGQ is unmasked and 336 wakes the answer wait. The 100 us step remains only while 336 is not live. A silent 336 cannot stall it. A live wait looks again after a 10 ms grace (twice Linux's 5 ms). An answer found there is taken and counted as `gmu_irq_missed` (A830Hfi.cpp:100). After 3 misses in a row, the waits poll for the boot (`gmu_irq_silent=1`, console `PianoA830: GMU IRQ 336 silent: polling`). Every deadline check follows a look at the queue |
| 9 | a6xx_gmu.c:451-452 (OOB ack) | polled | A830Gmu.cpp:594 (`oobSet`) | **same** (polled; short and rare) |
| 9b | a6xx_gmu.c `a6xx_gmu_irq_disable` (`disable_irq` of both lines, then masks) | waits for a running handler before the GMU goes down | A830Gmu.cpp:1175 (`quiesceInterrupts`), called by slumber S9 (A830PowerState.cpp:443 through the irq hook), `forceOff` and `forceOffStrict` | **same guarantee**, in the other order: masks first, then the top halves are shut out (seq_cst count and gate) and a running one is waited for (at most 1 ms, `quiesce_late`). coldBoot opens the gate again |
| 10 | msm_gem_submit.c:631, :282-313, :386, :733 | submit: `queue->lock`, then drm_exec (VM resv + BO resv), `gem_lru_mutex`, `idr_lock`, sched push | NativeAdrenoSubmit.cpp:433 (`holdJobs`), :190 (`retireJobs`) | **different**: no per-BO lock. One VM records-lock acquisition per job holds every BO, and one retires them |
| 11 | msm_ringbuffer.c:34-35 (`msm_job_run`) | global `gpu->lock` ("TODO per-ring lock") | NativeAdrenoSubmit Ring lock (one ring) | **same** (one ring, one lock; microseconds) |
| 12 | msm_gem_vma.c:191 (`vm->mmu_lock`) | per-VM lock, only for VM_BIND table work | NativeAdrenoVm.cpp:56-95 (table lock + records lock) | **same split** now. Before, one VM lock covered table work *and* every submit's describe/hold/retire/clean, so a submission waited out another process's map (int-134: 135 ms) |

**VM lock order (W-025).** A connection's own lock → Retire → Ring or Memory → VM table lock → VM records lock. The table lock
covers map, unmap, park, trim, audit and every walk over the mapping slots. The records lock covers the handle index, each record's
jobs and last use, the maintained list, the display leases, the BOs' device references and the poison bit. Rules:
- Anything in that list changes only with both locks held.
- A record's table fields change only before its handle is published or after it is removed.
- An unmap hides its record under the records lock (with the busy check) before its table work, so a hold of it is refused at once.
- The records lock is never held across a table transaction, and nothing takes the table lock while holding it.

The meter line's `lk` gains a fifth figure: connection / Ring / Memory / VM table / VM records.

**Host proof.**
- `test_vmlocks`: a submission's describe, holds, maintenance and retirement finish, with no recorded wait, beside a map stopped
  inside its table transaction.
- `test_vmlocks --threads` (TSan): submitters, mappers, an unmapper racing the holds, the trim and the slot walks.
- `test_vm`: the waiter's records-lock calls pass while an unmap holds the table lock in its TLBSYNC; only its slot walk waits.

**Tablet proof (for the integration run; inferred until then).** Read-only:
- `sysctl machdep.piano_gpu_paged`: the `tlbi trim-asid= unmap-asid= unmap-val= val-pages=` row. Sample it twice; the difference
  over the interval gives invalidates per second by kind. A map adds none.
- `sysctl machdep.piano_gpu_busy`: the `gap:` row. `slice_wakes` counts the fence-timer fires and stays flat while 332 is live;
  `event_wakes` counts IRQ wakes; `irq_missed` counts the watchdog's finds.
  The `lease pages:` row counts display leases by whether the surface's pages were known or compared ([dpu.md](dpu.md)).
- `sysctl machdep.piano_gpu_cp_timing`: `gmu_hfi_irqs= gmu_ao_irqs= hfi_wakes= hfi_irq_waits= hfi_polls= gmu_irq_missed=
  gmu_irq_silent=`. If 336 works: `hfi_polls` stays flat after boot and `gmu_irq_missed` and `gmu_irq_silent` stay at 0. If
  336 is silent: `gmu_irq_missed=3 gmu_irq_silent=1`, the console has `PianoA830: GMU IRQ 336 silent: polling` once, and
  `hfi_polls` climbs instead.
- The ramoops `gpu meter` line (pagani-gpu-kopt bits 4 and 5): the `lk` figures give the longest lock wait per lock.

Scenes: idle desktop 60 s, a Maps pan, a window drag. Then a 15 min mixed run with camera, Wi-Fi and GPU: the SMMU fault counters
(`smmu_cb0_watchdog_faults`, `smmu_cb0_irqs` above) must stay at 0.

#### GPU compute hold (W-396, 2026-12-30)

- **Why.** A program that computes on the GPU in bursts (an inference engine: a few hundred microseconds to a few milliseconds of
  work, then gaps of the same order up to tens of milliseconds) is no load the governor or the idle states see. Measured on the
  tablet, the same 64 MiB compute job: 33.9 GB/s submitted back to back, 26.9 after 1 ms of idle, 18.2 after 5 ms, 9.6 after 30 ms
  and 2.7 after 200 ms. The windows are mostly idle, so the clock is at the floor; GX collapses 300 us after each burst (IFPC);
  the 100 ms P1 slumber takes the whole GPU down. The kernel's own boost (`adreno830_dcvs_boost`, at most 5 s, the clock alone)
  has no entry for a process and keeps the GPU out of neither idle state.
- **The method.** `NativeAdrenoMethodComputeHold = 26` (`NativeAdrenoABI.h`), optional as PerfCounters (24) and BoBind (25) are:
  `NativeAdrenoAbiVersion` stays 6, and a kernel without the method answers `kIOReturnUnsupported` (the client then computes
  without the hold). Any connection of the accelerator may call it (`IOServiceMatching("AGXAccelerator")`, open type `0x64147`):
  a process needs no root and no sysctl, and it may open a connection of its own beside its Metal ones. Structure input
  `NativeAdrenoAbiComputeHold {uint32_t mhz_or_level; uint32_t hold_ms;}` (8 bytes), no output, no scalars; selector 26 directly
  or through the NTNL tunnel.
  - `mhz_or_level`: 0 gives the lease back now; 1..16 is a GMU level (one beyond this bin's table: its top); above 16 a floor
    in MHz, the lowest level at or above it (above every level: the top, so 1100 asks for the top of any bin).
  - `hold_ms`: 0 gives the lease back now; else the lease's length from this call, at most 10000. A longer one is refused
    (`kIOReturnBadArgument`), not shortened: a client that asked for more than it gets would renew too late.
  - A call replaces the connection's lease (its floor and its end). The client renews every few seconds while it computes.
  - Answers: success; `kIOReturnBadArgument` (a record of another size, an output, `hold_ms` above 10000);
    `kIOReturnNoResources` (16 other connections hold a lease now); `kIOReturnNotReady` (the governor has not started);
    `kIOReturnAborted` (the connection is closing); `kIOReturnUnsupported` (a hand-off connection, or an older kernel).
- **Lifetime.** The lease is the connection's. It ends when its time is over, at a call with a zero, and when the connection
  closes: `clientClose` gives it back, so a process that exits or is killed holds nothing afterwards. Of several connections'
  leases the highest floor counts, each until its own end.
- **What a lease does** (`A830ComputeHold.h`; the leases live in `A830PowerState`, under its mutex for writers and lock-free for
  the service thread):
  - *The clock.* `A830Dcvs::wanted` raises its level to the lease's before it clamps to `ceiling()`, as a boost does. Every
    ceiling still wins: the knob, the thermal loop, the guard, PianoThermal's and the battery's external slots, Low Power Mode.
    The service thread is woken by the call and again at the lease's end, where the clock falls back. A fixed level
    (`pagani-gpu-dcvs=0`) stays fixed.
  - *No slumber.* `A830PowerState::tick` enters no slumber while a lease applies (the P1 time, the run-time switch, the screen
    rule and the dark mode alike), and counts the quiet time again from the lease's end. A GPU asleep when the lease is taken is
    woken in the call (`A830WakeExplicit`), as a submission would wake it. The active-idle vote below the demand floor and the
    host's idle votes (`ops_.idleTick`) stay away for the lease.
  - *GX.* With IFPC the power state machine holds one OOB_GPU reference for however many leases there are, taken in the first
    call and given back with the last lease or at its end. A GMU that refuses it is asked again by the next call, not on every
    tick; the lease then holds the clock and the slumber only.
  - A lease is not an activity reference (`acquire()`), so no transition waits for one. A slumber entry gives the OOB_GPU
    reference back before its S2 (S3 could not reach the idle level under it); a recovery forgets it (the GMU restart drops every
    reference) and the lease takes a new one when the GPU is back.
- **System sleep.** A lease is not in force while the suspend gate is shut or the board's sleep marker is set: `suspend()` goes
  down with its usual sequence and never answers Busy for a lease, and without the gate (`piano-gpu-suspend=0`) `systemSleep()`
  gives the reference back before the system sleeps. No call wakes a GPU behind the shut gate. The kernel clock does not run
  during the sleep, so what was left of a lease applies again after the wake: the service thread restores the floor and, once
  the GPU is up, the reference. A GPU the resume left asleep comes up with the next call or the first submission.
- **The line.** `sysctl machdep.piano_gpu_compute_hold` (read-only, any user; reads no register and takes no lock):
  `status` (0, or -1 before the governor runs), `leases` (connections holding now), `level` and `mhz` (the highest floor asked
  for, before the ceilings), `remaining_ms` (until the last lease ends), `in_force` (0 while the system sleeps), `oob` (the
  OOB_GPU reference is held), then since boot `sets` (leases taken or renewed), `releases`, `refused` (the table was full),
  `wakes` (slumbers a call ended), `oob_takes` and `oob_failures`. `level` and `mhz` are what was asked for: the level the
  governor votes is that or the ceiling below it (the status row's clock).
- **Cost of holding.** While a lease applies the GPU draws what it draws at that floor with GX on and nothing voted down: a
  client that stops computing should give the lease back (a zero) and not wait for its end.
- **Host tests**: `test_a830hold`, in both passes (the upstream one and `--macos`): the lease table (the highest of several, a
  slot back at its end, 16 owners), the arguments, the floor under the knob, guard, external and thermal ceilings, a close and a
  zero at the next tick, a 10 s lease back at 10 s on the tick the service thread asked for, no P1 slumber and the wake by the
  call, a lease taken while the thread is on its way into the slumber, the OOB_GPU reference (one for many, back at the end,
  before S2, forgotten by a recovery, a refusal not retried per tick); in the `--macos` pass also `suspend()` / `resume()`
  during a lease (never Busy for it; 20 cycles with IFPC and P1), a lease that ended during the sleep, the sleep marker without
  the gate, the active-idle vote and the host's idle votes.
- **Not compiled here, not yet run on the tablet.** The IOKit wrapper's part (`NativeAdrenoPublish.cpp`: the table entry, the
  call, the two releases) and the sysctl (`board/PianoA830.cpp`) are kernel-only and no host test builds them. On the tablet:
  the bandwidth of the 64 MiB job at 1, 5, 30 and 200 ms gaps under a lease (the goal: 30 GB/s or more at 30 and 200 ms);
  `oob 1` and a flat `machdep.piano_gpu_ifpc` entry count while a lease applies; a killed client's lease gone at once
  (`leases 0`); a lid close and open during a lease (the sleep taken, `in_force` back to 1 after the wake); the temperature and
  the thermal ceiling over a long hold.

#### How Unreal Engine finds the GPU (W-648, 2027-01-02)

Games made with Unreal Engine ended 0.9 s after their start on v1.3.11, always in `FMetalDynamicRHI`'s constructor, reading address 0x28.
The constructor takes the first entry of the engine's list of GPUs and reads the vendor in it; the list was empty. In the report's
registers the list's pointer is 0, and the instructions are `ldr w8,[x25,#0x28]` and the compare with the adapter's vendor.

How the list is made (`FMacPlatformGPUManager`, the same in 4.27, 5.0, 5.7 and 5.8 on Apple silicon; read in the sources and in the
arm64 code of Epic's own installer, which stores the vendor at 0x28, the device number at 0x2c and the memory at 0x30 of an entry, the
three places the crashing code reads):

1. every service of the class **`AppleARMIODevice`** whose own `device_type` is **data** that begins with "sgx";
2. below it, the first child whose own `IOMatchCategory` is the string `IOAccelerator`; its registry entry ID is kept;
3. from that child's **own** properties `MetalPluginName` (a string; without it the GPU is left out), `vendor-id` (data), `model` (a
   string), `IOGLBundleName` and `CFBundleIdentifier`. The memory is three quarters of `hw.memsize`, the device number the first four
   letters of `hw.targettype`.

On Apple silicon nothing is matched against the `MTLDevice`: the engine asks for the default device and uses entry 0. Only on Intel does
it compare `registryID`. No count is checked in a shipped game.

| | Apple's | ours before | ours now |
|---|---|---|---|
| class of the device above the accelerator | `AppleARMIODevice` | `NativeAdrenoGpuPublished : IOService` | `NativeAdrenoGpuPublished : AppleARMIODevice` |
| its `device_type` | data "sgx" | none | data "sgx" |
| the accelerator's own `vendor-id` | 0x106b | only on its parent | 0x5143 (Qualcomm), and still on its parent |
| the accelerator's own `model` | the `MTLDevice`'s name | none | the `MTLDevice`'s name, `Piano A830 Direct (Apple Metal)` |

The accelerator's keys alone would not have helped: step 1 fails first. The class was there already, in `ARMPlatformStandIn`, for the
Apple kexts that link against it (`package/include/AppleARMIODevice.h`); PianoA830 now names that kext as a library. That Unreal looks
there was first reported in yzddmr6/onepluspad-2pro-macos #608, and that project publishes its GPU the same way since 0.16.0; this
code is our own. Apple's `IOSourceVersion`, `GPUConfigurationVariable`, `SCMVersionNumber` and the counter bundles are left out: they
describe Apple's driver and GPU, and nothing true can be put there. `device-id` stays on the parent: Apple's accelerator has none.

Who else looks there:

- No Apple driver starts on the new class. In Apple's 27.3 collection 190 personalities ask for `AppleARMIODevice`; each also asks for a
  name or the `device_type` "lan-sync", which ours does not have, and none names "sgx".
- MetalPerformanceShadersGraph looks for a number on both classes (`gpu-core-count`, inferred); it is on `AGXAccelerator` as before.
- ANGLE (Chrome) takes `vendor-id` from `AGXAccelerator` or its parents, and Dawn from the parents: the same value as before.
- System Information has `model`, `vendor-id` and `gpu-core-count` among its strings; `thermalmonitord` has `AGXAccelerator`, as before.

The vendor stays Qualcomm's. The device's name has "Apple" in it, so the engine expects 0x106b, finds 0x5143, writes "GPU descriptor …
failed to match Metal" into its log and does not take the size of the memory: the texture pool is then the game's fixed
`r.Streaming.PoolSize`. Nothing ends because of it.

Check: [`unreal-gpu-list`](../../tooling/native/unreal-gpu-list/unreal-gpu-list.m) does the same search (this Mac or the tablet: PASS or what is missing); its
host test runs it over a Mac's node, the old node of the tablet, the new one, and ten incomplete ones. **Host only.** Tablet row:

1. `unreal-gpu-list` says PASS, one GPU, the registry ID of the Metal device; on v1.3.11 it says "Unreal finds no GPU".
2. System Information → Graphics names the GPU and six cores; Activity Monitor's GPU column moves; Chrome's `chrome://gpu` still has
   hardware acceleration; the desktop, sleep and wake are as before.
3. An Unreal game gets past the start; if it still ends, the new report names the next place.
