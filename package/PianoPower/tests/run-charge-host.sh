#!/bin/bash
# Portable policy, wire/contract, gauge bus and battery regression tests.
set -euo pipefail

D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
# shellcheck source=scripts/ci/host-test-jobs.sh
source "$D/scripts/ci/host-test-jobs.sh"
P=$D/package/PianoPower
python3 "$P/tests/full-stats/host.py"
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-charge-host.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
# PianoMca.c maps its property ids through the firmware known-set tables (piano-fwset, firmware/known-sets/README.md): the
# generated PianoFwSets.h/.c beside the objects, and PianoFwSets.o linked wherever PianoMca.o is.
G=$T/gen
python3 "$D/tooling/firmware/make-fwset-header.py" --sets "$D/firmware/known-sets" --sets "$P/tests/fixtures/fwsets" --out-dir "$G"
for f in PianoMca ChargePolicy; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$G" -c "$P/$f.c" -o "$T/$f.o"
done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$G" -c "$G/PianoFwSets.c" -o "$T/PianoFwSets.o"

san=(-g '-fsanitize=address,undefined' -fno-sanitize-recover=all)

compile_and_run() {
  local test=$1
  shift
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/${test%_san}.cpp" "$@" -o "$T/$test"
  "$T/$test"
}

run_charge_test() {
  case $1 in
    qc_buck_host|battery_heat_host|direct_supply_host|contract_link_host|pdo_firmware_host|fastcharge_host|log_quiet_host|fw_source_host|xiaomi_orig_replay_host|session-stock-buck)
      compile_and_run "$1" -I "$D/package/include" "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o"
      ;;
    power_buck_health_stress_host)
      (cd "$P/tests" && compile_and_run "$1" -I "$D/package/include" "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o")
      ;;
    fwset_mca_host)
      # The codec through the firmware known sets (its header's build line): the C objects and the generated table.
      compile_and_run "$1" -I "$G" "$T/PianoMca.o" "$T/PianoFwSets.o"
      ;;
    pps_buck_hv2_audit_host)
      # Its header's build line compiles the C sources as C++ (c99 designators, _Static_assert): the generated table with them.
      (cd "$P/tests" && "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -Wno-c99-designator "${san[@]}" -D_Static_assert=static_assert \
         -I .. -I ../../include -I "$G" -x c++ "$1.cpp" ../ChargePolicy.c ../PianoMca.c "$G/PianoFwSets.c" -o "$T/$1") && "$T/$1"
      ;;
    policy_host)
      compile_and_run "$1" "$T/ChargePolicy.o"
      ;;
    power_host_san)
      local f
      for f in PianoMca ChargePolicy QcomQrtr; do
        "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$G" -c "$P/$f.c" -o "$T/${f}_power.o"
      done
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$G" -c "$G/PianoFwSets.c" -o "$T/PianoFwSets_power.o"
      compile_and_run "$1" "${san[@]}" -I "$D/package/include" "$T/PianoMca_power.o" "$T/PianoFwSets_power.o" "$T/ChargePolicy_power.o" "$T/QcomQrtr_power.o"
      ;;
    cp_driver_host_san)
      compile_and_run "$1" "${san[@]}"
      ;;
    chargerdata_acsync_host_san)
      # ChargerData's reasons from the real policy, the root domain's AC mirror, the external power's debounce (AcDebounce.c).
      local f
      for f in AcDebounce ChargePolicy; do
        "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -c "$P/$f.c" -o "$T/${f}_acsync.o" || return
      done
      PIANO_TEST_NO_REAL_DEVICE=1 compile_and_run "$1" "${san[@]}" "$T/AcDebounce_acsync.o" "$T/ChargePolicy_acsync.o"
      ;;
    cp_session_host|charge_parity_host|session-stock)
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/${1}_session.o"
      compile_and_run "$1" -I "$D/package/include" "$T/${1}_session.o" "$T/ChargePolicy.o" || return
      if [[ "$1" == charge_parity_host && -n "${PIANO_ANDROID_CHARGE_CAPTURE:-}" ]]; then
        python3 "$P/tests/replay-android-charge.py" "$PIANO_ANDROID_CHARGE_CAPTURE" "$T/$1"
      fi
      ;;
    cp_session_host_san)
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_san.o"
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -c "$P/ChargePolicy.c" -o "$T/ChargePolicy_san.o"
      compile_and_run "$1" "${san[@]}" -I "$D/package/include" "$T/ChargePumpSession_san.o" "$T/ChargePolicy_san.o"
      ;;
    loan_settle_host|pump_route_host)
      # G3 (P7): the pump session's clean stand-down for a reverse-VBUS source loan. pump_route: the session and the buck in turn.
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/${1}_session.o"
      compile_and_run "$1" -I "$D/package/include" "$T/${1}_session.o" "$T/ChargePolicy.o" "$T/PianoMca.o" "$T/PianoFwSets.o"
      ;;
    *)
      compile_and_run "$1"
      ;;
  esac
}

run_charge_sim() {
  # T-CP fork B: 45 scenarios, 17 guard mutants, 10 integrated sensitivity cases and randomized fuzz.
  # The full qualification runs `cp_sim_host 10000`. This suite runs both fuzz loops at 1000, with ASan/UBSan.
  local f
  for f in ChargePumpSession ChargeMipps ChargePolicy PianoMca; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -I "$D/package/include" -I "$G" -c "$P/$f.c" -o "$T/${f}_cpsim.o" || return
  done
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$G" -c "$G/PianoFwSets.c" -o "$T/PianoFwSets_cpsim.o" || return
  compile_and_run mipps_host_san "${san[@]}" "$T/ChargeMipps_cpsim.o" || return
  compile_and_run mipps_mca_host_san "${san[@]}" "$T/ChargeMipps_cpsim.o" "$T/PianoMca_cpsim.o" "$T/PianoFwSets_cpsim.o" || return
  compile_and_run ubuntu_charge_host_san "${san[@]}" -I "$D/package/include" \
    "$T/ChargePumpSession_cpsim.o" "$T/ChargePolicy_cpsim.o" "$T/PianoMca_cpsim.o" "$T/PianoFwSets_cpsim.o" || return
  compile_and_run cp_mca_host_san "${san[@]}" -I "$D/package/include" \
    "$T/ChargePumpSession_cpsim.o" "$T/ChargeMipps_cpsim.o" "$T/ChargePolicy_cpsim.o" "$T/PianoMca_cpsim.o" "$T/PianoFwSets_cpsim.o" || return
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 "${san[@]}" -I "$P" -I "$D/package/include" "$P/tests/cp_sim_host.cpp" \
    "$T/ChargePumpSession_cpsim.o" "$T/ChargeMipps_cpsim.o" "$T/ChargePolicy_cpsim.o" "$T/PianoMca_cpsim.o" "$T/PianoFwSets_cpsim.o" -o "$T/cp_sim_host" || return
  CPSIM_REAL_FUZZ=1000 "$T/cp_sim_host" 1000
}

tests=(battery_heat_host qc_buck_host direct_supply_host qc_direct_host log_quiet_host charge_offer_host power_host_san policy_host contract_link_host xiaomi_orig_replay_host pdo_firmware_host fastcharge_host contract_host contract_init_host
       cp_driver_host cp_driver_host_san cp_session_host cp_session_host_san loan_settle_host pump_route_host charge_parity_host battery_host
       session-stock session-stock-buck
       charge_state_host power_buck_health_stress_host fwset_mca_host pps_buck_hv2_audit_host fw_source_host chargerdata_acsync_host_san)
jobs=$(host_job_limit)
if (( jobs == 1 )); then
  run_host_jobs "$T" run_charge_test "${tests[@]}"
  run_charge_sim
else
  # Keep a slot for the simulator for its entire run. The shorter jobs use only the other slots.
  CI_SUBJOBS=$((jobs - 1)) run_host_jobs "$T" run_charge_test "${tests[@]}" > "$T/other-tests.log" 2>&1 &
  other_tests=$!
  simulator_status=0
  run_charge_sim || simulator_status=$?
  other_status=0
  if wait "$other_tests"; then
    cat "$T/other-tests.log"
  else
    other_status=$?
    cat "$T/other-tests.log" >&2
  fi
  if (( simulator_status )); then
    printf 'cp_sim_host failed (exit %d)\n' "$simulator_status" >&2
    exit "$simulator_status"
  fi
  exit "$other_status"
fi
