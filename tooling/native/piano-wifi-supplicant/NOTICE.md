# WPA3-SAE interoperability references

- Ath12kWifi at 61c3fac122ccfdc54c4adc70eae93c545918928c. The SAE host tests and the supplicant source lock provided the interoperability reference for group 19 H2E.
- wpa_supplicant 2.12, the release pinned by Ath12kWifi at that commit. Its SAE implementation generated the independent H2E password-element fixture. Its EAPOL-Key implementation specifies the AKM 8 AES-CMAC behavior.
- RFC 4493 section 4 and RFC 5903 section 8.1 supply the public cryptographic test inputs and results.

## Managed Wi-Fi

yzddmr6/onepluspad-2pro-macos at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
(BSD-2-Clause-Patent, copyright (c) 2026, Leo Zhang. All rights reserved.)
supplied the native handoff design and wire reference in
userland/wifi-services/sm8750-wifi-supplicant/{EnterpriseState.h,sm8750-wifi-supplicant.c}.
tooling/native/piano-wifi-supplicant/{piano-wifi-supplicant.c,ManagedJoin.h,tests/managed_host.c} implements it with Piano state,
bounded waits and per-association ownership. See UPSTREAM and package/PianoWifi/LICENSE.
Donor root LICENSE: Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
The donor driver LICENSE and package/PianoWifi/LICENSE share the same terms.
Piano supplicant changes and its original scheduling test are GPL-2.0-or-later.
