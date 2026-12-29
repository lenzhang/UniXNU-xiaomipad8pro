#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# FD A (out/fd/piano-uefi-A-bundled.fd) with every delta of firmware/patches/: tooling/firmware/setup-mu.sh, then
# tooling/unixnu.sh build firmware (DarwinBoot from out/deps/DarwinBoot with firmware/patches/darwinboot/), checked and stamped:
#   <fd>.ram-payload-first   its SHA-256: UniXNU.efi has firmware/patches/unixnu/0001 (a boot image's RAM payload wins over the ESP)
#   <fd>.ram-window          its SHA-256 and DarwinBoot's legacy L2 parser bound (13 GiB); the boot-probed L0/L1 plan is not
#                            a per-SKU window request. tooling/bootimg/build-ram-images.py uses this only for old-ADT compatibility.
#   <fd>.memory-plan         its SHA-256 and plan version 1: DarwinBoot.efi has firmware/patches/darwinboot/0006 (FDT/UEFI probe).
# The previous FD is kept as <fd>.prev (with its stamps): the rollback when the new one does not boot.
#   tooling/firmware/build-fd.sh          Auto-discover v4 masters. JOBS defaults to 10. Logs are beside the FD.
#   --require-private-sprites             Require all five v4 masters. --allow-neutral-sprites selects the public build.
#   tooling/firmware/build-fd.sh --icon-dir DIR   Build with local icon masters and save the FD in a separate private directory.
#   PIANO_PRIVATE_FD_DIR=/absolute/path           Override the default out/fd/private-picker location.
#   PIANO_SPLASH_LOGO=/absolute/path/logo.png     Optional private pre-picker boot splash logo (never committed).
#   PIANO_EFI_MAP_AUDIT_FD=1             Include the opt-in EFI map recorder for RAM qualification.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
R=${UNIXNU_RESEARCH:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research}
M=$R/Mu-Silicium-piano
B=$M/Build/pianoPkg/DEBUG_CLANGPDB
# The baker validates all five masters before setup touches the build tree.
# It handles --icon-dir, --require-private-sprites and --allow-neutral-sprites.
if [ "${1:-}" = --help ]; then
  echo "usage: ${0##*/} [--icon-dir DIR] [--require-private-sprites | --allow-neutral-sprites]"
  exit 0
fi
icon_dir=
sprite_args=(--prepare)
while [ "$#" -gt 0 ]; do
  case $1 in
    --icon-dir) icon_dir=$(cd "${2:?missing icon directory}" && pwd)
                sprite_args+=("$1" "$icon_dir"); shift 2 ;;
    --require-private-sprites|--allow-neutral-sprites) sprite_args+=("$1"); shift ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
cd "$D"
PRIVATE_SPRITE_DIR="$D/out/switch-apple-ui/bootmenu/private-assets"
sprites=$(python3 tooling/bootmenu/bake-assets.py --output-dir "$PRIVATE_SPRITE_DIR" "${sprite_args[@]}")
case $sprites in
  private-v4|neutral) echo "picker sprites: $sprites" ;;
  *) echo "unable to select picker sprites" >&2; exit 1 ;;
esac
FD_DIR=out/fd
FD_FILE=$FD_DIR/piano-uefi-A-bundled.fd
mkdir -p "$FD_DIR"
# Fast fail before the long build: a DEBUG/Print statement in a patch that does not close its parentheses (12-17, 7d554b70b).
python3 tooling/firmware/check-patch-debug-parens.py || exit 1
tooling/firmware/setup-mu.sh
# pianoPkg is a separate checkout from DarwinBoot. Keep this WP2 patch under the allowed darwinboot directory and apply it
# explicitly; setup-mu.sh's DarwinBoot series must not try to apply a pianoPkg patch. Safe to rerun.
pkg_patch=firmware/patches/darwinboot/pianoPkg-memory-map-boot-services.patch
if ! git -C "$R/piano-uefi-UniXNU-piano" apply --reverse --check "$D/$pkg_patch" 2>/dev/null; then
  git -C "$R/piano-uefi-UniXNU-piano" apply "$D/$pkg_patch"
fi
ln -sfn "$R/piano-uefi-UniXNU-piano/uefi/Binaries/piano" "$M/Binaries/piano"
build_args=(firmware --skip-preflight -j "${JOBS:-10}")
picker_check=(--require-picker)
cleanup_paths=()
# Keep both panel images and any per-unit mapping in the disposable package.
package_dir=$(mktemp -d "$D/out/fd/package.XXXXXX")
cleanup_paths+=("$package_dir")
trap 'rm -rf "${cleanup_paths[@]}"' EXIT
cp -R "$R/UniXNU/package/." "$package_dir"
lib=$package_dir/UniXNUPkg/Library/UniXNULib
python3 firmware/bootmenu/touch/stage.py "$lib/PianoPicker"
build_args+=(--local-module "package:main=$package_dir")
if [ "$sprites" = private-v4 ]; then
  if [ -n "${PIANO_PRIVATE_FD_DIR:-}" ]; then
    mkdir -p "$PIANO_PRIVATE_FD_DIR"
    FD_DIR=$(cd "$PIANO_PRIVATE_FD_DIR" && pwd)
  else
    FD_DIR="$D/out/fd/private-picker"
    mkdir -p "$FD_DIR"
  fi
  FD_FILE=$FD_DIR/piano-uefi-A-bundled.fd
  cp "$PRIVATE_SPRITE_DIR/picker_private_sprites.h" "$lib/PianoPicker/"
  cat >> "$lib/UniXNULib.inf" <<'EOF'

[BuildOptions]
  GCC:*_*_AARCH64_CC_FLAGS = -DPICKER_PRIVATE_SPRITES
EOF
  picker_check=(--private-picker)
  if [ -n "${icon_dir:-}" ]; then picker_check+=(--icon-dir "$icon_dir"); fi
fi
if [ -n "${PIANO_SPLASH_LOGO:-}" ]; then
  [ -f "$PIANO_SPLASH_LOGO" ] || { echo "missing PIANO_SPLASH_LOGO: $PIANO_SPLASH_LOGO" >&2; exit 2; }
  splash_hdr="$M/Silicon/Silicium/SiliciumPkg/Library/BootManagerLib/CustomBootLogo.h"
  cleanup_paths+=("$splash_hdr")
  trap 'rm -rf "${cleanup_paths[@]}"' EXIT
  python3 tooling/firmware/bake-splash-logo.py \
    --input "$PIANO_SPLASH_LOGO" \
    --output "$splash_hdr" \
    --size "${PIANO_SPLASH_LOGO_SIZE:-360}" \
    --circle-mask
fi

log=$FD_DIR/build-A-bundled.log
tooling/unixnu.sh build "${build_args[@]}" > "$log" 2>&1 || { tail -20 "$log"; exit 1; }
strings -a "$B/AARCH64/UniXNU.efi" | grep -F 'config: volume %s' >/dev/null \
  || { echo "UniXNU.efi lacks firmware/patches/unixnu/0001 (config: volume)" >&2; exit 1; }
python3 - "$B/AARCH64/DarwinBoot.efi" <<'EOF' || { echo "DarwinBoot.efi lacks firmware/patches/darwinboot/0001" >&2; exit 1; }
import sys
sys.exit(0 if 'taken (largest run)'.encode('utf-16-le') in open(sys.argv[1], 'rb').read() else 1)
EOF
python3 - "$B/AARCH64/DarwinBoot.efi" <<'EOF' || { echo "DarwinBoot.efi lacks firmware/patches/darwinboot/0006" >&2; exit 1; }
import sys
# 0006 logs its plan line through DEBUG (ASCII) since D1; older 0006 used Print (UTF-16). The AsciiStrCmp key literal is
# code, so it survives a DEBUG print level that drops DEBUG_INFO strings.
data = open(sys.argv[1], 'rb').read()
sys.exit(0 if any(m in data for m in (b'memory-plan L%u', 'memory-plan L%u'.encode('utf-16-le'), b'piano-memory-plan\0')) else 1)
EOF
LC_ALL=C grep -aFq 'piano-nvram-path-b' "$B/AARCH64/DarwinBoot.efi" ||
  { echo "DarwinBoot.efi lacks the Path B NVRAM restore" >&2; exit 1; }
LC_ALL=C grep -aFq 'piano-nvram-qual' "$B/AARCH64/DarwinBoot.efi" ||
  { echo "DarwinBoot.efi lacks the Path B qualification key" >&2; exit 1; }
if [ "${PIANO_EFI_MAP_AUDIT_FD:-0}" = 1 ]; then
  LC_ALL=C grep -aFq 'piano-efi-map-audit' "$B/AARCH64/DarwinBoot.efi" ||
    { echo "DarwinBoot.efi lacks the EFI map recorder" >&2; exit 1; }
fi
python3 tooling/switch/check-fd-patch.py --fd "$B/FV/SILICIUM_UEFI.fd" "${picker_check[@]}"
if [ -f "$FD_FILE" ] && ! cmp -s "$FD_FILE" "$B/FV/SILICIUM_UEFI.fd"; then
  cp "$FD_FILE" "$FD_FILE.prev"
  for s in ram-payload-first ram-window memory-plan; do
    if [ -f "$FD_FILE.$s" ]; then cp "$FD_FILE.$s" "$FD_FILE.prev.$s"; else rm -f "$FD_FILE.prev.$s"; fi
  done
fi
cp "$B/FV/SILICIUM_UEFI.fd" "$FD_FILE"
SUM=$(shasum -a 256 "$FD_FILE" | cut -c1-64)
echo "$SUM" > "$FD_FILE.ram-payload-first"
echo "$SUM 0x340000000" > "$FD_FILE.ram-window"
echo "$SUM 1" > "$FD_FILE.memory-plan"
echo "$FD_FILE: sha256 $SUM (RAM payload first; memory plan v1; legacy L2 window up to 13 GiB)"
