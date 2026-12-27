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
. "$D/tooling/k27/k27-sdk-env.sh"
. "$D/tooling/k27/probe.sh"
P=$D/package/PianoThermal; O=$D/out/native-kexts/PianoThermal
mkdir -p "$O/host-tests"
# Host fixtures exercise production policy and transport helpers with regular or instrumented builds.
host_flags=(-O2 -Wall -Wextra -Werror)
frame_flags=(-Wframe-larger-than=384)
if [[ ${PIANO_THERMAL_HOST_SANITIZE:-0} == 1 ]]; then
  host_flags+=(-g -fsanitize=address,undefined -fno-sanitize-recover=all)
  frame_flags=()
fi
# The shared RPMh implementation belongs to PianoA830. Build it for the CPU interconnect fixture.
RPMH_DIR=$D/package/PianoA830/adreno830/platform/sm8750
"${CC:-cc}" -std=c11 "${host_flags[@]}" -c "$RPMH_DIR/Sm8750Rpmh.c" -o "$O/host-tests/Sm8750Rpmh.o"
"$D/package/common/tests/run.sh" >&2
for fixture in "$P"/tests/*_host.cpp; do
  case $fixture in   # these are built by their scripts, over the fixtures of schedutil_host.cpp and thermal_stall.cpp
    */decay_host.cpp) python3 "$P/tests/decay_host.py"; continue ;;
    */scene_host.cpp) python3 "$P/tests/scene_replay.py"; continue ;;
    */pressure_host.cpp) python3 "$P/tests/pressure_replay.py"; continue ;;
  esac
  test_name=${fixture##*/}
  test_name=${test_name%.cpp}
  inputs=("$fixture")
  if [[ $test_name == cpu_icc_host ]]; then inputs+=("$O/host-tests/Sm8750Rpmh.o"); fi
  "${CXX:-c++}" -std=c++20 "${host_flags[@]}" ${frame_flags[@]+"${frame_flags[@]}"} \
    -I "$P" -I "$D/package/include" -I "$RPMH_DIR" "${inputs[@]}" -o "$O/host-tests/$test_name"
  "$O/host-tests/$test_name"
done
"${CXX:-c++}" -std=c++20 "${host_flags[@]}" -DSTORAGE_VOTE_GLUE -I "$P" -I "$P/tests" "$P/StorageVoteTest.cpp" -o "$O/host-tests/StorageVoteTest"
"$O/host-tests/StorageVoteTest"
python3 "$P/tests/test_thermal_events.py"
python3 "$P/tests/test_thermal_stall.py"
if [[ ${PIANO_THERMAL_HOST_SANITIZE:-0} == 1 ]]; then
  python3 "$P/tests/test_thermal_events.py" --threads
  python3 "$P/tests/test_thermal_events.py" --mutants
  python3 "$P/tests/test_thermal_stall.py" --mutants
fi
DTB=${PIANO_DTB:-$D/out/inputs/piano-boot.dtb}
if probe_input "thermal DT tables (PIANO_DTB)" "$DTB"; then
  command -v dtc > /dev/null || probe_failed "thermal DT tables" "no dtc in PATH to decompile $DTB (brew install dtc)"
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
python3 "$D/tooling/k27/build-native-kext.py" PianoThermal "$P/PianoThermal.cpp" "$P/PianoThermalAdc.cpp" "$P/PianoThermalIrq.cpp" "$P/PianoCpuIcc.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" -I "$P" --obj "${K27_OBJ:-k27-native-obj}" --extra-flag=-Wframe-larger-than=384
# The GPU hooks come from PianoA830, a library of the descriptor, resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _adreno830_dcvs_park \
  --library-prefix _adreno830_dcvs_load --library-prefix _adreno830_thermal_state --library-prefix _piano_log_verbose --library-prefix _piano_spmi_words \
  --library-prefix _Sm8750CmdDb --library-prefix _Sm8750BcmCommand --library-prefix _Sm8750RpmhCpuIcc >&2
