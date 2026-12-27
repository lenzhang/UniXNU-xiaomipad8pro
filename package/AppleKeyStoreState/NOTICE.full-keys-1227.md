# Attribution: software SecureToken, owner and reference keys (full-keys-1227)

Adapted from **yzddmr6/onepluspad-2pro-macos** (https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Licence: BSD-2-Clause-Patent (`LICENSE` beside this file has the same terms).
Copyright (c) 2026 yzddMr6 and contributors. Changes: Copyright (c) 2026 Leo Zhang.

- Upstream paths: `drivers/common/platform/KeyStoreStandIn.cpp`; its host doubles `drivers/common/platform/tests/KeyStoreHostFixture.h`.
- Piano destination: `package/AppleKeyStoreState/`: `KeyStoreFileVault.h`, `KeyStoreAcm.h`, `KeyStoreCall.h`,
  and parts of `NativeKeyStoreEvents.cpp`, `PianoKeyStore.cpp`, `KeyStoreCrypto.h`, `KeyStoreDer.h` and `tests/KeyStoreHost.h`.
- Adaptation: one file per policy, Piano's per-account bags and board functions, its error codes for a closed bag and a missing
  identity (`UPSTREAM`), tests rewritten. The blob formats are unchanged.

| Commit | Subject | What it gave |
|---|---|---|
| `324095dc9356a6f4946ca7aec1e490cbdfa007fa` | platform: port system-keybag AppleKeyStore service for bluetoothd | the service and its key derivation; the bag calls were taken before this change |
| `111362e0bb7c404b2d177937cc21308628916277` | platform: add capability whitelist and per-UID user keybags to KeyStoreStandIn | the entitlement table (kClientPolicy) |
| `1ff8c12f1842ac0c06500035096efc2dbefb92c4` | platform: implement software FileVault SecureToken ops in KeyStoreStandIn | KeyStoreFileVault.h: the SecureToken blobs and selectors 74..78, 84, 85 |
| `53aa55681380cb7a46f9c7136afb37b822371f77` | platform: say what the software SecureToken changes, in comments and docs | the statement of what a software SecureToken is not |
| `5aabfbfa73233b3a650e9b51f566c2e642af8724` | keystore: inject verified ACM passphrase and BootPolicy credentials | KeyStoreAcm.h: the two credentials |
| `ed12fcd62766ffbbc469b1c7ecf546e521c5a48e` | keystore: one place writes the frame of an ACM credential | KeyStoreAcm.h: the command frame |
| `129013f869e16678d20a91b9f33a8e2a1d578817` | keystore: name the user where AppleCredentialManager looks for it | KeyStoreAcm.h: the place of the user UUID |
| `be95309bd54b9ae5ef6ebc83c285e14c6198663a` | keystore: open the account's keybag with the password that opens the device | already the rule of selector 9 here; checked, no code taken |
| `e4a0c2484c64fa5be9835fcd70d0cfe6367a329b` | keystore: ask of a caller what AppleSEPKeyStore asks, and no more | the entitlement rows for filevault, access-keychain-keys and sik.access |
| `ff9e80ece9b85e86cb12888af9e7ecc09c7735e5` | keystore: an account with a SecureToken owns the volume | kFvStateOwner in KeyStoreFileVault.h |
