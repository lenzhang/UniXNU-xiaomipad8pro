#!/bin/bash
# Build package/PianoThermal (SoC temperatures from the four TSENS controllers, the thermal protection policy, the CPU clusters'
# frequency over SCMI) as a k27 native kext: the host tests first (tests/thermal_host.cpp: the TSENS v2 decode and the sensor map,
# the poll against a register model, the policy state machine with its hysteresis, the SCMI transport and perf protocol against a
# model of the CPUCP, the governor), then the objects in out/native-kexts/PianoThermal for tooling/k27/kext/PianoThermal.json.
# Inert without the boot arguments piano-thermal / piano-cpufreq (docs/drivers/thermal.md). With the piano DT (PIANO_DTB, default
# out/inputs/piano-boot.dtb) and dtc, both required, Tsens.h's sensor map is also checked against its thermal zones
# (tooling/k27/check-thermal-map.py). B6 (the board thermistors on the PMIC ADC, piano-thermal-adc): tests/adc_host.cpp (the NTC
# curve, the ADC5 gen3 conversion and its error paths against a model of the SPMI arbiter, SDAM and PBS, the board-temperature
# API), and with the DT AdcChannels.h's map against the ADC node (tooling/k27/check-adc-map.py); PianoThermalAdc.cpp is the kext's
# second object. The uplow interrupt (piano-thermal-irq, docs/drivers/thermal.md section 13): package/common's PianoIrq.h tests,
# tests/uplow_host.cpp (TsensIrq.h against a model of the controllers and a level line), with the DT TsensIrq.h's SPI table against
# the TSENS nodes (tooling/k27/check-tsens-irq.py); PianoThermalIrq.cpp is the third object. tests/test_thermal_events.py runs the
# thermal thread's own functions, cut out of PianoThermal.cpp, against a virtual clock and the scheduler's event rates;
# tests/test_thermal_stall.py stops the thread at every place of a pass, with a die that heats at the recorded slopes (section 18).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent),
#                PIANO_THERMAL_HOST_SANITIZE=1 (ASan + UBSan for the host fixtures; then also the threads under TSan and
#                the lists of faults the event and stall fixtures must find)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
. "$D/tooling/k27/probe.sh"
P=$D/package/PianoThermal; O=$D/out/native-kexts/PianoThermal
mkdir -p "$O/host-tests"
# Host fixtures exercise production policy and transport helpers with regular or instrumented builds.
host_flags=(-O2 -Wall -Wextra -Werror)
frame_flags=()
[ "$(uname -m)" != arm64 ] || frame_flags=(-Wframe-larger-than=384)   # an x86 frame says nothing about the kext's
if [[ ${PIANO_THERMAL_HOST_SANITIZE:-0} == 1 ]]; then
  host_flags+=(-g -fsanitize=address,undefined -fno-sanitize-recover=all)
  frame_flags=()
fi
RPMH_DIR=$D/package/PianoA830/adreno830/platform/sm8750
"$D/package/common/tests/run.sh" >&2
build_fixture() {   # NAME
  "${CXX:-c++}" -std=c++20 "${host_flags[@]}" ${frame_flags[@]+"${frame_flags[@]}"} \
    -I "$P" -I "$D/package/include" -I "$RPMH_DIR" "$P/tests/$1.cpp" -o "$O/host-tests/$1"
}
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
for fixture in "$P"/tests/*_host.cpp; do
  case $fixture in   # these are built by their scripts, over the fixtures of schedutil_host.cpp and thermal_stall.cpp
    */decay_host.cpp) python3 "$P/tests/decay_host.py"; continue ;;
    */scene_host.cpp | */pressure_host.cpp | */cpu_icc_host.cpp) continue ;;   # tests/run-driver-host.sh
  esac
  test_name=${fixture##*/}
  test_name=${test_name%.cpp}
  build_fixture "$test_name"
  "$O/host-tests/$test_name"
done
"${CXX:-c++}" -std=c++20 "${host_flags[@]}" -DSTORAGE_VOTE_GLUE -I "$P" -I "$P/tests" "$P/StorageVoteTest.cpp" -o "$O/host-tests/StorageVoteTest"
"$O/host-tests/StorageVoteTest"
python3 "$P/tests/test_thermal_events.py"
if [[ ${PIANO_THERMAL_HOST_SANITIZE:-0} == 1 ]]; then
  python3 "$P/tests/test_thermal_events.py" --threads
  python3 "$P/tests/test_thermal_events.py" --mutants
fi
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
bash "$P/tests/run-driver-host.sh"
if [[ ${PIANO_THERMAL_HOST_SANITIZE:-0} == 1 ]]; then python3 "$P/tests/test_thermal_stall.py" --mutants; fi
DTB=${PIANO_DTB:-$D/out/inputs/piano-boot.dtb}
if probe_input "thermal DT tables (PIANO_DTB)" "$DTB"; then
  command -v dtc > /dev/null || probe_failed "thermal DT tables" "no dtc in PATH to decompile $DTB (brew install dtc)"
  for fixture in thermal_host adc_host uplow_host; do build_fixture "$fixture"; done
  "$O/host-tests/thermal_host" --map > "$O/host-tests/map.txt"
  python3 "$D/tooling/k27/check-thermal-map.py" "$DTB" "$O/host-tests/map.txt" \
    || { echo "Error: Tsens.h's sensor map differs from the DT's thermal zones" >&2; exit 1; }
  "$O/host-tests/adc_host" --map > "$O/host-tests/adc-map.txt"
  python3 "$D/tooling/k27/check-adc-map.py" "$DTB" "$O/host-tests/adc-map.txt" \
    || { echo "Error: AdcChannels.h's map differs from the DT's ADC node" >&2; exit 1; }
  "$O/host-tests/uplow_host" --map > "$O/host-tests/uplow-map.txt"
  python3 "$D/tooling/k27/check-tsens-irq.py" "$DTB" "$O/host-tests/uplow-map.txt" \
    || { echo "Error: TsensIrq.h's interrupt table differs from the DT's TSENS nodes" >&2; exit 1; }
fi
k27_hidevent_headers
python3 "$D/tooling/k27/build-native-kext.py" PianoThermal "$P/PianoThermal.cpp" "$P/PianoThermalAdc.cpp" "$P/PianoThermalIrq.cpp" "$P/PianoCpuIcc.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" -I "$P" \
  -I "$D/package/PianoSensors/hid" -I "$K27_HEADER_ROOT/inc-hid" -I "$HIDEVENT" -I "$K27_HEADER_ROOT/inc-gfx" \
  -I "$K27_HEADER_ROOT/storage-abi/include" -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 --obj "${K27_OBJ:-k27-native-obj}" --extra-flag=-Wframe-larger-than=384
# The GPU hooks come from PianoA830, a library of the descriptor, resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix __ZN17IOHIDEventService --library-prefix __ZNK17IOHIDEventService --library-prefix __ZTV17IOHIDEventService \
  --library-prefix __ZN10IOHIDEvent16temperatureEvent --library-prefix __ZN10IOHIDEvent10powerEvent \
  --library-prefix _adreno830_dcvs_park \
  --library-prefix _adreno830_dcvs_load --library-prefix _adreno830_thermal_state --library-prefix _piano_log_verbose --library-prefix _piano_spmi_words \
  --library-prefix _Sm8750CmdDb --library-prefix _Sm8750BcmCommand --library-prefix _Sm8750RpmhCpuIcc \
  --library-prefix _Sm8750RpmhDdrLe >&2
