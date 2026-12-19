#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The unit's signed loader boot_a (host only; nothing touches a device): the selector, the loader's firmware volume and the boot
# DTB packed over the unit's stock boot, signed with the key that signed the boot_a the unit runs now. The recipe of the
# 2026-12-17 pad1 loader (docs/uefi-switch-y12t-rebase.md "Build, sign and register"), one command per unit:
#
#   build-loader-boot-a.sh --pad pad1 --fd-dir FD_BUILD_DIR --android-boot STOCK_BOOT.img --dtb BOOT.dtb \
#       --key-file BOOT_KEY.pem --pubkey BOOT_PUBLIC.pem --installed-boot-a INSTALLED_SIGNED.img --avbtool avbtool.py --out DIR
#
#   --fd-dir          tooling/firmware/build-fd.sh output: piano-uefi-A-bundled.fd and its three stamps (the loader's FD: it must
#                     pass check-fd-patch.py --require-loader, i.e. no debug text on the panel and both logo readers)
#   --android-boot    the unit's stock boot.img (pad1: android-boot-17e89056.img = its boot_b)
#   --key-file        the unit's boot key (used by path only, never printed or copied). pad1: private/keys/piano-boot-local-rsa4096.pem;
#                     pad2 signs with its own key, never pad1's, never the RAM-image key
#   --installed-boot-a  a signed boot_a image the unit runs now (the signing key's public half must be the one in its AVB footer:
#                     a wrong key would make the unit refuse the boot, as the first 2026-12-17 attempt with f5151930 showed)
#   --pubkey          the unit's boot public key (PEM) the finished image is verified with (avbtool verify_image --key)
# Writes DIR/boot-piano-selector-loader-<pad>.img (unsigned) and ...-signed.img, their SHA256SUMS and loader-<pad>.json (hashes
# of the inputs, the public key's sha1, the signed image's sha256). Ends with "LOADER-BOOT-A rc=0" and the signed image's path.
set -euo pipefail
usage() { sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
PAD= FD_DIR= ANDROID= DTB= KEY= PUB= INSTALLED= AVBTOOL= OUT= SELECTOR=
while [ $# -gt 0 ]; do
  case $1 in
    --pad) PAD=$2; shift 2;; --fd-dir) FD_DIR=$2; shift 2;; --android-boot) ANDROID=$2; shift 2;; --dtb) DTB=$2; shift 2;;
    --key-file) KEY=$2; shift 2;; --pubkey) PUB=$2; shift 2;; --installed-boot-a) INSTALLED=$2; shift 2;;
    --avbtool) AVBTOOL=$2; shift 2;; --out) OUT=$2; shift 2;; --selector-bin) SELECTOR=$2; shift 2;; -h|--help) usage;; *) echo "unknown option $1" >&2; usage;;
  esac
done
for v in PAD FD_DIR ANDROID DTB KEY PUB INSTALLED AVBTOOL OUT; do [ -n "${!v}" ] || { echo "--$(echo $v | tr A-Z_ a-z- ) is required" >&2; usage; }; done
case $PAD in pad1|pad2) ;; *) echo "--pad is pad1 or pad2" >&2; exit 2;; esac
D=$(cd "$(dirname "$0")/../../.." && pwd)
FD=$FD_DIR/piano-uefi-A-bundled.fd
for f in "$FD" "$ANDROID" "$DTB" "$KEY" "$PUB" "$INSTALLED" "$AVBTOOL"; do [ -f "$f" ] || { echo "missing: $f" >&2; exit 2; }; done
[ ! -e "$OUT" ] || [ -z "$(ls -A "$OUT" 2>/dev/null)" ] || { echo "--out $OUT exists and is not empty" >&2; exit 2; }
mkdir -p "$OUT"
export PATH=/opt/homebrew/bin:$HOME/.local/bin:$PATH
fdsum=$(shasum -a 256 "$FD" | cut -d' ' -f1)
for stamp in ram-payload-first ram-window memory-plan; do
  [ "$(cut -d' ' -f1 "$FD.$stamp" 2>/dev/null)" = "$fdsum" ] || { echo "$FD.$stamp does not name the FD's SHA-256 $fdsum" >&2; exit 3; }
done
# The loader's FD is the point of the step: no debug text on the panel, both logo readers (defects 2 and 3).
python3 -I "$D/tooling/switch/check-fd-patch.py" --fd "$FD" --require-loader > "$OUT/check-fd-loader.log" 2>&1 \
  || { grep '^FAIL' "$OUT/check-fd-loader.log" >&2; echo "the FD $fdsum is not a loader FD" >&2; exit 3; }
tail -1 "$OUT/check-fd-loader.log"
# The key guard: the signing key's public half must be the AVB key of the boot_a the unit runs.
pubsha() { shasum "$1" | cut -d' ' -f1; }
ktmp=$(mktemp -d "${TMPDIR:-/tmp}/loader-key.XXXXXX"); trap 'rm -rf "$ktmp"' EXIT
python3 "$AVBTOOL" extract_public_key --key "$KEY" --output "$ktmp/key.avbpubkey" >/dev/null
keysha=$(pubsha "$ktmp/key.avbpubkey")
instsha=$(python3 "$AVBTOOL" info_image --image "$INSTALLED" 2>/dev/null | sed -n 's/^ *Public key (sha1): *//p' | head -1)
[ -n "$instsha" ] || { echo "no AVB public key in $INSTALLED" >&2; exit 4; }
[ "$keysha" = "$instsha" ] || { echo "the key's public sha1 ${keysha:0:8} is not the AVB key ${instsha:0:8} of $(basename "$INSTALLED"): refusing to sign" >&2; exit 4; }
echo "key guard: the signing key is the unit's installed boot_a key (public sha1 ${keysha:0:8})"
# The selector (host tests first), the boot wrapper with the loader FD, the pack over the stock boot.
if [ -z "$SELECTOR" ]; then
  make -C "$D/firmware/selector" test OUT="$OUT/selector" > "$OUT/selector-make.log" 2>&1 || { tail -15 "$OUT/selector-make.log" >&2; exit 5; }
  make -C "$D/firmware/selector" OUT="$OUT/selector" >> "$OUT/selector-make.log" 2>&1
  SELECTOR=$OUT/selector/selector.bin
fi
[ -f "$SELECTOR" ] || { echo "no selector.bin" >&2; exit 5; }
# build-boot.py reads the Ubuntu v1.1.0 host tools from PIANO_V110: the one the --avbtool lives in, else this tree's private/.
if [ -z "${PIANO_V110:-}" ]; then
  case $AVBTOOL in */private/v1.1.0/upstream/*) PIANO_V110=${AVBTOOL%%/upstream/*};; *) PIANO_V110=$D/private/v1.1.0;; esac
fi
export PIANO_V110 PIANO_PRIVATE_FD_DIR=$FD_DIR
python3 -I "$D/tooling/persist/build-boot.py" --series 12 --fd "$FD" --dtb "$DTB" --out "$OUT" > "$OUT/build-boot.log" 2>&1 \
  || { tail -15 "$OUT/build-boot.log" >&2; exit 6; }
WRAP=$OUT/boot-piano-macos-persistent-v12.img; [ -f "$WRAP" ] || { echo "no boot wrapper" >&2; exit 6; }
U=$OUT/boot-piano-selector-loader-$PAD.img; S=$OUT/boot-piano-selector-loader-$PAD-signed.img
python3 -I "$D/tooling/switch/pack-selector.py" "$ANDROID" "$SELECTOR" "$WRAP" -o "$U" > "$OUT/pack.log" 2>&1 || { tail -10 "$OUT/pack.log" >&2; exit 7; }
SIGN_DRY=1 bash "$D/tooling/bootimg/sign-on-remote.sh" --props-from "$U.avb.json" "$U" > "$OUT/sign-dry.log" 2>&1 || { cat "$OUT/sign-dry.log" >&2; exit 8; }
# Signed on this host with the key by path; the key is neither read here nor copied (sign-on-remote.sh hands it to avbtool).
SIGN_HOST=local SIGN_KEY="$KEY" bash "$D/tooling/bootimg/sign-on-remote.sh" --props-from "$U.avb.json" "$U" > "$OUT/sign.log" 2>&1 \
  || { tail -10 "$OUT/sign.log" >&2; exit 8; }
[ -f "$S" ] || { echo "no signed image" >&2; exit 8; }
python3 -I "$D/tooling/switch/pack-selector.py" --check-signed "$S" "$ANDROID" --unsigned "$U" > "$OUT/check-signed.log" 2>&1 \
  || { cat "$OUT/check-signed.log" >&2; exit 9; }
tail -1 "$OUT/check-signed.log"
vd=$(mktemp -d "${TMPDIR:-/tmp}/loader-verify.XXXXXX"); ln -s "$S" "$vd/boot.img"
python3 "$AVBTOOL" verify_image --image "$vd/boot.img" --key "$PUB" > "$OUT/verify_image.log" 2>&1 && vr=0 || vr=$?
rm -f "$vd/boot.img"; rmdir "$vd"
[ "$vr" = 0 ] || { cat "$OUT/verify_image.log" >&2; echo "avbtool does not verify the loader with $PUB" >&2; exit 9; }
echo "avbtool verify_image: the loader verifies with $(basename "$PUB")"
python3 -I - "$OUT/loader-$PAD.json" "$PAD" "$fdsum" "$SELECTOR" "$DTB" "$ANDROID" "$U" "$S" "$keysha" <<'PY'
import hashlib, json, sys
out, pad, fd, selector, dtb, android, unsigned, signed, keysha = sys.argv[1:]
sha = lambda p: hashlib.sha256(open(p, 'rb').read()).hexdigest()
json.dump({'pad': pad, 'fd_sha256': fd, 'selector_bin_sha256': sha(selector), 'dtb_sha256': sha(dtb),
           'stock_boot_sha256': sha(android), 'unsigned_sha256': sha(unsigned), 'signed_sha256': sha(signed),
           'signing_key_public_sha1': keysha}, open(out, 'w'), indent=2, sort_keys=True)
PY
(cd "$OUT" && shasum -a 256 "$(basename "$S")" "$(basename "$U")" "$(basename "$U").avb.json" boot-piano-macos-persistent-v12.img "loader-$PAD.json" > SHA256SUMS)
echo "LOADER-BOOT-A rc=0 $PAD signed $S sha256 $(shasum -a 256 "$S" | cut -d' ' -f1)"
