# `PianoFingerprint`

Native XNU kernel driver for the Xiaomi Pad 8 Pro (`piano`, SM8750) side-mounted Goodix GF3656 fingerprint sensor and native macOS Touch ID bridge.

## Responsibilities
1. **Sensor hardware control**: votes `vreg_l9b_3p3` (`3.3 V` HPM) via RPMh/SPMI, toggles reset (`TLMM GPIO 73`, active-low), and handles rising-edge IRQ (`TLMM GPIO 85`) without touching TZ-reserved SPI GPIOs (`36–39, 48–51, 74`).
2. **QTEE `SMCInvoke` transport**: allocates and lends 3 boot-reserved contiguous DMA slabs (`1536 KiB`, `1536 KiB`, `12 MiB`) via `IOSubMemoryDescriptor::withSubRange` so loading the ~11.7 MiB `gfpia.elf` TA never hits `-ENOMEM` after long uptime; coexists with `PianoKeyboard`'s `0x2000` RPMB listener via `piano_devauth_rpmb_buffer`.
3. **Scoped RPMB bridge**: forwards read/write-counter requests and strictly scoped `0x0003` authenticated writes via `NativeUfs`'s `hostRpmbWrite`, hard-refusing key programming (`0x0001`), config writes, and purge.
4. **Native Touch ID (`ACM` + `AppleKeyStoreState`) bridge**:
   - Calls `AppleCredentialManager::ProcessRawCommand` inside `acm->getWorkLoop()->runAction(...)` with `kAcmMesaSepPerm` (`0x0000010000000000ULL`) to register builtin Touch ID (`AcmSetBiometry`) and inject exact 305-byte (`0x131`) `kACMCredentialTypeBiometryMatched(3)` payloads on verified hardware matches.
   - When `unlock_uid != 0` (`BKOptionMatchForUnlock = 1`), invokes `piano_aks_unlock_with_acm(uid, acm_handle)` in `AppleKeyStoreState`, which verifies the `BiometryMatched` credential directly with ACM before unlocking the user's keybag.

See [docs/drivers/fingerprint-touchid.md](../../docs/drivers/fingerprint-touchid.md) for full details and tablet verification logs.
