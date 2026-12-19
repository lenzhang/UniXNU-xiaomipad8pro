# Step 3.6.78 pad1 package preparation

These scripts assemble a new beta1 KC, the Step 77 userland, the YUV-default fix, and the built-in camera extension fix. They do not choose the final TIP, boot a tablet, or install anything by default.

The full plan is recorded in the lead's display host-check area as `STEP78-PACKAGE-PLAN.md`.

## Prerequisites

- The final integrated Step 77 + video + camera commit (`TIP`), containing `95fc7208a`, `d4e6545db`, `74b397a38`, `cdd6f93b2`, and `56fbdb15c`.
- A sealed Step 77 pad1 kit and its `EXPECTED_STAGE_SUM`.
- The normal Step 65/77 release and producer worktrees under `$HOME/scratch` (override with `PIANO_SCRATCH`, `RELEASE78_WT`, and `PRODUCER78_WT`).
- Optional scratch mode only: `PIANO_CAMERA_APPROVAL` naming the genuine B-TC approval capture, and `PIANO_FULL_SEED` naming a full sparse seed whose geometry exactly matches Step 77 pad1 (33,554,432 pages / 137,438,953,472 logical bytes). Neither is needed for the installed-store kit. The old 12 GiB-class `out/turnip-a830/stage/scratch-data.img` is not accepted.
- Before the installed-store RAM path: the lead's explicit `RAM78_MODE=installed-store` decision. This path resumes and changes pad1's Data.

## Commands

All shell entry points default to `--dry-run` or `--check-only`; Python mutation entry points default to dry validation.

```bash
# Read-only checks at any TIP
bash tooling/release/step78/producer78.sh --dry-run TIP
bash tooling/release/step78/build-kc78.sh --check-only TIP
bash tooling/release/step78/chain-landdb1x.sh --dry-run TIP
bash tooling/release/step78/package-camera78.sh --dry-run TIP
bash tooling/release/step78/wt-s36p78-make.sh --dry-run TIP
bash tooling/release/step78/build-ram78.sh --dry-run TIP
bash tooling/release/step78/pad1-proof78.sh --dry-run TIP

# Foreground host production (build/sign only; no fastboot or install)
PIANO_CAMERA_APPROVAL=/path/to/genuine-capture \
PIANO_FULL_SEED=/path/to/pad1-matching-full-seed \
RAM78_MODE=installed-store \
bash tooling/release/step78/producer78.sh --build TIP
```

`producer78.sh` runs `landdb1x`, the new KC and audits, the Metal build, the signed camera package, release registration, the Step 77 userland stager, the nine-row camera layer, ESP/installer composition, sealing, offline verification, and RAM-image construction. Full-seed generation is a separate optional `seed-from-live78.py` step. For a custom RAM output, set `RAM78_OUT` before the producer and `RAM78_RECORD` before the proof runner.

## Artifact contract

- `/Volumes/extssd2tb/scratch/s36p78-staging/audited-kcs-s36p78`: `KC-s36p78-beta1.bin`, `K-s36p78.macho`, audit/provenance JSON, firmware, SHA256SUMS.
- `$RELEASE78_WT/out/camera-s36p78-package`: all three signed camera executables, both app seals, and `cdhashes.json`.
- `$RELEASE78_WT/out/step36p78-pad1`: Step 77 userland plus exactly nine replaced camera rows, updated archive and trust cache, composed ESP and rollback pair, manifest and SHA256SUMS; an optional `seed-s36p78` when scratch mode is explicitly built.
- `/Volumes/extssd2tb/scratch/s36p78-staging/ram-pad1`: signed RAM image and `ram-record.json`.

The installed ESP keeps the 32-byte installed-store placeholder. The full camera seed is an optional volatile/scratch artifact; it is not silently substituted into the pool-only installed-store boot.

**A `data-persist=2` RAM boot runs pad1's INSTALLED userland.** It proves the new KC, trust cache, boot-time YUV default, CPUs, GUI and QuickTime path. It does not install or prove the Step 78 Metal driver or camera extension. Those driver/camera gates run only after the kit is installed and the camera extension is activated on the installed boot.

The RAM proof's QuickTime gate requires the tour step and two recorded frames with non-black luma and average saturation at least 30 (the Step 77 colored/black controls measured 41.7/16.8). The frames remain in the evidence directory for human review.

## Proof, install, rollback

After production and the lead's Data-mode decision:

```bash
RAM78_MODE=installed-store bash tooling/release/step78/pad1-proof78.sh --ram TIP
```

This checks boot, ssh, GUI/login, 8/8 CPUs, boot-time YUV=false, GPLite, userland sums, activation, and the new runtime CDHash. Manually verify coloured 1:1 QuickTime playback and Magnifier front/rear discovery, then record `RAM-OPTICAL-PASS` in the proof directory. Installation refuses without that file and `RAM78_OPTICAL_CONFIRM=1`:

```bash
RAM78_OPTICAL_CONFIRM=1 bash tooling/release/step78/pad1-proof78.sh --install TIP
```

The generated installer performs its normal `--check` and maint dry run before writing only `boot_a` and the ESP. It performs read-back and cold-boot regression; the proof runner rechecks YUV and camera runtime state. Repeat the optical checks on disk.

Rollback first deactivates the new extension and restores Step 77 userland, then uses the Step 78 kit's own maint rollback for the Step 77 ESP and matching `boot_a`, and finally reactivates the old extension and checks its old CDHash:

```bash
ROLLBACK78_CONFIRM=1 bash tooling/release/step78/pad1-proof78.sh --rollback TIP
```

Never boot the old ESP while Step 78-only code or registration is still installed. Never touch xbl/abl/tz/hyp/vbmeta/dtbo/persist/vendor_boot, any `_b` partition, or the Data store in the maint install/rollback path.

## Lead decisions still open

1. Installed-store attended RAM proof versus a lead-supplied scratch-store plan. The ordinary pool-only line cannot boot a full seed with `data-persist=0`.
2. The genuine approval capture and full sparse base-seed inputs.
3. Whether to retain the existing release policy that trust-caches Capture. The camera layer preserves the old policy; it does not change it independently.
