# Known issues

## Step 3.6.79 candidate — December 20, 2026

Both reference units are installed and verified. Unit 1's runner passed **21/0**; unit 2's runner is HOLD only on an NPU RAM
helper's lock-owner-name bug (its installed verify, cold GUI, userland, cameras, NPU probe and GPU-fault rows passed). These are the current user-visible
open items from the December 19/20 tablet work. A host test or targeted pre-package proof is not a two-unit Step 79 PASS. Evidence:
[December 20 results](results-20261220.md).

- **Per-unit identity is enforced (release blocker closed, 2026-12-28).** All four build paths now create one identity per unit
  automatically and reuse it: `build-native-image.sh` (by `PIANO_HW_SERIAL`), Linux `build_linux.py` (by `--hw-serial`, digest in
  its ADT stamp), the installer (unique chip ID; old shared-identity ADTs migrate with ROM aligned to Wi-Fi), and the pipeline kit
  (auto-creation plus a `check-unit-identity.py` gate on the composed forward ADT requiring all six verdicts `PASS` before
  sealing). The pipeline work is host-tested here; tablet proof of the first per-unit-keychain install remains with the owner.
  No identity values belong in the repository. [Identity](identity.md#10-the-per-unit-mac-identity-file-2026-12-13)
- **Apps grid and Weather still run hot; Step 79 measurements are now received.** Unit 1's 60-second grid row measured 168
  render-server jobs/s (down from 1,038 in the comparable Step 78 row), but GPU median stayed 1,100 MHz and CPU peaked at
  105.4 °C. Weather measured 181.1 % CPU and WindowServer 36.0 %, with CPU median 104.8 °C / peak 107.3 °C (versus 66.8 % in
  the earlier Step 78 A/B). Submission rates fell; the thermal problem did not close. Smoothness and temperature are the owner's
  current priority for the follow-up package.
- **Weather particles are not drawn.** The particle index-buffer fix is pending after Step 79.
- **Safari VP9/AV1 hardware decode fails after some uptime.** A fresh Safari launch can work; later VP9 falls back to software
  and AV1 errors. The chunked decoder-arena allocation fix is host-only and planned for the next kernel collection.
- **On-screen keyboard drag over the bare desktop is 17-22 fps** (unit 1, Step 78, December 19). The same measurement was
  75-85 fps over Safari; the cause is open.
- **Maps camera drifts on fast zoom.** Installed Step 79 recorded 0 visibility-stream overflows and 0 direct failures; the
  camera-drift issue remains open.
- **Music (FairPlay) does not work.**
- **Blender starts, but its 3D viewport is black.** The out-of-process compiler fix is in Step 79; the remaining viewport
  refusal fixes are not.
- **NPU is not a Core ML backend.** Unit 2's RAM and installed proofs passed rpcmem allocation, FastRPC mapping, dspqueue
  create/export/write/close, 2.5 MB inline, probe B/checksum and killed-client exit. Approximately 10 MB inline allocation
  fails, queue creation after killing a client fails, no Apple ML model is accelerated by this path, and HTP model execution is
  unproven (the first library staging attempt failed its read-back check).
- **Windowed OpenGL renderer name reads `(null)`** although Chess and glwin render. Installed Step 79 Chess passed on unit 1.

### Earlier candidate items not re-tested on Step 79

The following RC1-era findings are retained as **NOT-RECHECKED**, not as current failures or fixes: WindowServer GPU page
faults at idle (previously contained), Mission Control fence timeouts, rounded-corner mask artefacts, A8Unorm destination
refusals, cursor-plane flash candidates, and boot-logo fallback behavior when the installer cannot generate the logo. The
December 17 S53 desktop breakage and login-wallpaper heap refusal have newer desktop/boot work, but no claim here closes them
without a matching Step 79 gate. See [December 17 results](results-20261217.md).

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
  (verified 2026-11-30; a 16 KiB probe build exists, first tablet run pending as of 2026-12-01). k27 0216 gives 64-bit processes
  16 KiB pages on the 4 KiB kernel (2026-12-28; built and host-tested, no tablet run).
- **VLC cannot play** (no OpenGL/CGL on this port; verified 2026-11-30). The fix ships later as one combined
  userland + kernel-collection step (noted 2026-12-01).
- **Historical, superseded for the current candidate:** Blender crashed on launch on 2026-11-30. It starts after the 12-19
  compiler-service fix; the current open issue is its black 3D viewport (see above).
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
- USB host devices, external displays (DisplayPort), stylus and 10-bit encode: not re-qualified on Step 79. Safari VP9/AV1
  and NPU/CDSP have newer results in the current section above; the old “host-only / excluded” NPU statement is superseded.

## Closed (verified fixed, shipped on the installed line)

- The tablet now boots with the keyboard cover detached (quiet selector; verified 2026-12-01 03:39).
- Cover and power-key settings are in **Piano Monitor > 所有设置 > 合盖、电源键与电池** (**All Settings > Cover & Power Key**). The legacy System Settings page was retired because its host left it blank on return visits.
- The November 27 disk-boot failure was root-caused (an IR driver data abort) and rolled back the same day; the
  current line boots from disk.
