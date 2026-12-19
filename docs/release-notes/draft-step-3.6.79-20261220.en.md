[简体中文](draft-step-3.6.79-20261220.md) | English

# DRAFT release notes — Step 3.6.79 candidate, December 20, 2026

> **DRAFT: no public version or tag has been assigned.** This describes source candidate `aabb30405` plus tooling-only commit
> `6b999047d`, not a published release. Final two-unit installed acceptance is still in progress, and a Step 3.6.80 may replace
> this candidate. Nothing here authorizes a publish.
>
> **Developer preview; source only.** No Apple software, root volume, ready-to-flash image, vendor firmware or per-unit
> calibration is distributed. Disk installation remains limited to the supported reference-unit layouts. Read
> [INSTALL.en.md](../INSTALL.en.md), generate the unit's own identity before building, and always RAM-boot before any disk write.

**Baseline:** the current public `main` tip of December 7 (local twin `480f1678`), which is later than the `v0.2.2` tag ·
**macOS:** 27.3 (26C5035r) · **Candidate:** Step 3.6.79 · **Test hardware:** the two Xiaomi Pad 8 Pro reference units ·
**Build host:** Apple-silicon Mac; see the install guide for exact requirements.

Every claim is labelled **tablet-targeted**, **RAM only**, **host-only**, or **being verified**. A targeted feature proof is not
a final installed Step 79 acceptance result. The detailed evidence is in [results-20261220.md](../results-20261220.md).

## Highlights since the last public source

- **QuickTime shows video again.** The black-picture regression is fixed and the picture was checked on the tablet. AVC/HEVC
  hardware decode remains a core feature; Safari VP9/AV1 after uptime is a separate known failure below.
- **Built-in cameras are visible to more apps.** Magnifier, Photo Booth and FaceTime find the cameras in the December 19/20
  checks. This is discovery and preview evidence, not a complete camera-quality or call qualification.
- **The desktop and Apps grid are usable.** The desktop remains clean after opening many apps, and the Apps grid and icons work.
  The graphics stack also includes newer Core Image, IOSurface, compute, WindowServer and recovery paths developed since
  December 7.
- **Windowed OpenGL works in a targeted proof.** Chess shows the board and all 32 pieces; glwin rendered 412 frames in 14 s on
  unit 1. Step 79 carries the direct GL drawable implementation. The renderer name still reads `(null)`.
- **Blender starts.** Shader compilation now goes through Apple's `MTLCompilerService`, avoiding the old in-process LLVM
  conflict. Its 3D viewport is still black.
- **Maps receives a real overflow fix.** The Vulkan visibility stream grows after a GMEM overflow instead of leaving later
  frames without the required visibility data. Fast-zoom camera drift remains a separate open issue.
- **The boot looks like a boot, not a debug console.** Unit 1 RAM video shows a centred, on-device-generated Apple logo and
  progress bar with no debug text. Final installed cold-boot verification on both units remains part of acceptance.
- **Lower graphics submission overhead.** Eligible pipelined SYSMEM render passes share one kernel job, up to engine and ABI
  limits; host replay preserved pass commands and ordering. The Apps-grid and Weather thermal benefit is **being verified**.
- **Hexagon NPU low-level calls advanced.** Unit 2 RAM tests pass rpcmem allocation, FastRPC mapping, dspqueue operations and
  2.5 MB inline. This is not a Core ML backend; larger inline allocation and post-kill queue re-creation still fail.
- **Per-unit identity building blocks exist.** A private generator creates serial, MLB, ROM and UUID values without printing
  them; ADT and NVRAM plumbing carries serial/MLB/ROM. Enforcement is incomplete and is a **release blocker**, not a finished
  feature; see below.

## Earlier December improvements included in this range

The candidate also includes the work recorded in the December 17 RC1 draft: broader Direct A830 rendering and recovery,
IOSurface pitch/copy-out compatibility, wider render-native clear-format handling, GPU fault containment, compute recovery,
and GPU/CPU performance work. Those are not all new tablet-verified fixes in Step 79.

The last measured benchmark snapshot in that draft was unit 2 Geekbench 7.1 Metal GPU **16443 / 16453** (December 17), versus
14971 on December 16, and CPU **2604 single-core / 9112 multi-core**. Later display, batching, loader and NPU changes were not
re-benchmarked in that record. No benchmark binaries are included in this repository or release.

## Step 79 verification snapshot

| Evidence | Result |
| --- | --- |
| Installed two-unit Step 79 acceptance | **IN PROGRESS** — no final visual, stability and recovery verdict in this draft |
| Unit 1 boot presentation | **RAM PASS** — logo, progress bar and no debug text; installed cold-boot carry-through still required |
| Unit 2 NPU | **RAM PASS for listed low-level calls** — not Core ML; the remaining failures are listed below |
| QuickTime, camera discovery, clean desktop/Apps grid, Chess, Blender launch | **Tablet-targeted PASS** — final packaged Step 79 re-checks remain |
| Step 79 land chain | **Host PASS** — engine 166/0/4, bundle-host 240 cases, lazy engine, CA 12 scenarios, render suite |
| FastRPC / dspqueue | **Host PASS** — 3,351,479/0 kernel checks, 5,527/0 port checks, 337/0 dspqueue checks |
| Blender compiler-service test | **Host timing flake recorded** — one PASS; two runs failed only kill/replacement timing after the request had finished |

See [December 20 results](../results-20261220.md) for exact scope and limitations. Older feature rows in
[STATUS.md](../STATUS.md) are historical unless the new current table supersedes them.

## Known issues

The full current list is [known-issues.md](../known-issues.md). In particular:

- **RELEASE BLOCKER: per-unit identity is not enforced.** The generator is manual; the builders accept an omitted file and can
  retain the legacy shared serial. `IOPlatformUUID` also remains shared without a separate per-unit chip-ID migration.
- **Apps grid and Weather run hot.** Step 79's submission-batching benefit is **being verified**, not measured.
- **TODO (lead):** fill in Apps-grid render-server jobs/s `<APPS_GRID_JOBS_S>` and Weather process CPU
  `<WEATHER_CPU_PERCENT>` from the 60-second Step 79 rows in both language versions before publication.
- **Weather particles are not drawn.** The fix is pending after Step 79.
- **Safari VP9/AV1 hardware decode fails after some uptime.** A chunked decoder-arena fix is host-only and intended for the
  next kernel collection.
- **On-screen keyboard drag over the bare desktop is 17-22 fps.** The cause is open.
- **Maps camera drifts on fast zoom.**
- **Music (FairPlay) does not work.**
- **Blender's 3D viewport is black.** Its launch fix does not fix the viewport.
- **NPU is not connected to Core ML; approximately 10 MB inline and post-kill queue creation fail.**
- **Windowed OpenGL's renderer name reads `(null)`**, despite the successful Chess/glwin rendering proof.
- Older RC1 findings not re-run on Step 79 are marked **NOT-RECHECKED** in the known-issues list, not silently closed.

The [v0.2.0-dp2 known-issue table](v0.2.0-dp2.en.md#known-issues) remains historical evidence for that older release. No old
issue is called fixed without newer tablet evidence.

## Per-unit identity: required install rule and current gap

Run `tooling/identity/gen-unit-identity.py` for the selected hardware unit **before the first build**. It uses cryptographic
randomness, creates a mode-0600 file without overwriting an existing identity, and never prints the values. Keep a private
backup beside that unit's records. The ADT build places serial, MLB and ROM; the platform stand-in mirrors MLB/ROM into NVRAM
with verdict-only logs.

**What is missing:** generation is not unconditional at install time; `build-native-image.sh` and the release composer permit a
missing file, and the static ADT fallback has a shared serial. The generated `platform-uuid` is not consumed: XNU derives
`IOPlatformUUID` from `unique-chip-id` and `chip-id`, whose default is shared. Changing that input affects keychain wrapping,
NativeAES, Bluetooth fallback addressing and ECID. The release path must refuse missing/mismatched identity and the owner must
resolve this migration before the per-unit requirement can be called satisfied. Never invent or copy another unit's values.

## Build and install

1. Read [INSTALL.en.md](../INSTALL.en.md) and [building.md](../building.md). The source-only release still needs the four
   non-public inputs listed there; non-reference units cannot use the disk writers, and Linux is not a build host.
2. Check out the eventual assigned release tag (this draft has none), fetch the pinned dependencies, and run the host checks.
3. Detect the one connected unit read-only and generate/retain its private identity **before** building. Confirm the ADT build
   actually receives `--unit-identity`; omission is not currently a hard failure.
4. Build locally from your own Apple IPSW and your unit's own data. No Apple or vendor image is supplied by the project.
5. RAM-boot first. Disk writes are limited to the supported reference-unit layouts and require the documented dry-run,
   verified backups and whole-region read-back.

There is no downloadable binary upgrade. Reference-unit maintainer packages keep per-unit rollback material, but those private
kits and hashes are not release attachments.

## Rollback

- **Before any write:** retain the Ubuntu-side full partition/GPT backup and this project's per-write backups. Do not retry an
  interrupted write blindly.
- **If the new system does not boot:** let the boot guard return to ABL fastboot, or use the documented hardware recovery.
  RAM images remain available and their payload takes precedence over the installed ESP.
- **Reference-unit Step 79 package:** revert the Data-side userland first while the Step 79 ESP still trusts both generations;
  verify the previous staging sums and camera registration. Then run that unit kit's recorded rollback chain to restore the
  Step 78 ESP and matching selector, with whole-region read-back. ESP restoration precedes selector restoration. This exact
  package rollback was dry-checked, not fully executed on a tablet.
- **Back to Android:** restore only your own Android boot set using the companion Ubuntu tool, as in
  [INSTALL.en.md — Recover](../INSTALL.en.md#recover). Never use another unit's backup or identity.

## Legal

Source is GPL-2.0-or-later with the exceptions in [NOTICE.md](../../NOTICE.md). Apple, Qualcomm and Xiaomi software, firmware,
keys and per-unit calibration are not distributed. This project is not affiliated with those companies.
