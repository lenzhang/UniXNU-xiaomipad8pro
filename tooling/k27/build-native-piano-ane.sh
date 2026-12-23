#!/bin/bash
# Build package/PianoAne (the neural-engine IOKit interface and its bounded transport to one root helper,
# docs/drivers/ane.md) as a k27 native kext: the host suite first (tests/run-ane-host.sh: the transport core under
# ASan+UBSan and TSan, the no-helper replies against the proof kext's, the property tables, the trace decoder), then
# the objects in out/native-kexts/PianoAne for tooling/k27/kext/PianoAne.json, then the import gate.
# Always linked; inert until a helper opens PianoAneControl.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CC/CXX (host compilers
#                for the tests), PIANO_ANE_OBJECTS (objects folder, default out/native-kexts/PianoAne)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
P=$D/package/PianoAne
O=${PIANO_ANE_OBJECTS:-$D/out/native-kexts/PianoAne}
mkdir -p "$O/host-tests"
bash "$P/tests/run-ane-host.sh" "$O/host-tests" || { echo "Error: PianoAne host tests failed" >&2; exit 1; }
# The frame guard (as PianoFastrpc's): every function's frame stays under 384 bytes; the per-call trace row and the
# large scratch live on the heap.
python3 "$D/tooling/k27/build-native-kext.py" PianoAne \
  "$P/PianoAne.cpp" "$P/PianoAneTrace.cpp" --out "$O" \
  --extra-flag=-Wframe-larger-than=384 --obj "${K27_OBJ:-k27-native-obj}"
# The IOSurface methods resolve against com.apple.iokit.IOSurface (a library in PianoAne.json) at the KC link.
[ ! -f "${KERNEL:-}" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix __ZN9IOSurface --library-prefix __ZNK9IOSurface --library-prefix __ZN13IOSurfaceRoot \
  --library-prefix __ZN20IOSurfaceSharedEvent --library-prefix __ZNK20IOSurfaceSharedEvent \
  --library-prefix __ZN28IOSurfaceSharedEventListener \
  | cut -c1-160 >&2
