# Fingerprint Sensor & Native macOS Touch ID (`PianoFingerprint` + `piano-biometrickitd`)

Native macOS Touch ID support for the Xiaomi Pad 8 Pro (`piano`, SM8750) using the side-mounted Goodix GF3656 capacitive fingerprint sensor, Qualcomm TrustZone (`gfpia.elf`, device-owned), `AppleCredentialManager` (`acm_fastsim=1`), and `AppleKeyStoreState`.

## 1. Hardware & TrustZone Boundary (Verified Against Stock DT / Linux Reference)
- **Sensor**: Goodix GF3656 (side power button, Type 49 / Dubai U4) behind Qualcomm TrustZone Secure SPI.
- **AP-controlled lines**:
  - Power rail: PMIC `L9B` (`vreg_l9b_3p3`, `3.3 V` HPM) via RPMh/SPMI (`PianoPower` / `PianoA830` owner tag).
  - Reset: `TLMM GPIO 73` (`ACTIVE_LOW`).
  - Interrupt: `TLMM GPIO 85` (`ACTIVE_HIGH`, rising-edge IRQ).
- **Hard safety invariants**:
  - Never touch TZ-reserved SPI/secure TLMM GPIOs (`36–39, 48–51, 74`).
  - `NativeUfs` `hostRpmbWrite()` strictly permits only `0x0003` authenticated data writes (+ `0x0005` `RESULT_READ`) with single-shot non-retrying SCSI issue; key programming (`0x0001`), config writes, secure write protect, and purge are hard-refused (`kIOReturnBadArgument`).
  - No vendor firmware or Apple binaries are included in this repository; `gfpia.elf` and Goodix model blobs are extracted locally from the tablet's own stock HyperOS partitions into `/usr/local/share/piano-goodix/`.

## 2. Architecture
1. **`package/PianoFingerprint` (`com.unixnu.driver.PianoFingerprint`)**
   - Manages sensor power/reset/IRQ and exposes `PianoFingerprintUserClient` for QTEE `SMCInvoke`, RPMB, and ACM calls.
   - Pre-allocates 3 contiguous DMA slabs at boot (`1536 KiB`, `1536 KiB`, `12 MiB`) lent via `IOSubMemoryDescriptor::withSubRange`, eliminating `-ENOMEM` when loading the ~11.7 MiB `gfpia.elf` after extended uptime.
   - Shares the `0x2000` QTEE RPMB listener buffer with `PianoKeyboard` via `piano_devauth_rpmb_buffer` (`package/PianoKeyboard/PianoDevauth.cpp`).
   - Calls `AppleCredentialManager::ProcessRawCommand` serialized on `acm->getWorkLoop()->runAction(...)` with `kAcmMesaSepPerm` (`0x0000010000000000ULL`):
     - Registers builtin Touch ID (`AcmSetBiometry`).
     - Injects exact 305-byte (`0x131`) `kACMCredentialTypeBiometryMatched(3)` payloads on verified hardware fingerprint matches.
     - For `BKOptionMatchForUnlock = 1` (`unlock_uid != 0`), calls `piano_aks_unlock_with_acm(uid, acm_handle)` in `AppleKeyStoreState`.
2. **`package/AppleKeyStoreState` (`KeyStoreAcm.h`, `NativeKeyStoreEvents.cpp`)**
   - Adds `acmHasCredential(handle, type)` (`kACMCommandContainsCredentialType`, command `4`, 32-byte wire frame).
   - Exports `piano_aks_unlock_with_acm(uint32_t uid, const uint8_t acmHandle[16])` and updates `unlockDevice()` (`scalarInput[3] != 0`) to verify `kAcmBiometryMatched` / `kAcmPassphrase` directly with ACM before calling `unlock(uid)`, allowing Lock Screen `pam_aks.so` (`lastatus`) to pass cleanly.
3. **`tooling/native/piano-touchid/piano-biometrickitd.mm`**
   - Subclasses `BiometricKitXPCServer` and publishes Mach service `com.apple.biometrickitd` (100% reversible via `/Library/LaunchDaemons/local.piano.touchid.plist` + `launchctl disable system/com.apple.biometrickitd`, zero `/System` modification).
   - Implements the exact macOS 27.3.1 `BiometricKit` / `LocalAuthentication` / `BiometricKitUI` wire contracts:
     - Returns a paired/authorized `BiometricKitAccessory` (`type=2, flags=0x6`) attached to identities (`Mac17,11` requirement).
     - Returns raw lockout bitmask `0x208` (`Unlocked + UnlockTokenValid`) in `getBioLockoutState` and `BKMatchDetailLockoutState`.
     - Delivers Stage 1 enrollment progress via `statusMessage: 100..355` (`percentCompleted = ((msg - 100) * 100) / 255`).
     - Supports Stage 2 extend-enrollment (`BKOptionMatchForExtendEnrollment = 1`, `BKFilterIdentity`) and sends `statusMessage: 99` (`0x63`, `BKOperationEndReasonCancelled`) on owner cancel so `BKUIFingerprintEnrollViewController` invokes `_finishEnrollmentPhaseTwo` and displays the Done button.

## 3. Deployment & Rollback (Zero `/System` Modification)
- Install built binaries to `/usr/local/libexec/piano-biometrickitd` and `/usr/local/bin/piano-fingerprint-ctl`.
- Disable stock `biometrickitd` and load the LaunchDaemon:
  ```sh
  sudo launchctl disable system/com.apple.biometrickitd
  sudo launchctl bootout system/com.apple.biometrickitd 2>/dev/null || true
  sudo install -m 644 -o root -g wheel local.piano.touchid.plist /Library/LaunchDaemons/local.piano.touchid.plist
  sudo launchctl bootstrap system /Library/LaunchDaemons/local.piano.touchid.plist
  ```
- Optional `sudo` Touch ID: add `auth sufficient pam_tid.so` to `/etc/pam.d/sudo_local`.
- **Rollback**:
  ```sh
  sudo launchctl bootout system/local.piano.touchid
  sudo rm -f /Library/LaunchDaemons/local.piano.touchid.plist
  sudo launchctl enable system/com.apple.biometrickitd
  ```

## 4. Real Tablet Verification Evidence (Xiaomi Pad 8 Pro, macOS 27.3.1 `26C91`)
- **ACM registration at boot**:
  `acmSetBiometry(builtin=1, avail=0x1) -> 0x0`
  `Listening on Mach service com.apple.biometrickitd (ready for Touch ID!)`
- **Native Lock Screen Touch ID unlock (~91–182 ms)**:
  `goodix event: FINGER_DOWN -> piano_goodix_verify rc=0 finger=6 -> acmInjectBiometryMatch(scope=1, flags=0x4) -> 0x0 -> DELIVERING matchResult identity='手指3' finger=6 credAdded=1`
- **Native System Settings → Touch ID & Password enrollment (Stage 1 + Stage 2 → Done button)**:
  Stage 1 (`statusMessage: 110..355`, 26 Goodix samples saved to TrustZone) → Stage 2 (`BKOptionMatchForExtendEnrollment=1`, `BKFilterIdentity`, `statusMessage: 99` on cancel → `_finishEnrollmentPhaseTwo` → Done) → `bioutil -c` reports `User 501: 2 biometric template(s)` persisting cleanly across cold reboots.
- **Cold-boot persistence**:
  Verified after reboot: `local.piano.touchid.plist` persists in `/Library/LaunchDaemons/`, `piano-biometrickitd` auto-starts, `acmSetBiometry` succeeds, and both TrustZone templates remain enrolled and unlock the lock screen.

## 5. Known Hardware Limitations
- **App Store purchases/installs and Apple Pay fall back to Apple ID password**:
  Local Touch ID workflows (Lock Screen unlock, System Settings enroll/rename/delete, `bioutil`, `sudo` via `pam_tid.so`, and apps using `LocalAuthentication` / `LAContext` without hardware BAA attestation) work end-to-end. However, App Store and Apple Pay authorization (`amsaccountsd` / `DeviceIdentity` / `PassKit`) requires Apple factory-provisioned Secure Enclave (`SEP`) Basic Attestation Architecture (`BAA`) signatures backed by the hardware System Identity Key (`SIK`, `kid=0`). Because SM8750 runs with `acm_fastsim=1` and software `AppleKeyStoreState` without an Apple SEP `SIK`, `ctkd` returns `0xe00002e2` (`NSOSStatusErrorDomain -25308`) during BAA certificate retrieval and `AMSBiometricsAvailabilityTask` (`AMSErrorDomain code=12`) falls back to the Apple ID password prompt.
