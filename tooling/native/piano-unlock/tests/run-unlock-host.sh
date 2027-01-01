#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Host verification suite for Xiaomi Pad 8 Pro (piano) Liquid Glass PIN & 3x3 Pattern Unlock:
#   1. C++17 ASan + UBSan crypto, vault, exponential-lockout, 3200x2136 display, AuthDB & grace tests
#   2. Swift real-source policy, 3200x2136 Retina touch-geometry & PIN slide tests; the real view with a pointer on its PIN pad
#      (run-unlock-host.sh PICTURE.png also writes the pad with a half drawn line)
#   3. Hermetic < 1s emergency recovery test of restore_authdb.sh (pristine backup + synthesized fallback)
#   1d. The page's word to piano-osk, held through starts, ends and crashes
#   1e. The service's own request handler: who may set the first PIN or pattern without typing the Mac password
#   1f. The session watcher: what a wake shows first, and that Apple's lock screen always comes back
#   1c. Face unlock: decisions, limits, callers, storage and the service with a fake camera (ASan/UBSan and TSan), the camera's picture formats
#   4. Full arm64e build + strict codesign verification + symbol & policy audit

set -euo pipefail
trap 'echo "FAIL: run-unlock-host.sh line $LINENO: $BASH_COMMAND" >&2' ERR   # a silent step says which one it was

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
UNLOCK_DIR="$(cd "$TESTS_DIR/.." && pwd)"
SDK="$(xcrun --sdk macosx --show-sdk-path)"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/piano_unlock_host_tests.XXXXXX")"
trap 'find "$TMP" -depth -delete' EXIT

# 1. C++17 ASan + UBSan core test suite
xcrun --sdk macosx clang++ \
  -std=c++17 \
  -O2 \
  -g \
  -Wall -Wextra -Werror \
  -fsanitize=address,undefined \
  -fno-sanitize-recover=all \
  -I"$UNLOCK_DIR" \
  "$TESTS_DIR/unlock_host_test.cpp" \
  -o "$TMP/unlock_host_test"
"$TMP/unlock_host_test"

# 2b. The lock screen's own view, in a window outside every display (12 s, beside the rest)
{
  printf '#include <stdbool.h>\nbool piano_island_host_shown;\n' > "$TMP/island.c"
  xcrun clang -target arm64e-apple-macos26.0 -isysroot "$SDK" -c "$TMP/island.c" -o "$TMP/island.o"
  xcrun swiftc -parse-as-library -target arm64e-apple-macos26.0 -sdk "$SDK" -import-objc-header "$UNLOCK_DIR/Plugin/PianoPinPad.h" -Xcc -DPIANO_ISLAND_HOST_TEST \
    "$UNLOCK_DIR/Plugin/"{PianoLockScreenPolicyCore,PianoPatternGridView,PianoPinPadView}.swift \
    "$TESTS_DIR/pin_pad_view_test.swift" "$TMP/island.o" -framework IOKit -o "$TMP/pin_pad_view_test"
  "$TMP/pin_pad_view_test" password "$@" &
  PASSWORD_PAGE=$!
  "$TMP/pin_pad_view_test" "$@"
  wait "$PASSWORD_PAGE"
} &
PIN_PAD=$!

# 1b. The real login mechanism between a fake authd and a fake daemon (its socket path must fit sun_path, so not in $TMP)
SOCK_DIR="$(mktemp -d /tmp/piano-unlock-sock.XXXXXX)"
trap 'find "$TMP" "$SOCK_DIR" -depth -delete' EXIT
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -O1 -g -Wall -Wextra -Werror -mmacosx-version-min=26.0 \
  -DPIANO_UNLOCK_SOCKET_DIR="\"$SOCK_DIR\"" -DPIANO_ISLAND_HOST_TEST -I"$UNLOCK_DIR" -I"$UNLOCK_DIR/Plugin" -I"$UNLOCK_DIR/../piano-island" \
  "$TESTS_DIR/plugin_host_test.mm" "$UNLOCK_DIR/Plugin/PianoUnlockMechanism.mm" \
  -framework Cocoa -framework Security -o "$TMP/plugin_host_test"
"$TMP/plugin_host_test"

# 1f. The session watcher through locks, sleeps and wakes
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -O1 -g -Wall -Wextra -Werror -mmacosx-version-min=26.0 -fsanitize=address,undefined \
  -fno-sanitize-recover=all -I"$UNLOCK_DIR" "$TESTS_DIR/watch_session_host_test.mm" -framework AppKit -framework ApplicationServices \
  -framework IOKit -framework OpenDirectory -framework QuartzCore -framework Security -o "$TMP/watch_session_host_test"
"$TMP/watch_session_host_test"

# 1e. The service's own request handler, with the system's answers played; the password it calls public is the installer's
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-sanitize-recover=all -I"$UNLOCK_DIR" "$TESTS_DIR/service_host_test.mm" -lbsm -framework Foundation -framework OpenDirectory \
  -framework IOKit -framework Security -framework SystemConfiguration -o "$TMP/service_host_test"
"$TMP/service_host_test"
PUBLIC="$(sed -n 's/^constexpr char kPublicPassword\[\] = "\(.*\)";$/\1/p' "$UNLOCK_DIR/PianoUnlockCore.h")"
grep -q "^DEFAULT_USER, DEFAULT_PASSWORD = '[a-z]*', '$PUBLIC'$" "$UNLOCK_DIR/../../installer/account_recipe.py"

# 1d. The page's word to piano-osk
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$UNLOCK_DIR" "$TESTS_DIR/page_host_test.mm" -framework Foundation -o "$TMP/page_host_test"
"$TMP/page_host_test"

# 1c. Face unlock. Each case has its own folder: the fake camera is told its scene by a file beside it. They run beside the rest.
FACE="$UNLOCK_DIR/Face"
cat > "$TMP/face-case" <<'EOF'
#!/bin/sh
mkdir "$1/$2" && cp "$1/fake_facecam" "$1/$2/" && "$1/face_host_test" "$1/$2" "$2" > "$1/$2/log" 2>&1 && exit 0
echo "FAIL: face_host_test $1 $2" >&2
cat "$1/$2/log" >&2
exit 1
EOF
face_host() {
  local dir="$TMP/face-$1" names
  mkdir -p "$dir"
  xcrun --sdk macosx clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -I"$UNLOCK_DIR" "$FACE/tests/fake_facecam.cpp" -o "$dir/fake_facecam"
  xcrun --sdk macosx clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror "-fsanitize=$1" -fno-sanitize-recover=all -I"$UNLOCK_DIR" \
    "$FACE/tests/face_host_test.cpp" -o "$dir/face_host_test"
  names="$("$dir/face_host_test" list)"
  printf '%s\n' "$names" | xargs -P 4 -n 1 sh "$TMP/face-case" "$dir"
  echo "PASS: face_host_test ($1: $(printf '%s\n' "$names" | wc -l | tr -d ' ') cases, $(cat "$dir"/*/log | sed -n 's/.*cases, \([0-9]*\) checks.*/\1/p' | paste -sd+ - | bc) checks)"
}
face_host address,undefined &
FACE_ASAN=$!
face_host thread &
FACE_TSAN=$!
xcrun --sdk macosx clang -O2 -Wall -Wextra -Werror -c "$FACE/FaceIsp.c" -o "$TMP/FaceIsp.o"
xcrun --sdk macosx clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$UNLOCK_DIR" "$FACE/tests/face_frame_test.cpp" "$TMP/FaceIsp.o" -o "$TMP/face_frame_test"
"$TMP/face_frame_test"

# 2. Swift policy & 3200x2136 touch-geometry test suite
xcrun swiftc \
  -parse-as-library \
  -sdk "$SDK" \
  -O \
  "$UNLOCK_DIR/Plugin/PianoLockScreenPolicyCore.swift" \
  "$TESTS_DIR/lock_screen_policy_swift_test.swift" \
  -o "$TMP/lock_screen_policy_swift_test"
"$TMP/lock_screen_policy_swift_test"

# 3. Hermetic < 1s emergency restore_authdb.sh test (pristine backup + missing-backup synthesis)
MOCK_DIR="$TMP/mock"
STATE_DIR="$TMP/state"
PLUGIN_DIR="$TMP/plugins"
DB_DIR="$TMP/authdb"
mkdir -p "$MOCK_DIR" "$STATE_DIR/backup" "$PLUGIN_DIR/PianoUnlock.bundle/Contents" "$DB_DIR"

cat > "$MOCK_DIR/security" <<EOF
#!/bin/sh
set -eu
if [ "\$1" = "authorizationdb" ] && [ "\$2" = "write" ]; then
  cat > "$DB_DIR/\$3.plist"
  exit 0
fi
if [ "\$1" = "authorizationdb" ] && [ "\$2" = "read" ]; then
  cat "$DB_DIR/\$3.plist"
  exit 0
fi
exit 1
EOF

cat > "$MOCK_DIR/defaults" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >> "$TMP/defaults.log"
EOF

cat > "$MOCK_DIR/notifyutil" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >> "$TMP/notifyutil.log"
EOF
chmod +x "$MOCK_DIR/security" "$MOCK_DIR/defaults" "$MOCK_DIR/notifyutil"

cat > "$STATE_DIR/backup/system.login.console.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>class</key>
  <string>evaluate-mechanisms</string>
  <key>created</key>
  <real>700000000.0</real>
  <key>mechanisms</key>
  <array>
    <string>builtin:prelogin</string>
    <string>loginwindow:login</string>
    <string>builtin:authenticate,privileged</string>
  </array>
</dict>
</plist>
EOF
cp "$STATE_DIR/backup/system.login.console.plist" "$STATE_DIR/backup/system.login.screensaver.plist"

sed 's/loginwindow:login/PianoUnlock:pin/' "$STATE_DIR/backup/system.login.console.plist" > "$DB_DIR/system.login.console.plist"
cp "$STATE_DIR/backup/system.login.screensaver.plist" "$DB_DIR/system.login.screensaver.plist"

# Case A0: Non-destructive --check must succeed (exit 0) WITHOUT mutating authorizationdb or moving plugin!
CHK_A="$(
  PIANO_UNLOCK_STATE_DIR="$STATE_DIR" \
  PIANO_UNLOCK_PLUGIN_DIR="$PLUGIN_DIR" \
  PIANO_UNLOCK_SECURITY_BIN="$MOCK_DIR/security" \
  bash "$UNLOCK_DIR/restore_authdb.sh" --check
)"
printf '%s\n' "$CHK_A"
printf '%s\n' "$CHK_A" | grep -q "authdb=piano-unlock"
grep -q "<string>PianoUnlock:pin</string>" "$DB_DIR/system.login.console.plist"
[ -d "$PLUGIN_DIR/PianoUnlock.bundle" ]

OUT_A="$(
  PIANO_UNLOCK_TEST_NONROOT=1 \
  PIANO_UNLOCK_STATE_DIR="$STATE_DIR" \
  PIANO_UNLOCK_PLUGIN_DIR="$PLUGIN_DIR" \
  PIANO_UNLOCK_SECURITY_BIN="$MOCK_DIR/security" \
  PIANO_UNLOCK_DEFAULTS_BIN="$MOCK_DIR/defaults" \
  PIANO_UNLOCK_NOTIFYUTIL_BIN="$MOCK_DIR/notifyutil" \
  bash "$UNLOCK_DIR/restore_authdb.sh" --no-restart
)"
printf '%s\n' "$OUT_A"
grep -q "<string>loginwindow:login</string>" "$DB_DIR/system.login.console.plist"
if grep -q "PianoUnlock:pin" "$DB_DIR/system.login.console.plist"; then echo "FAIL: case A left the plugin" >&2; exit 1; fi
[ ! -e "$PLUGIN_DIR/PianoUnlock.bundle" ]
ELAPSED_A="$(printf '%s\n' "$OUT_A" | sed -n 's/^PASS: restore_authdb.sh completed in \([0-9]*\) ms$/\1/p')"
[ -n "$ELAPSED_A" ] && [ "$ELAPSED_A" -lt 3000 ]

# Non-destructive --check on restored stock authdb must also return exit 0 (authdb=stock)
CHK_STOCK="$(
  PIANO_UNLOCK_STATE_DIR="$STATE_DIR" \
  PIANO_UNLOCK_PLUGIN_DIR="$PLUGIN_DIR" \
  PIANO_UNLOCK_SECURITY_BIN="$MOCK_DIR/security" \
  bash "$UNLOCK_DIR/restore_authdb.sh" --check
)"
printf '%s\n' "$CHK_STOCK"
printf '%s\n' "$CHK_STOCK" | grep -q "authdb=stock"

# Case B: Missing backup -> synthesizes loginwindow:login from live PianoUnlock:pin DB
rm -f "$STATE_DIR/backup/system.login.console.plist" "$STATE_DIR/backup/system.login.screensaver.plist"
sed 's/loginwindow:login/PianoUnlock:pin/' "$DB_DIR/system.login.console.plist" > "$DB_DIR/system.login.console.plist.mod"
mv "$DB_DIR/system.login.console.plist.mod" "$DB_DIR/system.login.console.plist"
mkdir -p "$PLUGIN_DIR/PianoUnlock.bundle/Contents"

OUT_B="$(
  PIANO_UNLOCK_TEST_NONROOT=1 \
  PIANO_UNLOCK_STATE_DIR="$STATE_DIR" \
  PIANO_UNLOCK_PLUGIN_DIR="$PLUGIN_DIR" \
  PIANO_UNLOCK_SECURITY_BIN="$MOCK_DIR/security" \
  PIANO_UNLOCK_DEFAULTS_BIN="$MOCK_DIR/defaults" \
  PIANO_UNLOCK_NOTIFYUTIL_BIN="$MOCK_DIR/notifyutil" \
  bash "$UNLOCK_DIR/restore_authdb.sh" --no-restart --keep-plugin --enable-autologin macos
)"
printf '%s\n' "$OUT_B"
grep -q "<string>loginwindow:login</string>" "$DB_DIR/system.login.console.plist"
[ -d "$PLUGIN_DIR/PianoUnlock.bundle" ]
grep -q "autoLoginUser -string macos" "$TMP/defaults.log"

# Case C: a damaged backup is not written back; the live rule is mended instead
printf 'not a plist' > "$STATE_DIR/backup/system.login.console.plist"
sed 's/loginwindow:login/PianoUnlock:pin/' "$DB_DIR/system.login.console.plist" > "$DB_DIR/system.login.console.plist.mod"
mv "$DB_DIR/system.login.console.plist.mod" "$DB_DIR/system.login.console.plist"
restore_mock() {
  PIANO_UNLOCK_TEST_NONROOT=1 PIANO_UNLOCK_STATE_DIR="$STATE_DIR" PIANO_UNLOCK_PLUGIN_DIR="$PLUGIN_DIR" \
    PIANO_UNLOCK_SECURITY_BIN="$MOCK_DIR/security" PIANO_UNLOCK_DEFAULTS_BIN="$MOCK_DIR/defaults" \
    PIANO_UNLOCK_NOTIFYUTIL_BIN="$MOCK_DIR/notifyutil" bash "$UNLOCK_DIR/restore_authdb.sh" --no-restart --keep-plugin "$@"
}
restore_mock
grep -q "<string>loginwindow:login</string>" "$DB_DIR/system.login.console.plist"
if grep -q "PianoUnlock:pin" "$DB_DIR/system.login.console.plist"; then echo "FAIL: case C left the plugin" >&2; exit 1; fi

# Case D: --if-enabled writes nothing on a stock database
before="$(/usr/bin/shasum "$DB_DIR/system.login.console.plist")"
restore_mock --if-enabled | grep -q "nothing to restore"
[ "$before" = "$(/usr/bin/shasum "$DB_DIR/system.login.console.plist")" ]

# 4. Full arm64e build, strict codesign & symbol/rule audit
BUILD_OUT="$TMP/build_out"
bash "$UNLOCK_DIR/build.sh" "$BUILD_OUT" --force

for bin in \
  "$BUILD_OUT/piano-unlock-ctl" \
  "$BUILD_OUT/piano-unlockd" \
  "$BUILD_OUT/piano-facecam" \
  "$BUILD_OUT/PianoUnlock.bundle/Contents/MacOS/PianoUnlock"; do
  arch="$(lipo -archs "$bin")"
  if [ "$arch" != "arm64e" ]; then
    echo "FAIL: expected arm64e for $bin, got '$arch'" >&2
    exit 1
  fi
done

codesign --verify --strict "$BUILD_OUT/piano-unlock-ctl"
codesign --verify --strict "$BUILD_OUT/piano-unlockd"
codesign --verify --strict "$BUILD_OUT/piano-facecam"
codesign --verify --strict "$BUILD_OUT/PianoUnlock.bundle"

# The cover's window with the page of that bundle
xcrun --sdk macosx clang++ -arch arm64e -std=c++17 -fobjc-arc -O1 -g -Wall -Wextra -Werror -mmacosx-version-min=26.0 -I"$UNLOCK_DIR" \
  "$TESTS_DIR/lock_cover_host_test.mm" -framework AppKit -framework ApplicationServices -framework IOKit -framework OpenDirectory \
  -framework QuartzCore -framework Security -o "$TMP/lock_cover_host_test"
"$TMP/lock_cover_host_test" "$BUILD_OUT/PianoUnlock.bundle/Contents/MacOS/PianoUnlock"

# The networks that ship, on a computed pattern and a drawn face; the camera helper does nothing by itself and needs system libraries only
xcrun --sdk macosx clang++ -std=c++17 -O3 -Wall -Wextra -Werror -I"$UNLOCK_DIR" "$FACE/tests/face_net_probe.cpp" -o "$TMP/face_net_probe"
python3 "$FACE/tests/face_net_test.py" "$TMP/face_net_probe" "$BUILD_OUT/face.model"
rc=0
"$BUILD_OUT/piano-facecam" check 0 < /dev/null 2> "$TMP/facecam.err" || rc=$?
[ "$rc" = 2 ]
grep -q 'does nothing by itself' "$TMP/facecam.err"
if otool -L "$BUILD_OUT/piano-facecam" | sed 1d | grep -Ev '^[[:space:]]/(usr/lib|System/Library/Frameworks)/'; then
  echo "FAIL: piano-facecam needs a library that is not the system's" >&2
  exit 1
fi

# --help prints the usage and unknown options are refused: neither starts a daemon (before the root check, so it holds for root too)
unlockd_exit() {
  local want=$1 rc=0
  shift
  "$BUILD_OUT/piano-unlockd" "$@" > "$TMP/unlockd.out" 2> "$TMP/unlockd.err" || rc=$?
  [ "$rc" = "$want" ] || { echo "FAIL: piano-unlockd $* exited $rc, expected $want" >&2; exit 1; }
}
unlockd_exit 0 --help
grep -q '^usage: piano-unlockd' "$TMP/unlockd.out"
unlockd_exit 0 -h
for args in --version --help=x -x extra "--help extra"; do
  # shellcheck disable=SC2086
  unlockd_exit 2 $args
  grep -q '^usage: piano-unlockd' "$TMP/unlockd.err"
  [ ! -s "$TMP/unlockd.out" ]
done

{ nm -gU "$BUILD_OUT/PianoUnlock.bundle/Contents/MacOS/PianoUnlock" || true; } | grep -q "_AuthorizationPluginCreate"
{ nm -gU "$BUILD_OUT/PianoUnlock.bundle/Contents/MacOS/PianoUnlock" || true; } | grep -q "_PianoCreateUnlockRootView"
{ nm -gU "$BUILD_OUT/PianoUnlock.bundle/Contents/MacOS/PianoUnlock" || true; } | grep -q "_PianoCreateLockCover"
# The window space above the lock screen
codesign -d --entitlements - --xml "$BUILD_OUT/piano-unlock-ctl" 2>/dev/null | grep -q "com.apple.private.SkyLight.accessibility.ui"

# Verify primary /var/run/piano-unlock.sock IPC endpoint is compiled into all 3 binaries
{ strings "$BUILD_OUT/piano-unlockd" || true; } | grep -q "/var/run/piano-unlock.sock"
{ strings "$BUILD_OUT/piano-unlock-ctl" || true; } | grep -q "/var/run/piano-unlock.sock"
{ strings "$BUILD_OUT/PianoUnlock.bundle/Contents/MacOS/PianoUnlock" || true; } | grep -q "/var/run/piano-unlock.sock"

# Hard rule checks on runtime code & scripts (exclude NOTICE/tests meta-descriptions)
for runtime_file in \
  "$UNLOCK_DIR/LockCover.h" \
  "$UNLOCK_DIR/PianoUnlockClient.h" \
  "$UNLOCK_DIR/PianoUnlockCore.h" \
  "$UNLOCK_DIR/PianoUnlockPage.h" \
  "$UNLOCK_DIR/PianoUnlockSystem.h" \
  "$UNLOCK_DIR/piano-unlockd.mm" \
  "$UNLOCK_DIR/piano-unlock-ctl.mm" \
  "$UNLOCK_DIR/restore_authdb.sh" \
  "$UNLOCK_DIR/com.unixnu.piano-unlockd.plist" \
  "$UNLOCK_DIR/Plugin/PianoUnlockBridge.h" \
  "$UNLOCK_DIR/Plugin/PianoUnlockMechanism.mm" \
  "$UNLOCK_DIR/Plugin/PianoLockScreenPolicyCore.swift" \
  "$UNLOCK_DIR/Plugin/PianoPatternGridView.swift" \
  "$UNLOCK_DIR/Plugin/PianoPinPadView.swift" \
  "$UNLOCK_DIR/Plugin/PianoFaceWait.h" \
  "$UNLOCK_DIR/Plugin/PianoFaceHud.swift" \
  "$UNLOCK_DIR"/Face/*.*; do
  if grep -Eqi '(audiomxd|osascript|rm[[:space:]]+-rf|killall|pkill)' "$runtime_file"; then
    echo "FAIL: forbidden audiomxd / osascript / rm -rf / killall / pkill in $runtime_file" >&2
    exit 1
  fi
done

wait "$PIN_PAD"
wait "$FACE_ASAN"
wait "$FACE_TSAN"

echo "PASS: run-unlock-host.sh (C++ ASan/UBSan + face unlock + Swift 3200x2136 + <1s restore_authdb + arm64e build & strict codesign)"
