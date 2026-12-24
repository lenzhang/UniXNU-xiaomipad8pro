#!/bin/bash
# Build package/NativeSoftGpu (a registry IOAccelerator that only advertises the NativeSoftMetal plugin: WindowServer without a GPU driver)
# as a k27 native kext: objects in out/native-kexts/NativeSoftGpu, and out/k27/kext/NativeSoftGpu.json (the descriptor with @OUT@
# filled in) for a test KC: PIANO_EXTRA_KEXTS=out/k27/kext/NativeSoftGpu.json tooling/k27/build-native-image.sh.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), MACOS_SDK (the macOS SDK whose
#                Kernel.framework has IOKit/graphics/IOAccelerator.h; default: xcrun's macosx SDK)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
k27_graphics_headers
python3 "$D/tooling/k27/build-native-kext.py" NativeSoftGpu "$D/package/NativeSoftGpu/NativeSoftGpu.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  -I "$GFX" --obj "${K27_OBJ:-k27-native-obj}"
mkdir -p "$D/out/k27/kext"
python3 "$D/tooling/k27/plugin-name.py" --header "$D/package/PianoA830/adreno830/NativeAdrenoABI.h" \
  --json "$D/tooling/k27/kext/NativeSoftGpu.json" --out "$D/out/k27/kext/NativeSoftGpu.json" --out-root "$D/out"
echo "$D/out/k27/kext/NativeSoftGpu.json"
