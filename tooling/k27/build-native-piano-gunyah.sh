#!/bin/bash
# Build package/PianoGunyah (virtual machines under the stock Gunyah hypervisor, docs/drivers/gunyah.md) as a k27 native kext: the host
# tests first (tests/run.sh: the driver's own sources against a model of the hypervisor and its resource manager, 20 machines started and
# killed among them), then the objects in out/native-kexts/PianoGunyah for tooling/k27/kext/PianoGunyah.json.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CXX (host compiler for the tests, default
#                c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
P=$D/package/PianoGunyah; O=$D/out/native-kexts/PianoGunyah
if host_tests_here "$0" "$@"; then
  mkdir -p "$O/host-tests"   # also keeps the block from being empty when check-kext-imports.py leaves the next line out
  "$P/tests/run.sh" "$O/host-tests"
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
python3 "$D/tooling/k27/build-native-kext.py" PianoGunyah "$P/PianoGunyah.cpp" "$P/GunyahMachine.cpp" "$P/GunyahRm.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" -I "$P" -I "$D/package/common" --obj "${K27_OBJ:-k27-native-obj}" --extra-flag=-Wframe-larger-than=2048
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" | cut -c1-160 >&2
