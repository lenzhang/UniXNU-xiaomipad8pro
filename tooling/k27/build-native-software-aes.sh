#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build package/SoftwareAES (UniXNU's software IOAESAccelerator, for AppleImage4's finalization: package/SoftwareAES/UPSTREAM) as a k27
# native kext: objects in out/native-kexts/SoftwareAES for tooling/k27/kext/SoftwareAES.json.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
T=$D/out/native-kexts/SoftwareAES/host-tests
mkdir -p "$T"
flags=(-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
# native_aes_host includes NativeAES.cpp: the kernel headers it names are empty here, and the test has the stand-ins.
for h in $(sed -n 's/^#include <\(.*\)>$/\1/p' "$D/package/SoftwareAES/NativeAES.cpp" "$D/package/SoftwareAES/OriginalAESABI.h"); do
  mkdir -p "$T/include/$(dirname "$h")"; : > "$T/include/$h"
done
for t in aes_request_host fairplay_diag_host native_aes_host; do
  "${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$T/include" -I "$D/package/SoftwareAES" "$D/package/SoftwareAES/tests/$t.cpp" -o "$T/$t"
  "$T/$t"
done
python3 "$D/tooling/k27/build-native-kext.py" SoftwareAES "$D/package/SoftwareAES/NativeAES.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  --obj "${K27_OBJ:-k27-native-obj}"
