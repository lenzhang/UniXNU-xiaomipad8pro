## Managed Wi-Fi

yzddmr6/onepluspad-2pro-macos at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
(BSD-2-Clause-Patent, copyright (c) 2026, Leo Zhang. All rights reserved.)
supplied the native handoff design and wire reference in
drivers/soc/wifi/Sm8750Wifi/{Sm8750Wifi.cpp,Sm8750Wifi80211.h,Sm8750WifiEthernet.cpp,Sm8750WifiNet.h,WifiApple80211.h,WifiNet.h,WifiAssocSnapshot.h,WifiSta.h,WifiProfile.h}.
package/PianoWifi/{PianoWifi.cpp,PianoWifi80211.h,PianoWifiEthernet.cpp,PianoWifiNet.h,WifiApple80211.h,WifiNet.h,WifiAssocSnapshot.h,WifiSta.h,WifiProfile.h,WifiUserControl.h} implements it with Piano state,
bounded waits and per-association ownership. See UPSTREAM and package/PianoWifi/LICENSE.
Donor root LICENSE: Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
The donor driver LICENSE and package/PianoWifi/LICENSE share the same terms.
Original controls in package/PianoWifi/tests/{apple80211,net,sta,sae}_host.cpp.

## Late firmware and restarts

WifiRestart.h, tests/latewifi_host.cpp and tests/latewifi_sources.py are new code of this repository (BSD-2-Clause-Patent,
Copyright (c) 2026 Leo Zhang). The timeouts of drivers/net/wireless/ath/ath12k in yzddmr6/linux-sm8750-piano at b5100d5f2e0b
(ATH12K_QMI_WLANFW_TIMEOUT_MS, MHI_TIMEOUT_DEFAULT_MS) were read for their behaviour. No code was taken from it.

## AirDrop AWDL RSSI and block-ack recovery

Adapted from sqlsec/Snapdragon-Hackintosh PR #120, commit `bca6ed3e57199f2fadc501d8ddc7499b9270a628`, MIT License,
Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors (`LICENSES/Snapdragon-Hackintosh-MIT.txt`).
- Per-frame RX RSSI from the frame's own descriptor: `tools/patches/ath12k-awdl-en0-channel-and-rssi.patch`
  (`wifi7/dp_mon.c`, `RX_MSDU_END_INFO12_USER_RSSI`, 0/0x80 none) re-expressed in `WifiHw.h` (`kRxDescInfo12`),
  `WifiDp.h` (`dpRxUserRssi`, `DpRxMeta::rssiDbm`), `PianoAwdlRadio.h` (`piano_wifi_awdl_rx_data.rssi_dbm`) and
  `WifiAwdlBridge.h` `onRxData`; tests `awdl_radio_host` (`testRxDescriptorRssi`) and `awdl_bridge_host`. Piano's AWDL action
  frames come from WMI_MGMT_RX's own per-frame header (no monitor status ring is used); the descriptor value is the DP path's.
- AWDL block-ack recovery: the ADDBA/DELBA hook and queue update of `X1EWifiAwdl.cpp` / the overlay's `nw_awdl_ba_rx_hook`
  and `awdl_build_addba_action`, re-expressed in `WifiAwdlBridge.h` (`handleBaAction`, `buildBaResponse`, reorder-queue
  update) with the `awdl_bridge_host` checks. The reference's bulk hardware-data-path stall fallback has no counterpart in
  Piano's WMI data TX path, whose bounded NO_ACK retries and slot timeouts stand.
