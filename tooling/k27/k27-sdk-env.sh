# SPDX-License-Identifier: GPL-2.0-or-later
# shellcheck shell=bash
# Variables are read by the calling wrappers.
# shellcheck disable=SC2034
# Source after setting D to the repo root. The SDK contains compile inputs
# only. A linked kernel and Apple collections are separate, per-line inputs.
PIANO_K27_SDK=$(python3 -B "$D/tooling/k27/k27_tree.py") || exit 1
if [ -n "$PIANO_K27_SDK" ]; then
  export PIANO_K27_SDK K27_RECIPE_DIR="$PIANO_K27_SDK/recipes"
  K27_HEADER_ROOT=$PIANO_K27_SDK/headers
  K27_PRIVATE_HEADERS=$PIANO_K27_SDK/xnu/osfmk
  [ -d "$K27_PRIVATE_HEADERS" ] || K27_PRIVATE_HEADERS=
  unset PIANO_K27_TREE
elif [ -n "${K27_RECIPE_DIR:-}" ]; then
  if [ "${1:-}" = headers ]; then
    : "${K27_KEXT_HEADERS:?set the directory with the verified kext header inputs}"
    python3 -B "$D/tooling/kernel/build-kernel.py" --check-kext-headers || exit
    K27_HEADER_ROOT=$K27_KEXT_HEADERS
    if [ -n "${K27_XNU_PRIVATE_HEADERS:-}" ]; then
      python3 -B "$D/tooling/kernel/build-kernel.py" --check-xnu-private-headers || exit
      K27_PRIVATE_HEADERS=$K27_XNU_PRIVATE_HEADERS
    else
      K27_PRIVATE_HEADERS=$K27_RECIPE_DIR/../../xnu/osfmk
    fi
  fi
else
  . "$D/tooling/k27/k27-tree.sh"
  K27_HEADER_ROOT=$PIANO_K27_TREE/out/x12377
  K27_PRIVATE_HEADERS=$K27_HEADER_ROOT/xnu-m/osfmk
fi

if [ -n "${K27_RECIPE_DIR:-}" ]; then
  KERNEL=${K27_KERNEL:-}
  K27_BASE=${K27_KC:-$D/out/inputs/k27/kc27.bin}
else
  KERNEL=${K27_KERNEL:-$PIANO_K27_TREE/out/k27/kernel-k27-0059-native.macho}
  K27_BASE=$PIANO_K27_TREE/out/kc/kc27.bin
fi

# Keep graphics isolated from the rest of Kernel.framework.
k27_graphics_headers() {
  local sdk
  if [ -n "$PIANO_K27_SDK" ]; then
    GFX=$K27_HEADER_ROOT/inc-gfx
  else
    sdk=${MACOS_SDK:-$(xcrun --sdk macosx --show-sdk-path)}
    GFX=$D/out/k27/inc-gfx
    mkdir -p "$GFX/IOKit"
    ln -sfn "$sdk/System/Library/Frameworks/Kernel.framework/Headers/IOKit/graphics" "$GFX/IOKit/graphics"
  fi
  [ -f "$GFX/IOKit/graphics/IOAccelerator.h" ] || { echo "no IOKit/graphics/IOAccelerator.h in $GFX" >&2; exit 1; }
}

# IOHIDEventService.h and IOHIDInterface.h (PianoTouch's pen), which inc-hid does not carry. inc-hid goes first on the include path:
# it has the private keys the macOS SDK lacks.
k27_hidevent_headers() {
  local headers
  headers=${MACOS_SDK:-$(xcrun --sdk macosx --show-sdk-path)}/System/Library/Frameworks/Kernel.framework/Headers
  HIDEVENT=$D/out/k27/inc-hidevent
  mkdir -p "$HIDEVENT/IOKit"
  ln -sfn "$headers/IOKit/hid" "$HIDEVENT/IOKit/hid"
  ln -sfn "$headers/IOKit/hidevent" "$HIDEVENT/IOKit/hidevent"
  ln -sfn "$headers/IOKit/hidsystem" "$HIDEVENT/IOKit/hidsystem"
  ln -sfn "$headers/HIDDriverKit" "$HIDEVENT/HIDDriverKit"
  [ -f "$HIDEVENT/IOKit/hidevent/IOHIDEventService.h" ] || { echo "no IOKit/hidevent/IOHIDEventService.h in $headers" >&2; exit 1; }
}
