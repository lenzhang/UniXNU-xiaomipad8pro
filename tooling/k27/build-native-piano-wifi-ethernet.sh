#!/bin/bash
# Build package/PianoWifi/PianoWifiEthernet.cpp (the macOS side of the Wi-Fi path: an IOEthernetController that publishes the
# built-in primary en0 with its link down until the station's port opens, docs/drivers/wifi.md) as a k27 native kext: the
# objects in out/native-kexts/PianoWifiEthernet for tooling/k27/kext/PianoWifiEthernet.json. It has no hardware of its own and
# matches PianoWifi, which registers at its start at every level.
# The same translation unit carries PianoWifi80211 (PianoWifi80211.h, docs/drivers/wifi-menu.md section 5: the controller as a
# Wi-Fi interface for airportd, only with piano-wifi-apple80211=1): its host tests (the apple80211 request model and the
# descriptor prepare/complete model) run first, its kernel entries' stack is bounded after the compile, and the imports are checked
# against the kernel (IONetworkingFamily's and PianoWifi's are the KC link's to resolve).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ, CXX (host
#                compiler for the test, default c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
. "$D/tooling/k27/probe.sh"
P=$D/package/PianoWifi; O=$D/out/native-kexts/PianoWifiEthernet
mkdir -p "$O/host-tests" "$O/gen"
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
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
fi
host_tests_done
# en0's identity and naming: the drivers' own text and the descriptor's personalities on a model of IOKit, the network stack and
# configd's namer, in every order of a cable, a radio and the namer (tests/primary_host.cpp).
python3 "$P/tests/primary_sources.py" "$O/gen/primary.inc"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" -I "$D/package/include" -I "$O/gen" "$P/tests/primary_host.cpp" -o "$O/host-tests/primary_host"
"$O/host-tests/primary_host" || { echo "Error: PianoWifiEthernet host tests failed (primary_host)" >&2; exit 1; }
# These two need macOS's <net/if_media.h> and <net/if_dl.h>.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/awdl_core_host.cpp" -o "$O/host-tests/awdl_core_host"
"$O/host-tests/awdl_core_host" || { echo "Error: PianoWifiEthernet host tests failed (awdl_core_host)" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/apple80211_host.cpp" -o "$O/host-tests/apple80211_host"
"$O/host-tests/apple80211_host" || { echo "Error: PianoWifiEthernet host tests failed (apple80211_host)" >&2; exit 1; }
. "$D/tooling/k27/k27-sdk-env.sh" headers
python3 "$D/tooling/k27/build-native-kext.py" PianoWifiEthernet "$D/package/PianoWifi/PianoWifiEthernet.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" -I "$K27_HEADER_ROOT/inc-net-piano" --obj "${K27_OBJ:-k27-native-obj}"
# PianoWifi80211's entries run on a requesting process's kernel stack (the ioctl, airportd's: 16 KiB with the syscall's and the
# network stack's frames above ours) and on thread calls: at most 4 KiB of our own frames each. 3 KiB until wifi-gap A4
# (20261130-gap-wifi-bands) widened RegulatorySnapshot::Channel with maxBwMhz (58 channels, +6 B each): the ioctl path's
# local snapshot copies grew filterIoctl's worst chain 3056 -> 3744 (zz-c17-merge merge bisect, commit 225c6040), still
# 12.3 KiB free above on the 16 KiB stack.
for entry in filterIoctl attachTick scanDoneTick associationTick __ZN14PianoWifi802116reportEPKc sysctlAccept netPacketInput netBatchFinish; do
  python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoWifiEthernet.o" "$entry" --max 4096 --brief --indirect userIn,userOut >&2
done
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix __ZN18IONetworkInterface --library-prefix __ZN19IONetworkController --library-prefix __ZNK19IONetworkController \
  --library-prefix __ZN20IOEthernetController --library-prefix __ZNK20IOEthernetController --library-prefix __ZN15IONetworkMedium \
  --library-prefix __ZN19IOEthernetInterface --library-prefix __ZNK18IONetworkInterface \
  --library-prefix __ZNK19IOEthernetInterface --library-prefix __ZTV18IONetworkInterface \
  --library-prefix __ZTV19IOEthernetInterface --library-prefix __ZTV19IONetworkController \
  --library-prefix __ZTV20IOEthernetController --library-prefix _piano_wifi_net_ --library-prefix _piano_wifi_assoc_ --library-prefix _piano_wifi_user_control --library-prefix _piano_wifi_airlink_ | cut -c1-160 >&2
