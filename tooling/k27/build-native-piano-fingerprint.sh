#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build package/PianoFingerprint (side-mounted Goodix GF3656 power/reset/IRQ, QTEE SMCInvoke
# transport, and the ACM biometry credential + AppleKeyStoreState bridge) as a k27 native kext.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj),
#                K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
P=$D/package/PianoFingerprint
O=$D/out/native-kexts/PianoFingerprint
INC=(-I "$P" -I "$D/package/common" -I "$D/package/PianoKeyboard" -I "$D/package/PianoPower" -I "$D/package/PianoA830" -I "$D/package/NativeUfs" -I "$D/package/AppleKeyStoreState")
# Its own copies of the secure-call and QTEE message code, as PianoKeyboard has; the lock and bridge words are PianoA830's alone.
python3 "$D/tooling/k27/build-native-kext.py" PianoFingerprint "$P/PianoFingerprint.cpp" "$D/package/PianoKeyboard/QcomTeeMsg.c" \
  "$D/package/PianoPower/Sm8750Scm.c" "$D/tooling/k27/NativeKextGlue.cpp" "${INC[@]}" --obj "${K27_OBJ:-k27-native-obj}" >&2
# From the libraries of the descriptor: the lock words (PianoA830: docs/scm-lock.md), QTEE's RPMB listener (PianoKeyboard), the RPMB
# reads (NativeUfs), the key store's fingers (AppleKeyStoreState) and the credential manager.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_scm_ \
  --library-prefix _native_ufs_rpmb_ --library-prefix _piano_devauth_rpmb_buffer --library-prefix _piano_aks_finger_ \
  --library-prefix _ProcessRawCommand | cut -c1-160 >&2
