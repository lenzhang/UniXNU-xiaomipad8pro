#!/bin/bash
# Build package/PianoUsbHost (the USB-C port's one owner and its USB host mode, docs/drivers/usb-host.md) as a k27 native kext: the host
# tests first (tests/: the port session, the notifications, the DIO4485, the combo PHY USB 3 shares with the display, the role switch and
# the xHCI stop, the SMMU identity map, interrupt source 0, the repeater, the port power hold, and the port's replay, which links
# PianoUsbHost.cpp itself against a stand-in kernel and board), then the objects in out/native-kexts/PianoUsbHost for
# tooling/k27/kext/PianoUsbHost.json. PianoDwc3 (device mode) is asked through its platform functions only; its PianoUsbHw.h,
# PianoPower's SPMI observer headers and package/common/PianoIrq.h are included, not copied.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
P=$D/package/PianoUsbHost; O=$D/out/native-kexts/PianoUsbHost
INC=(-I "$P" -I "$D/package/PianoDwc3" -I "$D/package/PianoPower" -I "$D/package/include")
mkdir -p "$O/host-tests"
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
for t in host_session_host port_notification_host dio4485_host combo_phy_host xhcihost_host smmu_identity_host nub_interrupt_host host_trace_host repeater_host port_power_hold_host; do
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    "${INC[@]}" "$P/tests/$t.cpp" -o "$O/host-tests/$t"
  "$O/host-tests/$t" || { echo "Error: PianoUsbHost host test $t failed" >&2; exit 1; }
done
"$P/tests/run-port-replay-host.sh"
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
python3 "$D/tooling/k27/build-native-kext.py" PianoUsbHost "$P/PianoUsbHost.cpp" "$D/tooling/k27/NativeKextGlue.cpp" "${INC[@]}" \
  --obj "${K27_OBJ:-k27-native-obj}"
# PianoPower's connector status and port notifications (package/include/{PianoUsbcContract,PianoAdspContract}.h) and PianoA830's GCC vote
# lock come from kexts listed before PianoUsbHost and named as libraries by the descriptor: the KC link resolves them by name.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _piano_usbc_ \
  --library-prefix _piano_port_ --library-prefix _piano_spmi_words --library-prefix _sm8750_gcc_vote_owner --library-prefix _sm8750_gcc_branch_users | cut -c1-200 >&2
