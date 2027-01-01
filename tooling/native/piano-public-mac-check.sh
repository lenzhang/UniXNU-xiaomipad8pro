#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027, Leo Zhang. All rights reserved.
# piano-public-mac-check: does macOS on the tablet take itself for a Mac as Apple sells it, and does what it loads on demand arrive?
# docs/maintenance-release.md, "Not an Apple-internal system (W-530)". As root on the tablet, somebody logged in, with a network:
#
#   sudo sh piano-public-mac-check.sh [SECONDS]
#
# It opens System Settings > Wallpaper in the user's session and asks Apple's public update server for its list, without an account. Then
# somebody clicks a picture there that has the download arrow: no program can ask for one without Apple's entitlement. It waits SECONDS
# (300; 0 leaves that row out) for the picture. One "PASS" or "FAIL" line for each row; status 0 when every row passed, 2 when one was
# left out. Nothing else is changed.
# Host test: test-public-mac-check.py (the commands from PATH, the files below PIANO_CHECK_ROOT).
R=${PIANO_CHECK_ROOT:-}
STEP=${PIANO_CHECK_STEP:-5}
WAIT=${1:-300}
case $WAIT in *[!0-9]*|'') sed -n '3,14s/^# \{0,1\}//p' "$0"; exit 64 ;; esac
[ "$(id -u)" = 0 ] || { echo 'run it as root: sudo sh piano-public-mac-check.sh'; exit 64; }
bad=0 left=0
row() {   # row STATUS NAME DETAIL: STATUS 0 is a pass
  if [ "$1" = 0 ]; then echo "PASS $2: $3"; else echo "FAIL $2: $3"; bad=$((bad + 1)); fi
}
# Where a clicked picture arrives: a still one as a MobileAsset, an Aerial in the user's Library, a movie of one of Apple's wallpaper
# extensions (Tahoe: com.apple.NeptuneOneExtension) in that extension's container. 27.3.1 uses the last two.
pictures() {
  {
    find "$R/System/Library/AssetsV2/com_apple_MobileAsset_DesktopPicture" -type f -path '*.asset/AssetData/*' -size +1000k
    find "$home/Library/Application Support/com.apple.wallpaper/aerials/videos" \
      "$home/Library/Containers"/com.apple.*/Data/Library/'Application Support'/Videos \
      "$home/Library/Containers/com.apple.wallpaper.agent/Data/Library/Application Support/com.apple.wallpaper/aerials/videos" \
      -type f -size +1000k
  } 2>/dev/null | sort
}

# ---- what macOS says it is
says=$(csrutil status 2>&1 | head -1)
case $says in *Internal*|*unknown*|'') st=1 ;; *'System Integrity Protection status:'*) st=0 ;; *) st=1 ;; esac
row $st csrutil "$says"

# os_variant's answers, two bits each: 2 no, 3 yes. Bits 0 to 3 are Apple's files and the kernel's word, 6 and 7 Apple's diagnostics.
value=$(sysctl -n kern.osvariant_status 2>/dev/null)
case $value in ''|*[!0-9]*) st=1 value='no value' ;; *) [ $((value & 0xcf)) -eq $((0x8a)) ] && st=0 || st=1 ;; esac
row $st osvariant "$value (the low byte without bits 4 and 5 is 0x8a on a Mac)"

unit=$(ioreg -p IODeviceTree -r -n chosen -d 1 2>/dev/null | grep '"internal-use-only-unit"')
case $unit in ''|*'<00000000>'*) st=0 ;; *) st=1 ;; esac
row $st 'device tree' "${unit:-no internal-use-only-unit}"

if [ -e "$R/AppleInternal" ] || [ -e "$R/System/Volumes/Data/AppleInternal" ]; then st=1; else st=0; fi
row $st 'no /AppleInternal' "$([ $st = 0 ] && echo absent || echo 'the folder is there')"

# ---- the desktop
user=$(stat -f %Su "$R/dev/console" 2>/dev/null) uid=$(id -u "${user:-nobody}" 2>/dev/null)
missing=
for name in WindowServer Dock Finder WallpaperAgent; do pgrep -x "$name" >/dev/null || missing="$missing $name"; done
[ -z "$missing" ] && [ "${uid:-0}" -ge 501 ] && st=0 || st=1
row $st desktop "user ${user:-nobody}${missing:+, not running:$missing}"

home=$(dscl . -read "/Users/$user" NFSHomeDirectory 2>/dev/null | sed -n 's/^NFSHomeDirectory: //p')
store="$home/Library/Application Support/com.apple.wallpaper/Store/Index.plist"
if [ ! -f "$R/Library/Desktop Pictures/Golden Gate.jpg" ]; then
  row 1 'default picture' 'no /Library/Desktop Pictures/Golden Gate.jpg'
elif grep -a -q 'default/DefaultAerial\.jpg' "$store" 2>/dev/null; then
  row 1 'default picture' 'the wallpaper store still names the hidden file'
else
  row 0 'default picture' 'the gallery has it'
fi

camera=$(systemextensionsctl list 2>&1 | grep 'com\.unixnu\.PianoCamera')
case $camera in *'activated enabled'*) st=0 ;; *) st=1 ;; esac
row $st camera "$(printf '%s' "${camera:-the extension is not listed}" | tr -s '\t' ' ')"

# ---- what is loaded on demand
T=$(mktemp) || exit 1
trap 'rm -f "$T"' 0 1 2 15
pictures > "$T"
began=$(date '+%Y-%m-%d %H:%M:%S')
launchctl asuser "${uid:-0}" sudo -n -u "#${uid:-0}" -- open 'x-apple.systempreferences:com.apple.Wallpaper-Settings.extension' >/dev/null 2>&1
softwareupdate --list >/dev/null 2>&1 &
list=$!
new='' waited=0
[ "$WAIT" = 0 ] || echo "now click a picture with the download arrow in System Settings > Wallpaper (waiting $WAIT s)"
while [ "$WAIT" != 0 ]; do
  new=$(pictures | comm -13 "$T" - | head -1)
  [ -z "$new" ] && [ "$waited" -lt "$WAIT" ] || break
  sleep "$STEP"
  waited=$((waited + STEP))
done
# The list takes up to a minute by itself.
while kill -0 "$list" 2>/dev/null && [ "$waited" -lt 60 ]; do sleep "$STEP"; waited=$((waited + STEP)); done
kill "$list" 2>/dev/null

said=$(log show --start "$began" --info --style compact --predicate 'process == "mobileassetd"' 2>/dev/null)
hosts=$(printf '%s\n' "$said" | grep -oE 'https?://[A-Za-z0-9.-]+' | sort -u)
internal='//(basejumper|gdmf-staging|[a-z0-9.-]*(-int|-uat|-stg|\.sd)\.apple\.com)'   # seen on a tablet, or beside the public ones in MobileAsset
inside=$(printf '%s\n' "$hosts" | grep -E "$internal" | tr '\n' ' ')
public=$(printf '%s\n' "$hosts" | grep -E '//(mesu|gdmf)\.apple\.com$' | tr '\n' ' ')
got=$(printf '%s\n' "$said" | grep -cE 'Catalog download for: .* got: [1-9][0-9]* assets')
[ -z "$inside" ] && [ -n "$public" ] && [ "$got" -gt 0 ] && st=0 || st=1
row $st catalog "$got answered; public: ${public:-none}${inside:+; Apple-internal: $inside}"

if [ "$WAIT" = 0 ]; then
  echo 'LEFT OUT wallpaper: run it again without 0'
  left=1
else
  [ -n "$new" ] && st=0 || st=1
  row $st wallpaper "${new:-no new picture of the system, the user or a wallpaper extension within $waited s}"
fi

[ "$bad" = 0 ] || { echo "RESULT FAIL ($bad)"; exit 1; }
[ "$left" = 0 ] || { echo 'RESULT PASS, one row left out'; exit 2; }
echo 'RESULT PASS'
