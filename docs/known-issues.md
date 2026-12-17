# Known issues

## RC1 candidate — December 17, 2026

The RC1 source candidate has **not completed an installed-tablet visual gate**. These are today's open items; a host test
or an isolated probe is not marked as a tablet-verified fix. Evidence and measurements: [December 17 results](results-20261217.md).

- **pad1 S53 desktop compositing breakage:** seen on the same boot as 516,319 unsupported-clear errors; the 55-format change in RC1 is an inferred fix, not verified until the RC1 visual gate passes.
- **Login wallpaper heap refusal:** pad1 refused a 3200x2136 BGRA8 automatic-heap placement; RC1b keeps the S54 heap series and adds the heap lifetime fix (host-proven, pad-unverified); the black login wallpaper remains open.
- **NPU:** the Hexagon CDSP and FastRPC stack serves by default and the unsigned process domain loads our DSP code, but nothing accelerates Apple's ML yet: Core ML lists no Neural Engine, and the HVX demo stops at the shared DSP buffer allocation (`rpcmem_alloc2`) before any HVX call.
- **A8Unorm as a destination:** pad2 probes still refuse it as a Core Image render destination and an MPS writable destination; the other final icon-probe cases pass.
- **Rounded-corner mask artefacts:** straight 45-degree window-corner cuts remain; constant/linkage/descriptor tracing landed and host shader checks passed, but the pad cause and a rendering fix are open.
- **WindowServer `Render timed out fence` in Mission Control:** six messages were captured on pad1 KC53 without a GPU fault or recovery; cause open.
- **WindowServer GPU page faults at desktop idle (contained):** pad2 on installed RC1 logged 4 WindowServer faults in 10 minutes (`uche_client_pf` BR_SP); each terminated the faulting context with no recovery and no lost command buffer. The same fault shape is in pad2 logs from before RC1 (S47, S49, S50); cause open.
- **Boot logo fallback:** the installer generates `EFI/UniXNU/boot-logo.bin` on the tablet over SSH; if that step reports it is unavailable, the loader shows its ring fallback instead of the logo.
- **Cursor-plane flash candidate:** the first cursor-plane presents precede a white/banded flash class; the covered-only flip fix is host-proven but pad-unverified, and cursor active-bit/INTF-underflow checks remain open.

## Older release and installed-line notes

> **For v0.2.0-dp2 (reference build `w49-r5u6`, 2026-12-06), read the known-issue tables of the
> [release notes](release-notes/v0.2.0-dp2.en.md) first** ([中文](release-notes/v0.2.0-dp2.md)): they are newer than the c17.2 section below
> (Bluetooth, volume keys, `pmset` sleep, IR transmit, auto-brightness, Firefox, windowed OpenGL and OpenCL were re-checked on
> 2026-12-06). The entries below describe the c17.2 line of 2026-12-01 and keep their own dates.

One entry per open problem a user can hit on the installed c17.2 line (installed 2026-12-01). Each entry names the
newest date we verified it is still true. Fixes that are already built but not yet proven on the tablet say so
explicitly — nothing here is claimed fixed until it is verified on hardware. Statuses per feature:
[STATUS.md](STATUS.md). A friendlier Q&A introduction: [FAQ.md](FAQ.md).

Verified fixes that shipped with the installed line and closed older issues (the selector now boots with no cover
attached, the Settings power pane opens, and the November 27 disk-boot failure was root-caused and rolled back the
same day) are listed at the bottom.

## Power and charging

- **After unplugging, the battery can sit at "AC attached; not charging"** (verified 2026-12-01). A fix for the
  stuck state is in the installed line; the decision logic that lets it happen is still pending tablet proof.
- **The 67 W Xiaomi fast charger can fail while the tablet is under load** (verified 2026-12-01). A 5 A start-word
  mitigation is installed; a retest under load is pending.
- **Some chargers never negotiate USB-PD at all** (verified 2026-12-01). The fix exists behind a boot argument the
  owner must enable and is not shipped by default.
- The 80 % charge hold was retired: the battery now charges to full on the battery-driven policy
  (verified 2026-11-29 on the installed system).

## GPU and display

- **After the GPU gets hot, it can latch at 342 MHz until you reboot** (verified 2026-12-01). A latch guard is in
  the installed line; the on-tablet check has not run yet.
- **After a long sleep, the GPU stays capped near 342 MHz (~20 fps UI) until you reboot** (verified 2026-12-01).
  A post-sleep grace fix is in the installed line; the on-tablet check has not run yet.
- **Safari's frame pacing, reread on 2026-12-01: requestAnimationFrame runs at a clean 120.0 callbacks/s** on the
  installed line (missed callbacks ≤ 0.12 %; the earlier "about 90 fps / vsync failed" reading was a test-page
  classification artefact — WebKit's whole-millisecond timestamps counted 10-11 ms intervals as 16.7 ms frames).
  The panel-side check — a flip-ring capture during a Safari animation, which alone proves every callback reaches
  the glass — is still pending, so Safari 120 Hz presentation is not yet confirmed end to end.
- **After the display sleeps, the panel can wake grey/frozen until you reboot** (verified 2026-11-30 owner check;
  2026-12-01 evidence review). The replay fix is unproven; a December 1 RAM attempt never actually slept, so it is
  not a pass either.
- **The screen scans at 120 Hz but composition delivers roughly 60 new frames/s** (flip-ring measurement on the installed
  system, 2026-11-29); Safari's rAF cadence above is callback-side only until the panel-side capture lands.

## Sleep, battery life, clock

- **Sleep needs `pmset -b relative wake N` to work, and closing the lid does not put the tablet to sleep**
  (verified 2026-11-30 owner check).
- **Idle battery drain is higher than it should be: about 1,100 wake-ups per second** (verified 2026-12-01 event
  audit). Around nine fixes are queued.
- **The boot clock starts about 12 days early until network time arrives** (diagnosed read-only 2026-11-30). The
  hardware RTC counter restarted at the November 23 full battery drain and no layer stores the corrected offset
  when the clock is set, so every boot since then dates from the stale count until the network time daemon
  corrects it ~74 s after boot. A fix exists in the line (the driver keeps the offset in a writable PMIC cell and
  the boot dates from it); it is not yet proven on the tablet.
- **Apple account services can busy-spin a CPU core after the clock step** (diagnosed read-only 2026-11-30). When
  the Wi-Fi transmit ring (128 slots) fills, sends come back as bare "buffer full" errors with no flow-control
  advisory, so Apple's network stack and its QUIC retries spin in a tight loop. The overdue-work burst caused by
  the 12-day clock step is the known trigger; the real fix (turning a full ring into backpressure) is not
  implemented yet, and the clock fix removes this trigger but not the loop mechanism.

## Wireless

- **Wi-Fi caps at 20 MHz on modern (VHT) routers despite an 80/160 MHz link mode** (verified 2026-12-01). Speeds
  are far below the radio's potential; connecting itself works.
- **LAN access needs a per-app grant in Settings ▸ Privacy & Security ▸ Local Network** (verified 2026-12-01).
  Without the grant, local connections fail; with it, peers work.

## Bluetooth and audio

- **A2DP audio plays the right channel in both ears; the HFP call mic is near-silent** (verified 2026-11-30 owner
  check).
- **The owner's own Bluetooth keyboards and mice have never been paired** (as of 2026-11-30); HID input is proven
  only against a Linux test peer.

## Apps

- **Switching front/back camera inside Chrome fails** (verified 2026-12-01); the first camera open and the first
  switch in Camera-aware apps work (192 frames, clean, 2026-12-01).
- **Edge, VS Code and Spotify helper processes crash** — Chromium assumes 16 KiB pages and this kernel uses 4 KiB
  (verified 2026-11-30; a 16 KiB probe build exists, first tablet run pending as of 2026-12-01).
- **VLC cannot play** (no OpenGL/CGL on this port; verified 2026-11-30). The fix ships later as one combined
  userland + kernel-collection step (noted 2026-12-01).
- **Blender crashes on launch** (Metal SIGSEGV; verified 2026-11-30).
- **Telegram and Zoom refuse their Metal libraries** (`MTLAssetUpgraderD` aborts; verified 2026-11-30).
- **IINA playback stalls** (verified 2026-11-30).
- **The `cpufamily` sysctl reads 0** (verified 2026-11-30), which confuses tools that map CPU family to
  capabilities.

## Hardware still unproven

- **IR remote transmit is not fixed — the installed release candidate does not transmit either** (verified
  2026-12-01 17:0x on the installed c17.3 candidate). The SE15 engine's FIFO interface is firmware-disabled
  (`IF_DISABLE=1`); all three earlier transmit lanes (SE-internal DMA, FIFO PIO) wedged the machine within
  ~10 ms, so the candidate ships a refusal guard instead: sends are rejected up front and the tablet survives.
  The only owner mode that can actually transmit is GPI DMA, and that path has not landed. The receive driver
  comes up clean and reports ready, but no actual reception has been confirmed on the tablet yet (the dedicated
  receiver was never set up for a capture).
- USB host devices, external displays (DisplayPort), stylus, VP9/AV1 decode and 10-bit encode: untested on the
  tablet. NPU/CDSP work is host-tested only and is excluded from this release.

## Closed (verified fixed, shipped on the installed line)

- The tablet now boots with the keyboard cover detached (quiet selector; verified 2026-12-01 03:39).
- The Settings power pane opens on the c17 line (the earlier "refuses to open" result was a test artefact).
- The November 27 disk-boot failure was root-caused (an IR driver data abort) and rolled back the same day; the
  current line boots from disk.
