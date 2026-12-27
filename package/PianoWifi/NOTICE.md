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
