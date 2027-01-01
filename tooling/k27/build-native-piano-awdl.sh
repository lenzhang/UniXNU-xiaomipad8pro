#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build package/PianoWifi/PianoAwdl (awdl0: a native IO80211Controller with an IO80211AWDLProtocol interface on PianoWifi's radio,
# docs/drivers/wifi-awdl.md) as a k27 native kext: objects in out/native-kexts/PianoAwdl for tooling/k27/kext/PianoAwdl.json.
# Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 tools/build-support/wifi-kexts.py.
#
# Fails closed on ABI drift, in this order:
#   1. awdl-abi.py self-test   the gates still refuse a drifted vtable and a changed collection
#   2. sanitized host tests    awdl_state_host, awdl_teardown_host
#   3. awdl-abi.py check-kc    the Apple collection is the one the manifest pins (SHA-256, slots, diversities, instance sizes)
#   4. awdl-abi.py header      Apple*26C5035r.h, generated into the output directory, never committed
#   5. build-native-kext.py    the four sources; then OSMetaClassBase's reserved slot 3 is bound to 27's Dispatch
#   6. awdl-abi.py check-object / check-imports
#   environment: KC_BASE (the Apple collection the KC is built from), PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_KERNEL, K27_OBJ, CXX
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
P=$D/package/PianoWifi/PianoAwdl; O=$D/out/native-kexts/PianoAwdl
KC=${KC_BASE:-$D/out/inputs/k273/kc/kc273-mac17j.bin}
[ -f "$KC" ] || { echo "Error: no Apple collection at $KC (KC_BASE): awdl0's ABI gate needs the collection it is pinned to" >&2; exit 1; }
ABI=$(python3 "$P/awdl-abi.py" select "$KC")
abi() { python3 "$P/awdl-abi.py" "$1" --abi "$ABI" "${@:2}"; }
mkdir -p "$O/host-tests" "$O/gen"
abi self-test
for t in awdl_state_host awdl_teardown_host; do
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I "$P/tests/hostkit" -I "$P" "$P/tests/$t.cpp" -o "$O/host-tests/$t"
  "$O/host-tests/$t" || { echo "Error: PianoAwdl host test failed ($t)" >&2; exit 1; }
done
abi check-kc "$KC"
abi header --out "$O/gen"
python3 "$D/tooling/k27/build-native-kext.py" PianoAwdl "$P/PianoAwdlController.cpp" "$P/PianoAwdlInterface.cpp" \
  "$P/PianoAwdlInfra.cpp" "$P/PianoAwdlQueues.cpp" "$D/tooling/k27/NativeKextGlue.cpp" -I "$O/gen" -I "$P" -I "$K27_HEADER_ROOT/inc-net-piano" --obj "${K27_OBJ:-k27-native-obj}"
LLVM_OBJCOPY=$(command -v llvm-objcopy || true)
[ -n "$LLVM_OBJCOPY" ] || LLVM_OBJCOPY="$(brew --prefix llvm)/bin/llvm-objcopy"
[ -x "$LLVM_OBJCOPY" ] || { echo "Error: llvm-objcopy is required for PianoAwdl" >&2; exit 1; }
OBJECTS=("$O/PianoAwdlController.o" "$O/PianoAwdlInterface.o" "$O/PianoAwdlInfra.o" "$O/PianoAwdlQueues.o")
for o in "${OBJECTS[@]}"; do
  "$LLVM_OBJCOPY" --redefine-sym=__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev=__ZN15OSMetaClassBase8DispatchE5IORPC "$o" "$o.new"
  mv "$o.new" "$o"
done
for c in Controller Interface Infra; do abi check-object --class "PianoAwdl$c" "$O/PianoAwdl$c.o"; done
KERNEL_ARGS=()
[ ! -f "$KERNEL" ] || KERNEL_ARGS=(--kernel "$KERNEL")
abi check-imports --descriptor "$D/tooling/k27/kext/PianoAwdl.json" ${KERNEL_ARGS[@]+"${KERNEL_ARGS[@]}"} "$KC" "${OBJECTS[@]}"
