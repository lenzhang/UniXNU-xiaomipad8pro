#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
# The on-screen keyboard (configs/userland.toml unit piano-osk): piano-osk, the task that decides when it is there, and
# PianoTouchKeyboard.app, the on-screen keyboard for loginwindow, lock screen and desktop (with floating pinch mini mode, key flicks,
# quick-restore pill, touch text-selection handles/action bar and 3-finger fullscreen pull). Thin arm64e, macOS 14+, signed ad hoc;
# AMFI runs a file with one of these entitlements only when its CDHash, which goes to stderr, is in the trust cache:
#   piano-osk             com.apple.private.accessibility.visuals: Universal Access takes the one switch-off of its keyboard;
#                         com.apple.private.tcc.allow [kTCCServiceListenEvent]: display-wake HID listener while locked or dark
#   PianoTouchKeyboard    com.apple.developer.hid.virtual.device: IOHIDUserDevice makes it a keyboard;
#                         com.apple.private.SkyLight.accessibility.ui: window space above the lock screen (level 400);
#                         com.apple.private.tcc.allow [kTCCServiceAccessibility, kTCCServiceListenEvent, kTCCServicePostEvent]:
#                         desktop touch text-selection bounds/handles and 3-finger fullscreen exit/split
#   usage: build.sh OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
app=$O/PianoTouchKeyboard.app
id=com.unixnu.inputmethod.touchkeyboard
sdk=$(xcrun --sdk macosx --show-sdk-path)
rm -rf "$app"
mkdir -p "$app/Contents/MacOS"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
link() {   # link "SOURCE..." OUTPUT FRAMEWORK...
  local source sources=() output=$2 framework args=()
  for source in $1; do sources+=("$H/$source"); done
  shift 2
  for framework in Carbon CoreFoundation CoreGraphics Foundation IOKit AppKit "$@"; do args+=(-framework "$framework"); done
  xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=14.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -F"$sdk/System/Library/PrivateFrameworks" -I"$H/../piano-island" -I"$H/../piano-pen" \
    -DTOUCH_KEYBOARD_ID="\"$id\"" -DTOUCH_KEYBOARD_PRODUCT='"PianoTouchKeyboard"' \
    -DTOUCH_KEYBOARD_APP='"/Library/Input Methods/PianoTouchKeyboard.app"' "${sources[@]}" "${args[@]}" -o "$output"
}
cat > "$work/osk.entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>com.apple.private.accessibility.visuals</key>
  <true/>
  <key>com.apple.private.security.no-container</key>
  <true/>
  <key>com.apple.private.tcc.allow</key>
  <array>
    <string>kTCCServiceListenEvent</string>
  </array>
</dict>
</plist>
EOF
cat > "$work/keyboard.entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>com.apple.developer.hid.virtual.device</key>
  <true/>
  <key>com.apple.private.SkyLight.accessibility.ui</key>
  <true/>
  <key>com.apple.private.security.no-container</key>
  <true/>
  <key>com.apple.private.tcc.allow</key>
  <array>
    <string>kTCCServiceAccessibility</string>
    <string>kTCCServiceListenEvent</string>
    <string>kTCCServicePostEvent</string>
  </array>
</dict>
</plist>
EOF
sign() {   # sign ENTITLEMENTS-PLIST IDENTIFIER TARGET
  codesign --force --sign - --identifier "$2" --pagesize 4096 --entitlements "$1" "$3" 2>/dev/null
  codesign --verify --strict "$3"
  codesign -dvvv "$3" 2>&1 | grep -E '^(Identifier|CDHash)=' >&2
}
link piano-osk.m "$work/piano-osk"
sign "$work/osk.entitlements" com.unixnu.piano.osk "$work/piano-osk"
mv -f "$work/piano-osk" "$O/piano-osk"
link 'TouchKeyboard.m TouchBoard.m TouchAssist.m' "$app/Contents/MacOS/PianoTouchKeyboard" ApplicationServices InputMethodKit QuartzCore SkyLight
install -m 0644 "$H/Info.plist" "$app/Contents/Info.plist"
for language in en zh-Hans; do
  mkdir -p "$app/Contents/Resources/$language.lproj"
  install -m 0644 "$H/$language.lproj/InfoPlist.strings" "$app/Contents/Resources/$language.lproj/InfoPlist.strings"
done
sign "$work/keyboard.entitlements" "$id" "$app"
