# Native DPU display path: survey (B1a), zero-copy flips (B1b), refresh (B1c), Night Light (B1d), panel off/on (B1e)

Status, 2026-11-12: **B1a passed on the tablet** with `piano-dpu-ahb-vote=1` (dpu-ahb1, `logs/usb-console/20261112-083454`): VIG0+VIG1
1600x2136 from the splash (stride 12800, 'BGRA' with SRCC3_EN, source split: VIG1's source and output at x 1600, both pipes at stage
5 of LM0 and LM1, blend op 0x400, constant alpha 0xffff0000), ctl0 video mode on INTF1+INTF2, DSC 03, 119.878 Hz, DMA0..5 and VIG2/3
idle, the SMMU route 0x800 -> bank 2 (stage 1, AArch64), translation off. B1b's serving profile (`piano-dpu=2 piano-dpu-flip=4`) reflushes the boot framebuffer once, takes over the SMMU bank, and serves flips (§4.2, §8). **B1c, B1d, B1e built and host-tested**
(`piano-dpu-refresh`, `piano-dpu-pcc`, `piano-dpu-panel`, each opt-in on top of `piano-dpu` >= 1; `DpuSlices.cpp`, NativeGopDisplay's
callouts behind the same arguments; §4.3-4.5, §8.1-8.3); not run on the tablet. Template: `README.md`. Supersedes `display.md`
§2/§4/§8 for the DPU (that page's GOP half is `native-gop-display.md`). Backlog item B1 (`../BACKLOG-hardware.md`).

## 1. Purpose and gate

NativeGopDisplay copies every WindowServer frame into the boot framebuffer with the CPU: ~39 ms per copy (34 ms reading the surface
uncached), up to seven copies per swap (the swap and refresh ticks 1, 2, 4, 8, 16, 30), so a blinking cursor costs about half a CPU
core, and the panel runs at ABL's 120 Hz whether anything moves or not. The DPU can scan an IOSurface directly (a *flip*: one source
address per pipe, latched at the next frame), switch the panel to 60 Hz while idle, tint the picture (Night Light) in its colour
block for free, and stop scanning on display sleep. Gate: battery life (owner priority) and daily use; prerequisite of B8 (DP).

## 2. Hardware facts

Sources: the piano boot DT (`out/inputs/piano-boot.dtb`, "DT"); the Ubuntu piano kernel's msm DPU/DSI driver and SM8750 catalog
(`unixnu-research/ubuntu-ref/kernel`, piano/dev 7f8d6bed, GPL: facts only, "msm"); the piano panel driver ("panel"); the stock panel
XML in the UEFI trees ("XML"); Project-SunUEFI's piano notes ("SunUEFI"); other UniXNU ports ("sheng" = SM8550 under the same
hypervisor family, "K90" = an SM8750 phone). Every offset is in `package/PianoDpu/DpuHw.h`.

| Item | Value | Source | State |
|---|---|---|---|
| MDSS | `ae00000` (0x1000), SPI 83 level, its own interrupt controller: DPU hwirq 0, DSI0 4, DSI1 5, DP 12; HW_INTR_STATUS +0x10; GDSC + clocks MDSS_AHB/MDP/vsync (19.2 MHz) | DT | verified |
| DPU 12.0 | `ae01000` (0x93000); VBIF `aeb0000`, REGDMA (LUT DMA) `af80000`; MDP clock ≤ 575 MHz | DT, msm catalog | verified |
| Pipes | VIG0..3 `+0x4000/6000/8000/a000` (QSEED3, CSC), DMA0..5 `+0x24000..2e000` (DMA4/5 cursor); SRC_SIZE +0, SRC_XY +8, OUT_SIZE +0xc, **SRC0..3_ADDR +0x14..0x20 (32 bits)**, YSTRIDE0/1 +0x24/28, SRC_FORMAT +0x30, UNPACK +0x34, MULTIRECT +0x170 (rect 1 regs +0x160..17c) | msm | verified |
| CTL | CTL0..5 `+0x15000` step 0x1000; DPU 12 has no CTL_LAYER: PIPE_ACTIVE +0x12c / LAYER_ACTIVE +0x130 / INTF_ACTIVE +0xf4 / DSC_ACTIVE +0xe8; FLUSH +0x18 (VIG0 b0, VIG1 b1, VIG2 b2, VIG3 b18, DMA0..5 b11,12,24,25,13,14; DSPP b29, INTF b31); video mode needs no START | msm | verified |
| LM | LM0..7 `+0x44000` step 0x1000, pairs; 11 blend stages at +0x40+0x30·s (FG_SRC_SEL +4: type/rect/id per byte, two pipes per stage); max mixer width 2560, so 3200 needs two LMs | msm | verified |
| DSPP | DSPP0..3 `+0x54000` step 0x2000 (LM n → DSPP n); **PCC v6 +0x1700**: enable +0, 3×3 S3.15 (0x8000 = 1.0) at +0x10..0x30; GC v2 +0x17c0 (its LUT only through REGDMA's indexed port); flush CTL_DSPP_n_FLUSH +0x13c+4n bit 4 (PCC) / 5 (GC) + CTL_FLUSH b29 | msm | verified |
| DSC | cores `+0x80000..83000`, two encoders each; piano: 10 bpc → 8 bpp, slice 800×24, 2 slices/link, DSC 1.1, block prediction | msm, panel, XML | verified |
| INTF | INTF1 = DSI0 `+0x35000`, INTF2 = DSI1 `+0x36000` (INTF0/3 DP); timing in INTF clocks (HSYNC_CTL, VSYNC_PERIOD_F0 = vtotal·htotal); FRAME_COUNT +0xac, LINE_COUNT +0xb0 (enable +0xa8); vsync = TOP INTR bit 27 (INTF1) / 29 (INTF2) at `+0x10/0x14/0x18` | msm | verified |
| DSI | `ae94000` master + `ae96000`, bonded, sync, 4 lanes each, **video mode**, PHYs `ae95000/ae97000` (3 nm); timing shadow DB_MODE/TIMING_FLUSH near +0x1e4..0x1ec | DT, SunUEFI | verified; shadow offsets needs-boot |
| Panel | NT36532, 3200×2136, per link HFP 117 / HSYNC 16 / HBP 16, VFP 68 / VSYNC 2 / VBP 104 (120 Hz); link fixed 1197.5 Mbit/s/lane; ID gpio100 low = p81 42-02-0a, high = 35-02-0b | XML, panel | verified |
| Modes | refresh by **HFP**: 144 Hz 42, 120 Hz 234, 90 Hz 618 (full panel); **60 Hz = the 120 Hz timing with VFP + 2310 (vtotal 4620)**; panel rate group B2/B3 = 0x91/0x40 (120 and 60), 0x00/0x00 (144), 0x00/0x80 (90); 42-02-0a writes B3 then B2, 35-02-0b B2 then B3 | panel, XML, SunUEFI oem-refresh | verified |
| Stock switching | `dfps_immediate_porch_mode_vfp`: 120↔60 (and 50/48/30) by VFP only, seamless; SunUEFI's Linux port does the same (DSI timing double buffer + INTF_VSYNC_PERIOD_F0 in one frame-synced flush), touch firmware unaffected; 90/144 are full modesets | SunUEFI | verified (their device runs) |
| Splash | `fc800000` (0x2b00000, no-map), 3200×2136 x8r8g8b8, stride 12800; DDR vote avg 3 280 896 kB/s = 3200·2136·4·120 | DT | verified |
| XNU RAM | 0x8c0000000..0xc00000000 only: **every IOSurface is above 4 GiB**; the DPU's fetch addresses are 32-bit (msm limits its address space to 0x1000..4 GiB) | `dts/piano.dts`, msm_kms.c | verified |
| SMMU | DT `iommus = <apps_smmu 0x800 0x2>` (0x800, 0x802; 0x801 secure bank in the stock overlay); under UEFI one entry SMR 0x80020800 → **translate, bank 2** (stage 1, stage 2 bypass) | DT, SunUEFI smmu observer | verified (UEFI); at XNU: needs-boot |
| Boot route | Linux keeps 0x800 on its boot bank as an identity domain; **moving the live stream to the emulated bypass bank reset the SM8750** | msm arm-smmu-qcom.c | verified (Linux) |
| Bank 2 contents | translation on or off, TTBR0, what it maps | sheng: bank 3 SCTLR 0xe0 (off); SunUEFI fixture 0x1e5 (on?) | **needs-boot (B1a)** |
| Pipes ABL uses | which pipe(s), multirect or two pipes, alpha, CTL, LMs, DSPP in path | Linux at 144 Hz: one DMA pipe multirect 2×1600; K90: VIG0+VIG1 | **needs-boot (B1a)** |
| Clocks | MDSS AHB may be gated (an SM8750 phone read it off and hung on an ungated read). On piano under XNU (2026-11-12, dpu1, dpu-c0, the panel lit): GCC_DISP_AHB_CBCR (GCC 0x27004) **0x88000003** = CLK_ENABLE (bit 0) and HW_CTL (bit 1, hardware clock gating) set, CLK_OFF (bit 31) set: enabled and hardware-gated, idle between accesses; hf-axi 0x08200001 running. Linux only sets bit 0 on it (gcc-sm8750's kept-on list) and its halt check skips CLK_OFF in hardware gating mode | Adreno830 docs, K90; tablet; msm gcc-sm8750.c, clk-branch.c | the reading: verified; that DISPCC reads behind it work: **needs-boot (B1a with `piano-dpu-ahb-vote`)** |
| Underrun, engine | TOP0 INTR_STATUS bits 26/28 latch INTF1/INTF2 underruns, enabled or not (INTR_CLEAR +0x18, write-one-to-clear); INTF_STATUS +0x26c bit 0 = engine running (EN = 0 stops it at its frame end); INTF_CONFIG bit 31 = programmable fetch; COUNT_EN 3 = both counters | msm dpu_hwio.h, dpu_hw_intf.c, catalog | verified (sources) |
| CTL flush | CTL_INTF_FLUSH +0x110 bit n = INTF n, CTL_DSPP_n_FLUSH bit 4 = PCC, CTL_FLUSH bit 31 (INTFs) / 29 (DSPPs); cleared by the hardware at the latch; video mode: the flush before a timing engine starts | msm dpu_hw_ctl.c, dpu_encoder_phys_vid.c | verified (sources); write-one-to-set: inferred |
| DSI command path | per controller (offsets from its base): CTRL bit 2 command mode (set beside video for a transfer); CMD_DMA_CTRL +0x3c (31 broadcast, 30 master, 28 from buffer/FIFO, 26 low power); DMA length +0x4c; TRIG_CTRL +0x84 (DMA trigger 2:0, 4 = software; bit 12 BLOCK_DMA_WITHIN_FRAME); TRIG_DMA +0x90; STATUS0 bit 1 DMA busy; INTR_CTRL +0x110 (bit 0 DMA done, write-one-to-clear; odd bits enables); TEST_PATTERN_GEN_CTRL +0x15c = 0x30006 makes the DMA read the controller's command FIFO +0x17c (no DMA buffer through the SMMU); +0x390 bit 1 cleared for the transfer; short write = header 0x80000000 \| 0x05 << 16 \| command, a pad word, length 4 | msm dsi.xml, dsi_host.c; UniXNU-sm8750-common PeripheralIO.h | verified (sources); +0x390's meaning, TRIG_CTRL as left: needs-boot (B1e logs them) |
| DCS mode | the panel's commands go in low power (MIPI_DSI_MODE_LPM), on both links (DSI0 then DSI1) | panel | verified (source) |
| Panel sleep | off: 0x28, 20 ms, 0x10, 100 ms; on: 0x11, 120 ms, 0x29, 10 ms; the stock term sequence is the same (05 28, FF 14, 05 10, FF 64) | panel, XML | verified (sources) |
| DSI timing shadow | DB mode +0x1e8, flush +0x1e4; +0x1ec is the TPG FIFO reset | Xiaomi's and OnePlus's `dsi_ctrl_reg.h`, the sister tablet port | **settled** (2026-12-31): SunUEFI's +0x1ec / +0x1e8 were 4 bytes off ([why](dpu-m3.md#runtime-60-90-120-and-144-hz)) |
| macOS's colour inputs | `swap_set_color_matrix`: IOMFBColorFixedMatrix is not a bare 9 × u64: the identity arrives as 0 0 0, 1 0 0, 0 1 0 in its first 72 bytes (pad1, 2026-12-27), so it is logged and not applied; `set_gamma_table`: IOMFBGammaTable taken as 3 × (1 + 256) u32, 0xc0c bytes (iOS night-light tools' layout) | Asahi, GammaThingy (facts) | **inferred: needs-boot (B1d-0 logs the raw bytes)** |

## 3. Ubuntu as the specification

- Pipe/CTL/LM/INTF programming: `dpu_hw_sspp.c` (address/stride/format per rect), `dpu_hw_ctl.c` (v12 active masks, flush),
  `dpu_hw_lm.c` (v12 source select), `dpu_hw_intf.c` (timing engine), `dsi_host.c:dsi_timing_setup` (bonded halves, DSC).
- Refresh: modes and rate registers in `panel-novatek-nt36532.c` (§2); Ubuntu switches by full modeset; SunUEFI's
  `0002-display.patch` (`msm_dsi_host_update_vfp`, `dpu_hw_intf_update_vtotal`) is the seamless VFP path to follow.
- Panel off (K:72cfce4c86e5, "use the P81 stock shutdown timing"): DCS display-off 0x28, 20 ms, sleep-in 0x10, 100 ms, reset
  asserted, supplies off in reverse with post-off waits avee 2 ms, avdd 3 ms, vddio 2 ms. On: supplies, reset pin (active low)
  physically 0 for 10 ms, 1 for 3, 0 for 3, 1 for 15; vendor/PWM/DSC-enable/B2/B3 init,
  sleep-out 0x11, 120 ms, display-on 0x29, then the 128-byte PPS on both links. Ubuntu v1.4.0's
  kernel `83f0f89bed14` supersedes the earlier slave-first teardown: stop master INTF1, prove both
  effective engines stopped, reset and hand off the shared CTL with pixel resources retained, then stop
  slave INTF2. DSI host 1 powers off before host 0, PHYs after; never reset MDSS while the panel scans.
  [Pinned sequence and byte comparison](dpu-m5-analysis.md#end-to-end-wake-audit-2026-11-28)
- Night Light: GNOME's gamma LUT through GC v2 over REGDMA (`dpu_hw_gcv2.c`); `dpu_crtc.c` maps a CTM to the PCC (S3.15).
- Measured (Linux): MDSS IRQ ~137/s with vblank on, ~8/s idle; 144 Hz: one DMA plane, multirect 2×1600, XR24.

## 4. Design

**4.1 PianoDpu owns the DPU.** One driver writes DPU/DSI/SMMU-bank registers: PianoDpu (levels ≥ 2). NativeGopDisplay keeps the
IOMFB side and hands each eligible swap's main surface to PianoDpu through
`callPlatformFunction` (`PianoDpuFlip`, `package/PianoDpu/PianoDpuFlipClient.h`). The copy thread calls PianoDpu after its GPU fence wait (the request carries
the IOSurface, its memory descriptor, offset, row bytes, size, format, planes, and NativeGopDisplay's mean copy time for PianoDpu's
log); the call returns once the hardware latched or refused. A refusal (not 'BGRA', not serving, a failure) → the copy thread copies
the frame into the boot framebuffer, which is off the panel while a surface is shown, and then asks for the boot framebuffer back
(`surface = nullptr`): the copy never shows half done. The swap completes on the work loop only after that (a provider-less
`IOInterruptEventSource` the copy thread fires), so the surface it replaces is released to WindowServer only once the new one latched;
a flipped swap needs no refresh copies, and NativeGopDisplay's VBL timer runs only while refresh copies or a stalled queue need it.

**4.2 Zero-copy scanout (B1b).** The verdict: **feasible, through the SMMU only.** XNU owns no memory below 4 GiB and the SSPP
address registers are 32-bit, so physically contiguous surfaces would not help: the DPU's stream needs a stage-1 translation that
maps IOVA windows below 2 GiB onto each surface's pages (surfaces need no contiguity). The route must stay on its boot bank (moving
the live stream reset the SoC on Linux); the bank itself is reprogrammed in place, as ShengUfs did on SM8550 (sheng i562–i564):
1. *Table* (`DpuSmmu.h`): 4 KiB granule, T0SZ 32 (32-bit IOVA, walk from level 1), L1[2], L1[3] = 1 GiB identity blocks for
   0x80000000–0xffffffff, read-write as the untranslated bank was (the splash at 0xfc800000 keeps scanning through the switch), L1[1]
   and everything below 0x10000000 invalid, L1[0] → L2 → L3 windows: 4 slots of 32 MiB at 0x10000000 + 32 MiB·n, read-only, each
   surface followed by a 4-page guard on a zeroed 16 KiB scratch page (a fetch burst past the last row reads zeros instead of
   faulting). One 3200×2136 surface is 6675 pages. A scaled desktop larger than such a window (3600×2403) is mapped at the slot's wide
   view instead, 4 windows of 40 MiB at 0x32000000 + 40 MiB·n (`kWideBase`); a native frame's address never changes. With the cursor
   windows there are 98 contiguous table pages, written
   through the cacheable kernel mapping and cleaned by VA (DC CVAC) before every TLB sync (the walker is not coherent:
   TCR IRGN0/ORGN0 = 0, MAIR0 attr 0 = 0x44 normal
   non-cacheable; MAIR0's other attributes and MAIR1 are ours too but unused, MAIR1 is not written). TCR2 PASize = IDR2's output size
   (at least 36 bits: XNU's RAM ends at 0xc00000000; capped at 48) and SEP = 7 (sheng: SEP 0 faulted every IOVA with bit 31 set). The
   format is decided at run time from the survey: CBAR type 1 (stage 1, stage 2 bypass) → stage-1 descriptors and TCR/TCR2/MAIR0;
   type 0 (stage 2 only, translation off) → stage-2 descriptors (MemAttr normal NC, S2AP) and a VTCR-format TCR (SL0 level 1, PS);
   types 2/3, an AArch32 bank (CBA2R VA64 0), IDR0 without the stage, IDR2 without 4 KiB AArch64 tables: refused (copies).
2. *Bank off* (SCTLR.M = 0, sheng's case): TTBR0 (its ASID = the bank's number, every leaf not-global: `package/include/PianoSmmuLeaf.h`), TCR2, MAIR0, TCR; TTBR0/TCR read back (else: "the bank
   ignores our writes", undone); FSR cleared (RESUME when stalled); TLBIALL + TLBSYNC + TLBSTATUS (bounded, never a zero store); then
   SCTLR = found − CFCFG + M + CFRE + CFIE + HUPCF (0xe0 → 0x161: a fault terminates its own access, never stalls the display, and the
   accesses after it go on for both outputs); M read back; FSR watched for
   50 ms of the display's own fetches; a fault (with FAR/FSYNR0 logged) undoes it all to the found values. *Bank on* (ABL's tables
   live): only with `piano-dpu-smmu=3`, after the walk of ABL's tables found the boot framebuffer mapped to itself every 2 MiB and at
   its last page; then the same sequence, through "translation off" first (identity either way, so the panel does not change) instead
   of a TTBR0 switch at vblank. The stream's SMR, S2CR, CBAR and CBA2R are never written; the kernel glue refuses any SMMU store
   outside the bank's page.
3. *Per swap* (`DpuFlip.h`, the "PianoDpuFlip" service, step 4): the request's rules: 'BGRA', 0 or 1 plane, at least 3200×2136,
   row bytes 12800..0xffff and a multiple of 64, offset a multiple of 64, rows fitting a 32 MiB window (a policy, not a measured DPU
   limit: the splash's 12800 and msm's 128-byte-aligned buffers meet it; anything else is copied). The window: found by (surface,
   memory) or the LRU slot that is neither shown nor pending (its old surface unmapped, TLB synced, then released); the memory
   `prepare()`d, its physical segments listed as 4 KiB pages (inside XNU's RAM, 4 KiB aligned), the PTEs written and cleaned, TLB
   synced, the first/last/guard page checked through our own tables; the surface and its memory retained while mapped. The clean:
   the CPU may have drawn the frame (CompositorSW), so what it left in its caches has to reach memory. The kernel gives each VM object
   a generation of its pages' cache attributes (k27 0174). A window reads the attributes of every page and cleans the whole backing
   through the DRAM aperture once for each generation. While the generation stays, a write-combined backing needs one DSB per flip and
   any other gets DC CVAC over the rows the DPU fetches. See [the clean policy](dpu-m2-analysis.md#one-walk-for-each-generation-k27-0174).
   The flip: for each pipe/rect of the survey's path, SRC = window + offset + (rect's splash offset / 12800) × row bytes
   + (offset % 12800) (VIG1 by SRC_XY or by its own address both work; multirect: SRC0 and SRC1, both YSTRIDE0 halves), YSTRIDE0 = the
   surface's row bytes, SRC_FORMAT with SRCC3_EN cleared when the path has per-pixel alpha (restored for the boot framebuffer); DSB,
   CTL_FLUSH = the pipes' bits (or `piano-dpu-flush`); FLUSH polled after each vsync interrupt (or every ~1 ms) until the pipes' bits
   read 0, at most `piano-dpu-latch` ms; then FSR and the underrun bits are checked. The previous window stays mapped (evictable) and
   NativeGopDisplay completes the swap only after this returns. With M2, a re-show of the same window, offset and stride still takes
   the eligibility check and DSB before returning.
4. *Vblank*: SPI 83 (INTID 115) through `armcpu_spi_attach` (`package/common/PianoIrq.h`'s SpiLine and storm guard), attached once
   setup has turned the DPU's INTR_EN off and found MDSS HW_INTR_STATUS 0 (else polled: "another block holds the line"); the handler:
   MDSS status bit 0 → DPU INTR_STATUS & INTR_EN → INTR_CLEAR, the waiter kicked (no bit: a stray for the guard). The INTF1 vsync bit
   (27) is enabled only around a flush, so an idle desktop takes **no** display wake-ups: no MDSS interrupt, and NativeGopDisplay's
   timer stops while nothing needs it. Three 10 ms waits in a row without an interrupt → polled for the boot. The underrun bits (26,
   28) are read raw (setup checks that the raw status latches with its enable off; if not, they are enabled so they latch, and the
   handler's cleared bits are kept for the check).
5. *Safety*: an SMMU fault, a UBWC decode error, a missed latch or an underrun costs its frame. A fault is charged to the output whose
   window its address is in, counted, and cleared. A new frame that faults in its own window or does not decode is taken off: the
   picture before it goes back, both links pass it, the window is let go, and the request answers kPianoDpuFlipFault with no latch
   time, so the caller copies the frame. Under the frame shown either is counted like an underrun: two checks of the watch in a row
   give flips up for a while (copies, then a re-arm flip). A direct frame that fails goes back to the shadow and the next one is tried.
   What names no single output (a write, a stall, an address outside every window, a bank that is not ours, several faults while the
   external display scans), or a readback that is not what was written → the pipes back to the boot framebuffer (as found, alpha bit included) and that latch awaited; only then
   the bank back as found and every window let go (with a pipe that might still fetch a window, the window and its memory stay:
   translation off would turn its IOVA into a physical address); flips off for the boot ("PianoDpuFlip" answers kPianoDpuFlipOff,
   NativeGopDisplay copies). A revert while idle leaves the last copied frame in the boot framebuffer on the panel until the next swap.
6. *Cursor* (B1b step 5). With a qualified native-size CTL0 route, DMA4 scans a linear premultiplied BGRA IOSurface up to
   128×128. The fifth IOVA window has two guarded cursor mappings. The outgoing glyph stays wired through the drain edge on both
   links. The cursor clean uses the wired DRAM aperture before a flush, including layer-1 swaps that reuse the backing. The
   driver clips all four edges in panel coordinates and advances the source origin by the clipped amount. Both mixers select
   DMA4 at stage 6, even when the glyph fits wholly on one side. A move across the seam keeps the same selectors.

   The DMA4-only flush is `0x2000` for moves and glyph changes while visible. Same-slot visible cursor moves write the
   DMA4 shadow registers and set `CTL_FLUSH` bit 13 (`0x2000`) asynchronously without waiting for VBlank (matching Linux
   `drm/msm` legacy cursor updates): multiple moves within one VBlank coalesce with newest winning, a subsequent base flip
   in the same VBlank waits on both its base bits and any pending `0x2000`, and `cursorRoute()` / `directBasePlan()`
   permit only `0x2000` when an async cursor flush is pending. Show, hide, glyph-slot replacement, `clearCursor()`,
   mode/panel transitions, and fallback after `latchLimitUs()` without a VBlank remain synchronous (`waitDirectLatch` /
   `waitLatch`) so `CTL_FLUSH` drains to zero before any backing retires or timing changes. Show and hide add LM0, LM1 and
   CTL (`0x220c0`). A simultaneous frame uses the same flush with the VIG0/VIG1 bits added. A hide, refusal, display-off
   edge, panel sleep or mode change removes the selectors and the active bits before proceeding. If a recovery latch cannot
   be verified, the flipper quarantines the output and holds the mappings.

   Cursor-only swaps notify `PianoDpuSwap` with `kPianoDpuSwapCursorOnly`: `DpuIdle::Controller::cursor()` keeps lit static
   idle at 120 Hz during pointer motion and drops back to `idleHz` after `idleMs` of stillness, while incrementing a
   separate `cursors=` counter in `machdep.piano_dpu_idle_state` instead of `frames=` or `content_frames`.

   The route is the boot path's crossbar exactly as the plan has it, so that a quarantining flush puts back what was there
   (`cursorRoute`, `DpuFlip.h`: some 140 register reads). Since 2026-12-24 (W-202) a cursor request reads it back only when it can
   have changed (`verifyRoute`, the epoch `routeChanged()` counts): the first request; a latch that did not come or a word that did
   not read back; a base program of another kind (the boot framebuffer, a surface, UBWC, a video, a scale); mixers blanked or
   revealed; any register store of the slices (mode, refresh, PCC, panel); the end of a panel power transaction; a DP store to a
   controller or a mixer; a position-only move that finds the flush before it pending past the latch limit. After a flip of the
   same program the next request reads the words that flip wrote (address and pitch of both pipes, and of the metadata plane when
   compressed). The bond is checked by every request (`bondedDirect`, 10 reads): the links' timing engines run by themselves and can
   leave step with no store. A refusal leaves the route unproven, so every request reads it whole until it matches. The cursor's own words
   are read back where they are written. `cursor route: verified N after-flip N mismatched N` in the periodic lines and the snapshot
   counts them; `verified` must grow with a mode switch and stay still while the pointer moves. A refusal names its first failing check: PianoDpu notes each
   new check once with the read word and the word it wanted (`DMA4 cursor route refused: pipe1-qseed: read 00100000 expected
   00200000`) and counts every refusal of it; the request carries the check (`routeReason`) and NativeGopDisplay's flip-mode
   line prints the counts after the total (`refusals=route=4318,route.pipe1-qseed=4318`). The names: `base`, `counter`, `bond`
   (the bonded DSI pair), `smmu-<reg>`, `pipe<side>-<field>` (`index`, `offset`, `multirect`, `qseed`, `addr`, `stride`,
   `unpack`, `opmode`, `format`, `srcsize`, `srcxy`, `outsize`, `outxy`), `ctl<n>-<reg>` (`intf`, `top`, `fetch`, `pipe`,
   `layer`, `wb`, `cwb`, `flush`) and `lm<side>-<field>` (`opmode`, `outsize`, `bg`, `stage<k>`, `stage<k>-blend`,
   `stage<k>-alpha`). Two checks compare what the cursor plane needs rather than the boot's exact words (2026-12-08, after both
   pads refused every cursor request and no log said which check): a VIG QSEED3 scaler left on at 1:1 (source and output one
   size, unity phase steps) is taken, since it passes the VIG pixels unchanged and DMA4 is blended after it, and a mixer stage
   the plan leaves unused is taken when its selector names no pipe in either byte, not only when it is exactly `0xc0c0`. Over a scaled desktop
   (W-465) the QSEED words must be the staged program's. A
   scaler at any other ratio, a pipe staged in any other stage and every other word still refuse, each by name.

   The default `native-gop-display-cursor-plane=1` keeps the cursor out of CPU composition while DMA4 can present it.
   `native-gop-display-cursor-plane=0` or root's live `machdep.native-gop-display-cursor-plane=0` selects the existing
   software cursor and pauses flips while it is visible. A live disable clears DMA4 immediately. The next swap uses
   the software plan. A software cursor already drawn into the boot framebuffer needs a new frame before DMA4 can take over.

   **Step 5** (`piano-dpu-flip=5`, with the cursor plane enabled) first shows a 128×128 checker with a transparent hole
   over the boot framebuffer near centre, across the seam and clipped at the right edge, one second each. The probe hides
   the checker before serving swaps. Inspect the hole, seam and right edge on the tablet and confirm FSR and underruns stay zero.
   Boot with `piano-dpu-snapshot=1` for a read of the SMMU bank, CTL0 active masks and the two LM selectors under the flip lock.

   | Linux file:line | Ours file:line | Same/different/missing |
   |---|---|---|
   | `catalog/dpu_12_0_sm8750.h:126`, `dpu_kms.c:840` | `DpuHw.h:74`, `DpuOverlayPlan.h:141` | Same DMA4 base and cursor capability. The cursor uses DMA4 in single-rect mode. |
   | `dpu_hw_sspp.c:21`, `:147`, `:263`, `:375`, `:446`, `:472`, `../mdp_format.c:350` | `DpuHw.h:79`, `DpuCursorPlan.h:7`, `:28` | Same linear BGRA (DRM ARGB8888), SRCC3_EN, PE_OVERRIDE, 1:1 rectangles, pixel-extension ROI, address and pitch. |
   | `dpu_plane.c:871`, `dpu_crtc.c:397`, `:438`, `:550` | `DpuOverlayPlan.h:149`, `DpuCursorPlan.h:69` | Same one source across a two-mixer pair and global output coordinates for the pair. |
   | `dpu_crtc.c:323`, `dpu_hw_lm.c:150`, `:205`, `:285`, `:378` | `DpuOverlayPlan.h:144`, `DpuCursorPlan.h:69` | Same v12 crossbar, 10-bit alpha and premultiplied operation including COLOR_OUT3. |
   | `dpu_hw_ctl.c:231`, `:248`, `:773`, `:888` | `DpuHw.h:92`, `DpuOverlayPlan.h:143`, `DpuFlip.h:537` | Same DMA4/LM0/LM1/CTL flush bits and v12 active masks. Legacy CTL_LAYER staging is disabled on v12. |
   | `dpu_plane.c:1518`, `:1526`, `:1802` | `DpuCursorPlan.h:19`, `DpuFlip.h:1111` | Different commit granularity. Linux uses an atomic commit. DMA4 reuses the flip lock and flushes just the SSPP for motion. QoS, CDP and VBIF tuning are left as found pending the underrun check. |

**4.3 Refresh switching (B1c).** M3 establishes a fixed 60 Hz timing with programmable fetch enabled. The original
B1c 120 ↔ 60 Hz experiment below requires programmable fetch off. [M3 qualification](dpu-m3.md)
120 ↔ 60 Hz is a VFP-only change: no DCS command (B2/B3 are the same), no clock change, no DSC or
touch impact (SunUEFI ran 30/48/50/60/120 seamlessly). At a frame boundary, on both links: DSI DB_MODE = 1, TOTAL.V_TOTAL = 4620 − 1
(2310 − 1 back), TIMING_FLUSH = 1; INTF1/INTF2 VSYNC_PERIOD_F0 = 4620·htotal; CTL_INTF_FLUSH (INTF1|INTF2) + CTL_FLUSH b31; DB_MODE =
0 after the latch. Programmable fetch stays off (the 120 Hz family has 106 lines of VSYNC+VBP, more than the 24-line worst case, so
none is needed; a moving prefetch offset would need its own update). *Implemented* (`DpuRefresh.h`): the twelve stores are one list
(`plan()`, logged as is by `piano-dpu-refresh=plan`): DSI0 then DSI1 (the clock master first, SunUEFI's stock order; every store of
the frame is a shadow taken at the same frame start, so the order does not change the latch), then the INTFs and the CTL, all with
interrupts off inside INTF1's lines 200..2000 (a frame start at least 310 lines away); DB mode cleared after CTL_FLUSH bit 31 reads 0.
Verified: both periods read back, the refresh measured frame edge to frame edge over 250 ms (60.0 or 120.0 Hz within 2 %), INTF2
counting INTF1's frames (the halves in lockstep), no underrun (cleared first). Any anomaly switches back the same way and turns the
slice off for the boot. Refused before any store: not the 120 Hz family, a DSI TOTAL that disagrees with its INTF, programmable fetch
on, a gate closed. Policy (`auto`): 60 Hz once no *burst* of swaps (2 within 250 ms) came for 1 s, 120 Hz at the next burst, 200 ms
dwell: a blinking cursor (2 swaps/s) is no burst and stays at 60. NativeGopDisplay reports every frame it shows (`PianoDpuSwap`);
WindowServer keeps seeing one timing in the B1c experiment (frames simply take two periods while idle). 90/144 change HFP and the
panel's rate group (B2/B3 over the DSI command path while video runs). Risks: a missed DSI/INTF pairing shows a grey or torn screen
(Ubuntu's full-modeset 60 Hz was grey until the stock order was used); the TDDI touch follows display timing (watch touch at 60 Hz);
the DSI shadow offsets are confirmed by B1a's raw `timing words`.

**4.4 Legacy PCC experiment (B1d).** DSPP0 and DSPP1 each take the same S3.15 matrix. Input R contributes to outputs R/G/B at
+0x10/+0x14/+0x18, input G at +0x1c/+0x20/+0x24, and input B at +0x28/+0x2c/+0x30. Enable is +0 bit 0.
CTL_DSPP0/1_FLUSH bit 4 and CTL_FLUSH bit 29 latch the words with the frame. A warm white point can use a diagonal
(e.g. 3400 K ≈ 1.0, 0.73, 0.45). macOS reaches the display through IOMFB's `swap_set_color_matrix` (slot
343), which NativeGopDisplay logs but does not apply (its layout is not a bare 3x3), and `set_matrix` (Night Shift). Its ICC blocks are
declined ([native-gop-display.md](native-gop-display.md#5f-icc-blocks-w-513)). `set_gamma_table` (slot 307)
stays a stub: its table is opaque and unsized, so no driver reads it.
A per-channel linear gamma ramp maps onto a PCC diagonal. A non-linear one needs GC v2 via REGDMA.
Re-applied at display-on; no CPU cost per frame. Needs the DSPP in ABL's path (B1a reads the PCC/GC enables; LM n → DSPP n is the
catalog's wiring). *Implemented* (`DpuPcc.h`): the matrix decoded as S31.32 (each negative word read as two's complement or as
sign-magnitude, whichever is within ±4; else refused), one per IOMFBColorMatrixFunction, their product; a diagonal is moved from
linear light (where a display pipeline applies it) to the encoded values the PCC sees, d → d^(1/2.2) from a 257-entry table (no
floating point; `piano-dpu-pcc-encode=0` sends it as is), any other matrix is applied as sent and logged as an approximation;
negative coefficients clamped to 0 (msm drops the sign when it converts a CTM, so the PCC's negative encoding is unproven;
`piano-dpu-pcc-negative=1` sends two's complement). An ICC curve block whose three ramps are scaled copies
(within 2 %) becomes the diagonal of their scales. The stores: every DSPP of the path the same, the nine words then the enable,
CTL_DSPP_n_FLUSH bit 4, CTL_FLUSH bit 29, the latch (60 ms) and a read-back. At the start the PCC as found (the identity, normally)
is written once: the write path checked with no visible change; a found non-identity matrix is kept as the base, macOS's applied
before it. A matrix that arrives while the panel sleeps is kept and written at the wake (the light sleep keeps the DSPP's registers
anyway).

**4.4.1 Night Shift (M4).** CoreBrightness sends the white point through WindowServer and CoreAnimation to IOMobileFramebuffer's
location-9 `set_matrix` (slot 309) and its independent `setBrightnessCorrection` (slot 314). M1 passed 44/44 observation checks.
It recorded a signed, general matrix, a unity correction, and all-zero matrices around display-off. Its slider and OFF
windows contained no logged matrix changes. The M1 observer counted repeats and logged changes, so the test windows
need both counts and PCC snapshots to distinguish a repeat from a missing callback.

The Linux reference is the piano kernel at `b5100d5f2e0b`, under `drivers/gpu/drm/msm/disp/dpu1`.
The [M4 PCC colour analysis](dpu-m4-pcc-colour.md) gives the full register comparison and the y12q blue-cast evidence.

Since W-664 the matrix is in the UCSC block of the panel's pipes, in linear light, and the PCC keeps the firmware base and the
brightness correction: [the matrix in linear light](dpu-m4-pcc-colour.md#the-matrix-in-linear-light-w-664). The table below is about the
PCC.

| Linux reference | M4 path | Comparison |
|---|---|---|
| `dpu_crtc.c:45–46,794–817` converts DRM's sign-magnitude S31.32 CTM and discards the sign | `DpuPcc.h` and `DpuNightShift.h` decode Apple's two's-complement S31.32 and apply the unsigned Q16.16 correction | M4 writes signed 18-bit two's-complement words and follows Qualcomm SDE's input-grouped register layout. Optical verification is pending. |
| `dpu_hw_dspp.c:15–26,58–76` programs the nine coefficients and enable or bypasses PCC | `DpuPcc.h` uses the same offsets and restores the captured enable and coefficient words | Same register sequence. M4 retains the firmware base when the input returns to neutral. |
| `dpu_crtc.c:862–863,894–911` stages PCC for every mixer on a colour change or modeset | `DpuSlices.cpp` serializes colour, mode and wake requests on its worker | Same modeset replay, with display-wake replay and retention across silent slider changes. |
| `dpu_hw_ctl.c:144–180,394–413` stages DSPP sub-block flushes and triggers CTL once | `DpuPcc.h` stages both DSPP PCC masks before one CTL flush, waits for its latch and reads back both halves | Same order. M4 checks the latch and both sets of register words. |

M4 starts with `native-gop-display-night-shift=1` and `piano-dpu>=1`. M4 owns the two PCC blocks when the legacy PCC argument is
also present. It captures the enable and nine coefficient words from each DSPP at startup. The worker writes the matrix to the pipes'
UCSC and multiplies the firmware base (identity when it is disabled) by the unsigned correction gain (unity at `0x10000`) for the
PCC. It retains the last matrix when a slider step only sends a correction or sends no callbacks. A location-9 identity turns the UCSC
off and restores the captured base, including disabled PCC and the original words. All-zero matrices are treated as blanking markers, preserving the last colour across wake.
An OFF operation with no usable matrix or correction leaves the previous transform in effect. A unity correction preserves
the selected matrix. M1 received unity alongside its non-identity matrix.

Display wake, a successful `set_digital_out_mode`, and a successful PianoDpu refresh switch replay the desired state. The PCC
transaction holds the same lock as the flip engine until the latch and read-back finish. Each changed program updates the property
`piano-dpu-night-shift-ucsc`; a line goes to the log when the matrix goes on or off and at a replay. On a failed transaction the worker
attempts to restore the last verified words in the pipes and on both DSPPs.

**4.5 Panel off/on (B1e, M5a).** With the default display sleep, the backlight goes dark and the DPU keeps scanning. M5a adds
light sleep and stops fetch using the B1e command path. The DCS packet uses the host command FIFO described by the DSI0 FIFO
helper in `UniXNU-sm8750-common` PeripheralIO. Light sleep retains panel supplies, panel reset, PHY and the configured DPU pixel path. With M4 on as well
(lead/v131y12m merge), PianoDpu replays Night Shift inside the synchronous wake, before NativeGopDisplay releases the display;
M4 alone keeps its notify from the display power gate.

Optical status of the stopped-engine sleep (2026-11-28): **HOLD**. The default light sleep keeps the engines running. The m5ab1 video-only
handoff clears host contention and keeps DSI1 FIFO-clean but still wakes dark at YAVG 21.5. The
[M5 fix-image gate](dpu-m5-analysis.md#fix-image-gate) records the completed host analysis;
panel command receipt and decoder state remain unknown, so B1 M5 is still open.

At startup the M5a worker checks the live dual-DSI video path, requests both INTF frame and line counters with `COUNT_EN = 3`
where needed, and verifies that both frame and line counters actually advance. The qualification capture showed live counters on
both links while `COUNT_EN` read back zero. The readback is diagnostic. If the live counter check fails, an M5a sleep request is
logged and returns `kIOReturnNotReady` before queuing panel work. NativeGopDisplay uses backlight-only sleep, releases touch on
wake, and requests the configured Night Shift replay. A failure during an accepted panel transition still uses the wake path to
check recovery.
In `DpuPanel.h`, the off sequence transmits both DCS commands from the two host FIFOs while timing runs. It uses hardware
blanking when available and waits for INTF1's front porch otherwise. Each command has a 50 ms DMA completion deadline.
The porch wait takes the line time of the live timing, sleeps at most once, and polls from there: with 2310 lines the window is lines
2244..2302, 213 us at 120 Hz, 284 us at 90 and 177 us at 144 (60 and 30 Hz: 8.5 and 25.2 ms), and a blocking sleep can end later than
that. Until W-451 it slept again after each miss, with the 120 Hz line time, and at 144 Hz once passed seven porches in 50 ms.
The worker then clears the master request, waits for both effective engines to stop, hands off the CTL to INTF2 and stops
INTF2. It clears programmable fetch after both counters freeze.

On wake, the worker proves both INTFs are quiescent, preserves both hosts' control and clock words, and resets both DSI
controllers with the SM8750 clock force-on mask. It sends LP DCS 0x11, waits 120 ms, sends 0x29, and waits 10 ms with the hosts
in command-only mode. It restores video mode, programmable fetch and the bonded CTL route, waits for the flush, then starts
both INTFs and checks lockstep before replaying PCC. With `piano-dpu-panel-engines=0`, timing stays on and wake commands
still use the video blanking path.

The M5 grey wake (`machdep.piano_dpu_panel` bit 4, 2026-11-30): Sleep In wipes the NT36532's own configuration — the
vendor pages, the page-10 DSC-enable block, the rate group and the loaded PPS — and the wake's `0x11`/`0x29` alone left the
panel decoding nothing (flat grey; the private evidence notes). With the bit on, the wake replays
the panel's on-command from `data/panel/nt36532-on-command.tbl` (the bytes of the pinned Linux reference and the stock boot
loader's panel descriptor, byte-identical; `PanelTables.h`, `tooling/panel/panel-tables.py`) **before `0x11`** — the order all
three references and the table's own header send it, since the IC samples its configuration at sleep-out
(`M5-GREY2.md`); one DCS packet per record on both links, and the 128-byte DSC PPS after `0x29` + 10 ms before video — a DSI
long packet of data type 0x0A on both links, packed by `DpuDsc.h` (our own VESA DSC 1.1 implementation) from
`data/panel/nt36532-dsc.tbl` and checked byte-for-byte in the host tests against the committed `packed128` and the
configuration the DPU's own DSC encoders run. `dcsAllowed` widens to the table's command bytes only while the bit is on;
a hung replay record or PPS is taken back by the stopped hosts' reset and the wake stands, logging one on-command/PPS line.
The replay exists only for a wake with stopped engines, where the references send it. The default light sleep keeps the video
engines running: it sends `0x11`/`0x29` alone whatever the bit says, because no reset may take back a FIFO of a running host.

A failed wake aborts an owned DMA in the stopped command path before restoring its saved settings. When the hosts can
be restored, the driver attempts the bonded video restart. The copy worker waits for each sleep and wake to
end, without a deadline: until then the touch stays parked and the backlight off (`drm_panel_unprepare` orders it so too).
With the engines running, a wake command that was not sent (no front porch within 50 ms, a busy host) is tried three times. If it still was
not sent, nothing reached the panel and the scan-out never stopped: the panel stays asleep, the flips stay paused, and PianoDpu answers
`kIOReturnNotReady`. NativeGopDisplay then keeps the backlight off and the touch parked but the display attached, so block 0x41 and
`set_digital_out_mode` go on answering, and the next wake request asks again (W-451). A refused bandwidth vote before the wake ends the same way.
A rate change whose check fails, and the check of the way back too, ends in the same dark but attached state (W-462): `holdTiming` pauses
the flips with every window still pinned, and NativeGopDisplay's `holdPanel` turns the lamps off and asks for the panel's wake once. That wake
(`recoverTiming`) writes the wanted rate again through the ordinary CTL flush, also when the registers already read it, and checks it as at a
start: five windows of four frames, each link by itself, up to three times. A pass resumes the flips; a refusal waits for the next wake request.
Every wake request runs the panel's wake again after one that left the panel dark (W-627). To macOS the display is on then, so the power key's
user-active request brings no power change. PianoPolicy therefore also calls NativeGopDisplay (`PianoDisplayWake`) with each wake it asks
for (power key, cover, its keyboard, motion), and `PanelPower::request` takes a repeated "on" after a refused wake. On a lit display, and on
one that macOS has off, the call does nothing. Until v1.3.11 only a display off and on came back here, and only a restart helped (GitHub #62).
The timing engines are not stopped for it, because a wake after stopped engines can be grey. The idle refresh stays off for the boot, as after
its other failures. An MDP clock in an unknown state, and every flush or SMMU state of the pipes that could not be proven, still end the
presentation for the boot: a display off and on says nothing about the memory the pipes read.
A wake that missed a command over verified scan-out answers `kIOReturnIOError`: the copy worker releases touch, resumes
presentation and the backlight, and skips physical panel sleep for the rest of the boot. A wake that cannot verify both links
(split DSI totals or INTF periods, a stopped engine, an unfinished DMA) leaves the flips paused and answers `kIOReturnOffline`:
the backlight stays off, touch stays parked and the work loop takes the display offline, as after an unverified mode switch.
Linux orders it the same way: a failed panel enable returns before `backlight_enable` and before the panel's touch resumes
(`drm_panel.c`, `drm_panel_prepare` / `drm_panel_enable`). See the [y12p wake analysis](dpu-m5-analysis.md#y12p-qual1-first-wake) for register and reset evidence.

**4.6 External DisplayPort (B8) needs:** the DP controller `af54000` (INTF0, INTF3 for MST) and the USB/DP combo PHY (lanes 4,
1.62–8.1 Gbit/s), AUX + link training (DPCD), HPD and orientation from the DSP's altmode service and the Type-C mux (B7, PianoPower's
DSP), DISPCC's DPTX link/pixel clocks from the PHY's PLL, a second CTL with its own LM pair (+ MERGE_3D for widths above 2560, i.e.
4K) and pipes, a from-scratch INTF0 timing (nothing is left by ABL), a second IOMFB display, the same SMMU windows (stream 0x800),
and DDR/MDP votes for 4K60 (+2 GB/s). B1b's flip machinery and SMMU windows are its base. The B8 design: `displayport.md`.

**4.7 Power estimate** (*inferred*: no measurement on piano yet; core and DDR energy are generic SM8750-class figures).

| Change | Saved | Order of power |
|---|---|---|
| Zero-copy (B1b), cursor blink, ~2 swaps/s | 12–14 copies/s × 39 ms ≈ 0.5 core-s/s, and ~0.7 GB/s of copy traffic (27 MB read + 27 MB write per copy) | ~0.3–0.7 W CPU + ~0.05 W DDR |
| Zero-copy, animation | the copy tops out near 25 frames/s (39 ms each); a flip costs a few register writes (plus ~50 KB of PTEs once per surface) | 60 fps possible at a few mW |
| Vblank IRQ masked when idle | 60 timer wake-ups/s → 0 | deeper CPU idle |
| 120 → 60 Hz when idle (B1c) | DPU fetch 3.28 → 1.64 GB/s, a lower DDR/bus floor; panel drive halves; DSI link unchanged (fixed rate, clock lane in HS) | ~0.1–0.3 W |
| Panel sleep + engines off on display sleep (B1e) | the remaining 3.28 GB/s fetch and the panel's drive | ~0.3–0.5 W over backlight-off alone |

**4.8 Idle refresh (2026-11-29, `DpuIdle.h`, opt-in).** The panel is a video-mode LCD: it has no command mode, no self-refresh and
no VRR, so the DPU must stream every frame. What it does have is the stock DFPS family: the 120 Hz line with the vertical front porch
stretched to 60 Hz (below that the stock system stretches the 90 Hz line, 4.9). The idle refresh uses that family below macOS: macOS keeps the one published
120 Hz timing (`IOMFBDisplayRefresh`, the software VBL, flip completions), and PianoDpu alone lowers the rate while nothing changes.
- **Rates.** Any rate of the family with a whole number of lines: vtotal = 277200 / Hz (`modes::familyMode`, 10..120 Hz, 90 excluded
  because kModes' 90 Hz is the HFP mode). Inside the family, B2/B3 stay the same, so a switch sends no DCS command.
- **Transaction.** It is M3's verified runtime switch (`DpuModeSwitch.h`, `Options::vfpFamily`), run by the slices worker as an
  internal caller under the flip transaction lock: the timing words are stored in a window of INTF1 lines 200..1000, the CTL latch
  is awaited, one target period is measured on both links, and the Night Shift PCC is replayed. Any anomaly rolls back, and the
  mechanism turns off for the boot. After a rollback that left the rate below 120 Hz, the worker makes three more tries to get back up.
- **Triggers down.** Bit 1: no submitted swap (NativeGopDisplay sends `PianoDpuSwap` for every swap under `piano-dpu-modes=120`) and
  no input report for `idle_ms` (default 1100 ms, Android's idle timer). Then `idle_hz` is used, or, with `deep_ms`, 60 Hz first and
  `idle_hz` after `deep_ms` more. Bit 0: the display is off (`PianoDpuIdleDisplay` 0, sent after the backlight goes dark), then
  `dark_hz` (default 30). Scan-out itself keeps running. Stopping it needs the panel's own sleep (DCS 0x28/0x10, §4.5), and that path is
  held, so the dark state is the lowest stable refresh instead.
- **Content rate (bit 3, 8).** While lit and with no input or display-on for `idle_ms`, new frames arriving at no more than 60 per
  second (counted as swaps in the last second) run the panel at 60 Hz instead of 120: a 24/30 fps video, a slow animation, a still
  desktop. It is entered at 60 or fewer swaps in the window and left above 65 (hysteresis), at once on input or display on. With bit 1
  the lower of the two rates applies (a stopped picture still goes to `idle_hz`). The state line adds `content_frames` (swaps in the
  last second) and the last reason reads `content-rate`. A source above 60 fps whose swaps the 60 Hz panel's completions pace down to
  about 60 can stay at 60 Hz until input arrives; the tablet A/B measures it.
- **Triggers up.** The first submitted swap (bit 2: two within 250 ms, so a blinking cursor stays low). Any input report (touch,
  keyboard cover, trackpad, buttons, through `PianoPerfInput.h`, before WindowServer's first frame for it). A mode call. The bits
  cleared. Display on: `PianoDpuIdleDisplay` 1 is synchronous and is called before `piano-display-power` and the backlight, so the
  backlight never lights a stretched frame. It waits for 120 Hz, at least 150 ms and longer from a dark rate below 30 Hz
  (`idle::displayOnWaitMs`).
- **What WindowServer sees.** Nothing changes in the published timing. The software VBL ticks at 120 Hz while frames flow and stops
  when idle, as before. The first flip after an idle period latches at the next frame start of the low rate (≤ one long frame). The
  up-switch holds the flip lock for window + latch at the old rate plus two 120 Hz edges: 34 ms from 60 Hz, 68 ms from 30 Hz and
  201 ms from 10 Hz on the timed model (`tests/dpu_idle_host.cpp`). So the frames right after a stillness are late by about that much,
  once. The flip latch timeout follows the frame (two frames + 2 ms when that is longer than `piano-dpu-latch`).
- **Dark-only by default with the built-in presentation pair.** On that pair, `piano-dpu-idle-refresh` defaults to 1, the panel
  drops to `dark_hz` (30 Hz by default) with the display off, and the lit bits are masked. The downshift waits until any live
  direct scan-out has handed back to shadow. Other configurations default to 0. The root sysctls `machdep.piano_dpu_idle_refresh` (bits),
  `machdep.piano_dpu_idle_hz`, `machdep.piano_dpu_idle_dark_hz`, `machdep.piano_dpu_idle_ms` and `machdep.piano_dpu_idle_deep_ms`
  change it on a running boot. `machdep.piano_dpu_idle_state` reads the rate, the target, the transitions, the last reason, the
  up-switch times and the time at each rate. The external hardware pair and `piano-dpu-panel` refuse idle refresh.
  The lit idle and content-rate policies require an external presentation without `piano-dpu-dyn-refresh=1` and direct scan-out disabled.
  It is armed only after NativeGopDisplay's first verified 120 Hz mode call.
- **Failures (2026-11-29, after the first tablet run).** The runtime cadence check measures two line-anchored positions per link
  (frame and line counters read together inside the active lines), so it does not depend on when the polling thread wakes. The
  runtime latch is judged by INTF1's frame counter: it must be the first edge after the stores. The last failure is kept in the
  state sysctl (`fail_reason`, `fail_restore`, `fail_outcome`, the decision, `from->to`, the measured rate, frames and period,
  underruns, age), with a counter per reason. A switch that fails its checks but rolls back verified is retried after 500 ms; the third such rollback in a row (no committed
  switch in between), an unverified scanout or a refusal turns the mechanism off. Writing the bits again re-arms it, at most
  three times a boot, and only while presentation and M3 are healthy (EBUSY otherwise).

**4.9 A still picture at 60 Hz (W-497, W-631, `DpuStill.h`; on for every start since 2027-01-01).** The timing engines stretch the front
porch by themselves (`INTF_AVR_CONTROL`, `INTF_AVR_VTOTAL`), from a selected rate of 90, 120 or 144 Hz. No DCS command and no timing word
changes. At 120 Hz the long frame is the stock device tree's own 60 Hz timing (4620 lines); at 144 and 90 Hz it is the same length with that
mode's line, which the stock system does not use. A selected 60 Hz stays as it is.
- **Why 60 (W-631, GitHub #63).** Up to v1.3.11 it was 30 Hz, and on a BOE panel (35-02-0b) the top of the screen flickered each time the
  picture came to rest or moved again. What HyperOS does on this panel:

  | | HyperOS | up to v1.3.11 | now |
  |---|---|---|---|
  | lowest rate of the 120 Hz timing (B2/B3 = 91/40) | 60 Hz | 30 Hz | 60 Hz |
  | 50, 48, 30 Hz | the 90 Hz timing, B2/B3 = 00/80 | | |
  | 144 Hz timing (00/00) | never stretched | 30 Hz | 60 Hz |
  | still picture | 50 or 60 Hz, 1.1 s after the last picture | 30 Hz, 0.1 s | 60 Hz, 0.1 s |
  | time without a scan in a long frame | 9.2 ms at 50, 8.6 ms at 60 Hz | 25.2 ms at 120, 26.6 ms at 144 Hz | 8.6 ms at 120, 9.9 ms at 144, 5.9 ms at 90 Hz |

  Sources: `mi,mdss-dsi-supported-fps-list` and `qcom,mdss-dsi-timing-switch-video-command` of each timing in the live device tree of a BOE
  tablet with HyperOS 3.0.303 (the CSOT node has the same values); the kernel log of that tablet (`dsi_display_set_mode`): 120, 60, 50, 90
  and 144 Hz and never 30; SurfaceFlinger's idle timer, 1100 ms, and its time at 50 Hz, 9.7 of 16.5 minutes. So HyperOS lists 30 Hz but was
  not seen to use it, and it never gives the panel 30 Hz with the B2/B3 words of 120 Hz. That the long time without a scan and those words
  are what makes the change visible is inferred: an LTPS LCD loses charge until the next scan, the gate drivers rest meanwhile, and the top
  lines are the first ones scanned after it. At 90 Hz, where the long frame was HyperOS's own 30 Hz timing with the right words, the reporter saw much less of it.
- **When.** Twelve frames with no picture, or two seconds after the last input. Input is every report of PianoTouch (from the first frame
  with a contact, a resting finger included), PianoKeyboard, PianoDwc3 and PianoInput, and every move of the pointer plane, which is how
  a Bluetooth mouse is seen. The keys of a Bluetooth keyboard are not seen: each is a picture. A linked pen out of its place keeps the rate.
- **The way back.** The panel and the touch controller are one chip, the touch firmware scans in the front porch, and the reference
  counted one touch watchdog reset in 15 porches cut short (`efaf434b`). So the bit changes only while both links read picture lines
  (up to line 1942). In the first 5.8 to 9.3 ms of a long frame the change is immediate and that very frame is an ordinary one. Later the
  long frame runs to its end. From the event to the next frame start that is at most 9.7 ms at 120 Hz and 10.8 ms at 144 Hz (host
  model), against 8.3 and 6.9 ms of an ordinary frame; at 90 Hz it is no longer than an ordinary frame. Every later frame has the selected rate.
- **What it costs.** About two thirds of the gain of 30 Hz are left (inferred, [power.md](../power.md)). For input the wait is now almost that of the selected rate.
- **Why it was off.** On 2026-12-27 flips latched after 21 ms on average and the panel refused to sleep ("still frame did not end"). The
  exit ran in the vsync interrupt and wanted a picture line there. On this tablet that interrupt comes at the programmable fetch start,
  67 lines before the wrap (W-203), so the exit could miss every time and the panel stayed at 30 Hz (inferred; the fix of that day read
  the line up to 64 times, which may be shorter than 67 lines). The exit now looks for a picture line with a thread call every 3 ms and
  needs no interrupt. The host model runs every case with the interrupt at the wrap, 67 lines before it, and at line 2243 of a long frame.
- **Readings.** `machdep.piano_dpu_idle_state`: `still`, `still_enters`, `still_exits`, `still_at_once` (the change was immediate),
  `still_last_us` and `still_max_us` (from the event to the change, which can be 3 ms after the frame start), `still_lost` (no picture
  line in 72 ms: must be 0). `machdep.piano_dpu_still` 0 or 1 is for measurements. Written while the panel sleeps it used to fail with
  "Resource busy", because nothing may touch the timing then; now the wake takes the new value.

## 5. IOKit family / ABI

Level 1: `PianoDpu : IOService` on IOPlatformExpertDevice, registers nothing; properties `piano-dpu`, `piano-dpu-survey` (one line),
`piano-dpu-refresh-mhz`. Level 2 (B1b) registers the service and publishes `piano-dpu-b1b` ("step N passed", "step 4 serving", "off
for the boot: why"). Built: `callPlatformFunction("PianoDpuFlip", request)` (`PianoDpuFlipClient.h`: a versioned request, synchronous
until the latch or the refusal, the result one of shown / off / format / planes / size / stride / align / memory / slots / clean /
latch / fault / underrun). With a writing slice on (at any level), the service is registered too and answers (each only records a
request and wakes the slices' thread):

| Function | Caller | Parameters |
|---|---|---|
| `PianoDpuSwap` | NativeGopDisplay's `program_hardware_gated`, each frame shown (`piano-dpu-refresh=auto`) | none |
| `PianoDpuMode` | NativeGopDisplay startup, synchronously (`piano-dpu-modes=1`, `=120` or `=144`) | p1 = configured fixed rate, p2 = optional `unsigned *` for the verified rate |
| `PianoDpuColorMatrix` | none since W-513 (was NativeGopDisplay's `set_block` 0x33) | p1 = the 72 bytes, p2 = the function, p3 = the third argument |
| `PianoDpuGammaTable` | none since W-513 (was NativeGopDisplay's `set_block` 0x34) | p1 = the words, p2 = 771 |
| `PianoDpuPanel` | NativeGopDisplay's copy worker, synchronously, outside the display gate (`piano-dpu-panel=1`) | p1 = on |

Properties include `piano-dpu-refresh-hz`, `piano-dpu-panel` (`awake`/`asleep`/`fault`) and `piano-dpu-pcc` (the diagonal in thousandths).
All from the IOMobileFramebufferLegacy hooks (the 27.0.1 ABI generated at build time).

## 6. Boot args

| Argument | Default | Meaning |
|---|---|---|
| `piano-dpu` | 0 | 1: the read-only survey (loads only); 2: the survey, then B1b flip startup (`piano-dpu-flip`) |
| `piano-dpu-ahb-vote=0\|1\|2` | 0 at level 1, 1 at level 2 (2026-11-12) | §8 "B1a with the AHB vote": 1 the gate takes Linux's rule for GCC's hardware-gated display AHB branch (CLK_ENABLE set only if clear: nothing written on the tablet), 2 also forces it on. Level 2 needs the survey's path, which needs the gate open: dpu-ahb1 passed with 1 |
| `piano-dpu-flip=N` | 4 | 0 keeps the boot framebuffer. 4 starts the normal flip service. 5 runs the DMA4 cursor probe before serving. |
| `piano-dpu-direct-scanout=0` | 1 | Turns off the single-layer desktop handoff for A/B. The fixed internal flip profile uses the A830 producer lease when admission passes. |
| `piano-dpu-irq=0` | 1 | CTL_FLUSH polled every ~1 ms instead of the vsync interrupt (SPI 83); with 0 nothing serves the vsync clients either |
| `piano-dpu-latch-2stage=1` | 0 | For serving flips with no live vsync IRQ, sleep until 300 µs before the next predicted INTF1 VBLANK when the phase is fresh, then poll every 150 µs. A coarse wake that finds CTL already accepted discards the anchor. Read `piano-dpu-latch-2stage` on the PianoDpu service and coarse/fine/overshoot totals in the optional cadence log |
| `PianoDpuVblank` (platform function, no boot arg of its own) | — | K11 #6: the vsync as NativeGopDisplay's tick (its `native-gop-display-vblank-irq` decides; docs/drivers/native-gop-display.md). The caller hands its provider-less `IOInterruptEventSource` and the TOP INTR vsync bits it wants (INTF1 27 the panel, INTF0 25 the DP head); while armed this driver keeps those bits on between its flips (a flip's enable-off does not take a client's bit), the SPI 83 handler triggers the source per edge, and the slices' frame waits (`DpuSlices.h` `waitFrameEdge`, `DpuModeSwitch.h` `waitPosition`, the `Io` `waitEdge`) sleep on the same wake instead of their 50/100 us spins. `kIOReturnOffline` when the vsync interrupt is not live (`piano-dpu-irq=0`, a storm, not serving): the caller keeps its timer. Two slots: the panel's and the DP head's instances can be armed at once |
| `piano-dpu-flush=MASK` | 0 | the CTL_FLUSH bits of a flip instead of the pipes' own (0x3 for VIG0+VIG1); e.g. 0x20003 adds the CTL's bit 17 if the pipes' bits alone do not latch |
| `piano-dpu-underrun=0` | 1 | ignore underruns during startup and flip recovery |
| `piano-dpu-latch=MS` | 50 | the latch timeout (10..500): past it, the frame is dropped and the one before it stays |
| `piano-dpu-yuv=1` | 0 | Fullscreen `420v` video on the base VIG pair (§ YUV base plane, increment 2). Read by NativeGopDisplay (IOMFB YUV keys, the video slot role, `machdep.piano_dpu_yuv` 0/1 at run time) and by PianoDpu (`PianoDpuVideoRequest`, the MM0 video vote). With 0 every published key, flip register write and vote is that of the image without it. PianoDpu reads only the boot-arg: the sysctl stops or re-enables the NativeGopDisplay side |
| `piano-dpu-pipeline=1` | 0 | NativeGopDisplay's side of the flip path: a queued swap waits for the GPU sequence read when it was queued; live off-control `machdep.piano_dpu_pipeline`. PianoDpu itself is unchanged (one flip per latch). See [native-gop-display.md](native-gop-display.md) §3 and [the swap pipeline](m120-throughput.md#swap-pipeline-2026-11-29). |
| `piano-dpu-cadence=S` | 0 | two lines every S s of flips, each under the console's 256-byte line: `cadence N:` latched-flip interval percentiles and bands (<=9.5, 9.5-12.5, 12.5-18, 18-26, 26-35, >35 ms), new frames per second; `cadence N cpu:` the clean, the latch wait, the CPU part (map + clean) and the arrival (request after the previous latch: a late frame vs a slow flip) percentiles; the presented cadence of the 120 Hz contract (`native-gop-display-120`) |
| `piano-dpu-watch=S` | 10 | the fault/underrun check while a surface is on the panel (0 off; nothing wakes while the boot framebuffer is) |
| `native-gop-display-cursor-plane=0\|1` | 1 | DMA4 cursor on the qualified built-in flip route. Root can set `machdep.native-gop-display-cursor-plane` to 0 or 1 while running. |
| `piano-dpu-smmu=N` | 2 | 0 skip the SMMU; 1 global pages; 2 also the bank's registers (required for flip startup); 3 also walk the bank's translation (loads from the boot loader's table memory: opt-in; with it B1b may take over a bank the boot loader translates) |
| `piano-dpu-measure=MS` | 1000 | the frame-counter interval (20..10000) |
| `piano-dpu-delay=S`, `piano-dpu-repeat=S`, `piano-dpu-samples=N` | 0, 0, 3 | wait first; re-measure every S s, N times (after WindowServer starts, across display sleep) |
| `piano-dpu-refresh=plan\|60\|120\|auto` | off | B1c (needs `piano-dpu` >= 1): plan = the verdict and the twelve stores logged, nothing written; 60/120 = switch once at the start; auto = the idle policy (NativeGopDisplay reports swaps with the same argument) |
| `piano-dpu-modes=1`, `=120` or `=144` | 0 | M3 verifies one fixed internal timing. `=1` selects 60 Hz. `=144` qualifies 144 Hz after the MM0 vote. Leave `piano-dpu-refresh` unset. [M3 qualification](dpu-m3.md) · [MM0 analysis](dpu-m3-bandwidth.md) |
| `piano-dpu-refresh-db=0\|1` | 1 | the DSI timing shadow: 1 DB mode +0x1e8 and flush +0x1e4, 0 TOTAL written directly |
| `piano-dpu-refresh-test=N` | 0 | first N round trips 120 → 60 → 120, a second at each rate; stops at an anomaly |
| `piano-dpu-refresh-idle=MS`, `-burst=N`, `-window=MS`, `-dwell=MS` | 1000, 2, 250, 200 | the policy |
| `piano-dpu-idle-refresh=N` | 1 with the built-in presentation pair, otherwise 0 | §4.8 idle refresh under `piano-dpu-modes=120`: bit 0 display off → `dark_hz`, bit 1 lit static → `idle_hz`, bit 2 burst rule, bit 3 content rate (60 Hz at <= 60 swaps/s); live through `machdep.piano_dpu_idle_refresh` |
| `piano-dpu-cold=0` | 1 | 1: system sleep takes the panel's and the MDSS's power (`DpuCold.h`). 0: the panel's sleep commands only, and the kernel then never asks for the system state (k27 0228, [power.md](../power.md) §3.8) |
| `piano-dpu-idle-hz=HZ`, `-idle-dark-hz=HZ`, `-idle-ms=MS`, `-idle-deep-ms=MS` | 60, 30, 1100, 0 | its parameters (a 120 Hz VFP-family rate 10..120; 100..600000 ms; 0..600000 ms), live through the matching `machdep.piano_dpu_idle_*` |
| `piano-dpu-pcc=1` | 0 | B1d: the PCC as found written once (`swap_set_color_matrix` is only logged by NativeGopDisplay, the ICC blocks are declined) |
| `native-gop-display-night-shift=1` | 0 | M4 location-9 matrix in the panel pipes' UCSC, brightness correction on DSPP0/1 (§4.4.1) |
| `piano-dpu-pcc-encode=0`, `piano-dpu-pcc-negative=1` | 1, 0 | a diagonal as sent (default: linear → encoded); negative coefficients as two's complement (default: clamped) |
| `piano-dpu-pcc-test=R,G,B` | none | a test diagonal in thousandths written as the PCC's values after the start (0..4000 each) |
| `piano-dpu-panel=0\|1` | on | the panel's light sleep (DCS 28/10, wake 11/29) with the engines running; given as `=1`, M5a: engines and scanout fetch stop too, with `piano-backlight=2` and the configured touch driver |
| `piano-dpu-panel-engines=0`, `piano-dpu-panel-hs=1` | 0 (1 when `piano-dpu-panel` is given), 0 | DCS only (engines keep running); DCS in high speed |
| `piano-dpu-panel-test=N` | 0 | Standalone `piano-dpu=1` test, N cycles of 5 s asleep and 5 s awake. Use display power for flip-mode qualification. |
| `piano-dpu-snapshot=1` | 0 | B1 milestone 1 (`DpuSnapshot.h`, `DpuSnapshot.cpp`): `sudo sysctl -n machdep.piano_dpu_snapshot` reads the path's registers at the call (loads only, behind the survey's gate; root; at most once per 100 ms): CTL, INTF1/2 timing, engines and counters, both DSI controllers' TOTAL/ACTIVE, timing-shadow words, command path and clock/lane state, the DSPPs' PCC/GC, the live mode classified against `DpuModes.h` and each mode's 144/120/90/60 Hz words, B1c's VFP verdict; each line also on the console (`PianoDpu: snap: ...`) |
| `piano-dpu-clkread=1` | 0 | Enables the root snapshot with MDP RCG/PLL0 rates, display CRM configuration and RPMh read responses for apps DRV-2 MM0/SH0/ACV/MC0 and MMCX/MXC. [SM8750 readback](dpu-clkread.md) |

The handoff requires a fresh, full-panel slot 0 submission, a verified linear BGRA or UBWC layout and a producer lease for
the exact backing and rendered revision. PianoA830 certifies the swap's fence in the current producer epoch and that no job may still write it, and excludes writes
and cache changes to the leased allocation. An ordinary refusal can use the flip or copy path. When retiring a known frame,
the worker can compose privately and recheck the producer before publishing the shadow.

An indeterminate flip can still hold the offered allocation. The worker presents the last complete shadow before any attempt
to decode those tiles, since the GPU can refuse their import until the display lease ends. CTL acceptance can precede the
drain on both links. During that interval the pipes can already contain the submitted UBWC program while the last confirmed
frame is linear. Retirement recognizes both programs and retains both windows until the shadow flush clears and both links have
left the old frame.

A direct window with the same surface, descriptor, length, layout, UBWC modifier and memory attribute generation can be
reused without listing pages or invalidating the TLB. A superseded window keeps its surface, descriptor and prepare. The
bounded LRU skips shown, pending and held windows. Replacement and eviction release the pin only after unmapping and TLB
synchronization.

A stage 1 range larger than a cursor window (512 pages) is invalidated with one `TLBIALL`, on both outputs, when it is mapped and when
it goes. A smaller one, and stage 2, go page by page. Each of those stores takes the hypervisor's trap, about 10 us: a panel
window's 6,679 pages took 71 ms, and 119 to 134 ms when another window had to go first (both tablets, 2026-12-31), between the GPU's
fence and the flush. The other windows' entries go with the `TLBIALL` and are walked again. `window_maps` and `window_map_us` of
`machdep.piano_dpu_present_timing` count the panel windows mapped since boot and the time they took, the evictions included.

The clean of a direct frame follows the policy of every flip (the clean, section 4.2 step 3): a write-combined backing is cleaned as
a whole once for each generation of its attributes, then a frame needs the DSB alone. An ordinary flip and a direct frame of one
window share that knowledge. This work lies between the GPU's fence and the flush, so each microsecond of it is taken from the
GPU's part of the refresh. Until GitHub #29 every direct frame cleaned all of its 27 MB there: `fence_to_flush_us` of
`machdep.piano_dpu_present_timing` read 2 to 8 ms and more for as many frames as `machdep.piano_dpu_direct_scanout` counted hits.
Nothing in that interval waits for the panel; the wait for the latch comes after the flush. The `clean:` lines count direct frames too.
What then remained, 1 to 2 ms for most direct frames, holds the GPU lease's comparison of 6,832 pages (W-203). PianoA830 now does it
once for each wiring of a surface ([producer lease](dpu-direct-scanout-design.md#a830-producer-lease)): in
`machdep.piano_gpu_busy`, `lease pages: known` counts the leases that needed no comparison and `compared` those that did. A drag
adds three `compared` for a swapchain of three surfaces. Tablet 2, 2026-12-31, four drags: 2,880 known, 69 compared.

A window holds a producer lease from the flush that stages it to the flush that replaces it, and that flush ends the lease only
with proof: none of its stores was refused, both pipes read back the new address, and both links have left the old frame (next
paragraph). Without it the leases, the pins and the panel's power stay, and the caller asks again. The next return to the shadow
that has the proof ends every lease. PianoDpu answers that return also after flips went off for the boot, and the watch leaves an
uncertain direct frame to it.

Both links have left the old frame when each is past its programmable fetch start (`DpuFlip.h`, `edgeProof`). The order in a frame,
measured on the tablet on 2026-12-01 over 3,995 latches: the last line of the picture is 2241, the fetch start (`INTF_PROG_FETCH_START`)
is in line 2243 of 2310, and there `CTL_FLUSH` clears and the vsync interrupt comes (first reading after it: line 2246 to 2278).
`FRAME_COUNT` moves only when the lines wrap, 67 lines (0.24 ms at 120 Hz) later, so 3,961 of those latches read an unmoved counter;
the other 34 were flushed between the fetch start and the wrap. A counter that has not moved therefore says nothing against the edge.

The proof has two halves. After the flush write both links were seen more than 12 lines ahead of the fetch start (12 lines are the
bound of the bonded pair), so the flush was pending for the whole of the next fetch on both. And with `CTL_FLUSH` at 0 each link is
past that start: its line is behind it, or its counter has moved and its line is not among the last 12 before the next start. The
links must be in phase at that look. INTF2 may be up to 12 lines behind INTF1, so the wait looks again after 50 us. A flush written
just before the fetch start, or behind it, gets its first half at the first lines of the next frame. Only a long still frame has no
lines to go by; there one more edge on both links after the acceptance is counted.

Until W-203 every direct frame waited for that second edge, and the copy worker and the swap's completion with it: two pictures were
never less than two refreshes apart. The first form of the proof (`2939c1471b`) asked for a moved counter at the interrupt. That was
never true, the wait slept to the next interrupt, and a drag stayed at every second refresh (71.7 pictures a second at 144 Hz). One
flip in flight is enough for a picture at every refresh, because the wait now ends at the edge and the next flush follows about 1 ms
later. `machdep.piano_dpu_present_timing` counts how the waits end: `edge_at_once`, `edge_another` (waited for a second interrupt),
`edge_late_flush` (written too close to the fetch start or behind it), and the looks that said no with the reason: `lines` (no lines
to go by), `unarmed`, `left` and `right` (that link is not past its start), `pair` (the links are not in phase).
`edge_last_no_line` and `edge_last_no_step` hold both links' line and counter step at the last no.

An ordinary flip always completed at the acceptance. What is checked after the wait (translation faults, underruns, UBWC errors) is
therefore seen for the first microseconds of the new frame's fetch only; the rest of that frame is checked with the next flip or by the watch.

A request refused before its flush leaves the display as it was: the frame shown is still served. The exception is a surface that
an older, unanswered ordinary flush can still put on the panel. That window keeps the lease the request brought, and the answer is
Indeterminate, so that the caller asks for the shadow.

After a proven return the answer is Shown whatever is found next, without a second flush. An underrun on the way is counted. A
fault that names no single output is logged, counted and cleared, as Linux's `arm_smmu_context_fault` does, and flips and the
hardware cursor go on. Left recorded, it would end every later read of both outputs on a bank whose HUPCF reads back 0. If the bank
is not known to be ours, nothing in it is touched, the windows keep their pins and flips are off for the boot. An unacknowledged
TLB invalidation keeps that one window pinned and out of use until a later window needs one, and refuses no other window.

An unclear fault under an ordinary flip still ends flips for the boot.

PianoDpu publishes one record per latched new surface through the [read-only flip ring](../tools/frametime.md#panel-side-series-the-flip-ring).

## 7. Kernel collection

`tooling/k27/build-native-piano-dpu.sh` (host tests `tests/dpu_host.cpp`: the gate and what is never loaded (VBIF, REGDMA, DSI
PHYs, the DP controller and INTF0/3, a DSI controller whose byte or pixel clock is off), the decoders, a modelled ABL path, the SMMU scan, the walk; then the objects and the import check). PianoDpu is in
`configs/k27-native-kexts.txt`, so every `build-native-image.sh` links it. B1b: `DpuSmmu.h` (the bank, the table, the windows),
`DpuFlip.h` (the engine), `DpuFlip.cpp` (the kernel side), `PianoDpuFlipClient.h` (NativeGopDisplay's interface); host tests
`tests/dpu_flip_host.cpp` against models of the DPU (shadow and latched pipe registers, CTL_FLUSH pending to the next frame, TOP
INTR, the frame counter, every rect's first and last pixel fetched through the SMMU each frame), the SMMU (bank registers, a TLB only
TLBIALL empties, the walk of DRAM, SEP and level-0 faults, FSR/FAR) and RAM (only cleaned lines reach the walker): the table layout
and descriptors (both stages), the plan for every route and bank kind, the enable and its undo, the bank-on take-over, all four
steps, the service (windows, LRU, TLB invalidation on eviction, every refusal, the clean policy, the alpha bit, multirect, a VIG1 by
address), the reverts, the interrupt, the summary; mutations (no TLB sync on eviction, no clean of a table) fail them.
B1c-B1e: the writing slices' tests run on `tests/dpu_model.h`, a
timed register model (INTF frames and counters, CTL latches at the frame start, INTF/DSPP/DSI shadows, the DSI timing shadow at either
candidate place, the command DMA from the FIFO in the blanking, the panel halves following DCS, the store guard, fault injection):
`dpu_refresh_host.cpp` (the exact twelve stores, one frame and the line window, 100 round trips, both shadow layouts, the anomalies and
reverts, the policy and a 30 s session), `dpu_pcc_host.cpp` (S31.32 both sign conventions, the product, the gain table against
pow, S3.15 words, the stores read back by the survey's decoder, the gamma fit; the UCSC's words, its one flush with the PCC, its pipes and the colours that come out), `dpu_panel_host.cpp` (the packet, the stores and
their restore, blanking with and without the hardware's block, refusals, the sleep/wake order and timing, 50 cycles, failures).

Header variables shared between translation units (`DpuHw.h`'s `pageManagedHook` and `dramTopHook`, `VideoHw.h`'s pair): the kext is
compiled with `-fapple-kext`, which gives a C++17 `inline` variable internal linkage (kxld and the fileset KC have no weak coalescing),
so every translation unit owns a private copy. `PianoDpu.cpp` bound its copy while `DpuFlip.cpp`'s SMMU gate read its own constant
nullptr ("the DRAM top was not probed", the bank refused, every frame CPU-copied: the r5u9u boot); the host tests link with a normal
compiler, which merges the variable, so no host test can see it. Such a variable is therefore `extern` under `#ifdef KERNEL` with exactly
one definition in the kext's `.cpp` (`inline` only in the host-test branch). `tooling/k27/check-kext-header-linkage.py` enforces it: a
lint over `package/**/*.h` (no mutable namespace-scope `inline` variable outside the host-test branch; CI runs it with its self-test as
`tooling/k27/test-check-kext-header-linkage.py`) and an object check (with the pinned k27 tree: `nm -m` of `DpuFlip.o`, `PianoDpu.o`
and `PianoVideo.o` must show the hooks as an undefined external reference there and one external definition in the owner).

## 8. Hardware test plan (RAM boots; B1a and B1c's plan unattended, the rest attended)

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-dpu=1" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-dpu1 && cp -R out/ram out/ram-dpu1
python3 tooling/native/usb-console.py --capture 1000 &   # then: tooling/native/native-loop.sh out/ram-dpu1/boot-piano-macos-ram-A-bundled.img
grep -a "PianoDpu" logs/usb-console/<newest>-port0.txt
```

**B1a expected** (seconds after the kext starts; nothing changes on the panel; `...` = values to record):
```
PianoDpu: start: piano-dpu=1 smmu=2 measure=1000 ms delay=0 repeat=0 samples=3 (MDSS 0xae00000, DPU 0xae01000, DSI 0xae94000/0xae96000)
PianoDpu: level 1: loads only, nothing written
PianoDpu: stage 1: clock gate: GCC display AHB, DISPCC MDSS GDSC / AHB / MDP (read only)
PianoDpu: clocks: gcc disp ahb ........ (enable 1, hw gating ., clk-off .: running|hardware-gated, idle) hf-axi ........ (clk-off 0)
PianoDpu: clocks: dispcc mdss gdsc 8....... (on) ahb ... non-gdsc-ahb ... mdp ... vsync ... pclk .../... byte .../... esc0 ...
PianoDpu: clocks: mdp rcg cmd ... cfg ... (source N, divider ...)
PianoDpu: gate: MDSS powered, AHB and MDP clocks on
PianoDpu: stage 2: MDSS, DPU and DSI registers (read only)
PianoDpu: pipe VIG0 rect 0: 1600x2136 @0,0 -> 1600x2136 @0,0 addr fc800000 stride 12800 format ........ unpack 03020001 'BGRA' ... [splash at 0,0]
PianoDpu: pipe VIG1 rect 0: ... [splash at 1600,0]              (or one DMA pipe with rect 0 and rect 1: multirect)
PianoDpu: ctl0: video mode, group 15, intf INTF1+INTF2 (master 00000002), lm LM0+LM1, pipes ..., dsc 03, merge3d 00, ...
PianoDpu: lm0: out 1600x2136 ...; stage N: VIG0 rect 0 ...     lm1: ... (right of a split pair) ...
PianoDpu: dspp0: pcc off|on ... ; gc off|on ...                (dspp1 the same)
PianoDpu: dsc0 enc0: ... (video) conf ... (bpc 10, bpp 8.0, block-pred on, v1.1) picture 1600x2136 slice 800x24, input pingpong ...
PianoDpu: intf0 and intf3 (DP): not read (nothing drives DP)
PianoDpu: intf1 INTF1 (DSI0): engine on; htotal 576 (hsync 16 hbp 16 active 427 hfp 117) vtotal 2310 (vsync 2 vbp 104 active 2136 vfp 68); ...
PianoDpu: dsi0: ctrl ........ (on, video, 4 lanes, clock lane) ...: Ubuntu's 120 Hz mode (full-panel HFP 234, vtotal 2310); compression on ...
PianoDpu: panel id gpio100: cfg ... io ... -> p81 42-02-0a (rate-group registers B3 then B2)     (or 35-02-0b, B2 then B3)
PianoDpu: SMMU scr0 ... idr1 60000053: 127 stream-match groups, 83 banks, 128 pages
PianoDpu: SMMU group N smr 80020800 (id 0x800 mask 0x2) s2cr ........ (translate, bank 2) cbar ........ (stage 1, stage 2 bypass) ...
PianoDpu: SMMU bank 2: sctlr ........ (translation off|on, ...) tcr ... ttbr0 ... mair0 ... fsr 00000000
PianoDpu: refresh: intf1 frames A -> A+120 in 100xxxx us: 120.0xx Hz (INTF pixel clock ~159667 kHz); line ...
PianoDpu: path: VIG0+VIG1 (2 rects) from the splash, stride 12800 -> ctl0 (video, 1 CTLs on the DSI INTFs) -> LM0+LM1 (staged: yes) -> dsc 03 -> INTF1+INTF2 (dual DSI); 120.0xx Hz measured
PianoDpu: zero-copy: flip = the SRC address of VIG0+VIG1 (both rects when multirect) + ctl0 FLUSH 00000003 (no START in video mode); format takes a 'BGRA' IOSurface as is ...
PianoDpu: zero-copy route: 0x800 -> a stage-1 bank with translation off (IOVA = PA): ShengUfs's recipe applies ...   (or: translation on ...)
PianoDpu: summary: pipes ... stride 12800 ctl0 lm LM0+LM1 intf INTF1+INTF2 dsc 03 video 120.0xx Hz smmu bank-off bank 2 panel p81 ...
PianoDpu: stage 5: done
PianoDpu: done: N MMIO loads, 0 stores; P pages mapped, 0 map failures
```
The pipe names, alpha, timing numbers and route are what B1a is for: the INTF's compressed width (427) and wide-bus split are
inferred from Linux and may read differently. Failure lines: `gate: MDSS AHB clock off: ...` or `gate: GCC display AHB clock off: ...` (nothing of MDSS read: B1a with
the AHB vote, below), `dsi1: not read (its byte clock ... or pixel clock ... is off)` (the
slave link's clocks are not where Linux has them: record the CBCRs), `refresh: intf1 frame counter did not move ... disabled` (counters
off: the refresh then comes from B1b's vsync interrupt), a hang before `stage 2` lines (an ungated block: report the last line).
With a `bank-on` route, run once more with `piano-dpu-smmu=3`: `walk: iova 0xfc800000 -> pa 0xfc800000 ... (identity)`.

**B1a with the AHB vote** (`piano-dpu-ahb-vote`, 2026-11-12, queue5 P13; `DpuAhbVote.h`). dpu1 and dpu-c0 stopped at
`gate: GCC display AHB clock off` with the CBCR at 0x88000003 (§2 Clocks): the software vote the plan was to write is already
there, the branch is hardware-gated. `piano-dpu-ahb-vote=1`: CLK_ENABLE set if clear (none on the tablet), under PianoA830's GCC
vote lock (`sm8750_gcc_vote_owner`, tag "DPU1"), then the gate's GCC check by Linux's rule (enabled + hardware-gated = on);
DISPCC's GDSC/AHB/MDP stay strict. `=2`: also HW_CTL cleared (the branch forced on), the strict rule then wants CLK_OFF clear
within 500 µs before any DISPCC load; the bits it changed are set back after the survey (kept for the boot with `piano-dpu=2` or
a writing slice). Without the argument level 1 stores nothing. Neither bit can stop the scan-out (inferred: the pixels come over
hf-axi and DISPCC's MDP clock; this branch is the register interface and the vote only makes it run more): unattended, the panel
stays lit; the failure mode is a stall on the first DISPCC load, which the Gunyah watchdog or `piano-reset-after` resets into ABL
fastboot (`piano-reset-to=bootloader`).
```sh
# unattended, 5 minutes; then the same with piano-dpu-ahb-vote=2 only if =1 stops after its "clocks: gcc" line
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-dpu=1 piano-dpu-ahb-vote=1" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-dpu-ahb1 && cp -R out/ram out/ram-dpu-ahb1
```
Expected, then B1a's lines from `stage 2` on:
```
PianoDpu: level 1: loads only, but piano-dpu-ahb-vote=1: GCC_DISP_AHB_CBCR (GCC 0x27004) enable set if clear, under the GCC vote lock, before the survey
PianoDpu: stage 1: clock gate: piano-dpu-ahb-vote first (GCC_DISP_AHB_CBCR, under the GCC vote lock), then GCC display AHB, DISPCC MDSS GDSC / AHB / MDP (read only)
PianoDpu: ahb vote 1: GCC_DISP_AHB_CBCR 88000003: already enabled (the boot's vote); nothing written; enabled and hardware-gated: on by Linux's rule
PianoDpu: clocks: gcc disp ahb 88000003 (enable 1, hw gating 1, clk-off 1: hardware-gated, idle) hf-axi 08200001 (clk-off 0)
PianoDpu: clocks: dispcc mdss gdsc 8....... (on) ahb ........ ...
PianoDpu: gate: MDSS powered, AHB and MDP clocks on
PianoDpu: stage 2: MDSS, DPU and DSI registers (read only)
...
PianoDpu: done: N MMIO loads, 0 stores; P pages mapped, 0 map failures
```
With `=2`: `ahb vote 2: GCC_DISP_AHB_CBCR 88000003 -> wrote 88000001 (hw gating off) under the GCC vote lock (1 tries); now
08000001 after N us: passes the gate's rule`, at the end `ahb vote 2: undone after the survey: GCC_DISP_AHB_CBCR 88000003 (found
88000003)` and `done: ... 2 stores (piano-dpu-ahb-vote's, GCC_DISP_AHB_CBCR only)`. Failure meanings: the console stops after
the `clocks: gcc` line (a DISPCC load stalled: the hardware gating does not wake on an access from this master; report it, try
`=2`); `gate: MDSS GDSC off` or `MDSS AHB clock off` (DISPCC read fine, its own branches are off under XNU: DISPCC 0x80b0's enable
is the next one-register vote, a later image); `does NOT pass the gate's rule` with `=2` (forcing does not start it: its parent is
off); `the GCC vote lock stayed taken` (another kext held it 50 ms: nothing written, run again).

**B1b flip service.** The serving profile runs the boot reflush and SMMU checks during startup.

```sh
# step 4: the desktop through flips, 30 minutes ('BGRA' frames need vmm-present 0); since 2026-11-12 NativeGopDisplay's flip mode is
# on by itself with piano-dpu=2 piano-dpu-flip=4
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=2100 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-dpu=2 piano-dpu-flip=4" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-dpu2-4 && cp -R out/ram out/ram-dpu2-4
# or step 4 on the desk-dev desktop (its arguments are 959 bytes; these 29 more stay under DarwinBoot's limit)
DESK_RTC_OFFSET=... DESK_EXTRA="piano-dpu=2 piano-dpu-flip=4" tooling/k27/build-desktop-images.sh desk-dev
grep -a "PianoDpu\|NativeGopDisplay: flip" logs/usb-console/<newest>-port0.txt
```
(`...` = values to record; the latch times are anywhere from a few µs to one frame, 8.3 ms at 120 Hz.)

On the serving profile, NativeGopDisplay
finds PianoDpu at its first swaps. Pass: the desktop shows (login, cursor), the cursor blinks, a dragged window does not tear,
NativeGopDisplay's periodic line shows `N swaps flipped ..., 0 copied` and its copy count near 0, CPU idle near 0 with a blinking
cursor, the summary's vsync interrupt count grows only while something moves, 30 minutes without a `revert:` line. Then once with
`PIANO_VMM_PRESENT=1`: every swap refused as `format` and copied, the desktop as before.
```
PianoDpu: B1b: serving flips: 4 windows, clean 1, latch timeout 50 ms, watch 10 s,
          vsync interrupt
NativeGopDisplay: flip mode: each frame offered to PianoDpu (piano-dpu=2 piano-dpu-flip=4), copied
          when refused; a swap completes once on the panel
NativeGopDisplay: flips through PianoDpu: a 'BGRA' swap is shown by the DPU itself, the others are copied
PianoDpu: flip 1: 3200x2136 row 12800 -> window 0 iova 0x10000000 (mapped now), clean .... us, ctl0 flush 00000003 latched in .... us
          (1 vsync interrupts)                                                     (the first 8 flips, then:)
PianoDpu: flips: N in the last 60 s (N in all: latch mean ... us max ... us; ... shown again; ... maps mean ... us; ... cleans mean ...
          us; ... back to the boot framebuffer); refused: format 0 planes 0 size 0 stride 0 align 0 memory 0 slots 0 clean 0
          off 0; copies avoided N, CPU time saved ~... ms (copies at ... us mean minus ... ms of flip work); vsync interrupts N (live);
          state serving                                                            (at most once a minute, when anything happened)
NativeGopDisplay: flip mode: N swaps flipped (no copy, no refresh copies), M copied (PianoDpu refused them or is not serving)
PianoDpu: clean: shown N maps N evictions N passes N init N renewed N skip N failed 0
PianoDpu: clean: fallback handoff N unknown-mode N mode N generation N attrs N backing 0 init-clean 0
PianoDpu: clean: pixel-us N check-us N
PianoDpu: cursor route: verified N after-flip N mismatched N
```
Record: the latch mean/max, the clean mean (the CPU cost of a clean of up to 27 MB by VA), the maps count (WindowServer's swap chain
length). In the clean lines `init` counts the first walk of a window, `renewed` the walks after the kernel changed an attribute,
`skip` the frames that needed one DSB, and `check-us` the time of the walks and of reading the generation. `fallback` counts the frames
that were cleaned row by row, by reason: the producer still drawing, a cache mode that is unknown or not write-combined, no generation,
a page that is not write-combined. Failure lines: `NativeGopDisplay: flip refused (...)` (the first 8, with the reason), `revert:
...` then `B1b off for the boot: ...` (the copy from then on), `SMMU fault at a flip: fsr ... far ..., the panel's` (or `the external output's`, or `owner unclear`) / `flip: underrun ...` / `watch:
...`, `vsync: 3 waits of 10 ms in a row with no interrupt ...: polled from now on`. On a qualified route, the periodic line's
`plane_swaps` and `plane_moves` grow with the pointer visible and the copied and cursor-forced counts stay flat. See the step-5
probe in §4.2.6 for the geometry and the boot comparison.

B1c, B1d, B1e: below (§8.1-8.3).

Every image of B1c-B1e is built like B1a's, with its arguments in `PIANO_EXTRA_ARGS` after `piano-dpu=1`, and copied away (each build
rewrites `out/ram`); `build-ram-images.py` refuses a command line over DarwinBoot's 1023 bytes, so keep each image to its own slice.
The survey's lines (B1a above) come first in every run; the slices start after its `stage 5: done`. `...` = values to record. They
are tested at `piano-dpu=1`. With `piano-dpu=2`, the slice and flip threads share the CTL transaction lock.
The B1c refresh transaction also checks INTF underrun status.

```sh
img() { PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=${2:-300} PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-dpu=1 $3" \
          tooling/k27/build-native-image.sh && rm -rf "out/ram-dpu-$1" && cp -R out/ram "out/ram-dpu-$1"; }
img c0 300  "piano-dpu-refresh=plan"                          # B1c, unattended: nothing written
img c1 300  "piano-dpu-refresh=60"                            # B1c, attended: switch once, stay at 60
img c2 600  "piano-dpu-refresh=120 piano-dpu-refresh-test=50" # B1c, attended: 100 switches
img c3 900  "piano-dpu-refresh=auto piano-backlight=2"        # B1c, attended, desktop: the policy
img d0 900  "piano-dpu-pcc=1"                                 # B1d-0, attended, desktop: what Night Shift calls
img d1 300  "piano-dpu-pcc=1 piano-dpu-pcc-test=1000,1000,500" # B1d, attended: a visible tint
img e0 300  "piano-dpu-panel=1 piano-dpu-panel-test=3"        # B1e, attended: 3 sleep/wake cycles, backlight left on
img e1 1800 "piano-dpu-panel=1 piano-dpu-pcc=1 piano-dpu-pcc-test=1000,1000,500 piano-backlight=2 piano-usb-shell=1"   # B1e + B1d persistence
```
Run each as B1a (`usb-console.py --capture`, `native-loop.sh out/ram-dpu-<name>/boot-piano-macos-ram-A-bundled.img`), then
`grep -a "PianoDpu\|NativeGopDisplay: \(PianoDpu\|display\|swap_set\|set_gamma\)" logs/usb-console/<newest>-port0.txt`.

### 8.1 B1c refresh

**c0** (plan; nothing on the panel changes, no store):
```
PianoDpu: slices: piano-dpu-refresh=plan pcc=0 panel=0 (B1c/B1d/B1e: these write; the survey above stays read only)
PianoDpu: stage 5: done                                                        (the survey's last lines)
PianoDpu: slices: path: ok; ctl0 (top f0000000 intf 6 master 2) lms 03 dspps 3; intf1 en 1 status 1 frame ..., intf2 en 1 status 1 frame ...
PianoDpu: refresh: plan only (nothing written); now 2310 lines (120 Hz); DSI timing shadow: SunUEFI's (mode +0x1ec, flush +0x1e8); policy idle 1000 ms, burst 2 in 250 ms, dwell 200 ms; the path takes a VFP switch
PianoDpu: refresh: link 0: intf1 config ........ hsync 02400010 period 00144d80 (htotal 576 vtotal 2310) counters 3; dsi0 total 0905023f (vtotal 2310) shadow words ........ ........ ........
PianoDpu: refresh: link 1: intf2 ... (the same) ...; dsi1 total 0905023f (vtotal 2310) shadow words ...
PianoDpu: refresh: plan to 60 Hz, inside INTF1 lines 200..2000 of one frame: 0xae941ec=00000001 0xae9402c=120b023f 0xae941e8=00000001 0xae961ec=00000001 0xae9602c=120b023f 0xae961e8=00000001 0xae3600c=00289b00 0xae3700c=00289b00 0xae16110=00000006 0xae16018=80000000; after the latch 0xae941ec=00000000 0xae961ec=00000000
PianoDpu: slices: serving (refresh off, pcc off, panel off)
```
The INTF's 576-clock line and the DSI's 576-pixel link line are B1a's inference (compressed, wide bus); the plan uses whatever the
registers hold. Record the three `shadow words` per link: they say where the timing shadow is (a DB-mode word reads 0 or 1). A
refusal instead of `the path takes a VFP switch` (`programmable fetch is on`, `a DSI TOTAL does not match`, `INTF vtotal is neither
2310 nor 4620`) means no switch image is run until the survey explains it.

**c1** (60 Hz once): the same start, then (the panel must not flash, go grey or tear; touch keeps working):
```
PianoDpu: refresh: 60 Hz; now 2310 lines (120 Hz); DSI timing shadow: SunUEFI's (mode +0x1ec, flush +0x1e8); ...; the path takes a VFP switch
PianoDpu: refresh: 2310 -> 4620 lines (60 Hz, piano-dpu-refresh=60): ok in ... us: latched in ... us (< 8400), 12 stores, line window 1 of 3; measured 59.9.. Hz (frames 1./1. in 2..... us, lockstep); periods 00289b00/00289b00 dsi totals 120b023f/120b023f; switch 1
PianoDpu: slices: serving (refresh fixed, pcc off, panel off)
```
and the survey's repeated samples (add `piano-dpu-repeat=10`) read `60.0.. Hz`. Failure lines: `refresh: 2310 -> 4620 lines (60 Hz,
...): ANOMALY: <why>; switched back, verified` then `refresh: off for this boot` (the panel back at 120 Hz): `an INTF underran` or
`the measured refresh is not the expected one` (those runs drove the DSI shadow at SunUEFI's place, 4 bytes off); `CTL_FLUSH bit
31 did not clear within 60 ms` → the CTL latch is not what msm says (report the line); `... SWITCHED BACK BUT THAT FAILED TOO` → a
grey or torn panel until `piano-reset-after`. The touch: with the panel at 60 Hz, `piano-touch=2` keeps reporting (watch it once).

**c2** (100 switches): 100 `refresh: ... ok` lines (the first 50 and the 100th are logged) and
`PianoDpu: refresh: test: 100 of 100 switches ok in ... s`; then `already 120 Hz`. Pass: no visible flicker beyond the rate change,
no anomaly.

**c3** (the policy on the desktop): `NativeGopDisplay: PianoDpu callouts: frames shown (piano-dpu-refresh=auto)`, `NativeGopDisplay:
PianoDpu service found: PianoDpu`, then about a second after the desktop settles `refresh: 2310 -> 4620 lines (60 Hz, idle): ok ...`,
on a scroll or a window drag `refresh: 4620 -> 2310 lines (120 Hz, swaps): ok ...`, and with only the cursor blinking it stays at 60.
`ioreg -l | grep piano-dpu-refresh-hz` follows. Every 10 minutes: `slices: alive: refresh 60 Hz (N switches, 0 failed, N swaps); ...`.

### 8.2 B1d Night Light

**d0** (B1d-0, the desktop; toggle Night Shift: System Settings → Displays → Night Shift → Turn On Until Tomorrow, slider warm):
```
NativeGopDisplay: PianoDpu callouts: colour matrices and gamma tables (piano-dpu-pcc)
PianoDpu: pcc: piano-dpu-pcc=1, dspp mask 3 (LMs 03), found off; encode diagonals to the encoded space, negative clamped to 0; macOS's matrices go in place of it
PianoDpu: pcc: base [1000 0 0 | 0 1000 0 | 0 0 1000] (thousandths, [output][input])
PianoDpu: pcc: the identity (no visible change) -> dspp mask 3: ok; latched in ... us, 23 stores (0 refused), 0 negative clamped, 0 saturated; words R 08000 00000 00000 G 00000 08000 00000 B 00000 00000 08000; apply 1
... then one of:
NativeGopDisplay: swap_set_color_matrix #1 (call N): function F arg 0x..: 0000000100000000 0000000000000000 ... | ... | ... 0000000100000000
PianoDpu: pcc: matrix call 1: function F arg 0x..: (the same words): taken
PianoDpu: pcc: macOS's matrices [1000 0 0 | 0 9.. 0 | 0 0 7..] (thousandths, [output][input])
PianoDpu: pcc: macOS's matrices -> dspp mask 3: ok; latched in ... us, 23 stores ...
... or:
PianoDpu: pcc: gamma call 1: 771 words: ok (worst deviation from scaled ramps N/1000)
```
The point is the raw bytes: the identity must read as `0000000100000000` on the diagonal (S31.32) for the matrix path; any other
shape (32-bit words, 16.16, a header) is reported and DpuPcc.h's decoder follows it. Night Shift's matrix (if it comes this way) should
be a diagonal with R ≈ 1000; the panel then warms on both halves equally. The gamma line belongs to an ICC curve block. `matrix call
...: a word is outside +-4.0 read either way` means the layout is not S31.32.

**d1** (a visible tint without macOS): the identity line, then `pcc: test (piano-dpu-pcc-test) [1000 0 0 | 0 1000 0 | 0 0 500]` and
`pcc: the test diagonal -> dspp mask 3: ok; ... words R 08000 00000 00000 G 00000 08000 00000 B 00000 00000 04000; apply 2`. Pass: the
whole panel yellower, both halves the same. `CTL_FLUSH bit 29 did not clear within 60 ms` or `a PCC word did not read back`: the
DSPP is not in ABL's path (the survey's dspp lines say what was found); `pcc: off for this boot after 3 failed writes`.

### 8.3 B1e panel sleep

**e0** (no desktop needed; the backlight stays on, so the panel is lit black for 5 s three times):
```
PianoDpu: panel: dsi0 command path: ctrl ........ status ........ fifo ........ cmd-dma ........ dma1 ........ length ........ trig ........ (dma trigger 4 software, DMA blocked within the frame) intr ........ tpg 00000000 ack ........
PianoDpu: panel: dsi1 command path: ...
PianoDpu: panel: piano-dpu-panel=1: sleep with the display (low-power DCS, then the timing engines stopped); nothing of the panel's reset or supplies is touched
PianoDpu: panel: sleep (DCS 28/10, master-first CTL handoff): ok (step 5); dcs 28 sent in ... us, 10 sent in ... us; engines intf1 ... us intf2 ... us status 0/0; at 0/2./12./13. ms
PianoDpu: panel: wake (DCS 11/29, bonded route and timing): ok (step 3); dcs 11 sent in ... us, 29 sent in ... us; engines intf1 ... us intf2 ... us status 1/1, counting in lockstep; at 0/0/12./13. ms
PianoDpu: panel: test cycle 1 of 3 done                                         (three times)
```
Pass: the picture goes black, comes back whole (no garbled frame, both halves aligned) each time; the survey's samples
(`piano-dpu-repeat=2`) show the INTF1 counter stopped while asleep (sample during the 5 s). The DSI command path line answers open
question 8 (`(dma trigger 4 software, ...)`; `no block: triggered in the front porch` works too). Failure lines: `sleep ...: DSI1's
command DMA did not finish within 50 ms (step 1)` (the FIFO route does not take the command: nothing else was done; report the
command-path lines), `the master did not stop both timing engines within 40 ms (step 3)`, `the slave handoff did not flush (step 4)`, `wake ...: a timing engine
did not report running within 50 ms (step 4)`. With NativeGopDisplay, capture the one `using backlight-only power for this boot` line and verify that subsequent display-power events still run.

**e1** (with WindowServer, 50 cycles: `pmset displaysleepnow` in the root shell, wake with `piano-input.py key shift`):
`NativeGopDisplay: display off` → PianoBacklight's `backlight OFF` lines and `PianoDpu: panel: sleep (...): ok (step 5)`. At the wake
`NativeGopDisplay: display on` → `panel: wake (...): ok`, `pcc: re-applied at the wake [1000 0 0 | 0 1000 0 | 0 0 500]` and its
apply line, then the backlight. Check that the tint survives every wake, touch and keyboard work, and the frame appears whole.

### 8.4. M5a display sleep qualification

The daily display-power callback blanks the KTZ8866 backlight while INTF1 and INTF2 continue scanning the active framebuffer. M5a uses the existing `piano-dpu-panel=1` opt-in to stop fetch at that boundary. The path is WindowServer and IOKit power → NativeGopDisplay's gated power callback and copy worker → PianoBacklight and PianoTouch → PianoDpu's panel sequence → dual DPU INTF and DSI video → NT36532. Pending swaps stay in the display's retained job queue until scanout can latch them again.

The y12m qualification failure occurred before the first DCS command. INTF1 and INTF2 were scanning, programmable fetch was enabled,
and subsequent M1 snapshots showed the frames and lines advancing with `count-en 0/0`. The slice requested the Linux enable bits
and interpreted their zero readback as proof that the counters had stopped. It then advertised panel readiness after disabling
M5a, so requests returned `kIOReturnIOError` from the worker and the engines stayed on in all ten cycles.

The y12o trace captured the next failure after the readiness fix. INTF2's enable request read back zero, yet the live status and counters showed
that it kept scanning with INTF1 for the entire 40 ms stop timeout. The stop sequence now follows Ubuntu's shared-CTL handoff and
restores the inherited route on wake. The row-by-row decode, reference comparison and fix-image gate are in the
[M5 analysis](dpu-m5-analysis.md).

Counter setup comparison for the Ubuntu v1.4.0 kernel (`83f0f89bed14`) and UniXNU-sheng (`00ba909`)

| Reference | PianoDpu path | Comparison |
| --- | --- | --- |
| `dpu_encoder_phys_vid.c:317,467` and `dpu_hw_intf.c:243–259` program video timing, including `INTF_FRAME_LINE_COUNT_EN = 3` at `+0xa8` | `DpuSlices.cpp:754–775` initializes panel counters after `readPath` validates the clocks, active CTL and both video links. `DpuSlices.h:255–264` uses the same enable value on INTF1 and INTF2. | Same counter register and value. Piano inherits a running video mode and issues only the missing counter enables. |
| `dpu_hw_intf.c:326–344` reads live frame and line counts when the timing engine is active. `ShengDpuObservation.c:24–34,64–67` records the counters and their enable bits in a read-only observation. | `DpuSnapshot.h:58–70` and `DpuSlices.h:103–116` read the live counts and raw enable bits. `DpuFlip.h:335–357` waits on CTL flush, with vsync for notification. | Same observation. Snapshot and flip paths leave the counter controls to the writing slice. M5a gates on measured progress on both links. |
| `dpu_encoder_phys_vid.c:235–253` and `dpu_hw_intf.c:284–305` set the programmable fetch start and CONFIG bit 31. `dpu_hw_intf.c:275–282` controls timing-engine enable independently. | `DpuPanel.h::programFetch` and `startEngines` handle fetch and timing on sleep and wake. | Same separation. Counter initialization leaves fetch, timing and CTL flush words untouched. |

| Reference | B1e baseline | M5a |
| --- | --- | --- |
| `drm_panel.c:764–862` blanks after notifying touch and enables the backlight before notifying touch | `NativeGopDisplay::do_power_state_change_gated` posts a backlight request in both directions before the panel request | Blank promptly at the logical display-off, then confirm both ICs and touch are quiet before DCS. Release the backlight only after the panel can display a frame. |
| `nt36532e-thp/core.c:621–658` quiesces touch SPI before panel disable and starts it after panel enable | `PianoTouch::powerStep` mutes reporting and still reads announced frames | Park touch transfers before DCS and release the touch worker once video is ready. |
| `panel-novatek-nt36532.c:169–198,821–853` sends display-off, waits 20 ms, sends sleep-in, waits 100 ms, then powers down | `DpuPanel.h::panelOff` uses the same DCS sequence | Keep the command order and retain reset, power and PHY state for light sleep. |
| `dpu_encoder_phys_vid.c:611–663` and `dpu_encoder.c:1385–1421,1450–1462` drain and stop the master, verify both effective stops, then reset, remove INTF1 and submit the slave route | `DpuPanel.h::panelOff`, `stopEngine`, `resetPanelCtl` and `submitPanelRoute` use the same order and retire the prior flush and a live master frame with polls | Same handoff. Native uses STATUS and raw counter freeze as the stop proof for the inherited display. |
| `dpu_encoder.c:1476–1498,2433–2457` waits for the slave's independent stop, then unbinds and flushes the empty CTL | `DpuPanel.h::panelOff` verifies both requests are off and the counters are frozen, then clears programmable fetch | Different cleanup. Native retains the slave route and all pixel resources for light sleep. |
| `dpu_hw_intf.c:285–305` sets FETCH_START before setting CONFIG bit 31 | B1e only stops and starts timing | Save both live fetch configurations, clear their enable bits for sleep and restore the saved starts and enable state before the wake flush. |
| `dpu_encoder.c:1862–1919` submits a shared flush once and `dpu_encoder_phys_vid.c:668–683` enables timing afterward. `panel-novatek-nt36532.c:652–654` sends sleep-out, waits 120 ms, then sends display-on | `DpuPanel.h::startEngines` restores the saved route and fetch, waits for the shared flush, then starts the pair. `panelOn` in y12p sent wake DCS after lockstep. | Same flush-before-enable order. Current M5a resets both hosts and sends 11 and 29 in LP command mode with the INTFs stopped. It then restores the original CTL before enabling timing and replays PCC before releasing the display-power clients. |

RAM-boot read list for the lead session

1. Use the daily flip profile on a volatile Data RAM boot with `piano-dpu-panel=1 piano-dpu-snapshot=1`. Record the boot args, DPU flip-serving line, `panel: INTF counters` (raw enable values before and after the enable request, plus the motion verdict), and `slices: serving` with `panel on`. Take two awake `sudo sysctl -n machdep.piano_dpu_snapshot` reads and record both backlight IC states. Verify both frame and line counters move with both engines running. A zero enable readback is acceptable with observed motion. If the live check fails, capture the `panel: sleep refused` line and verify the backlight-only wake, with both engines still running. Use a matched default-off run as the power control.
2. With a working desktop and the C920 capturing continuously, start with ten cycles of `pmset displaysleepnow` and keyboard-cover wake. Take two snapshot reads at least 100 ms apart in each sleep after the `PianoDpu: panel: sleep` success line and before wake. Expect both INTF enable and status bits clear, programmable fetch disabled and both frame and line counters stable. The selected CTL should be at ACTIVE 0x4, MASTER 0, with FLUSH clear. Save the first off and wake traces using the [M5 read list](dpu-m5-analysis.md#trace-read-list). Pair each success with a wake. Require both DCS completion masks to be 3 with `porch=0` and both INTFs still stopped at the two DCS boundaries. Check that both engines restart in lockstep before the next cycle. Verify there was no flip timeout or permanent copy fallback. Extend to 50 cycles for the full qualification, sampling the remaining cycles.
3. On wake compare the snapshot with the awake baseline, including both programmable fetch starts and enable bits. Verify scanout counters advance, a pending swap can latch, keyboard and trackpad work, and touch tap and scroll work. Check the C920 recording across all 50 wakes for garbled or split frames, flashes and stalls.
4. Record awake and asleep steady-state power with the same brightness, CPU/GPU workload, peripherals and measurement interval for both runs. Use a USB-C meter with identical charger conditions, or run unplugged and sample `Voltage` and signed `InstantAmperage` from `ioreg -r -c AppleSmartBattery -l` (`piano-power-ps=1`). Compare asleep with M5a disabled and enabled. Save the per-cycle results and wattage, including the measurement source.

### 8.4 M4 RAM-boot read list

Use the ordinary volatile-Data RAM profile with `piano-dpu=2 piano-dpu-snapshot=1 native-gop-display-night-shift=1` and prove
the GUI session and live flips before running the reads. Use M1's `nightshift.js` from the console user's session through
`/usr/bin/osascript -l JavaScript`. Keep the full event windows from the console and the CoreBrightness/WindowServer log.

1. Run `nightshift.js off` and `read` for the baseline. Confirm `NS_DONE` and `supports=true`. Save
   `sudo sysctl -n machdep.piano_dpu_snapshot`, with the gate open, and the DSPP0/1 enable and nine coefficients. Record
   `piano-dpu-night-shift-matrix-calls` and `piano-dpu-night-shift-correction-calls` from the PianoDpu IORegistry entry.
   Capture a white window spanning both halves with the C920. Keep the window, exposure and white balance fixed.
2. Run `nightshift.js on 1.0` and wait for the transition to settle. Save the same snapshot, callback counts and C920 frame.
   Look for accepted `set_matrix #` at location 9, `setBrightnessCorrection #` if sent, and
   `PianoDpu: night shift: UCSC read back` with the same control word for `vig0`, `vig1` and `dma4`. Confirm that both halves and the
   pointer warm consistently.
3. Run `nightshift.js strength 0.5`, then `strength 1.0`. Take the same readings after each step. A new matrix or a changed
   correction should update `piano-dpu-night-shift-ucsc`. A repeated or absent callback should keep the words and the measured colour stable.
   Compare the IORegistry counters to distinguish repeats from no callbacks. Record the CoreBrightness log as the positive
   control when its slider succeeds without a driver update.
4. While warm, read both DSPPs after display sleep/wake and after each accepted mode set available in that build. Require the
   `display wake` or mode-set replay line, the pre-transition UCSC words on the three pipes, and a matching C920 frame. Record any
   mode transition that the profile cannot exercise as pending.
5. Run `nightshift.js off` and wait for the transition. Require the base words and enable states on both halves and a C920
   frame matching the baseline. If CoreBrightness reports OFF and the counters show no driver update, record OFF as unresolved.
   Separate changes caused by a dark or blank display from changes in the white window's colour. Collect final flip and
   boot-session evidence.

## 9. Fallback

Without `piano-dpu` nothing is mapped. Every later level falls back to NativeGopDisplay's copy per swap (refusal) or for the boot (a
fault or a latch timeout re-points the pipes at the splash, which the copy keeps current). A hang or reset returns to Ubuntu (RAM
boots, `piano-reset-after`). A startup refusal keeps the boot framebuffer on the panel. A flip failure uses the recovery in §4.2.5.

## 10. Open questions

1. Is the MDSS AHB clock on at XNU time? → B1a gate line. 2026-11-12: GCC's display AHB branch reads enabled and hardware-gated
   (0x88000003), so the B1a gate closed on CLK_OFF; `piano-dpu-ahb-vote=1` reads behind it by Linux's rule (§8). DISPCC's own
   branches: that run's `clocks: dispcc` line; if its AHB (0x80b0) reads off, its enable is the next one-register vote.
2. Which pipes, rects, alpha, DSPP in path; INTF compressed width and wide bus? → B1a.
3. Bank 2: translation on or off, and is it the HLOS's to reprogram under Gunyah (sheng: yes on SM8550)? → B1a survey and B1b startup.
4. Is TCR2 PASize 36 bits enough, and does the walker accept tables above 4 GiB? → B1b SMMU readback (sheng used 48-bit, tables in RAM).
5. Settled 2026-12-31: the DSI timing shadow is + 0x1e8 (DB mode) and + 0x1e4 (flush), + 0x1ec is the TPG FIFO reset; SunUEFI's place was
   4 bytes off ([dpu-m3.md](dpu-m3.md#runtime-60-90-120-and-144-hz)).
6. M1 identified the location-9 matrix and correction. The M4 RAM run checks the signed PCC encoding, the white point on both
   halves, and callback delivery on slider and OFF (§8.4).
7. Does WindowServer accept a refresh change under one advertised timing (frames at 60 while it paces at 120)? → B1c.
8. Panel sleep via the DSI command FIFO while video runs: the panel driver sends in LP (MIPI_DSI_MODE_LPM), the default here;
   `piano-dpu-panel-hs=1` if LP fails. Is TRIG_CTRL's DMA trigger software and BLOCK_DMA_WITHIN_FRAME set as ABL left it? → e0.
9. Does an SSPP-only CTL_FLUSH latch on DPU 12 (sheng's DPU 9.2 did), or does it need the CTL's own bit 17? → B1b startup reflush
   (`piano-dpu-flush=0x20003` is the second try).
10. Does TOP INTR_STATUS latch the vsync and underrun bits with their enables off (msm reads it that way)? → B1b setup line.
11. What does a 27 MB clean by VA cost? → step 4 summary (`cleans mean`).
12. Does WindowServer keep up when a swap completes only at the latch (a real display's pace) instead of at once, and does it never
    draw into the surface on the panel (the family's in-use count, not NativeGopDisplay's `swap_wait` answer, guards that)? → step 4:
    frames per second in NativeGopDisplay's line, no tearing.
13. Under Gunyah, are the DPU bank's TTBR0/TCR/SCTLR the HLOS's to write (sheng: yes), and is IDR2's output size real? → B1b SMMU readback.
14. Does a DSI controller left in video mode with its INTF stopped (hours of display sleep) restart cleanly with the INTF? Linux has
   that state only between the encoder's and the host's disable. → e1's 50 cycles; the fallback is `piano-dpu-panel-engines=0`.
15. The TDDI touch while the panel sleeps (touch and display are one chip): PianoTouch may see errors until the wake → e1.
16. CTL_FLUSH is inferred to be write-one-to-set (msm writes its whole pending mask). Flips, refresh and PCC writes share the
    transaction lock. The B1b interrupt handler can acknowledge underruns while B1c is checking the links. B1c still checks rate and
    lockstep.
17. **Programmable fetch is on as the boot stages leave it** (installed v13.1y12k's survey, 2026-11-25: INTF_CONFIG 80800000 on INTF1
    and INTF2; bit 31 is msm's programmable-fetch enable, `dpu_hw_intf_setup_prg_fetch`), against §4.3's "stays off" (that is what
    Linux programs on piano: 106 lines of VSYNC+VBP exceed the 24-line worst case). So B1c's `refuse()` rejects the real path as built,
    and every porch switch (60 and 90/144 alike) must move INTF_PROG_FETCH_START (+0x170, counted from vsync in INTF clocks) with the
    timing: `DpuModes.h` plans it ((vtotal - lines) x htotal + 1); the snapshot reads the live start (the console cut it off).

## YUV base plane, increment 1

Host-only groundwork for a fullscreen NV12 (`420v`) video on the base VIG pair; **no runtime change on today's images**:
`IOMFBYUVSupportKey` stays false (`NativeGopDisplay.cpp`), so CA never detaches a `420v`, and nothing calls the new code outside the
host tests. The analysis (private `host-checks/20261208-hw-gap/REA-overlay-two-plane.md`) found the written two-plane design stale
(its overlay stage collides with the DMA4 cursor's foreground index 6) and the base VIG hard-wired to BGRA; this increment places the
video on the desktop's own pair and stage instead, so the cursor keeps DMA4 at stage 6 above it.

| Piece | Where | What |
|---|---|---|
| `scaler::yuv(rect, opMode, Nv12Planes, Matrix)` | `DpuScaler.h` | One VIG pipe's program: `SRC_FORMAT` 0x0192923f (4:2:0, pseudo-planar, tight unpack, YUV/CSC input bit 15, 8-bit), unpack 0x0201 (Cb then Cr), `SRC0/SRC1_ADDR`, `YSTRIDE0` = Y pitch \| CbCr pitch << 16, the CSC block, and the QSEED3 words in `rgb()`'s layout with the chroma source (half size), chroma phase steps (`src/2` against the same output) and the YUV + chroma-bilinear mode bits. `rgb()` is unchanged. `writeYuv` writes it (CSC enable last). |
| `validYuvSize`, `makeVideoPlan` | `DpuOverlayPlan.h` | The `420v` source of a size (width multiple of 4, even height, within the 4x scale limits, 1:1 allowed) on VIG0+VIG1 at the base stage (at most the cursor's), source-split (each pipe takes half of the source, the right one at `x = width / 2`), the desktop not staged. `Plan::yuv` marks it. The overlay ladder takes `Geometry::yuv` and then only a VIG pair (VIG2+VIG3), never a DMA pair. |
| `validatePixels(l, base, allowYuv=false)` | `GopDirectScanout.h` | With `allowYuv`, a linear two-plane `420v` base is accepted: whole luma plane to the whole panel, 64-byte pitch/offset rules per plane (`Surface::offset1/rowBytes1` for CbCr), plane 1 after plane 0, inside the guarded window. `420f` is refused (`format`): there is no full-range CSC table. A YUV overlay is refused. Every existing call keeps its behaviour (the live handoff never passes the flag). |
| `Flipper::stageYuvBase`, `clearYuvBase` | `DpuFlip.h` | After the flip writes the video program, `cursorRoute` compares the base pipes' format, unpack, op-mode, CSC enable and scaler mode/steps against the staged program instead of the surveyed BGRA words; the crossbar, stage, CTL, SMMU and bond checks are unchanged, so a foreign pipe in any stage still refuses. |

Register facts (Linux msm, read as data): **SM8750's VIG feature mask is the 10-bit CSC**, not the 8-bit one. Colour conversion is
therefore enabled in the CSC block's own op-mode word at SSPP + 0x1a00 (EN bit 0, SRC_DATAFMT bit 1), the matrix is S4.9 (the S15.16
table >> 7) from + 0x1a04, followed by pre clamp, post clamp, pre bias and post bias; the legacy `VIG_OP_CSC_EN` / `VIG_OP_CSC_SRC_DATAFMT`
(bits 17/18) belong to the scaler block's op-mode on 8-bit-CSC parts and are never written here (the brief's wording pointed at
`dpu_hw_sspp.c` :349-358, whose `setup_opmode` returns early on this part). The tables are BT.601 limited (msm's own, the matrix
numbers) and BT.709 limited (the standard coefficients rounded to 1/512: 1.164, 1.793, -0.213, -0.533, 2.112); the 10-bit pre-bias is
Y - 16 and C - 128, the pre clamp the limited-range window.

Not verified on hardware (live checks for increment 2): the QSEED3 mode word reuses `rgb()`'s bit 14 together with bit 12 (YUV) and the
chroma filter field 25:24; the chroma init phase is zero (no chroma siting correction); that 8-bit NV12 through the 10-bit CSC with
msm's 10-bit bias/clamp gives the right levels; the `YSTRIDE0` upper half for a pseudo-planar source in solo mode; whether the MDP core
clock holds 120 Hz with QSEED3 on both base pipes (`DpuHw.h:187`: PianoDpu does not vote it).

Increment 2 needs: (1) `IOMFBYUVSupportKey` on for the fullscreen case only, and a role for a detached `420v` slot in `GopLayerRoles.h`
(it classifies `other` today, nothing presents it); (2) the flip path: stage `makeVideoPlan` and call `scaler::writeYuv` per pipe in the
flip's transaction, `stageYuvBase` after it, restore the BGRA words (and `clearYuvBase`) when the video ends, and make the readback checks
near `DpuFlip.h:1510` compare the YUV words too; (3) the MM0 average/peak vote adding the overlay fetch (`DpuBandwidth.h`: an NV12 1920x1080
upscale reads about 3.1 MB a frame, ~373 MB/s at 120 Hz, plus QSEED prefill) and a check of the MDP core clock; (4) the live checks of the
REA gate: read back each pipe's `SRC_FORMAT`, the CSC op-mode word (+0x1a00), the scaler mode and steps, the movie visible, no INTF underrun
at 120 Hz, `copied` flat, the cursor on DMA4 (plane moves rise with the pointer, `cursorRoute` refusals flat).

Host tests: `dpu_overlay_plan_host` (program words and steps at 1920x1080 and 3200x2136, the CSC tables against msm's numbers, the
video plan and its refusals, the ladder), `gop_direct_scanout_host` (`validatePixels` with and without `allowYuv`), `dpu_flip_host`
(`testYuvCursorRoute`: the cursor shows, moves and clears over a staged video; foreign pipes, BGRA words, CSC and scaler state refuse by name).

## YUV base plane, increment 2

The caller side and the flip of the fullscreen `420v`, **host-tested and inert**: everything below is reachable only with `piano-dpu-yuv=1`
(boot-arg, default 0; NativeGopDisplay also mirrors it in the RW `machdep.piano_dpu_yuv`). It flips to default-on only after the live gate
below passes, in a later change.

| Piece | Where | What |
|---|---|---|
| Capability keys | `GopLayerRoles.h` `yuvCapability`, `NativeGopDisplay.cpp` | Switch 0: `IOMFBYUVSupportKey=false`, `IOMFBYUV420UnSupported=true`, `IOMFBYUVPackedUnSupported=true`, the three literals of the image without the switch (the start fixture pins the publication count and order). Switch 1: `true / false / true` (packed stays unsupported), so CA may detach a `420v`. |
| Video role | `GopLayerRoles.h` `SlotKind::video` | A `420v` in pass-through slot 2 or 3 whose destination is the whole panel; keyed by format + destination, so it never collides with the cursor (`BGRA` up to 128x128) or the desktop (RGB, panel size). The surface keeps its raw slot in role form (swap 1952 put the video on slot 2). Slot 0/1, windowed, `420f` and everything else stay `other`. |
| Windowed or unshowable 420v | `YuvState` | QuartzCore 27.3's `AppleDisplay::update_display_limits()` is called only once in `AppleDisplay::AppleDisplay` and never re-reads `IOMFBYUVSupportKey` at runtime after `setProperty()`, while detaching every `1:1` unscaled windowed `420v` layer and punching `(0, 0, 0, 0)` into `&BGA` (live gate item 8 result: windowed QuickTime `420v` became a black hole with `kPianoDpuYuvDefault=1`). `kPianoDpuYuvDefault` therefore stays `0` until two-plane windowed `420v` underlay exists; under explicit `piano-dpu-yuv=1` opt-in, the first unshowable `420v` still withdraws the registry keys and logs once. |
| Jobs | `GopCompose.h` `swapJob(.., videoSlot, videoEdge)`, `Job::video` | A new video frame, and the swap that starts or ends the video, are jobs of their own; the end composes the whole desktop, so the desktop's presentation (a BGRA flip or the boot framebuffer) takes the pipes back and PianoDpu restores the BGRA program in that flip. `Job` and `Pipeline` keep their sizes (the flag sits in padding; asserted). Refresh jobs leave a video alone. |
| Admission | `GopDirectScanout.h` `videoLayer`, `fillVideoRequest`, `videoMatrix` | The IOSurface's plane facts become the layer `validatePixels(allowYuv)` admits and the `PianoDpuVideoRequest` (`kPianoDpuFlipVideo`, flip version 4). BT.709 for HD sizes, BT.601 below (no colour attachments are read). The family's ready bit stands for the decoder's completion (no GPU fence on a video). |
| Flip | `DpuFlip.h` `requestVideo`, `Target::video`, `programVideo`, `leaveVideo` | The first frame: `cursorRoute` qualifies the crossbar, SMMU, bond and pipes exactly as for the DMA4 cursor (a visible cursor stays up), the inherited QSEED words are saved, the vote goes up, then one flush of the whole base plan writes `scaler::writeYuv` to VIG0 and VIG1 and `stageYuvBase` makes the route check follow the video's words. Later frames of the same size change only the plane addresses (the pipes' own flush); another size flushes the plan again. Leaving (a BGRA frame, `toBoot`, a revert, a refusal) writes CSC off, the surveyed unpack, the inherited QSEED/OP_MODE words and the BGRA address, pitch and format in one flush and `clearYuvBase`s. A refusal after the video is staged restores the BGRA program in a flip of its own, the result still naming the refusal. |
| Readbacks | `videoReadback`, `directBasePlan`, `cursorRoute` | After the flip: both pipes' QSEED words, `SRC_FORMAT`, unpack, both plane addresses, `YSTRIDE0` and the CSC enable word must equal the staged program, else revert (the matrix words are logged, not compared). `directBasePlan` compares the staged program (YUV or BGRA) and the staged plan's geometry. The watchdog treats the video like a scaled base (mixers blank, revert, native copy). |
| MM0 vote | `DpuBandwidth.h` `videoFetchKBps`, `mm0Vote(.., videoKBps)`, `DpuSlices.cpp` `voteVideoBandwidth` | NV12 `width * height * 1.5` bytes a frame at the panel's rate, +20 % for the QSEED prefill, added to the base average **and** peak (1920x1080 at 120 Hz: 447,897 kB/s, MM0 words 1176/2352 at unit 2,000,000 aux 32 against 1064/2128 for the base). Up before the flip that stages or grows the video, down after the flip that removes or shrinks it; an unacknowledged vote stops the first frame before any register is written. The vote is cast only when the video starts, not at boot, so a fixed-120 image still casts none without the switch. A mode switch while a video is staged (`voteModeBandwidth`) keeps the acknowledged video as bytes per frame (`modes::VideoVote`) and re-votes base(new mode) + that video at the new rate, so a 144 Hz switch never drops it; `voteVideoBandwidth` votes the mode the slices run (`gHz`). Leaving the video also zeroes SRC1_ADDR on the base pipes. The one default is `kPianoDpuYuvDefault` (`PianoDpuFlipClient.h`), pinned in `args-governed-defaults.txt`. |

**Inert proof (switch 0).** `dpu_flip_host` runs a BGRA session (flips, the DMA4 cursor shown and moved, the way back) and hashes every
register write in order: `dpu_flip_host hash` prints `bgra-session-writes d0ef988305f43162`, the same value the sources before this change
give (`-DPIANO_DPU_YUV_MAIN` build against the tree at `12ca2ec67`); the test also asserts the trace is identical with `cfg.yuv` on and off.
`requestVideo` with the switch off answers `kPianoDpuFlipOff` before reading or writing a register and casts no vote. The start fixture
asserts the keys for 0 and 1; `gop_video_role_host` asserts them against the three literals.

**Host tests.** `gop_video_role_host` (role classification for every slot and destination, the capability state machine, the role-form swap,
job sequences, `Job`/`Pipeline` sizes), `gop_direct_scanout_host` (`videoLayer`, request fields, matrix choice), `dpu_flip_host`
(`testVideoFlip`: switch 0, refusal before any write, the first frame with the vote up before the flush, steady frames, larger and smaller
sizes with the vote order, the cursor over the video and its route reasons, a foreign pipe refusing the next frame and restoring BGRA in
one flush, five refusal kinds, exit by BGRA frame, `toBoot` and `revert`, an underrun at a flip, the watchdog, `directBasePlan` readback),
`dpu_mode_switch_host` (vote amounts as `static_assert`s).

**Live gate (tablet, attended; nothing below has run).** Boot with `piano-dpu-yuv=1` added to the installed line (daily defaults otherwise),
`piano-dpu-snapshot=1 piano-dpu-clkread=1`, then play a fullscreen movie (QuickTime or Safari, full screen) at the panel's 120 Hz:

1. Start lines: `PianoDpu: B1b: piano-dpu-yuv=1: a fullscreen 420v is served ...` (the `yuv keys:` line is the republish after a withdrawal, not printed at boot). The registry keys read
   `ioreg -l | grep -E "IOMFBYUV"`: `IOMFBYUVSupportKey` Yes, `IOMFBYUV420UnSupported` No, `IOMFBYUVPackedUnSupported` Yes.
2. `yuv: swap N: the fullscreen video starts (slot 2)` then `yuv: video flip 1 shown (WxH 420v)` and the `PianoDpu: video VIG0:` / `video VIG1:` lines with
   `SRC_FORMAT=0192923f CSC=00000003` (both pipes), `SRC_SIZE`/`OUT_SIZE` the source half and `00858 0640`-class panel half, QSEED mode with bit 12 and
   bits 25:24 set, steps `src/dst` on both axes, the chroma steps half the luma source over the same output.
3. `sudo sysctl -n machdep.piano_dpu_snapshot` during playback: the VIG pipes' `SRC_FORMAT`, the CSC word (+0x1a00), the scaler mode and steps
   as in step 2; the same read after the movie ends shows the BGRA words again (`SRC_FORMAT` of the splash, CSC 0).
4. No INTF underrun at 120 Hz: the periodic flip line shows `underrun` flat and no `revert:` or `video:` refusal line; the TOP interrupt status
   bits 26/28 stay clear (snapshot).
5. The movie is visible and correct: colours (limited range, 709 for HD), no tearing, no green or purple band; chroma edges (a red/blue test
   clip) show no half-pixel shift (the chroma init phase is zero: record how large the shift is).
6. `copied` flat (the periodic line's copied and cursor-forced counts do not grow during playback).
7. The cursor stays on DMA4: `plane_swaps` and `plane_moves` rise with the pointer over the video, `route=` refusals flat.
8. The unshowable fallback: play a windowed movie. Expect one `yuv: swap N slot S: a detached 420v ... is not a fullscreen 420v` line and
   `yuv keys: IOMFBYUVSupportKey=0`; record whether CA then composes the movie (video visible in the window) or keeps detaching (the slot is dropped:
   the hole). `sudo sysctl machdep.piano_dpu_yuv=1` re-enables.
9. The MDP core clock holds 120 Hz: `piano-dpu-clkread=1` snapshot shows the MDP RCG source and divider during playback as before it; the
   vote line `mode: MM0 AB/IB <avg>/<peak> kB/s (video 447897 kB/s)` appears at the movie's start and a base-only line at its end.
10. Leaving: stop the movie, the desktop returns without a black frame; leave and re-enter five times; then `sudo sysctl machdep.piano_dpu_yuv=0`
    during playback, the next swap ends the video (`the fullscreen video ends`) and the desktop is back.
Fail-closed: a refused frame, an underrun or a latch failure puts the BGRA program back and withdraws the capability; record the log line.

**Not verified / deviations from the brief.** (a) PianoDpu reads `piano-dpu-yuv` from the boot-arg only; the sysctl is NativeGopDisplay's (a
`1` without the boot-arg published keys never reach a PianoDpu that serves them: it answers off and the fallback withdraws the capability).
(b) The video surface is held outside `Job` (the display class and `Job` are at their size limits): `Job::video` is a flag, the surface is
read under `fCopyLock` at run time, so a newer video frame wins over an older queued job. (c) The first-frame qualification is `cursorRoute`,
not `directBasePlan`: the latter compares the generated blend words, which the firmware's stage words do not match live (the cursor route keeps
the firmware's). (d) `NativeGopDisplay.cpp` is not compiled by any host recipe; its video functions were checked against doubles for syntax and
types only (`-fsyntax-only`), so the first kext build is the compile check. (e) `YSTRIDE1` and the original `SRC1_ADDR` are not saved: BGRA does
not read them. (f) The QSEED mode bits, the zero chroma phase, 10-bit CSC levels and the `YSTRIDE0` upper half are the increment-1 unverified
items and are what gate items 2, 3 and 5 test.

## The scaler's filter

W-559, `DpuScaleFilter.h` and `DpuScaler.h`. Host tested and modelled only; no tablet has run it yet.

**At the panel's own size nothing filters.** A 3200×2136 desktop ("looks like 1600×1068", the default) runs with the scaler words the
firmware left, which are off or a unity step, and every pixel reaches the panel as drawn. The four other sizes in System Settings go
through the VIG pair's scaler. No GPU pass scales the desktop. `GopScale.h` scales rows on the CPU, still bilinear, only for a frame
that cannot be scanned out directly.

**What was wrong.** Like mainline Linux, the driver chose the bilinear filter (mode 3) with a zero start phase. It averages two pixels
at almost every place, which takes contrast from thin strokes, and it moves the picture by up to half a source pixel.

**The filter.** Mode 2 takes four pixels a direction with weights from a memory of 33 words at VIG + `0xb00`; bit 0 of `0xa4c` makes
the next flush take them. Each word is one 1/64 of a pixel, up to the half, and the hardware mirrors the rest. It holds the weights
of the pixels -1, 0, +1 and +2 from the high byte down, in 1/256, the outer two signed. The sum is 256; a middle weight of 256 is written as 0.
The layout is known from the yzddmr6/onepluspad-2pro-macos project, which read it from a stock Android library. The vendor's
weights are not in this repository. Ours are computed at build time from R. Keys' cubic convolution (1981) with a = -3/4:

    |x| < 1:       (a + 2) |x|^3 - (a + 3) |x|^2 + 1
    1 <= |x| < 2:  a |x|^3 - 5a |x|^2 + 8a |x| - 4a

**Why this one.** A host model drew black text with CoreText at each size, scaled it to the panel with each filter and compared the
result with Lanczos-3. What a real Mac uses for its own scaled sizes is not known to us; Lanczos-3 is the common reference. Of
a = -0.4, -0.5, -0.6, -0.75, -1 and Lanczos-2, a = -0.75 was the closest over the four sizes together.

| Looks like | Distance to Lanczos-3, bilinear as it was / bilinear centred / now (rms of 255) | Detail kept, was / now | Text edge 10–90 %, was / now / Lanczos-3 (panel pixels) | Contrast of a 1-pixel line pattern, was / now |
|---|---|---|---|---|
| 1800×1202 | 5.1 / 4.2 / 1.8 | 85 / 103 % | 1.31 / 1.16 / 1.15 | 81 / 93 % |
| 1400×935 | 6.2 / 5.3 / 1.4 | 80 / 98 % | 1.41 / 1.18 / 1.14 | 80 / 92 % |
| 1200×801 | 9.4 / 5.9 / 1.5 | 82 / 98 % | 1.51 / 1.28 / 1.25 | 88 / 91 % |
| 1000×668 | 13.4 / 6.3 / 1.6 | 80 / 98 % | 1.67 / 1.40 / 1.37 | 77 / 89 % |

The first distance includes the shift of the zero start phase, which is not softness; the second is the fair comparison. No filter makes
these sizes as sharp as 1:1, Lanczos-3 neither: the desktop is drawn with other pixels than the panel has.

**The sampling.** `axis()` puts both pipes on one grid, centred on the panel. Each pipe keeps its half of the source and gets the
neighbours it needs from the other half through the pixel extension (`0x100`–`0x128`), so there is no step at the middle of the panel
([next section](#the-middle-of-the-panel)).

**When the words are written.** With each change to a scaled size, in the same flush as the other registers, and never for a frame of
the same size. The memory loses its words with the display's power: `cold::Run::dpuOn` writes them again after a sleep. The log line
`RGB scaler filter:` shows the mode and three words read back at a change of size; it decides nothing, since it is not known yet whether
this memory can be read.

**Not done.** The video's program (`scaler::yuv`) stays bilinear. The scaler's detail enhancer stays off, as its transfer function is
not documented. The clock and memory votes are unchanged: Linux's formula for them does not depend on the filter.

## The middle of the panel

W-572. A user of v1.3.7 at "looks like 1400×935" (a 2800×1869 surface, `lease-last-width`) saw "a transparent line" in the exact middle,
with the parts on it slightly offset, most in text and in slow drags. Host tested and modelled only; the tablet row is
`tooling/native/piano-middle-line`.

**The cause: the right half's scaler started in the wrong place.** The words of VIG1 (the right half) for that surface:

| Register of VIG1 | v1.3.7 | Now (W-559) | Meaning |
|---|---|---|---|
| `SRC_SIZE`, `SRC_XY` x | 1400, 1400 | 1400, 1400 | its own half |
| `0x100` extension left / right | 0 / 0 | 6 / 0 | columns of the left half that the filter reads |
| `0x108`, `0xa40` required width | 1400 | 1406 | its own and the extension's |
| `0xa10` step | `1c0000` | `1c0000` | 7/8 of a column for each panel pixel |
| `0xa90` start phase | 0 | `1e4000` | the grid centred on the panel |
| `0xa20` preload across | 4 | 12 | columns in the filter before the first pixel |

The preload places the first pixel. The stock library counts columns up to the far edge of a window of 12, so 7 puts the filter's middle on
the first column fetched (read from that library by yzddmr6/onepluspad-2pro-macos). With 4, which Linux writes too, each pipe starts three
columns early. Before the panel's left edge nobody sees that: the first column is repeated. In the middle the left half ends three
columns short, and the right half has no columns before its own first one, so it repeats that. Two or three columns are missing and the
next one is 3.6 to 6.1 panel pixels wide, in all four scaled sizes. The strip stands still, and everything that moves through it is cut.
The column that v1.3.7 added to the left pipe for the filter does not change this. The same project saw a repeated column at the joints of a
OnePlus tablet with the same program (its commit 48a2484e63), then seams with stock weights and Linux's preload (99dd20d1b7).

**What cures it** is the sampling of W-559: one grid, the extension, and the preload that belongs to it. `dpu_scaler_host.cpp` `middle()`
reads both pipes' words and compares every panel pixel's place with one pipe for the whole panel: equal for each width the scaler takes.
What a window shows at any place on the desktop follows from that. The program of v1.3.7 is kept in the test and fails it.

**What it is not.** At the panel's own size nothing is scaled and the two halves meet pixel on pixel. The DSC slices end at 800, 1600 and
2400, so a slice edge would show three lines, and at every size. Nor do the halves take a new picture in different refreshes: the words of both pipes are
written first, then one store to `CTL_FLUSH` of CTL0 names VIG0, VIG1, LM0, LM1 and the CTL (`000200c3` in the flip trace), and CTL0
drives both links with INTF1 as their master (`CTL_INTF_MASTER`). In the report 5,454 pictures waited at the edge and no look found one
link behind the other (`edge_no_lines/unarmed/left/right/pair`, the last three 0).

**Not changed:** the full-screen video's program (`scaler::yuv`) still has Linux's start and no extension. It is used only for a 4:2:0
picture that covers the whole 3:2 panel, which a 16:9 film does not. It uses the bilinear mode, whose preload nobody has measured here.

## 11. Licence note

The msm DPU/DSI/SMMU and panel drivers, SunUEFI's Linux patches (GPL-2.0) and the stock panel XML are read as the specification
only (offsets, fields, sequences, delays); nothing is copied. B1d's matrix layout is a fact from Asahi Linux's DCP driver (GPL-2.0
OR MIT, read only); the gamma table's layout is the public iOS night-light tools' (from memory, unverified: B1d-0); B1e's DSI command
FIFO route follows UniXNU-sm8750-common's PeripheralIO.h (BSD-2-Clause-Patent), re-written. No vendor binary was read by us (the layout of the scaler's filter words is
a fact from another project that did, see "The scaler's filter"). PianoDpu is BSD-2-Clause-Patent; its shape comes from PianoAudio
(this repository). GopFramebuffer and ShengUfs (BSD-2-Clause-Patent) are the named donors of B1b: B1b re-expresses their address-only
flip, latch poll, window slots and in-place bank enable (with its SEP 7, terminate-on-fault and undo facts) in new code; the SMMU
registers and the descriptor format follow the ARM SMMU v2 architecture and VMSAv8-64 (ARM's public specifications). K90 (APSL 2.0)
was read for facts only. Provenance: `package/PianoDpu/UPSTREAM`.

## Fix-image gate

**HOLD under OWNER-1037.** Host verification covers the installed fixed-120 Hz profile with flip-lossless, M2, Night Shift and native
capture. B3 rotation, panel engine sleep and dynamic refresh retain their existing opt-in gates. Direct scanout still needs
tablet RAM qualification. The daily blank
path uses the backlight and leaves scanout active. The optional panel path parks presentation, restores its bonded fetch and timing
state, then replays colour. Physical lid and system sleep behavior still needs evidence from a separately authorized qualification.

| Area | Host audit result |
|---|---|
| Blank, lid and sleep recovery | Logical display power now reaches the Night Shift worker independently of the optional DCS panel transaction. An all-zero location-9 matrix still leaves the active transform intact. Wake or modeset forces replay of the last desired state on the live DSPP0/1 path, with up to three delayed retries after a deferral. The backlight-only path retains the M2 epochs because the WC mappings stay wired. Starting an optional panel timing transition invalidates the epochs. The next eligible GOP copy after a power edge composes the whole base again. |
| Fixed 120 Hz and opt-in refresh | The model verifies bonded 120 Hz, both DSPP readbacks, the fixed refresh attributes and the return to the same scanout target. Legacy VFP and legacy PCC writes now share the flip transaction lock. Legacy auto refresh backs off briefly when direct scanout owns the path. The dynamic selector can return `NotReady` while display power or PCC recovery is pending, preserving the current mode and presentation. Dynamic 60/120 and direct scanout remain mutually exclusive. |
| Native screenshot | Each attempt pins the DPU window and its prepared descriptor through readback. The copy worker and each staged chunk share a lock, with the lock dropped before user copyout. A power transition or presentation change invalidates the capture. Blank or unavailable returns `ENXIO`. Contention returns `EBUSY`, and the CLI makes at most eight attempts. The version 1 reply remains 3200×2136 in physical panel axes. The four-angle fixtures supply pre-rotated pixels and check corners and row padding. The live WindowServer surface layout in each orientation remains a hardware check. |
| M2 and backing lifetime | Legacy flip handoff retains the requested descriptor through the DPU call. M2 checks its identity before and after cleaning and refuses a stale backing before CTL programming. Cache qualification remains per wired slot and per backing. GOP damage compares full layout fields, including the visible plane offset and stride, and detects a replacement descriptor for the same current surface. The four-thread option applies to the legacy alias clean. M2 uses serial physical-aperture maintenance and drains it before programming. |
| Submit diagnostic | The sampler uses record `+0xd8` with ABI 2 and `+0x98` with ABI 1. PROGRAM still indexes by the family's request ID. The [presentation feedback gate](presented-time.md#fix-image-gate) remains open. |

**Host verification.** All 12 PianoDpu C++ suites, the Python startup-order check, and all 5 NativeGopDisplay C++ suites plus its C
screenshot suite passed. The compiled suites used ASan/UBSan and `-Wall -Wextra -Werror`. Both arm64e kext builds used the 27.3
mac17j inputs. The family comparison covered 379 IOMobileFramebuffer, 483 Legacy and 40 request slots. In-memory relocation found
zero unresolved imports (376 for PianoDpu and 581 for NativeGopDisplay) and verified 266 and 445 inherited PAC contracts
respectively. The privacy diff and documentation link checks passed.

**Qualification still pending.** An attended run needs to confirm repeated lid and s2idle recovery, both link counters and PCC
readbacks after wake, correct screenshot corners at all four angles, and stable flips and clean-skip accounting under allocation
churn. A failed hardware latch or loss of the SMMU/clock route across a real power transition remains outside the host model.
The hold stays in force.
