# `piano-touchid` — Native macOS Touch ID Daemon & CLI

Userland components for native macOS Touch ID on Xiaomi Pad 8 Pro (`piano`), backed by `PianoFingerprint.kext`, Qualcomm TrustZone (`gfpia.elf`, device-owned), `AppleCredentialManager`, and `AppleKeyStoreState`.

## Binaries
- `piano-biometrickitd`: Native Mach service (`com.apple.biometrickitd`) using `BiometricKitXPCServer` subclassing to serve:
  - Native macOS Lock Screen Touch ID unlock (`loginwindow` → `coreauthd` → `ACM` → `AppleKeyStoreState` → `pam_aks.so`)
  - Native System Settings → Touch ID & Password enrollment (Stage 1 `statusMessage: 100..355` + Stage 2 `BKExtendEnrollTouchIDOperation` + cancel `statusMessage: 99`), rename, and delete
  - `LAContext`, `bioutil`, and `sudo` (`pam_tid.so`)
- `piano-fingerprint-ctl`: CLI tool for direct TrustZone enrollment, verification, template listing, and deletion (`list`, `enroll`, `verify`, `delete`).
- `piano-fp-probe`: Low-level diagnostic tool for `PianoFingerprint.kext` IOUserClient.

## Build (macOS arm64)
```sh
make
```

## Runtime Dependencies (Device-Owned, Not Included in Repo)
Extract the signed Goodix TA (`gfpia.elf`) and model blobs from the tablet's own stock HyperOS partitions into `/usr/local/share/piano-goodix/` (never commit vendor firmware to this repository).

See [docs/drivers/fingerprint-touchid.md](../../../docs/drivers/fingerprint-touchid.md) for architecture, safety invariants, deployment, and rollback instructions.
