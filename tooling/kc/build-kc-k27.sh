#!/bin/bash
# Build a k27 kernel collection from a linked k27 kernel, without touching anything else.
# The KC half of the k27 tree's iterate-k27-piano.sh --no-boot, without its side effects (it overwrote out/k27/kc-k27.bin,
# rsynced to the signing host and copied kernel-k27.nm into the tablet's rig/).
#
#   build-kc-k27.sh KERNEL OUTPUT.bin [DESCRIPTOR.json ...]
#
# Environment:
#   KC_BASE    the Apple fileset KC (defaults to the selected line's pinned input, K27_KC or K273_KC)
#   KC_LINE    k27 (default, vma2) or k273 (mac17j)
#   KC_BUILDER explicit Python builder override. Legacy wrappers use an explicit PIANO_K27_TREE.
#   PIANO_XHCI_ABI  reviewed AppleUSBXHCI fixture for the k273 donor (same fixture as PianoXhciHost)
#   NATIVE     whitespace-separated native descriptors when none are given on the command line
#   KC_NATIVE_PLACEMENT  best-fit (default) or first-fit. KC_NATIVE_CONST_TO_TEXT=1 moves
#              relocation-free constants to __TEXT (docs/kc-space.md).
# Output: OUTPUT.bin, OUTPUT.natives.json, OUTPUT.log, OUTPUT.nm (llvm-nm -n of KERNEL), OUTPUT.sha256; the headroom left per
# segment kind (tooling/k27/kc-space.py --brief) on stdout.
# No password, no ssh: copying the KC anywhere is the caller's business.
set -euo pipefail
PIANO_REPO=$(cd "$(dirname "$0")/../.." && pwd)
KC_TOOLS=$PIANO_REPO/tooling/kc
. "$KC_TOOLS/kc-inputs.sh"
[ "$#" -ge 2 ] || { echo "usage: $0 KERNEL OUTPUT.bin [DESCRIPTOR.json ...]" >&2; exit 2; }
KERNEL=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
OUT=$(mkdir -p "$(dirname "$2")" && cd "$(dirname "$2")" && pwd)/$(basename "$2")
shift 2
if [ "$#" -eq 0 ]; then
  native=${NATIVE:-}
  read -r -a descriptors <<< "${native//$'\n'/ }"
  set -- ${descriptors[@]+"${descriptors[@]}"}
fi
[ "$#" -gt 0 ] || { echo "native kext descriptors are required (configs/k27-native-kexts.txt)" >&2; exit 2; }
kc_select_line
BUILDER=${KC_BUILDER:-$KC_TOOLS/kc-build.py}
KEEP=$KC_TOOLS/kc-keep.txt
LAYOUT=$KC_TOOLS/kc_layout.py
CHECK_KC=$KC_TOOLS/check-kc-output.py
NM=${LLVM_NM:-/opt/homebrew/opt/llvm/bin/llvm-nm}
LEGACY=${KC_BUILDER:-}
# An explicit tree override retains the original working directory, layout
# and keep list. An absolute standalone override can use the owned layout.
legacy_tree=
if [ -n "$LEGACY" ] && [ -n "${PIANO_K27_TREE:-}" ]; then
  . "$PIANO_REPO/tooling/k27/k27-tree.sh"
  legacy_tree=$PIANO_K27_TREE
fi
if [ -n "$LEGACY" ] && [ -z "$legacy_tree" ]; then
  case ${BUILDER##*/} in
    kc-build27-piano.py|kc-build273-piano.py)
      echo 'the legacy wrapper requires an explicit PIANO_K27_TREE for serializer preflight' >&2
      exit 2 ;;
  esac
fi
if [ -n "$legacy_tree" ]; then
  cd "$legacy_tree"
  if [ -f configs/kc-keep.txt ]; then KEEP=configs/kc-keep.txt; fi
  if [ -f k27/kc27-layout.py ]; then LAYOUT=k27/kc27-layout.py; fi
fi
kc_resolve_base "$PIANO_REPO"
if [ -n "$legacy_tree" ] && { [ -f scripts/kc-build.py ] ||
     [[ ${BUILDER##*/} == kc-build27-piano.py || ${BUILDER##*/} == kc-build273-piano.py ]]; }; then
  python3 "$CHECK_KC" --tree .
fi
if [ "$LAYOUT" != "$KC_TOOLS/kc_layout.py" ]; then
  layout=$(python3 "$LAYOUT" "$KC_BASE" "$KERNEL")
  if [[ $layout == *CONFLICT* ]]; then
    echo "layout CONFLICT: regenerate the segment addresses with $LAYOUT and relink the kernel" >&2
    exit 1
  fi
fi
DI=(com.apple.driver.DiskImages com.apple.driver.DiskImages.{FileBackingStore,KernelBacked,RAMBackingStore,ReadWriteDiskImage,UDIFDiskImage})
read -r -a roots <<< "$(tr '\n' ' ' < "$KEEP")"
python3 "$PIANO_REPO/tooling/k27/check-native-kexts.py" --self-test >&2
python3 "$PIANO_REPO/tooling/k27/check-native-kexts.py" "$PIANO_REPO" "$@" >&2
export KC_NATIVE_PLACEMENT=${KC_NATIVE_PLACEMENT:-best-fit}
scratch=$(mktemp -d)
trap 'rm -f "$scratch/routed.bin" "$scratch/base.bin" "$scratch/base.bin.new"; rmdir "$scratch"' EXIT
KC_LINK_INPUT=$scratch/routed.bin
if [ "$KC_LINE" = k273 ]; then
  python3 "$PIANO_REPO/tooling/k27/xhci-abi.py" route-ir0 "$KC_BASE" --out "$KC_LINK_INPUT" \
    --abi "${PIANO_XHCI_ABI:-$PIANO_REPO/data/usb-xhci/abi-26C5035r-mac17j.json}"
else
  cat "$KC_BASE" > "$KC_LINK_INPUT"
fi
if [ -n "$LEGACY" ]; then
  python3 "$PIANO_REPO/tooling/k27/normalize-bluetooth-codeless.py" "$KC_LINK_INPUT" "$scratch/base.bin"
  KC_LINK_INPUT=$scratch/base.bin
fi
# The code of the kept kexts under the kernel's segments moves in this copy of the base, so the builder sees it at its new place.
if [ "$LAYOUT" = "$KC_TOOLS/kc_layout.py" ]; then
  python3 "$LAYOUT" "$KC_LINK_INPUT" "$KERNEL" --check-linked --move --native "$@"
fi
python3 -u "$BUILDER" "$KC_LINK_INPUT" "$KERNEL" "$OUT" --keep ${roots[@]+"${roots[@]}"} "${DI[@]}" --native "$@" > "${OUT%.bin}.log" 2>&1 \
  || { tail -20 "${OUT%.bin}.log"; exit 1; }
grep -E "problem|wrote" "${OUT%.bin}.log" | cut -c1-120
if [ -n "$LEGACY" ] && ! grep -q "^native placement ($KC_NATIVE_PLACEMENT)" "${OUT%.bin}.log"; then
  echo "note: external KC builder may use first-fit placement (patches/k27-kc/README.md)"
fi
python3 "$PIANO_REPO/tooling/k27/check-native-kexts.py" "$PIANO_REPO" --kc-log "${OUT%.bin}.log" || { rm -f "$OUT"; exit 2; }
# KC_COMPACT_LINKEDIT=1 (the 27.3 line: tooling/k273/build-k273-image.sh): only the kept entries' symbols in __LINKEDIT
# (tooling/k273/compact-kc-linkedit.py; 27.3's mac17j base carries the symbols of 370 kexts, 21 MB more than ours keeps).
if [ "${KC_COMPACT_LINKEDIT:-0}" = 1 ]; then
  if ! python3 "$PIANO_REPO/tooling/k273/compact-kc-linkedit.py" "$OUT" "$OUT.compact" || ! mv "$OUT.compact" "$OUT"; then
    rm -f "$OUT" "$OUT.compact"
    exit 1
  fi
fi
# XNU needs XML prelink metadata. Check the final artifact before hashing it.
python3 "$CHECK_KC" "$OUT" "$@" || { rm -f "$OUT"; exit 2; }
python3 "$PIANO_REPO/tooling/k27/kc-space.py" "$OUT" --brief || true
"$NM" -n "$KERNEL" > "${OUT%.bin}.nm"
shasum -a 256 "$KERNEL" "$OUT" | tee "${OUT%.bin}.sha256"
