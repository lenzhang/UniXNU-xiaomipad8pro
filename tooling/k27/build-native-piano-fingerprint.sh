#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build package/PianoFingerprint (side-mounted Goodix GF3656 power/reset/IRQ, QTEE SMCInvoke
# transport with boot-reserved DMA slabs, scoped RPMB 0x0003 write bridge, and ACM biometry
# credential injection + AppleKeyStoreState unlock bridge) as a k27 native kext.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj),
#                K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
P=$D/package/PianoFingerprint
O=$D/out/native-kexts/PianoFingerprint
INC=(-I "$P" -I "$D/package/PianoPower" -I "$D/package/PianoA830" -I "$D/package/NativeUfs" -I "$D/package/AppleKeyStoreState")
python3 "$D/tooling/k27/build-native-kext.py" PianoFingerprint \
  "$P/PianoFingerprint.cpp" "$D/tooling/k27/NativeKextGlue.cpp" "${INC[@]}" \
  --obj "${K27_OBJ:-k27-native-obj}"
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix _piano_spmi_words \
  --library-prefix _piano_rpmh_ \
  --library-prefix _piano_ufs_rpmb_ \
  --library-prefix _piano_devauth_rpmb_buffer \
  --library-prefix _piano_aks_unlock_with_acm \
  --library-prefix __ZN22AppleCredentialManager17ProcessRawCommandE | cut -c1-160 >&2
