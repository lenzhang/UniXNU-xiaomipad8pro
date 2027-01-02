#!/bin/bash
# Build package/PianoWifi (the WCN7860 Wi-Fi on PCIe0: level 1 a read-only survey, level 2 the power sequence, level 3 the PCIe0
# root complex and the link, level 4 the firmware over MHI, level 5 the firmware's QMI service, level 6 the copy engine, the host
# transport and a passive scan) as a k27 native kext: the host tests first (tests/wifi_host.cpp: the level 1 read gates, the
# decoders, the SMMU scan, the cmd-db lookup and the PMIC survey; tests/bringup_host.cpp: the rail votes, the pin and PHY sequence
# order, the link polls and their timeouts, the configuration space and BAR sizing, the MHI boot state machine;
# tests/qmi_host.cpp: the QMI codec, the router, the MHI channels and the WLAN firmware's service; tests/wmi_host.cpp: the copy
# engine's registers and rings, the transport's handshake and credits, the firmware's message interface, the radio's set-up
# before a virtual device (the hardware mode, the parameters, the regulatory event and the channel list: docs §10.27), the scan
# and its list; tests/assoc_host.cpp: level 7's messages, built and read back the way the firmware reads them (the regulatory
# rules, the channel list, a started station, a peer, its association, the keys, a management frame) —
# each with its injected faults), then the objects in out/native-kexts/PianoWifi for tooling/k27/kext/PianoWifi.json. The macOS
# side of level 6 (en1) is its own kext: tooling/k27/build-native-piano-wifi-ethernet.sh. Inert without the boot argument
# piano-wifi (docs/drivers/wifi.md). No firmware is in the build: levels 4 and 5 read it at run time from the tablet's own
# modem_a partition.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
. "$D/tooling/k27/probe.sh"
P=$D/package/PianoWifi; O=$D/out/native-kexts/PianoWifi
mkdir -p "$O/host-tests" "$O/gen"
# The known-set tables (firmware/known-sets/README.md): hashes and sizes only, no blob; the level 4 image hash names the
# set selected with piano-fwset when this build's amss pin misses (WifiPbl.h fwsetClause, PianoWifi.cpp imageHash). From
# firmware/known-sets alone (the host tests link the same table); check-kext-fwsets.py fails the build on anything but the
# real sets (a host-test fixture set must never reach a kext).
python3 "$D/tooling/firmware/make-fwset-header.py" --out-dir "$O/gen"
python3 "$D/tooling/firmware/check-kext-fwsets.py" "$O/gen"
python3 "$D/tooling/persist/wifi_board_header.py" > "$O/gen/WifiBoard.h"
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
"$D/package/include/tests/run.sh"   # PianoWcnRails.h: the rails shared with PianoBluetooth (docs/drivers/bluetooth.md section 7)
# WifiQrtr.c (the copy of PianoPower's QRTR codec) is a C source: the level 5 test links its object.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/WifiQrtr.c" -o "$O/host-tests/WifiQrtr.o"
for t in user_control_host wifi_host qmi_host assoc_host profile_host sta_host dp_host dp_cache_host dma_layout_host phy_host width_host ba_host aspm_host deaf_join_host reg11d_host; do
  EXTRA=; [ "$t" = qmi_host ] && EXTRA="$O/host-tests/WifiQrtr.o"
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" -I "$O/gen" "$P/tests/$t.cpp" $EXTRA -o "$O/host-tests/$t"
  "$O/host-tests/$t" || { echo "Error: PianoWifi host tests failed ($t)" >&2; exit 1; }
done
# The restart, power and wait paths of PianoWifi.cpp itself, on a virtual clock (tests/latewifi_host.cpp).
python3 "$P/tests/latewifi_sources.py" "$O/gen/latewifi.inc"
# Its receive turn, with AirDrop's data beside the station's (tests/awdl_transfer_host.cpp).
python3 "$P/tests/awdl_transfer_sources.py" "$O/gen/awdl_transfer.inc"
# The held log's helper, likewise (tests/log_worker_host.cpp).
python3 "$P/tests/log_worker_sources.py" "$O/gen/log_worker.inc"
# The scan slot and the front end's completions, around a leave (tests/scan_leave_host.cpp).
python3 "$P/tests/scan_leave_sources.py" "$O/gen/scan_leave.inc"
for t in latewifi_host scan_leave_host log_worker_host bringup_host pcie_sleep_host msix_host irq_sleep_host awdl_bridge_host awdl_radio_host awdl_transfer_host net_host wmi_host he_host sae_host rejoin_regdb_model_host tx_pull_host wifi_reo_wmi_stress_host addba_churn_host wifi_conn_monitor_host dp_host dp_cache_host datapath_host datapath_vht_host dma_layout_host; do
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I "$P" -I "$D/package/include" -I "$O/gen" "$P/tests/$t.cpp" -o "$O/host-tests/$t"
  "$O/host-tests/$t" || { echo "Error: PianoWifi host tests failed ($t)" >&2; exit 1; }
done
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
# FatVolume.{c,h} is compiled straight from PianoPower.
python3 "$D/tooling/k27/build-native-kext.py" PianoWifi "$P/PianoWifi.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/WifiFirmware.c" "$D/package/PianoPower/FatVolume.c" "$P/WifiQrtr.c" "$P/WifiProfileFile.c" "$P/WifiProbeRoute.c" "$O/gen/PianoFwSets.c" \
  -I "$P" -I "$D/package/PianoPower" -I "$O/gen" -I "$K27_HEADER_ROOT/inc-net-piano" --obj "${K27_OBJ:-k27-native-obj}"
# The ladder's own frames stay well inside its 16 KiB kernel stack (boots 10c, 10d and 10d-ctl, 2026-11-14, overflowed it as level
# 6 began, with about 16 KiB of them: whole-object resets inlined into level 6, now renew() in place): at most 6 KiB from each
# thread's entry, the function-pointer targets of the I/O tables, the hooks and en0's callbacks included (an over-estimate).
IND=spmiRd,spmiWr,spmiDelay,hwRead,hwWrite,hwUdelay,hwMsleep,hwNow,hwVoteLock,hwVrm,hwPmic,hwStep,barRd,barWr,chipIoRead,chipIoWrite
IND=$IND,linkNote,publishRegulatory,staNote,staReport,staHook,wlfwClaim,wlfwSendMessage,wlfwFileSize,wlfwFileRead,wlfwMemory,wlfwRegion,wlfwStepNote,wlfwEventNote
IND=$IND,lockCountryTransport,piano_wifi_assoc_regulatory_end,macModeNote,awdlOnlyHook
for entry in __ZN9PianoWifi6threadEPvi __ZN9PianoWifi10stopThreadEPvi __ZN9PianoWifi10parkThreadEPvi deferPrinter portSend haltWatch; do
  python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoWifi.o" "$entry" --max 6144 --brief --indirect "$IND" >&2
done
# Keep the direct ladder chain and all discovery entries under 4 KiB. The older all-to-all indirect check
# above includes unrelated paths (e.g. SPMI reads calling staHook) and keeps its original 6 KiB ceiling.
python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoWifi.o" __ZN9PianoWifi6threadEPvi --max 4096 --brief >&2
for entry in awdlTurn awdlEnd staHook WifiAwdlBridge piano_wifi_awdl_; do
  python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoWifi.o" "$entry" --max 4096 --brief --indirect "$IND" >&2
done
# PianoA830's locks, NativeUfs's partition reader and PianoPower's ADSP timestamp are resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_gcc_vote_owner --library-prefix _piano_wcn_ --library-prefix _native_ufs_part_ --library-prefix _piano_spmi_words \
  --library-prefix _piano_adsp_ready_at_ms | cut -c1-160 >&2
