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
