#!/bin/bash
# Build package/PianoPolicy (piano's laptop-class policy: the cover, the keyboard's display wake, the power key, the power profile
# from macOS Low Power Mode; docs/policy.md) as a k27 native kext: the host tests first (tests/policy_host.cpp: every cover x power
# source x display x Low Power Mode x sleep combination, the notification sequences, the GPU ceiling in PianoA830's slot 1 or, without
# its slots, the one shared with PianoThermal; the profile through PianoThermal's Governor.h),
# then the objects in out/native-kexts/PianoPolicy for tooling/k27/kext/PianoPolicy.json. Inert without the boot argument
# piano-policy. No hardware is touched. The same kext carries the AppleSMC stand-in (AppleSmc.cpp; its own personality on IOResources,
# inert without piano-smc; tests/smc_host.cpp).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
P=$D/package/PianoPolicy; O=$D/out/native-kexts/PianoPolicy
mkdir -p "$O/host-tests"
k27_hidevent_headers
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/policy_host.cpp" -o "$O/host-tests/policy_host"
"$O/host-tests/policy_host" || { echo "Error: PianoPolicy host tests failed" >&2; exit 1; }
# The PM settings controller for the scheduled wakes (PmSchedule.h; k27 0088 with piano-sleep-sched=1): calendar -> UTC, refusals
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" \
  "$P/tests/sched_host.cpp" -o "$O/host-tests/sched_host"
"$O/host-tests/sched_host" || { echo "Error: PianoPolicy scheduled-wake host tests failed" >&2; exit 1; }
# The AppleSMC stand-in (AppleSmc.cpp, its answers in Smc.h; docs/policy.md section 12): inert without piano-smc.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/smc_host.cpp" -o "$O/host-tests/smc_host"
"$O/host-tests/smc_host" || { echo "Error: PianoPolicy AppleSMC stand-in host tests failed" >&2; exit 1; }
python3 "$P/tests/test_smc_client.py" || { echo "Error: PianoPolicy AppleSMC user client host tests failed" >&2; exit 1; }
python3 "$D/tooling/k27/build-native-kext.py" PianoPolicy "$P/PianoPolicy.cpp" "$P/AppleSmc.cpp" "$P/ExternalInput.cpp" "$D/tooling/k27/NativeKextGlue.cpp" -I "$P" \
  -I "$D/package/PianoSensors/hid" -I "$K27_HEADER_ROOT/inc-hid" -I "$HIDEVENT" -I "$K27_HEADER_ROOT/inc-gfx" -I "$K27_HEADER_ROOT/storage-abi/include" \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 --obj "${K27_OBJ:-k27-native-obj}"
# PianoThermal's breadcrumb (piano_thermal_state) comes from PianoThermal, a library of the descriptor, resolved by the KC link;
# IOHIDEventService and IOHIDEvent (ExternalInput.cpp) come from IOHIDFamily.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _piano_thermal_state \
  --library-prefix __ZN17IOHIDEventService --library-prefix __ZN10IOHIDEvent \
  | cut -c1-160 >&2
