#!/bin/bash
# Build package/PianoPower (battery and charging: the fuel gauges, the charger PMIC's port state, the audio DSP's charger firmware) as a
# k27 native kext: the host tests first (tests/power_host.cpp: the PMIC RTC readout and its date math (PmicRtc.h, RtcReadout.h), the
# charger PMIC discovery, the charger watchdog's gates, pets and clear (ChargerWdog.h) and the charging enable command's gates, set,
# pulse and register record (ChargerEnable.h) over an SPMI model, the software I2C bus against a bq27z561 model, the MCA codec and charging policy against a
# model of the DSP, and ChargePolicy wired to the codec (ChargeLink.h, piano-power-policy=1) against the same model; tests/policy_host.cpp:
# ChargePolicy.c alone against a firmware and source model; tests/port_events_host.cpp: the USB-C port events' fan-out), then the
# objects in out/native-kexts/PianoPower for tooling/k27/kext/PianoPower.json. Inert without the boot argument piano-power
# (docs/drivers/charging.md).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CC/CXX (host compilers
#                for the tests, default cc/c++)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
P=$D/package/PianoPower
T=$D/out/native-kexts/PianoPower/host-tests; mkdir -p "$T"
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$D/package/include" "$P/tests/observe_host.cpp" -o "$T/observe_host"
"$T/observe_host" || { echo "Error: read-only ADSP observation host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" -I "$D/package/include" \
  "$P/tests/cx_holders_host.cpp" -o "$T/cx_holders_host"   # machdep.piano_cx_holders: the AOP's log of who held CX in a sleep
"$T/cx_holders_host" || { echo "Error: CX holder log host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" -I "$D/package/include" \
  "$P/tests/ddr_stats_host.cpp" -o "$T/ddr_stats_host"   # machdep.piano_ddr_gears: the DRAM's gears and everyone's votes
"$T/ddr_stats_host" || { echo "Error: DRAM gear table host tests failed" >&2; exit 1; }
# The IPCC receive doorbell as an interrupt (AdspIpcc.h, piano-adsp-irq=1): the handler's drain over a fake RECV_ID
# register (a wake ends the wait at once, a foreign doorbell wakes nobody, 32 per entry, strays/storm and the misses
# fall back to the ladder), the wait's bound and the verdict's truth table.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/common" "$P/tests/adsp_irq_host.cpp" -o "$T/adsp_irq_host"
"$T/adsp_irq_host" || { echo "Error: PianoAdsp IPCC doorbell IRQ host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror "$P/tests/trace_host.cpp" -o "$T/trace_host"
"$T/trace_host" || { echo "Error: ADSP trace decoding host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/pon_history_host.cpp" -o "$T/pon_history_host"
"$T/pon_history_host" > "$T/pon-history-fixture.txt"
tail -1 "$T/pon-history-fixture.txt"
"$D/package/include/tests/run.sh"   # PianoScmLock.h: the secure-call lock around every SCM request and PAS sequence (docs/scm-lock.md)
G=$T/gen; mkdir -p "$G"
# The firmware known sets (firmware/known-sets/, boot arg piano-fwset) for the HOST TESTS: the C tables the codec and PianoPower
# map through, plus the shift/noid host-test fixtures beside the real sets. Host tests only: this directory is never on the kext's
# include path. The kext's own tables come from firmware/known-sets alone, generated into the kext's gen dir at the kext build
# below (a kext carrying "shift" would send shifted MCA property ids, writes included, to a real unit's charger firmware).
python3 "$D/tooling/firmware/make-fwset-header.py" --sets "$D/firmware/known-sets" --sets "$P/tests/fixtures/fwsets" --out-dir "$G"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$G" -c "$P/PianoMca.c" -o "$T/PianoMca.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$G" -c "$G/PianoFwSets.c" -o "$T/PianoFwSets.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/ChargePolicy.c" -o "$T/ChargePolicy.o"   # the charging policy (charging-policy.md)
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/policy_host.cpp" "$T/ChargePolicy.o" -o "$T/policy_host"
# MiPPS (ChargeMipps.h): the engine against a firmware + adapter model with TEST keys (RFC 4231, every command's timeout, the
# resend, detach/VBUS/service loss, the ID search, fuzz), and its transport through the codec's auxiliary channel (PianoMca.h)
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/ChargeMipps.c" -o "$T/ChargeMipps.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/mipps_host.cpp" "$T/ChargeMipps.o" -o "$T/mipps_host"
"$T/mipps_host" | tail -1 || { echo "Error: PianoPower MiPPS host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/mipps_mca_host.cpp" "$T/ChargeMipps.o" \
  "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/mipps_mca_host"
"$T/mipps_mca_host" | tail -1 || { echo "Error: PianoPower MiPPS transport host tests failed" >&2; exit 1; }
# The firmware-set selection of the codec (fwset_mca_host.cpp): os3 byte-identical, os4 the same ids, the numbering the firmware itself
# shows at a link-up (OS4.0.6.0's ids are one higher), the shift fixture moves the wire only, the noid fixture skips/refuses what it does not know.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$G" "$P/tests/fwset_mca_host.cpp" "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/fwset_mca_host"
"$T/fwset_mca_host" || { echo "Error: PianoPower firmware-set host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/contract_host.cpp" -o "$T/contract_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/contract_link_host.cpp" \
  "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/contract_link_host"
"$T/contract_link_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/pdo_firmware_host.cpp" \
  "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/pdo_firmware_host"   # piano-power-pdo-mca: the firmware's source list
"$T/pdo_firmware_host" || { echo "Error: PianoPower firmware PDO list host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/fastcharge_host.cpp" \
  "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/fastcharge_host"   # charge/pd1: the buck fast-charge set
"$T/fastcharge_host" || { echo "Error: PianoPower fast-charge host tests failed" >&2; exit 1; }
"$T/contract_host" || { echo "Error: PianoPower contract host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/contract_init_host.cpp" -o "$T/contract_init_host"
"$T/contract_init_host" || { echo "Error: PianoPower cold UCSI host tests failed" >&2; exit 1; }
"$T/policy_host" || { echo "Error: PianoPower charging-policy host tests failed" >&2; exit 1; }
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/QcomQrtr.c" -o "$T/QcomQrtr.o"   # the QMI helpers Servreg.h uses
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$D/package/include" -c "$P/QrtrPorts.c" -o "$T/QrtrPorts.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/QcomGlink.c" -o "$T/QcomGlink.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "$P/tests/glink_return_host.c" "$T/QcomGlink.o" -o "$T/glink_return_host"
"$T/glink_return_host" || { echo "Error: GLINK receive-return host tests failed" >&2; exit 1; }
RTC_SANITIZERS=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror "${RTC_SANITIZERS[@]}" -I "$P" -I "$D/package/include" "$P/tests/power_host.cpp" "$T/PianoMca.o" "$T/PianoFwSets.o" "$T/ChargePolicy.o" \
  "$T/QcomQrtr.o" -o "$T/power_host"
"$T/power_host" || { echo "Error: PianoPower host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/cp_driver_host.cpp" -o "$T/cp_driver_host"   # the SC8541 driver (ChargePump.h)
"$T/cp_driver_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" "$P/tests/cp_driver_host.cpp" -o "$T/cp_driver_host_san"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession.o"   # the pump session
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/cp_session_host.cpp" "$T/ChargePumpSession.o" \
  "$T/ChargePolicy.o" -o "$T/cp_session_host"
"$T/cp_session_host"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_san.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" -c "$P/ChargePolicy.c" -o "$T/ChargePolicy_san.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" -I "$D/package/include" \
  "$P/tests/cp_session_host.cpp" "$T/ChargePumpSession_san.o" "$T/ChargePolicy_san.o" -o "$T/cp_session_host_san"
"$T/cp_session_host_san"
"$T/cp_driver_host_san"
# G3 (P7): the pump session's clean stand-down for a reverse-VBUS source loan (no fault strike, no latch,
# restart refused while the loan is live, charging re-armed on its own afterwards, the 80% hold intact).
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_loan.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/loan_settle_host.cpp" \
  "$T/ChargePumpSession_loan.o" "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/loan_settle_host"
"$T/loan_settle_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/battery_host.cpp" -o "$T/battery_host"   # BatteryMap.h (piano-power-ps)
# The orderly shutdown at critical battery (CriticalBattery.h, piano-power-crit): limits, confirmation, band, never on external power
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" \
  "$P/tests/critical_host.cpp" -o "$T/critical_host"
"$T/critical_host" || { echo "Error: PianoPower critical battery host tests failed" >&2; exit 1; }
"$T/battery_host" || { echo "Error: PianoPower battery host tests failed" >&2; exit 1; }
# Reserve and emergency delivery through the worker, publisher and kernel patch fragments.
nice -n 19 python3 -B "$D/package/PianoPower/tests/sleep/reserve/host.py"
# ChargerData's reasons from the real policy, the root domain's AC adaptor mirror and the external power's debounce (ChargerData.h,
# AcDebounce.c: piano-power-ps-acsync / piano-power-ps-acdebounce), under ASan/UBSan
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" -c "$P/AcDebounce.c" -o "$T/AcDebounce_san.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" -c "$P/ChargePolicy.c" -o "$T/ChargePolicy_acsync_san.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" \
  "$P/tests/chargerdata_acsync_host.cpp" "$T/AcDebounce_san.o" "$T/ChargePolicy_acsync_san.o" -o "$T/chargerdata_acsync_host"
PIANO_TEST_NO_REAL_DEVICE=1 "$T/chargerdata_acsync_host" || { echo "Error: PianoPower ChargerData / AC sync host tests failed" >&2; exit 1; }
bash "$P/tests/gauge_owner.sh"   # a gauge that misses: what the battery still shows (GaugeOwner.h), from PianoPower.cpp itself
# The DSP client contract (package/include/PianoAdspContract.h): the QRTR port table against the router codec, the health pieces and
# the quiet flag (QrtrPorts.c, AdspHealth.h), the charger codec's "configured", GLINK's late registration (QcomGlink.c).
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/ports_host.cpp" "$T/QrtrPorts.o" "$T/QcomQrtr.o" \
  "$T/PianoMca.o" "$T/PianoFwSets.o" "$T/QcomGlink.o" -o "$T/ports_host"
"$T/ports_host" || { echo "Error: PianoPower client-contract host tests failed" >&2; exit 1; }
# The USB-C port events' read-only fan-out (PortEvents.c, the contract's "USB-C port events"; PianoDp's D2): registration, delivery,
# and the charger codec's side of the hook.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -DPIANO_PORT_EVENTS_TEST -I "$D/package/include" -c "$P/PortEvents.c" -o "$T/PortEvents.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/port_events_host.cpp" "$T/PortEvents.o" \
  "$T/PianoMca.o" "$T/PianoFwSets.o" -o "$T/port_events_host"
"$T/port_events_host" || { echo "Error: PianoPower port-event host tests failed" >&2; exit 1; }
# The USB-C relay (package/include/PianoUsbcContract.h, UsbcRelay.c): the requests a client may send, the queue, the ready transitions,
# whose a received message is, and PianoPower's order of the relay and the charger codec.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$D/package/include" -c "$P/UsbcRelay.c" -o "$T/UsbcRelay.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/usbc_host.cpp" "$T/UsbcRelay.o" "$T/PianoMca.o" "$T/PianoFwSets.o" \
  -o "$T/usbc_host"
"$T/usbc_host" || { echo "Error: PianoPower USB-C relay host tests failed" >&2; exit 1; }
# The connector arbiter (package/include/PianoUsbcArbiter.h): epochs, PAN ownership, admission, the live switch store and its dead-man
# timer, the lease word's USB2HOST bit, and the two-holder model over every ordering of the dock sequences.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/arbiter_host.cpp" -o "$T/arbiter_host"
"$T/arbiter_host" || { echo "Error: PianoPower USB-C arbiter host tests failed" >&2; exit 1; }
# wake-on-plug (WakeOnPlug.h, machdep.piano_power_wake_on_plug; owner UX 2026-12-01): the gate, the attach edges (never a
# detach), the asleep no (the wake mask unchanged there), the display and cover rules, the connector plan's consumer edge,
# and the 10 s bound for a flapping cable.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/wake_on_plug_host.cpp" -o "$T/wake_on_plug_host"
"$T/wake_on_plug_host" || { echo "Error: PianoPower wake-on-plug host tests failed" >&2; exit 1; }
# A plug on the way into sleep (after the handover, before the freeze): the driver's own functions cancel that sleep.
python3 -B "$P/tests/sleep/plug_at_entry_host.py" || { echo "Error: PianoPower plug-at-sleep-entry host tests failed" >&2; exit 1; }
# The pen on its magnetic dock (PenCharger/): the SC96231's state machine over the wire, and Hall sensor to rail and back through
# this driver's own worker code, the codec and the SC8541's gate.
bash "$P/PenCharger/tests/run-pen-host.sh" || { echo "Error: PianoPower pen charger host tests failed" >&2; exit 1; }
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
bash "$P/tests/run-battery-health-host.sh"
# The kernel's calendar uses the same arithmetic: k27 0060 adds PmicRtc.h unchanged as osfmk/arm64/piano_rtc.h.
for p in "$D"/patches/k27/0060-*.patch; do
  [ -f "$p" ] || continue
  awk '/^\+\+\+ b\/osfmk\/arm64\/piano_rtc.h/{f=1;next} f&&/^@@/{next} f&&/^(diff --git|-- $)/{f=0} f{sub(/^\+/,"");print}' "$p" \
    | cmp -s - "$P/PmicRtc.h" || { echo "Error: $(basename "$p")'s osfmk/arm64/piano_rtc.h is not package/PianoPower/PmicRtc.h" >&2; exit 1; }
done
# MiPPS's key file (ChargeMipps.h; the seeds and keys: third-party protocol material, NEVER in this repository): private/charging/
# mipps-keys.bin (PIANO_POWER_MIPPS_KEYS; PIANO_POWER_MIPPS=0 builds without it) is pinned as a PRIVATE file (firmware.py stage with a
# bare FILE: size and SHA-256 taken here, never printed) and staged in out/firmware/PianoPower/ for the ESP builders; the kext reads it
# at run time through <PianoFirmware.h>. Without the file the kext has no pin and MiPPS stays off (CN 4.1 A pump budget), logged.
O=$D/out/native-kexts/PianoPower
mkdir -p "$O/gen"
# The tables the KEXT embeds (PianoMca.c, PianoPower.cpp): firmware/known-sets alone (os3.0.303 and os4.0.5), generated into the
# kext's own gen dir beside the pins. Never the host tests' fixture tables ($G above): a kext carrying "shift" answers
# piano-fwset=shift with shifted MCA property ids on a real unit's wire, writes included, and real firmware maps them to other
# properties (the 11-24 MiPPS 100 mA lesson). check-kext-fwsets.py fails the build on anything but the real sets; the shared kext
# compiler (build-native-kext.py) repeats it on every PianoFwSets.c it is given.
python3 "$D/tooling/firmware/make-fwset-header.py" --out-dir "$O/gen"
python3 "$D/tooling/firmware/check-kext-fwsets.py" "$O/gen"
MIPPS_KEYS=${PIANO_POWER_MIPPS_KEYS:-$D/private/charging/mipps-keys.bin}
MIPPS_SRC=()
# PIANO_POWER_MIPPS=require (every build for a tablet: the charge pump needs MiPPS): no key file is an error, not a silent MiPPS-off
# kext. A git worktree has no private/ of its own: point PIANO_POWER_MIPPS_KEYS at the main checkout's (11-30: the
# installed combined11/12 kexts were built this way without it, and MiPPS did nothing on the installed system).
if [ ! -f "$MIPPS_KEYS" ] && [ "${PIANO_POWER_MIPPS:-1}" != 0 ]; then
  MAIN_KEYS=$(cd "$D" && git rev-parse --path-format=absolute --git-common-dir 2>/dev/null | sed 's#/\.git$##')/private/charging/mipps-keys.bin
  [ -f "$MAIN_KEYS" ] && [ "$MAIN_KEYS" != "$MIPPS_KEYS" ] &&
    echo "PianoPower: WARNING: this worktree has no MiPPS key file; the main checkout has one: PIANO_POWER_MIPPS_KEYS=$MAIN_KEYS" >&2
  if [ "${PIANO_POWER_MIPPS:-1}" = require ]; then
    echo "Error: PIANO_POWER_MIPPS=require and no key file at $MIPPS_KEYS (set PIANO_POWER_MIPPS_KEYS)" >&2; exit 1
  fi
fi
# The firmware loader (<PianoFirmware.h>) is always linked: the public build reads the user's own key file unpinned from the ESP
# (PianoPower.cpp mippsLoadKeys, tooling/installer/mipps_keys.py). The embedded pin source and PIANO_POWER_MIPPS_FILE=1 are added only
# when this build carries a key of its own (a private, single-unit kext).
MIPPS_SRC=("$D/package/common/PianoFirmware.cpp" "$D/package/common/PianoFirmwareCore.c" "$D/package/common/PianoFirmwareZlib.c" \
           -I "$D/package/common")
if [ "${PIANO_POWER_MIPPS:-1}" != 0 ] && [ -f "$MIPPS_KEYS" ]; then
  rm -rf "${O:?}/mipps"; mkdir -p "$O/mipps"
  cp "$MIPPS_KEYS" "$O/mipps/mipps-keys.bin"; chmod 600 "$O/mipps/mipps-keys.bin"
  python3 "$D/tooling/persist/firmware.py" stage --kext PianoPower --header "$O/gen/PianoPowerFirmwarePins.h" \
    --source "$O/gen/PianoPowerFirmware.c" "$O/mipps/mipps-keys.bin"
  rm -rf "${O:?}/mipps"
  printf '#pragma once\n#define PIANO_POWER_MIPPS_FILE 1\n' > "$O/gen/PianoPowerMippsFile.h"
  MIPPS_SRC=("$O/gen/PianoPowerFirmware.c" "${MIPPS_SRC[@]}")   # before the -I: build-native-kext.py takes its sources in one run
  echo "PianoPower: MiPPS's private key file pinned and staged (private: this unit's kext, never published)" >&2
else
  printf '#pragma once\n#define PIANO_POWER_MIPPS_FILE 0\n' > "$O/gen/PianoPowerMippsFile.h"
  rm -f "$D/out/firmware/PianoPower/mipps-keys.bin"
  echo "PianoPower: no embedded MiPPS key: the public build reads the user's own key file from the ESP if present (else standard PPS only)" >&2
fi
k27_hidevent_headers
python3 "$D/tooling/k27/build-native-kext.py" PianoPower "$P/PianoPower.cpp" "$P/PianoAdsp.cpp" "$P/PianoBattery.cpp" "$P/PenCharger/PenPower.cpp" \
  "$P/PenCharger/PianoPenCharger.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/ChargePumpSession.c" "$P/PianoQrtr.c" "$P/PianoAdspFirmware.c" "$P/QcomSmem.c" "$P/QcomSmp2p.c" "$P/QcomGlink.c" "$P/QcomQmp.c" \
  "$P/QcomRpmh.c" "$P/QcomMdt.c" "$P/QcomQrtr.c" "$P/QrtrPorts.c" "$P/PortEvents.c" "$P/FatVolume.c" "$P/Sm8750Scm.c" "$P/UsbcRelay.c" \
  "$P/PianoUsbcRelay.cpp" "$P/ChargeMipps.c" "$P/AcDebounce.c" "$O/gen/PianoFwSets.c" ${MIPPS_SRC[@]+"${MIPPS_SRC[@]}"} \
  -I "$P" -I "$D/package/common" -I "$O/gen" \
  -I "$D/package/PianoSensors/hid" -I "$K27_HEADER_ROOT/inc-hid" -I "$HIDEVENT" -I "$K27_HEADER_ROOT/inc-gfx" \
  -I "$K27_HEADER_ROOT/storage-abi/include" -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 --obj "${K27_OBJ:-k27-native-obj}"
# The imports the KC resolves from the libraries PianoPower.json names: NativeUfs's partition reads, PianoA830's secure-call
# lock word (package/include/PianoScmLock.h, docs/scm-lock.md).
# The kernel must define the remaining imports.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$D/out/native-kexts/PianoPower/objects.json" "$KERNEL" \
  --library-prefix __ZN17IOHIDEventService --library-prefix __ZNK17IOHIDEventService --library-prefix __ZTV17IOHIDEventService \
  --library-prefix __ZN10IOHIDEvent16temperatureEvent --library-prefix __ZN10IOHIDEvent10powerEvent \
  --library-prefix _piano_log_verbose \
  --library-prefix _native_ufs_part_ --library-prefix _sm8750_scm_owner --library-prefix _sm8750_scm_beat \
  --library-prefix _sm8750_scm_bridged --library-prefix _sm8750_scm_waitq \
  --library-prefix _piano_spmi_words \
  --library-prefix _Sm8750CmdDbCopy --library-prefix _Sm8750CmdDbBcm \
  --library-prefix _Sm8750BcmCommand --library-prefix _Sm8750RpmhAdspIcc \
  --library-prefix _Sm8750RpmhDdrLeaveOut | cut -c1-160 >&2
