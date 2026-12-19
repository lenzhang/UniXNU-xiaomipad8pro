# Step 3.6.77 pad1 package preparation

These scripts assemble a new beta1 KC, the Step 76 userland, the YUV-default fix, and the built-in camera extension fix. They do not choose the final TIP, boot a tablet, or install anything by default.

The full plan is recorded in the lead's display host-check area as `STEP77-PACKAGE-PLAN.md`.

## Prerequisites

- The final integrated Step 76 + video + camera commit (`TIP`), containing `95fc7208a`, `d4e6545db`, `74b397a38`, `cdd6f93b2`, and `56fbdb15c`.
- A sealed Step 76 pad1 kit and its `EXPECTED_STAGE_SUM`.
- The normal Step 65/76 release and producer worktrees under `$HOME/scratch` (override with `PIANO_SCRATCH`, `RELEASE77_WT`, and `PRODUCER77_WT`).
- For a real build: `PIANO_CAMERA_APPROVAL` naming the genuine B-TC approval capture, and `PIANO_FULL_SEED` naming a full sparse seed whose geometry exactly matches Step 76 pad1 (33,554,432 pages / 137,438,953,472 logical bytes). The old 12 GiB-class `out/turnip-a830/stage/scratch-data.img` is not accepted.
- Before the installed-store RAM path: the lead's explicit `RAM77_MODE=installed-store` decision. This path resumes and changes pad1's Data.

## Commands

All shell entry points default to `--dry-run` or `--check-only`; Python mutation entry points default to dry validation.

```bash
# Read-only checks at any TIP
bash tooling/release/step77/producer77.sh --dry-run TIP
bash tooling/release/step77/build-kc77.sh --check-only TIP
bash tooling/release/step77/chain-landdb1x.sh --dry-run TIP
bash tooling/release/step77/package-camera77.sh --dry-run TIP
bash tooling/release/step77/wt-s36p77-make.sh --dry-run TIP
bash tooling/release/step77/build-ram77.sh --dry-run TIP
bash tooling/release/step77/pad1-proof77.sh --dry-run TIP

# Foreground host production (build/sign only; no fastboot or install)
PIANO_CAMERA_APPROVAL=/path/to/genuine-capture \
PIANO_FULL_SEED=/path/to/pad1-matching-full-seed \
RAM77_MODE=installed-store \
bash tooling/release/step77/producer77.sh --build TIP
```

`producer77.sh` runs `landdb1x`, the new KC and audits, the Metal build, the signed camera package, release registration, the Step 76 userland stager, the nine-row camera layer, full-seed generation, ESP/installer composition, sealing, offline verification, and RAM-image construction. For a custom RAM output, set `RAM77_OUT` before the producer and `RAM77_RECORD` before the proof runner.

## Artifact contract

- `/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77`: `KC-s36p77-beta1.bin`, `K-s36p77.macho`, audit/provenance JSON, firmware, SHA256SUMS.
- `$RELEASE77_WT/out/camera-s36p77-package`: all three signed camera executables, both app seals, and `cdhashes.json`.
- `$RELEASE77_WT/out/step36p77-pad1`: Step 76 userland plus exactly nine replaced camera rows, updated archive and trust cache, full `seed-s36p77`, composed ESP and rollback pair, manifest and SHA256SUMS.
- `/Volumes/extssd2tb/scratch/s36p77-staging/ram-pad1`: signed RAM image and `ram-record.json`.

The installed ESP keeps the 32-byte installed-store placeholder. The full camera seed is a separate volatile/scratch artifact; it is not silently substituted into the pool-only installed-store boot.

## Proof, install, rollback

After production and the lead's Data-mode decision:

```bash
RAM77_MODE=installed-store bash tooling/release/step77/pad1-proof77.sh --ram TIP
```

This checks boot, ssh, GUI/login, 8/8 CPUs, boot-time YUV=false, GPLite, userland sums, activation, and the new runtime CDHash. Manually verify coloured 1:1 QuickTime playback and Magnifier front/rear discovery, then record `RAM-OPTICAL-PASS` in the proof directory. Installation refuses without that file and `RAM77_OPTICAL_CONFIRM=1`:

```bash
RAM77_OPTICAL_CONFIRM=1 bash tooling/release/step77/pad1-proof77.sh --install TIP
```

The generated installer performs its normal `--check` and maint dry run before writing only `boot_a` and the ESP. It performs read-back and cold-boot regression; the proof runner rechecks YUV and camera runtime state. Repeat the optical checks on disk.

Rollback first deactivates the new extension and restores Step 76 userland, then uses the Step 77 kit's own maint rollback for the Step 76 ESP and matching `boot_a`, and finally reactivates the old extension and checks its old CDHash:

```bash
ROLLBACK77_CONFIRM=1 bash tooling/release/step77/pad1-proof77.sh --rollback TIP
```

Never boot the old ESP while Step 77-only code or registration is still installed. Never touch xbl/abl/tz/hyp/vbmeta/dtbo/persist/vendor_boot, any `_b` partition, or the Data store in the maint install/rollback path.

## Lead decisions still open

1. Installed-store attended RAM proof versus a lead-supplied scratch-store plan. The ordinary pool-only line cannot boot a full seed with `data-persist=0`.
2. The genuine approval capture and full sparse base-seed inputs.
3. Whether to retain the existing release policy that trust-caches Capture. The camera layer preserves the old policy; it does not change it independently.
