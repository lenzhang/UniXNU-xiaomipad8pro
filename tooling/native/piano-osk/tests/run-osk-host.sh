#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The on-screen keyboard's host tests: the rules and the keys (plain C), the daemon against stand-ins, the same with one fault put in
# at a time, and the built programs. Nothing here reads or changes this Mac's settings, input sources or keyboards.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
for test in osk_policy touch_keys; do
  xcrun clang++ -std=c++17 "${flags[@]}" "$test.cpp" -o "$out/$test"
  "$out/$test"
done

daemon() {   # daemon DIRECTORY-OF-SOURCES OUTPUT [FLAG...]
  xcrun clang "${flags[@]}" -fobjc-arc -fblocks -I "$1" -DPROGRAM="\"$1/piano-osk.m\"" "${@:3}" osk_daemon_host.m \
    -framework Carbon -framework AppKit -framework CoreGraphics -framework Foundation -framework IOKit -o "$2"
}
daemon "$(cd .. && pwd)" "$out/daemon"
# The stand-ins are all there is: the harness has none of the calls that would change this Mac.
if nm -u "$out/daemon" | grep -E '_(TIS(Enable|Select|Deselect|Register|Create)|CFPreferences(Set|Copy|Get|App)|UAVirtual)|OBJC_CLASS_\$_NS(Workspace|RunningApplication)$'; then
  echo 'FAIL: the harness reaches the real system' >&2; exit 1
fi
"$out/daemon"

# fault NAME FILE FROM TO: the daemon's test finds it. Four at a time.
find_fault() {
  local dir=$out/fault.$5
  mkdir "$dir"
  cp ../piano-osk.m ../OskPolicy.h "$dir"
  FROM=$3 TO=$4 perl -0pi -e 'BEGIN { ($f, $t) = @ENV{"FROM", "TO"} } $n = s/\Q$f\E/$t/; END { exit !$n }' "$dir/$2" || { echo "FAIL: $1: nothing to change" >&2; exit 1; }
  daemon "$dir" "$dir/faulty" -w
  if "$dir/faulty" > /dev/null 2> "$dir/found"; then echo "FAIL: not found: $1" >&2; exit 1; fi
  echo "  found: $1 ($(tail -1 "$dir/found" | cut -c1-110))"
}
jobs=() count=0
finish() {
  local pid failed=0
  for pid in ${jobs[@]+"${jobs[@]}"}; do wait "$pid" || failed=1; done
  jobs=()
  return "$failed"
}
fault() {
  count=$((count + 1))
  find_fault "$@" "$count" &
  jobs+=($!)
  [ "${#jobs[@]}" -lt 4 ] || finish
}
echo 'faults put in:'
fault 'W-243, clicking by resting turned on with each switch' piano-osk.m 'gUa.setEnabled(on, dwellEnabled(), true, true)' 'gUa.setEnabled(on, true, true, true)'
fault "the sister port's constant, the user's choice turned off" piano-osk.m 'gUa.setEnabled(on, dwellEnabled(), true, true)' 'gUa.setEnabled(on, false, true, true)'
fault 'what the earlier watcher turned on is kept' piano-osk.m 'if (dwellEnabled()) {' 'if (false) {'
fault 'taken back again at every login' piano-osk.m 'if (!ran) return;' 'if (!ran) {}'
fault 'Pinyin added again at every login' piano-osk.m 'CFPreferencesSetAppValue(CFSTR("oskPinyinProvisioned"), kCFBooleanTrue, OWN_DOMAIN);' ''
fault 'nothing looks after the login window' piano-osk.m 'settle(left - 1);' ''
fault 'the looks do not end' piano-osk.m 'settle(left - 1);' 'settle(left);'
fault "another user's touch keyboard taken for this session's" piano-osk.m '&& strcmp(info->serial, user) == 0' '&& user[0]'
fault 'a stylus taken for a keyboard' OskPolicy.h 'primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&' ''
fault "the tablet's own keyboards taken for external ones" OskPolicy.h 'return !builtIn &&' 'return'
fault 'the touch keyboard stays beside a physical one' OskPolicy.h 'return OSK_STOP;' 'return OSK_NO_STEP;'
fault 'started before the old process has ended' OskPolicy.h 'if (*touch == OSK_TOUCH_THERE) *touch = OSK_TOUCH_FAILED;' '*touch = *touch == OSK_TOUCH_STOPPING ? OSK_TOUCH_ABSENT : OSK_TOUCH_FAILED;'
fault 'closed on the lock screen it does not come back' OskPolicy.h 'return wanted == OSK_ON ? !enabled' 'return wanted == OSK_ON ? !enabled && changed'
finish
echo "$count of $count found"

# An idle tablet may sleep: neither program can hold a power assertion.
bash ../build.sh "$out/built" 2> /dev/null
app=$out/built/PianoTouchKeyboard.app
for program in "$out/built/piano-osk" "$app/Contents/MacOS/PianoTouchKeyboard"; do
  if { nm -u "$program"; strings -a "$program"; } | grep -E 'IOPMAssertion|beginActivityWithOptions|performActivityWithOptions|UpdateSystemActivity|caffeinate'; then
    echo "FAIL: ${program##*/} can keep the tablet awake" >&2; exit 1
  fi
done
codesign --verify --strict "$app"
codesign -d --entitlements - --xml "$app" 2> /dev/null | grep -q com.apple.developer.hid.virtual.device
codesign -d --entitlements - --xml "$out/built/piano-osk" 2> /dev/null | grep -q com.apple.private.accessibility.visuals
for language in en zh-Hans; do plutil -lint -s "$app/Contents/Resources/$language.lproj/InfoPlist.strings"; done
# The names the build gives the programs and those the system reads are the same.
for name in "$(plutil -extract CFBundleIdentifier raw "$app/Contents/Info.plist")" "$(plutil -extract CFBundleExecutable raw "$app/Contents/Info.plist")"; do
  strings -a "$out/built/piano-osk" | grep -qx "$name"
done
strings -a "$app/Contents/MacOS/PianoTouchKeyboard" | grep -q '_Connection'
echo 'osk host suite passed'
