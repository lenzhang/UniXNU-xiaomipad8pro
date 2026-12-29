#!/bin/bash
# Build package/PianoWifi/PianoWifiEthernet.cpp (the macOS side of the Wi-Fi path: an IOEthernetController that publishes en1
# with its link down and the scan list of PianoWifi's level 6, docs/drivers/wifi.md section 13.1) as a k27 native kext: the
# objects in out/native-kexts/PianoWifiEthernet for tooling/k27/kext/PianoWifiEthernet.json. It has no hardware of its own and
# matches the resource PianoWifiLink, which PianoWifi publishes only when level 6 came up, so it is inert without piano-wifi=6.
# The same translation unit carries PianoWifi80211 (PianoWifi80211.h, docs/drivers/wifi-menu.md section 5: the controller as a
# Wi-Fi interface for airportd, only with piano-wifi-apple80211=1): its host tests (the apple80211 request model and the
# descriptor prepare/complete model) run first, its kernel entries' stack is bounded after the compile, and the imports are checked
# against the kernel (IONetworkingFamily's and PianoWifi's are the KC link's to resolve).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ, CXX (host
#                compiler for the test, default c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh" headers
. "$D/tooling/k27/probe.sh"
P=$D/package/PianoWifi; O=$D/out/native-kexts/PianoWifiEthernet
mkdir -p "$O/host-tests"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/apple80211_host.cpp" -o "$O/host-tests/apple80211_host"
"$O/host-tests/apple80211_host" || { echo "Error: PianoWifiEthernet host tests failed (apple80211_host)" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/iouc_host.cpp" -o "$O/host-tests/iouc_host"
"$O/host-tests/iouc_host" || { echo "Error: PianoWifiEthernet host tests failed (iouc_host)" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/tx_pull_host.cpp" -o "$O/host-tests/tx_pull_host"
"$O/host-tests/tx_pull_host" || { echo "Error: PianoWifiEthernet host tests failed (tx_pull_host)" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/wifi_apple80211_scan_stress_host.cpp" -o "$O/host-tests/wifi_apple80211_scan_stress_host"
"$O/host-tests/wifi_apple80211_scan_stress_host" || { echo "Error: PianoWifiEthernet host scan stress test failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/wifi_link_quality_host.cpp" -o "$O/host-tests/wifi_link_quality_host"
"$O/host-tests/wifi_link_quality_host"
# awdl0 (docs/drivers/wifi-awdl.md): the host tests of the AWDL control plane, then the IONetworkingFamily-188 form of
# IONetworkInterface.h (an IOEthernetInterface subclass needs its slots 5..10) ahead of the SDK's in the include path.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/awdl_core_host.cpp" -o "$O/host-tests/awdl_core_host"
"$O/host-tests/awdl_core_host" || { echo "Error: PianoWifiEthernet host tests failed (awdl_core_host)" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/awdl_ring_host.cpp" -o "$O/host-tests/awdl_ring_host"
"$O/host-tests/awdl_ring_host" || { echo "Error: PianoWifiEthernet host tests failed (awdl_ring_host)" >&2; exit 1; }
for c in nw_awdl_proto nw_p2p_awdl; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -c "$P/awdl/$c.c" -o "$O/host-tests/$c.o" \
    || { echo "Error: PianoWifiEthernet host compile failed ($c.c)" >&2; exit 1; }
done
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" -I "$D/package/include" "$P/tests/awdl_engine_host.cpp" "$O/host-tests/nw_awdl_proto.o" "$O/host-tests/nw_p2p_awdl.o" \
  -o "$O/host-tests/awdl_engine_host"
"$O/host-tests/awdl_engine_host"
python3 -I "$D/tooling/k27/sync-ionetworkinterface-188.py" "$K27_HEADER_ROOT/inc-net-piano" "$O/inc-net-188" >&2
python3 "$D/tooling/k27/build-native-kext.py" PianoWifiEthernet "$D/package/PianoWifi/PianoWifiEthernet.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" -I "$O/inc-net-188" -I "$K27_HEADER_ROOT/inc-net-piano" --obj "${K27_OBJ:-k27-native-obj}"
# PianoWifi80211's entries run on a requesting process's kernel stack (the ioctl, airportd's: 16 KiB with the syscall's and the
# network stack's frames above ours) and on thread calls: at most 4 KiB of our own frames each. 3 KiB until wifi-gap A4
# (20261130-gap-wifi-bands) widened RegulatorySnapshot::Channel with maxBwMhz (58 channels, +6 B each): the ioctl path's
# local snapshot copies grew filterIoctl's worst chain 3056 -> 3744 (zz-c17-merge merge bisect, commit 225c6040), still
# 12.3 KiB free above on the 16 KiB stack.
for entry in filterIoctl attachTick scanDoneTick associationTick __ZN14PianoWifi802116reportEPKc sysctlAccept netPacketInput netBatchFinish \
    PianoWifiAwdl7request PianoWifiAwdlUc14externalMethod PianoWifiAwdlInterface14performCommand PianoWifiAwdl15drainNodeEvents \
    PianoWifiAwdl5start PianoWifiAwdl8actionRx PianoWifiAwdl6dataRx PianoWifiAwdl12outputPacket PianoWifiAwdl12stateChanged \
    PianoWifiAwdl15sequenceChanged PianoWifiAwdl4stop; do
  python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoWifiEthernet.o" "$entry" --max 4096 --brief --indirect userIn,userOut >&2
done
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix __ZN18IONetworkInterface --library-prefix __ZN19IONetworkController --library-prefix __ZNK19IONetworkController \
  --library-prefix __ZN20IOEthernetController --library-prefix __ZNK20IOEthernetController --library-prefix __ZN15IONetworkMedium \
  --library-prefix __ZN19IOEthernetInterface --library-prefix __ZNK18IONetworkInterface \
  --library-prefix __ZNK19IOEthernetInterface --library-prefix __ZTV18IONetworkInterface \
  --library-prefix __ZTV19IOEthernetInterface --library-prefix __ZTV19IONetworkController \
  --library-prefix __ZTV20IOEthernetController --library-prefix _piano_wifi_net_ --library-prefix _piano_wifi_assoc_ --library-prefix _piano_wifi_user_control --library-prefix _piano_wifi_awdl_ | cut -c1-160 >&2
# awdl0 (docs/drivers/wifi-awdl.md): the layouts the KC link's vtable check (tooling/k27/kext/PianoWifiEthernet.json) compares with the
# family's — IOEthernetInterface's 346 slots, IOEthernetController's 400 — and the one thing a slot count cannot show: the subclass
# may name only the family's still-reserved IONetworkInterface slots 11..15 (27.3 exports no 5..10; sync-ionetworkinterface-188.py).
python3 "$D/tooling/k27/check-kext-vtable-slots.py" "$O/PianoWifiEthernet.o" PianoWifiAwdlInterface=346 PianoWifiAwdl=400
probe_output names "reserved IONetworkInterface slots" nm -m "$O/PianoWifiEthernet.o"
if probe_match "reserved slots named" grep '(undefined).*_RESERVEDIONetworkInterface' <<< "$names" > "$O/host-tests/reserved.txt" &&
   probe_match "reserved slots outside 11..15" grep -v 'RESERVEDIONetworkInterface1[1-5]Ev$' "$O/host-tests/reserved.txt"; then
  echo "Error: the object names a reserved IONetworkInterface slot the 27.3 family does not export (header sync)" >&2; exit 1
fi
