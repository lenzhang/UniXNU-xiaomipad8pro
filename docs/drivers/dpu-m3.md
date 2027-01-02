# Piano DPU M3 refresh modes

M3 keeps the 60, 90, 120 and 144 Hz hardware timing plans for the internal 3200 × 2136 display. The M3 boot path
publishes one fixed timing after verification. The 27.3 RAM boot captured for M1 was
scanning at 120 Hz with programmable fetch enabled on both interfaces. Each fetch start was `0x0013b6c1`, 67 lines before the
end of the frame. The DSI timing-shadow words at +0x1e4/+0x1e8/+0x1ec were idle (zero). Both command engines were configured for
software triggering with the in-frame DMA block clear.

| Reference path | Piano M3 path | Comparison |
| --- | --- | --- |
| Ubuntu `panel-novatek-nt36532.c:425–450`, four panel timings and fixed lane rate | `DpuHw.h` mode table and `DpuModes.h` per-link planner | Same porches. The compressed timing engine runs at 159,667,200 Hz at every rate. |
| Ubuntu `panel-novatek-nt36532.c:496–511,617–650`, module order and rate-group values | Rate-group writes on demand through the bonded DSI controllers | Same register values. In the initialization BOE takes B2 first and CSOT B3 first. A rate change sends B2 then B3 to both, as the stock timing-switch command does. |
| Ubuntu `dsi_host.c:1220–1260,1354–1391,1462–1494`, DSI video synchronization and DMA packet encoding | HS short writes in the common front porch with DMA completion checked on both controllers | Same short-packet layout. The driver uses the controller FIFO and checks the line counters before triggering. |
| Ubuntu `dpu_hw_intf.c:103–282,284–306`, timing setup and programmable fetch | Stage both interfaces together and move each enabled fetch start with the porch | Firmware already enabled fetch. The driver preserves its distance from the end of the frame. |
| Stock DFPS, master DSI host first with double buffering, followed by the HS timing-switch commands | Stage the DSI and INTF words together, verify the latch, send the new rate group when it changes | Different: stock also coordinates the SDE commit and clears the pen on exit from 60 Hz to a different rate group. The fixed 60 Hz path has no rate-group exit. |

### Pad 2 initial panel handoff

| Reference file and lines | Driver behavior |
| --- | --- |
| P81 boot panel description, `Panel_P81_42_02_0a_dualdsi_dsc_vid.xml:5,12,48` | Firmware selects HFP 117 per link, VFP 68 and 120 Hz (16.16). Both links must match the inherited register plan before the no-store handoff. [Panel XML](https://github.com/xiaomi-pad-8-pro-development/android_device_xiaomi_piano-uefi/blob/31545f9/uefi/Binaries/piano/RawFiles/Panel_P81_42_02_0a_dualdsi_dsc_vid.xml#L48) |
| Qualcomm downstream Android, `msm/dsi/dsi_display.c:5949–6008,9972–9990` | Continuous splash votes clocks, adopts the running engine and hands off the backlight. NativeGopDisplay can keep presenting through the PE framebuffer when the mode service refuses a request before modifying scanout. [Splash setup](https://github.com/MiCode/vendor_opensource_display-drivers/blob/aa06fd1757c28dce96fbe4e04d4530ec21b52aac/msm/dsi/dsi_display.c#L5949) · [Engine handoff](https://github.com/MiCode/vendor_opensource_display-drivers/blob/aa06fd1757c28dce96fbe4e04d4530ec21b52aac/msm/dsi/dsi_display.c#L9972) |
| Linux msm/DPU `dpu_hw_intf.c:326–344` and `dpu_encoder_phys_vid.c:728–752` at `83f0f89bed14` | Linux reads frame and line together and adjusts for programmable fetch near the porch. Piano samples both bonded links away from that boundary and subtracts the active-line time from the read timestamp. [INTF status](https://github.com/yzddmr6/linux-sm8750-piano/blob/83f0f89bed14/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_intf.c#L326) · [Frame count](https://github.com/yzddmr6/linux-sm8750-piano/blob/83f0f89bed14/drivers/gpu/drm/msm/disp/dpu1/dpu_encoder_phys_vid.c#L728) |
| Qualcomm downstream `dsi_display.c:5433–5483`, Linux panel `panel-novatek-nt36532.c:445–450` and DPU `dpu_encoder_phys_vid.c:316–332` | A refresh change programs the panel timing. The 60 Hz fallback doubles the vertical total on both links to 4620, retaining the 120 Hz link clock and panel command group. The existing transaction stages DSI totals, INTF timing and programmable fetch and checks the CTL latch and register readback. [Android DFPS](https://github.com/MiCode/vendor_opensource_display-drivers/blob/aa06fd1757c28dce96fbe4e04d4530ec21b52aac/msm/dsi/dsi_display.c#L5433) · [Panel modes](https://github.com/yzddmr6/linux-sm8750-piano/blob/83f0f89bed14/drivers/gpu/drm/panel/panel-novatek-nt36532.c#L445) |
| XNU `iokit/Kernel/IOService.cpp:1128–1135,5517–5588` (k27 build tree) | Re-registering the provider requests another matching pass. After a failed internal-panel start, release this instance’s resources, delay 250 ms and let IOKit allocate a fresh candidate for one whole-start retry. |

Pad 2 recorded both DSI engines live at frame 2264 or 2275 immediately before the two refused handoffs. Both one-second surveys measured within the 120 Hz band. The later 38 ms edge probe timestamped *thread observations* of two edges. Over six frames, unequal wake delays of about 1 ms can cross ±2%. A single missing count changes the estimate by about 20 Hz. The failing logs contain neither observation, so the triggering event on either boot remains unknown.

The 120 Hz boot profile samples six active-line positions over five intervals, each roughly four frames long. Each interval checks both counters and elapsed time against ±2%, with one missing count per link permitted over the whole window. Counter subtraction is modulo 2³². The driver permits three measurement windows. A store-free refusal of the inherited timing leads to the 60 Hz transaction. A correctly latched 60 Hz timing with moving, coherent links, good phase and no underrun can carry the panel through a persistent cadence discrepancy (`decision=fallback-60-timing`). A further store-free refusal, or a restored register plan with inconclusive counters, uses the firmware framebuffer with 60 Hz software presentation. A failed timing restore or hardware fault takes the delayed start retry. Fixed fallback disables idle rate changes.

The `initial mode` serial line records raw frame deltas, elapsed microseconds, raw millihertz, window count and decision. Read `machdep.piano_dpu_initial_mode` for per-boot verified, fallback, firmware, start retry and terminal failure counts. `machdep.piano_dpu_idle_state` includes the number of extra observation windows and presented-frame activity.

The stock sequence is described in the [MiCode DSI display driver](https://github.com/MiCode/vendor_opensource_display-drivers/blob/aa06fd1757c28dce96fbe4e04d4530ec21b52aac/msm/dsi/dsi_display.c#L5433)
and [SDE encoder driver](https://github.com/MiCode/vendor_opensource_display-drivers/blob/aa06fd1757c28dce96fbe4e04d4530ec21b52aac/msm/sde/sde_encoder.c#L7075).

The three panel rate groups use page select `FF 10` and unlock `FB 01` before the two module-ordered writes.

| Refresh | Horizontal front porch per link | Vertical front porch | B2 | B3 |
| --- | ---: | ---: | --- | --- |
| 60 Hz | 117 | 2378 | `91` | `40` |
| 90 Hz | 309 | 68 | `00` | `80` |
| 120 Hz | 117 | 68 | `91` | `40` |
| 144 Hz | 21 | 68 | `00` | `00` |

## y12n-qual1 boot refusal

The 2026-11-26 RAM qualification classified M3a as a code failure. The console measured 119.878 Hz on both links, with both
frame and line counters changing (lines 3633–3634). M5 then recorded `count-en 0/0 -> 0/0` and verified motion on both links
(line 3685). The M3 service advertised selectable refresh, then refused 120 → 60 Hz before staging timing (line 3692). The
combined refusal message left the CTL flush value unknown. The zero enable readback would independently have blocked any switch
that reached the counter check.

The `M3 initial 60 Hz mode refused` message (line 3693) came from `NativeGopDisplay::createDisplayAttributes` after its boot-time
`PianoDpuMode` request reached the same gate that serves later mode selections. It consequently published only the boot profile's
60 Hz timing while scanout remained at 120 Hz. Qualification stopped the M3 phase at enumeration. The transitions, delivered
cadence, and M3 interactions with M2/M4/M5 remain unmeasured on this boot.

The original M3 analysis traced timing, fetch and DSI programming from M1, and the integration analysis marked M3 counter
availability unknown. Neither traced how `countersOn` turned the enable readback into an admission check. The timed M3 model
also coupled successful enable readback to counter motion in its switch cases. M5 had already separated the two after its
previous qualification, but M3 still used the readback contract.

Ubuntu v1.4.0 pins the display kernel to `83f0f89bed14`. The Piano line numbers below refer to the y12n-qual1 code
(`061fe59c`). The available stock MiCode DSI source also updates the clock master first, then its peer. Its DFPS path
enables timing double buffering and performs the async timing update without an INTF COUNT_EN readiness check in that
DSI step. The matching stock SDE INTF and CTL source was unavailable for this comparison. [MiCode DSI display driver](https://github.com/MiCode/vendor_opensource_display-drivers/blob/aa06fd1757c28dce96fbe4e04d4530ec21b52aac/msm/dsi/dsi_display.c#L5102)

| Ubuntu v1.4.0 path | Piano y12n-qual1 path | Comparison |
| --- | --- | --- |
| `dpu_encoder_phys_vid.c:463–478,316–332` programs the video INTF and fetch. `dpu_hw_intf.c:243–259` writes `INTF_FRAME_LINE_COUNT_EN = 3` during timing setup. | `DpuSlices.h:260–269` requests the enable bits when needed on the inherited scanout. `DpuModeSwitch.h:302–305` also requires the bits to read back. | **Same** enable request. **Different** readback requirement. M3 can drop that requirement once motion is measured on both inherited links. |
| `dpu_hw_intf.c:326–356` reads live frame and line counts, with engine status guarding the paired status read. | `DpuSlices.h:107–119,176–184` reads the live counts. `DpuPanel.h:54–77` checks for advancing frames and lines, but `DpuModeSwitch.h:302–305` skips that check. | **Same** live observations. **Missing** motion check in M3. Share M5's two-link check before depending on the counters for timing. |
| `dpu_hw_ctl.c:88–93` reads `CTL_FLUSH`. `dpu_encoder_phys_vid.c:532–550` waits for the register to clear and reports its value on timeout. | `DpuModeSwitch.h:302–305` refuses a nonzero value before staging, under the flip lock. `DpuSlices.cpp:594–596` prints one reason for both checks. | **Same** zero test. **Different** wait policy. The preflight refusal avoids staging a second transaction over a pending commit. **Missing** the raw flush mask in the refusal. |

## y12o-qual1 underrun and login failure

The 2026-11-26 RAM run reached ssh and captured the NativeGopDisplay start and multiple WindowServer launches. The login
gate timed out. Console lines 3697, 3812–3813 and 3819 show the BOE module, Night Shift replay, both links verified at
60.043 Hz after 120 → 60, and four timing elements published with 60 Hz active. At 4648 the 60 → 144 request and its
restore both reported `an INTF underran`. AMFI logged core-dump denials from successive WindowServer PIDs starting on the
next line. The denials establish repeated process failure. The specific WindowServer exception and its recovery policy
remain unknown.

The IOAV timing inventory is a contract. In y12o, the kernel equated every calculable timing with a supported selection.
IOAV carries the full uncompressed raster, a 16.16 rate and a nominal raster clock. The refresh dictionary and slot 423
describe the active interval. The saved display identity and four timing IDs allow WindowServer to request 144 Hz during
startup even when the boot request has already made 60 Hz active. The 27.3 shared-cache symbols show
`CA::WindowServer::IOMFBDisplay` and `AppleDisplay::update_display_limits` in QuartzCore and imports of
`IOMobileFramebufferGetSupportedDigitalOutModes`, `GetDigitalOutMode` and `SetDigitalOutMode`. The NativeGopDisplay
virtual method returns the worker's IOReturn to IOMFB. Bounded verification on the worker's flip lock completes before
NativeGopDisplay changes the active ID, refresh property or VBL pacing. An error therefore leaves 60 Hz in software even
if the hardware recovery cannot be verified. The trace has no user-space stack to prove what handling follows that return.

### Transport and fetch budget

Ubuntu v1.4.0 pins the comparison to Linux `83f0f89bed14`. Its panel sets full-width HFP 42/234/618/234 for
144/120/90/60 Hz. At 144, the 3306 × 2310 uncompressed raster gives the DRM clock of 1,099,707 kHz (integer truncation).
The per-link compressed active interval is ceil(1600 × 8 / 30) = 427 clocks. Each link adds 16 sync, 16 back and
21 front. Thus 480 × 2310 × 144 = 159,667,200 Hz. The 120/90 modes use htotal 576/768 with the same vtotal.
60 uses 576 × 4620. All four give the same nominal compressed clock. Four D-PHY lanes and RGB101010 yield
159.6672 MHz × 30 / 4 = 1,197.504 Mbit/s per lane and 149.688 MHz byte clock. The stock group is 1,197.5 Mbit/s,
149.6875 MHz byte clock and 159.666666 MHz pixel clock. The sub-5-ppm rounding difference is immaterial here.
144 Hz therefore needs neither a different DSI PHY PLL nor a different slice setup. It needs timely delivery of each line.

The P81 10-bpc, 8-bpp DSC 1.1 profile has two 800 × 24 slices per link, 800 compressed payload bytes per slice-line
and 89 slice rows. Ubuntu computes packetization and the panel-specific PPS at modeset. Native inherits DSC and the
DSI stream configuration. Its 144 plan keeps the active width and the payload per line, while cutting line time
from 3.608 to 3.006 µs. The Android display capture lists 144 in the same group as 120, 90 and 60. The stock
timing-group documentation gives equal bit clocks and HS rate-group commands. The captured Android ODM `*_mi.xml`
files contain display calibration, so the exact 144 porches above are from the pinned Linux table. Stock clock and
command evidence comes from SunUEFI's `oem-refresh.md`, the P81 boot panel descriptions and the MiCode DFPS path.
SunUEFI's stock note labels the variants oppositely to the P81 panel XML and pinned Linux driver. The latter two
agree on BOE B2 first and CSOT B3 first, which is also the qual1 boot log's order. [SunUEFI OEM refresh trace](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402/docs/devel/hardware/oem-refresh.md)

The 144 fetch word is `(2310 − 67) × 480 + 1 = 0x00106da1` on each INTF. Leaving the 60 Hz word
`0x00280441` in place would put the start beyond the 144 frame. M3 actually stages the correct target word
and reads both back. In microseconds the 67-line advance shrinks from 241.70 to 201.42 and vsync + VBP from
382.40 to 318.66. Linux disables programmable fetch when those 106 lines already exceed the catalog's 24-line
worst case. SSPP bandwidth prefill is a separate 35-line budget in Linux. It fits within the 106 start-of-frame lines
at either rate, so it does not increase the Linux bandwidth formula here. It says nothing about VIG service during
active scanout, when each linear half must deliver 6,400 bytes per line every 3.006 µs at 144.

| Native linear BGRA, unity scale | 60 Hz | 90 Hz | 120 Hz | 144 Hz |
| --- | ---: | ---: | ---: | ---: |
| Active bytes per second, kB/s | 1,640,448 | 2,460,672 | 3,280,896 | 3,937,075 |
| One line's active-time throughput, both pipes, kB/s (`3200 × 4 × vtotal × Hz`) | 3,548,160 | 2,661,120 | 3,548,160 | 4,257,792 |
| Linux AB formula with 120% factor, total kB/s | 4,257,792 | 3,193,344 | 4,257,792 | 5,109,350 |
| Plane clock proxy, one 1600-wide half with 105% factor, MHz | 465.696 | 349.272 | 465.696 | 558.835 |
| Linux CRTC clock formula, full width before OPP cap, MHz | 931.392 | 698.544 | 931.392 | 1117.670 |

Linux splits AB across the ICC paths it acquires and passes the catalog's 800,000 kB/s minimum DRAM IB to each
path. IB is a separate peak argument with different aggregation from the splash OPP. Linux raises AB/IB before it
raises the MDP clock and caps the full-width clock calculation at the 575 MHz SM8750 OPP. The half-width figure shows
the 20% rate increase at each pipe and the 575 MHz OPP that would cover that estimate. It is a sizing proxy and does
not measure this firmware's VIG, DSC or clock-cycle requirements.

Piano's `kSplashAvgKBps` and `kSplashPeakKBps` are documentation constants for the Linux simplefb vote
(3,280,896/4,257,792 kB/s). PianoDpu issues no display interconnect vote and only votes the GCC register AHB
branch. The qual1 MDP RCG logged source 1 and divide-by-3, which gives no MHz without the PLL0 rate. The
PianoA830 idle DDR floor was level 5 (6,671 MB/s table entry, sized for 120 Hz). It provides shared DDR headroom,
with no per-display AB/IB, VBIF latency guarantee or MDP clock vote. The nominal splash AB is already 656,179
kB/s below the steady 144 payload before overhead, if the inherited display allocation was equivalent to that
reference. Qual1 contains no live display ICC, MDP PLL rate, VBIF pressure or per-link underrun timestamp. The exact
bottleneck remains unknown. Unchanged fetch/QoS resources and a shorter line deadline are the primary feed-side
suspects. A transition edge or panel/DSI sequencing issue remains possible.

### Line comparison at the y12o base (0ea7e24d)

The Sheng reference has counter and CTL observations in `DisplayTimingProbe.cpp:15–26` and a read-only survey contract
in `ShengDpuObservation.h:34–42` at `00ba909`. It supplies the same hardware observations for the admission check.
The P81 clock, DSC and mode-commit references come from MSM and stock P81. [Pinned Ubuntu kernel](https://github.com/yzddmr6/linux-sm8750-piano/tree/83f0f89bed14a0cb7d582a26e72bced0387870f4)

| Ubuntu file and lines, with stock where available | Piano file and lines | Comparison |
| --- | --- | --- |
| `panel-novatek-nt36532.c:420–450`, full raster and four porches. `dsi_host.c:608–655,658–687`, round compressed width per link and derive PCLK and byte rate. | `DpuHw.h:163–179`, `DpuModes.h:119–139`, `NativeGopDisplay.cpp:3052–3073`. | **Same** raster and compressed transport math. **Different** clock ownership. Native retains the running PHY and checks the timing family. Stock's equal clock groups support that choice. |
| `panel-novatek-nt36532.c:461–470,656–671,821–836`; `dsi_host.c:961–996,1042–1105`; `dpu_encoder.c:2067–2085,2149–2150`. | `DpuModes.h:119–139`; `DpuSlices.h:54–84` store allowlist. | **Same** slice geometry as the boot description. **Missing** live DSC/PPS and packetization verification. The retained VFP-only path uses the inherited payload format, H timing and rate group. |
| `dpu_encoder_phys_vid.c:176–212,225–250`; `dpu_hw_intf.c:284–306`. | `DpuModes.h:104–112,138`; `DpuModeSwitch.h:216–226,238–249`. | **Same** start formula. **Different** enable policy. Linux needs zero VFP fetch lines. The VFP-only change preserves the inherited 67-line advance. |
| `dpu_plane.c:116–184,1574–1583`; `dpu_core_perf.c:40–107,129–136,215–242,337–397`; `catalog/dpu_12_0_sm8750.h:439–465`; `sm8750.dtsi:4079–4081,4112–4142`. | `DpuHw.h:178–179`; `DpuAhbVote.h:15–22`; `DpuSlices.cpp:611–642`; `PianoA830.cpp:707–734`. | **Missing** per-mode MDP/ICC/MMCX vote. Keep the inherited 120-line-rate and measured 60 profile. Retain the firmware resources that delivered the same burst rate on qual1. Higher rates need measured clock and bandwidth ownership first. |
| `dpu_plane.c:196–310,354–409,1484–1533` drives SSPP FIFO fill, QoS LUT and VBIF outstanding limits. | `PianoDpu.cpp` survey; `DpuSlices.h:54–84`; qual1 console 258–265, VIG0/1 `fetch 0x87`, `qos 1`. | **Missing** a per-mode SSPP/VBIF program or deadline measurement. Preserve inherited VIG/flush configuration for the unchanged per-line rate. |
| `dsi_manager.c:208–335,358–411`; `dsi_host.c:387–417,2453–2455,2570`; `dpu_encoder_phys_vid.c:316–332,463–500`; `dpu_hw_ctl.c:144–180,339–344`. | `DpuModeSwitch.h:193–235,337–380`. | **Different** transaction. Linux programs on a full modeset, coordinates enable/flush, and stops the shared path before teardown. The retained M3 boot transaction uses SunUEFI's VFP shadow sequence. Simultaneity of both DSI and CTL latches during HFP changes is **unknown**. |
| `panel-novatek-nt36532.c:617–671`; stock clock-master-first DFPS and HS timing-video-switch with 60 Hz exit pen handling. | `DpuModeSwitch.h:89–190,337–343,363–377`. | **Same** group values and module order. **Different** timing of panel writes relative to SDE commit. The VFP-only path needs no rate-group DMA. |
| `dpu_encoder_phys_vid.c:532–550` reports CTL timeout; normal Linux enable/disable reinitializes timing and panel state. | `DpuModeSwitch.h:346–380`; `DpuSlices.cpp:251–259,623–632`. | **Different** live inverse transaction. **Missing** a fresh underrun observation boundary after restoring and reading back the old mode. |

### Why both verifications failed

The string at 4648 can come only from the final underrun predicate in `verifyRate`. The forward step therefore
got past timing readback, both HS DMA completions and the cadence and phase checks. The first sticky bit can have
been raised at any point from the pre-switch clear through the 144 verification. Neither DMA done nor register readback
proves that the first live frame latched atomically or that the panel accepted the new group on the expected frame.
The timed model idealized the DSI/CTL latch and checked matching totals and a fetch position inside blanking. It modeled
no bandwidth, clock margin, FIFO service deadline or mismatch between the panel's and controller's frame boundaries.
Its original one-shot underrun injection ended by the time recovery began.

The inverse operation cleared raw and IRQ-sticky underruns while 144 could still be scanning, waited for a safe
programming window, staged DSI0 then DSI1, INTF fetch/timing and the bonded CTL flush, and then sent the old group
into its front porch. A bad frame from the remaining 144 interval or from the timing/group handover could set the
bit again before the restored 60 interval. The restore's exact error shows the old timing, command-register readback,
cadence and phase passed. Persistent half-switched register state is therefore unnecessary to explain the log. Panel
acceptance and clean steady 60 scanout after the handover are both unknown from this capture. Record the transition
status up to old-mode restoration, then clear it and verify the restored rate and timing over complete frames. A
persisting underrun still fails recovery.

## Driver and boot arguments

`piano-dpu-modes=1` establishes the verified 60 Hz mode before NativeGopDisplay offers it as the single
`TimingElements` entry (ID 1000, color ID 100). `piano-dpu-modes=120` requests the same fixed contract at 120 Hz.
It verifies the inherited 120 Hz or the VFP-only return from 60 before publication.
`piano-dpu-modes=144` selects the experimental fixed 144 Hz profile. The mode caller waits for the MM0 vote before staging
timing. After a clean rollback it reports the restored 60 or 120 Hz to NativeGopDisplay for the single timing. A refusal
before staging or a failed rollback leaves timing registration unavailable on this profile. The switch is off by default.
See [the M3 bandwidth analysis](dpu-m3-bandwidth.md) and [the earlier high-refresh analysis](dpu-m3-144.md).
A stale higher timing ID returns `kIOReturnUnsupported` to IOMFB before a mode service call, property update or VBL change.
A request for the published timing remains idempotent. The 60 Hz VFP-only commit changes DSI TOTAL, the INTF
period and the enabled fetch starts. It retains the known 120 Hz line and link clocks and the inherited resources.
Omit `piano-dpu-refresh` on the M3 boot. With `=1`, a refusal before staging keeps the boot profile fallback.
With `=120` or `=144`, timing registration requires a verified mode. A verified rollback returns `kIOReturnAborted` to
startup with the verified 60 or 120 Hz rate for the single fixed timing. An unverified rollback returns
`kIOReturnOffline` and prevents timing registration.

| Refresh | Expected INTF clock | Frame interval | INTF programmable fetch start with the inherited 67-line lead |
| --- | ---: | ---: | --- |
| 60 Hz | 159,667,200 Hz | 16.667 ms | `0x00280441` |
| 90 Hz | 159,667,200 Hz | 11.111 ms | `0x001a4901` |
| 120 Hz | 159,667,200 Hz | 8.333 ms | `0x0013b6c1` |
| 144 Hz | 159,667,200 Hz | 6.944 ms | `0x00106da1` |

### Runtime 60, 90, 120 and 144 Hz

After a verified `piano-dpu-modes=120` startup the built-in panel offers four timings of color 100: 1000 (120 Hz, preferred), 1001
(60 Hz), 1002 (144 Hz) and 1003 (90 Hz). macOS lists them at every desktop size. A choice changes the panel itself. An old
`piano-dpu-dyn-refresh=0` on the boot line is ignored for the built-in panel; installed systems between 2026-12-29 and this change had it.

**What changes with the rate.** One link clock (1,197,500,000 bit/s per lane, `qcom,mdss-dsi-panel-clockrate` of every stock timing) and one
pixel clock (159,667,200 Hz per link) serve all four, for the CSOT (`P81_42_02_0a`) and the BOE (`P81_35_02_0b`) panel alike: their stock
timings and commands are identical. No PHY, PLL0 of the DSI, lane or DSC setting changes. Per link:

| Rate | HFP | VFP | Rate group on both links (page 0x10, HS): B2 / B3 |
| --- | ---: | ---: | --- |
| 60 Hz | 117 | 2378 | 91 / 40 |
| 90 Hz | 309 | 68 | 00 / 80 |
| 120 Hz | 117 | 68 | 91 / 40 |
| 144 Hz | 21 | 68 | 00 / 00 |

Leaving 60 Hz for 90 or 144 Hz sends the stock pen clear (`B2 80`, LP) one frame earlier. Source: the stock device tree of this tablet and
Xiaomi's `sde_encoder.c` / `dsi_ctrl_reg.h` (order and offsets, facts only).

**Order.** For 144 Hz: MM0 bandwidth vote, DDR vote, MMCX read at NOM_L1, MDP clock 532 → 575 MHz; a vote that fails refuses the switch before any
store. Then both hosts' double buffer on (`+0x1e8`), TOTAL and porches, their flush (`+0x1e4`), the INTF shadow words with `INTF_CONFIG2` bits
24 and 28 and `INTF_PROG_DR_START`, the CTL flush, the rate group, and the latch at the next frame. 2 ms later the hosts' flush and double buffer are
cleared. The new rate is counted on both links, with no underrun in a complete frame, before macOS gets its answer. Votes and clock go down
only after the slower timing is verified.

**Why it failed before (2026-12-28, 120 → 144 Hz).** The double buffer was driven 4 bytes off: `+0x1ec` is the TPG FIFO reset, `+0x1e8` the mode and
`+0x1e4` the flush [Xiaomi `dsi_ctrl_reg.h`; the reference]. The hosts then took a new line length at once and the engines at their next frame. 60 Hz
changes no line length, so it never showed there. That this caused the measured underrun (`0x14000000`) is inferred. An underrun inside the switching
frame alone is now logged (`underrun status ... in the switch itself`) and does not end the switch.

**When the rate command counts as sent.** Both hosts say so (`INTR_CTRL` bit 0, `STATUS0` not busy, no new error) within 50 ms. It is triggered
inside the front porch with interrupts off, and the host itself ends the transfer there. Until v1.3.11 our thread also had to see the bit
before the porch was over, 220 us at most at 120 Hz. A thread that was away for that long, as in the busy first seconds after a start, then refused the change,
the way back and the check at the wake: a black screen (W-627, GitHub #62). Xiaomi's `dsi_ctrl_dma_cmd_wait_for_done()` waits up to 1200 ms for the
same bit, does not look at the line, and after a timeout writes a log line and goes on. When the command of a way back reports an error, the old
timing is still checked as always; if that passes, the old rate is back with the picture on and the log names the command.

**A refused rate.** Store-free refusals and verified rollbacks keep the old rate and its published identity, and the selector answers success:
QuartzCore's `IOMFBDisplay::update_framebuffer_locked` calls `abort()` on any error of a built-in display ([binary] 26B131; the 2026-12-28 reports of
WindowServer end there), and WindowServer then starts over with the panel's highest rate. `PianoRefreshRefused` (Hz, 0: none) and `PianoRefreshHz` on
NativeGopDisplay say what happened, `piano-panel-rate` puts macOS back to the rate the panel runs, Piano Monitor tells the user. An unverified
scanout still answers `kIOReturnOffline`.

**A size a rate cannot carry.** A desktop larger than the panel is shrunk by the pipes, which then take more rows a line: the core clock has
to rise with it. The core runs at 575 MHz at 144 Hz and at 532 MHz at the other rates, so each rate has a tallest desktop (`DpuFlip.h`
`scaleRows`): 2307 rows at 144 Hz, 2562 at 120 and 60 Hz, 3416 at 90 Hz. Of the sizes offered only 3600×2403 ("More Space", 1800×1202
points) is above one of them: it needs 598 MHz at 144 Hz. Refused (`res=scale`), each picture is composed by the CPU, about 25 a second (tablet 1,
2027-01-01).

PianoDpu publishes the numbers as `piano-dpu-scale-rows-<Hz>` while its scaler is on; nobody else has a list of sizes. `piano-panel-rate`
compares them with the desktop's rows and sets the highest rate up to the one chosen that carries it, here 120 Hz. This is saved by macOS
at that size, so System Settings shows it and the next start has it. The rate chosen stays in `PreferredRefreshRate` and is set again with a size that
carries it. Piano Monitor says why the panel runs less. The pen's 120 Hz ([stylus.md](stylus.md)) goes on top of it: a change of the running system
only. External displays have no part in this. Not offering 144 Hz at that size was the other way: macOS itself multiplies sizes and
timings, so the driver cannot leave one pair out, and the user would be left at 120 Hz after going back to a smaller size.

**Asleep.** A choice made with the panel off is kept and applied at the wake before the backlight. The wake itself comes back at the rate the
panel had. At each display-on WindowServer first asks for the mode in force: `IOMobileFramebufferGetDigitalOutMode` is `get_block`
(selector 0x4f, slot 333) with type 0x41 and 44 bytes, of which it reads the colour id at +4 and the timing id at +8 [binary, 26C91].
NativeGopDisplay answers with the mode chosen last, an external display with its own. Until 2026-12-31 the answer was
`kIOReturnUnsupported`; WindowServer then set the preferred timing (120 Hz) and went on showing the user's choice.

**The two halves in step.** The check after a change compares the halves' periods over two position readings. What the readings can make of it
is the longer time one of them took (six registers, interrupts off) and two lines; anything above that is a real disagreement. The log of a
refusal has both numbers (`halves A of B ns apart`).

50, 48 and 30 Hz stay internal to idle and dark scanout.

Tablet, 2026-12-31 (build aaba6da0): the four rates change, 12 changes verified. Still needed: the chosen rate after display off and on and
after a restart, Night Shift, full-screen video.

#### External-presentation hardware pair

Selector 0x17 runs synchronously on the family's work-loop gate. A request waiting for panel power releases that
gate while retaining mode ownership, so power and swap completions can advance. A second selector waits for the
owner and uses the rate it actually published. The copy worker parks before the DPU transaction, preserving
pending swaps without requiring a gated completion. PianoDpu waits for current power and color work and drains
the shared flip lock. An outstanding CTL flush or a missed pre-store timing window is settled within the bounded
transaction. A request never queues hardware work for after its reply. An unresolved power or hardware stall
exhausts its guard and disconnects the pair.

Runtime staging, latch and each bonded edge wait retain the one-frame-plus-2-ms polling budget. The verifier
observes a complete target period and checks both links' timing, phase and underruns. Timing stores invalidate the
WC-clean epochs. With Night Shift enabled, the transaction replays the last verified PCC programs under the
flip lock and checks the final CTL state and bonded timing. A replay failure with verified PCC restoration still
requires a verified inverse timing transaction before it can report rollback. Unverified PCC or a pending
combined flush quarantines presentation.

The successful commit replaces two preinstalled IORegistry keys under the property lock and updates the active
rate and timer under the family gate. An armed timer restarts one new period after a rate change. An idle timer
resumes at the selected rate when work arrives. Slot 423 reports equal minimum and maximum and zero step
while timing is verified.

| Selector return | Meaning |
| --- | --- |
| `kIOReturnSuccess` | The requested timing is verified and published. A verified same-mode request preserves the timer epoch. |
| `kIOReturnBadArgument` / `kIOReturnUnsupported` | Invalid color or timing ID. |
| `kIOReturnAborted` | A failed transaction verified the previously published timing and PCC after recovery. The driver preserves their metadata and disconnects through the family's hot-plug path. |
| `kIOReturnOffline` | The selector is closing, already disconnected, or the request could not establish a verified result. An unverified transaction disables DPU flips and the watchdog, preserves scanout pins, stops GOP copies and swap completion, cancels the software VBL and withdraws the active timing claim. |

QuartzCore 27.3's external error path can clear its mode map. The hot-plug notification reports the terminal
disconnect, and the selector still returns the actual failure. The pair stays disconnected for the session.
Live WindowServer notification handling and CoreVideo delivery remain image qualification gates.

The runtime log records flip exclusion and two bonded frame-counter edges in Mach-derived microseconds. For transition
qualification, capture both INTF frame counters, line phase and raw/sticky underruns on the same clock before, through
and after selector 0x17. Sample the two physical INTFs every 100 µs for a bounded capture window independent of pending
flips. Store each observed counter advance and its time in a preallocated ring. Record the maximum actual sampling gap
and count a frame delta greater than one or ring overflow as missing coverage. Correlate the physical record separately
with the software timer, swap completions and CA/CoreVideo callbacks. Optical continuity also remains a hardware check.

The IOAV timing elements describe the uncompressed framebuffer raster. The fixed clock above is for the compressed, per-link
timing hardware. The DSI shadow is +0x1e8 (DB mode) and +0x1e4 (flush); +0x1ec is the TPG FIFO reset.
M1 read all three words at idle. Qual1 verified the VFP-only latch. The hardware timing of the ordered HS FIFO packets and
panel acceptance during rate-group changes remain open. [Qualcomm command path](https://android.googlesource.com/kernel/msm-extra/display-drivers/+/e7ab2aa8bd2f6f27b311ccada3722d20dee4bcef/msm/dsi/dsi_ctrl_hw_cmn.c)

## Interaction with M2/M4/M5

- **M2 verified-WC clean skip.** After any transaction that stages timing, the caller clears the clean verification for every
  retained flip slot while it still holds the flip lock. This includes attempts that roll back. The next eligible use of each
  backing runs the whole-backing clean and WC recheck again. A same-rate request or a refusal before timing stores keeps the
  existing verification.
- **M4 Night Shift.** With `native-gop-display-night-shift=1`, the caller replays the retained location-9 matrix and brightness
  correction on DSPP0 and DSPP1 after the new timing latch, or after a verified rollback. It holds the same lock through the
  PCC latch. M5 wake still replays Night Shift before the synchronous panel call returns to NativeGopDisplay.
- **M5 panel sleep and fetch.** The slices worker has exclusive ownership during panel power transitions. A request while the panel
  is asleep, scanout is stopped, or panel recovery is unsafe returns `kIOReturnNotReady` before timing or DSI stores. At an
  awake switch both enabled fetch starts move with the new timing and keep their lead from frame end. Panel sleep saves the
  current mode's starts and wake restores them before restarting scanout.

## RAM-boot read list

1. With M3 armed from boot, verify 120 → 60 on both links, one 3200 × 2136 timing at ID 1000, matching
   `IOMFBDisplayRefresh` and stable login. Compare the snapshot's 60 Hz totals, both fetch starts and underrun status.
2. Restart the GUI session and enumerate again. A saved higher rate must resolve to the offered 60 Hz timing. Check
   flip cadence, Night Shift, panel sleep/wake and touch on the fixed mode. Confirm that wake restores both 60 Hz fetch starts.
3. On a control boot with the M3 argument absent, check the existing single timing and zero M3 stores.
4. For `piano-dpu-modes=144`, capture the completion status and encoded X/Y of the MM0 command before the mode latch.
   Compare to a fixed-120 control with the same workload. Verify applied MM0/LLCC/DDR and MDP core/MMCX, then check
   per-INTF underruns through the transition, sustained idle and motion, and panel wake. Confirm a single fixed timing
   and matching delivered cadence after verification. If the transition fails, identify the failing interval and the
   rate that passed rollback verification.

The following Swift probe enumerates modes and can exercise a sequence through CoreGraphics. Run it in the logged-in GUI session.
It selects the built-in panel when present, with an identity match for the external presentation. It keeps the active logical
resolution when switching.

```swift
import CoreGraphics
import Foundation

var displays = [CGDirectDisplayID](repeating: 0, count: 16)
var count: UInt32 = 0
precondition(CGGetOnlineDisplayList(UInt32(displays.count), &displays, &count) == .success)
let online = displays.prefix(Int(count))
guard let panel = online.first(where: { CGDisplayIsBuiltin($0) != 0 }) ?? online.first(where: {
    CGDisplayVendorNumber($0) == 0x61a9 && CGDisplayModelNumber($0) == 0x8750
}), let initial = CGDisplayCopyDisplayMode(panel),
   let modes = CGDisplayCopyAllDisplayModes(panel, nil) as? [CGDisplayMode] else {
    fatalError("Piano panel or modes unavailable")
}
func hz(_ mode: CGDisplayMode) -> Int { Int(mode.refreshRate.rounded()) }

for mode in modes {
    print("\(mode.width)x\(mode.height) pixels=\(mode.pixelWidth)x\(mode.pixelHeight) \(mode.refreshRate) Hz")
}
print("active \(initial.refreshRate) Hz")
for rate in CommandLine.arguments.dropFirst() {
    guard let wanted = Int(rate), let mode = modes.first(where: {
        $0.width == initial.width && $0.height == initial.height &&
        $0.pixelWidth == initial.pixelWidth && $0.pixelHeight == initial.pixelHeight && hz($0) == wanted
    }) else { fatalError("mode unavailable: \(rate)") }
    let before = CGDisplayCopyDisplayMode(panel).map(hz)
    let result = CGDisplaySetDisplayMode(panel, mode, nil)
    Thread.sleep(forTimeInterval: 0.75)
    let after = CGDisplayCopyDisplayMode(panel).map(hz)
    print("\(before ?? 0) -> \(wanted) Hz: result \(result.rawValue), active \(after ?? 0) Hz")
    precondition(result == .success && after == wanted)
}
```

## Fix-image gate

Path: QuartzCore WindowServer selects an IOAV color/timing pair through IOMFB. NativeGopDisplay enumerates the timings
and validates the IDs. The synchronous PianoDpu startup call establishes 60 Hz under the flip lock.
The call checks the bonded CTL0/INTF1+2/DSI0+1 path carrying VIG0/1 through LM0/1 and DSC0/1 to the P81 panel.
Ubuntu uses full MSM modesets. SunUEFI has the live same-group VFP path and MiCode shows the separate SDE/DSI DFPS path.
NativeGopDisplay publishes the timing, slot 423, refresh dictionary and VBL period from the verified result.

Checks: **ours-OK** on qual1 for boot counter motion, the 120 → 60 commit, timing and cadence readback and Night Shift.
**ours-missing** for qualification at enumeration, per-mode MDP/ICC/VBIF sizing and the recovery underrun observation
boundary. **Unknown** are the precise failing interface and resource, the clock/urgency state at 144, a live clean 60 Hz
restore, power-state interactions after the fix, and the exact WindowServer failure after IOMFB returned the error.

Root cause: Unqualified 144 Hz was exposed as settable. The native VIG/DSC feed needs 20% higher per-line throughput
with unchanged resource programming. The live HFP and rate-group transition also lacks stock's coupled commit sequence.
The sticky underrun status leaves the failing frame unresolved. The restore used an observation window that included
the failed mode, so its error could also have come from 144 Hz frames.

ONE change: Make M3 a qualified fixed-mode contract. Publish 60 Hz only after verifying it or publish the confirmed
inherited 120 Hz as a single fallback after a verified rollback. Refuse unqualified requests before writes. Keep the
validated line rate, DSC configuration and inherited 120 Hz resources for 60 Hz. After a failed boot timing commit,
verify the previous timing and count underruns from a fresh baseline on restored scanout. Surface a persistent
failure as offline. Exercise the qual1 sequence and verify both the refusal and the recovery window in the timed model.
