#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build package/AppleKeyStoreState (opt-in software AppleKeyStore, inert without piano-aks=1) as a k27 native kext.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
python3 "$D/tooling/k27/build-native-kext.py" AppleKeyStoreState "$D/package/AppleKeyStoreState/NativeKeyStoreEvents.cpp" "$D/package/AppleKeyStoreState/PianoKeyStoreBridge.cpp" "$D/tooling/k27/NativeKextGlue.cpp" --obj "${K27_OBJ:-k27-native-obj}"
