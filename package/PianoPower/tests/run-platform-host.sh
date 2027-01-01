#!/bin/bash
# Run PianoPower's portable IPC, firmware, telemetry and contract tests.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-power-host.XXXXXXXX")
trap 'rm -rf "$T"' EXIT
# PianoMca.c maps its property ids through the firmware known-set tables (piano-fwset, firmware/known-sets/README.md): the
# generated PianoFwSets.h/.c in the build dir, and PianoFwSets linked wherever PianoMca is.
python3 "$(cd -- "$(dirname -- "$0")/../../.." && pwd)/tooling/firmware/make-fwset-header.py" --out-dir "$T/gen"
flags=(-Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" -I "$P/../include" -I "$T/gen")
cc=("${CC:-cc}" -std=c11 "${flags[@]}")
cxx=("${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$T")

# Compile C sources as C, including the dependencies of the mixed C++ suites.
for source in ChargePolicy FatVolume PianoMca QcomMdt QcomQmp QcomQrtr QcomRpmh QcomSmem QcomSmp2p QrtrPorts Sm8750Scm UsbcRelay; do
    "${cc[@]}" -c "$P/$source.c" -o "$T/$source.o"
done
"${cc[@]}" -c "$T/gen/PianoFwSets.c" -o "$T/PianoFwSets.o"
"${cc[@]}" -Wshorten-64-to-32 -c "$P/QcomGlink.c" -o "$T/QcomGlink.o"
"${cc[@]}" -c "$P/../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.c" -o "$T/Sm8750Rpmh.o"
"${cc[@]}" -DPIANO_PORT_EVENTS_TEST -c "$P/PortEvents.c" -o "$T/PortEvents.o"

run() {
    local source=$1
    shift
    local name=${source%.*} obj
    local -a objects=()
    for obj in "$@"; do
        objects+=("$T/$obj.o")
    done
    printf 'Running %s\n' "$name"
    case "$source" in
        *.c) "${cc[@]}" "$P/tests/$source" ${objects[@]+"${objects[@]}"} -o "$T/$name" ;;
        *.cpp) "${cxx[@]}" "$P/tests/$source" ${objects[@]+"${objects[@]}"} -o "$T/$name" ;;
    esac
    "$T/$name"
}

# Compile the kext's real image/reset path and console formatter against the
# host fixture's firmware, MMIO, boot-argument and SMC adapters.
python3 "$P/tests/adsp_pas_source.py" "$P/PianoAdsp.cpp" > "$T/AdspPasSource.inc"
run adsp_icc_host.cpp QcomMdt QcomRpmh Sm8750Rpmh Sm8750Scm QcomGlink PianoMca PianoFwSets
run battery_host.cpp
run contract_host.cpp
run contract_init_host.cpp
run contract_link_host.cpp ChargePolicy PianoMca PianoFwSets
run glink_return_host.c QcomGlink
run observe_host.cpp
run pdo_firmware_host.cpp ChargePolicy PianoMca PianoFwSets
run platform_host.c FatVolume QcomMdt QcomQmp QcomRpmh QcomSmem QcomSmp2p Sm8750Scm
run test_sm8750_scm.c Sm8750Scm
run scm_waitq_host.c Sm8750Scm
run pon_history_host.cpp
run port_events_host.cpp PortEvents PianoMca PianoFwSets
run ports_host.cpp QrtrPorts QcomQrtr PianoMca PianoFwSets QcomGlink
run power_host.cpp PianoMca PianoFwSets ChargePolicy QcomQrtr
"$P/tests/charge_source.sh"
"$P/tests/mipps_attach.sh"
run trace_host.cpp
run usbc_host.cpp UsbcRelay PianoMca PianoFwSets
run arbiter_host.cpp
"$P/tests/portcharge.sh"
"$P/tests/charge-controls.sh"
"$P/tests/gauge_owner.sh"
