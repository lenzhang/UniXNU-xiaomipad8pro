#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The on-screen keyboard's host tests: the rules and the keys (plain C), the daemon against stand-ins, the same with one fault put in
# at a time, the keyboard's layout, look and window, and the built programs. PICTURES=FOLDER keeps the pictures of the look. Nothing here reads or changes this Mac's settings, input sources or keyboards.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
for test in osk_policy touch_keys; do
  xcrun clang++ -std=c++17 "${flags[@]}" "$test.cpp" -o "$out/$test"
  "$out/$test"
done
xcrun clang "${flags[@]}" -fobjc-arc touch_layout.m -framework Carbon -framework Foundation -o "$out/touch_layout"
"$out/touch_layout"
xcrun clang "${flags[@]}" -fobjc-arc -DPIANO_OSK_HOST_TEST -c ../TouchBoard.m -o "$out/TouchBoard.o"
xcrun clang "${flags[@]}" -fobjc-arc -DPIANO_OSK_HOST_TEST -c ../TouchAssist.m -o "$out/TouchAssist.o"
xcrun clang "${flags[@]}" -fobjc-arc -DPIANO_OSK_HOST_TEST -DTOUCH_KEYBOARD_ID='"none"' -DTOUCH_KEYBOARD_PRODUCT='"none"' \
  touch_keyboard.m "$out/TouchBoard.o" "$out/TouchAssist.o" \
  -framework AppKit -framework ApplicationServices -framework Carbon -framework InputMethodKit -framework IOKit -framework QuartzCore -o "$out/touch_keyboard"
if nm -u "$out/touch_keyboard" | grep -E '_IOHIDUserDevice|_SLS|_(TIS(Enable|Select|Register))|_CFPreferences(Set|Copy|Get|App)|_notify_(post|set_state)|OBJC_CLASS_\$_(NSStatusBar|IMKServer|NSUserDefaults)$'; then
  echo 'FAIL: the keyboard test reaches the real system' >&2; exit 1
fi
"$out/touch_keyboard"
xcrun clang "${flags[@]}" -fobjc-arc -DPIANO_OSK_HOST_TEST osk_u2_u3_host.m "$out/TouchAssist.o" \
  -framework AppKit -framework ApplicationServices -framework Carbon -framework IOKit -framework QuartzCore -o "$out/osk_u2_u3_host"
"$out/osk_u2_u3_host"
xcrun swiftc -O -import-objc-header osk_u2_u3_swift_bridge.h osk_u2_u3_swift_test.swift -o "$out/osk_u2_u3_swift_test"
"$out/osk_u2_u3_swift_test"
xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc touch_look.m ../TouchBoard.m -framework AppKit -framework Carbon -framework CoreImage \
  -framework Metal -framework QuartzCore -o "$out/touch_look"
looks=()
for part in 0 1 2 3; do "$out/touch_look" "$part" ${PICTURES:+"$PICTURES"} & looks+=($!); done
for part in "${looks[@]}"; do wait "$part"; done

daemon() {   # daemon DIRECTORY-OF-SOURCES OUTPUT [FLAG...]
  xcrun clang "${flags[@]}" -fobjc-arc -fblocks -I "$1" -DPROGRAM="\"$1/piano-osk.m\"" "${@:3}" osk_daemon_host.m \
    -framework Carbon -framework AppKit -framework CoreGraphics -framework Foundation -framework IOKit -o "$2"
}
daemon "$(cd .. && pwd)" "$out/daemon"
# The stand-ins are all there is: the harness has none of the calls that would change this Mac.
if nm -u "$out/daemon" | grep -E '_(TIS(Enable|Disable|Select|Deselect|Register|Create)|CFPreferences(Set|Copy|Get|App)|UAVirtual|_notify_(post|set_state|register)|IOHID(Device|Element|CheckAccess|RequestAccess)|IOPMAssertion|CGDisplayIsAsleep)|OBJC_CLASS_\$_NS(Workspace|RunningApplication)$'; then
  echo 'FAIL: the harness reaches the real system' >&2; exit 1
fi
"$out/daemon"

# fault NAME FILE FROM TO: the daemon's test finds it. Four at a time.
find_fault() {
  local dir=$out/fault.$5
  mkdir "$dir"
  cp ../*.[hm] "$dir"
  FROM=$3 TO=$4 perl -0pi -e 'BEGIN { ($f, $t) = @ENV{"FROM", "TO"} } $n = s/\Q$f\E/$t/; END { exit !$n }' "$dir/$2" || { echo "FAIL: $1: nothing to change" >&2; exit 1; }
  if [ "$2" = TouchHands.h ] || [ "$2" = TouchKeys.h ]; then xcrun clang++ -std=c++17 -w -O1 -I "$dir" -DHANDS="\"$dir/TouchHands.h\"" touch_keys.cpp -o "$dir/faulty"
  elif [ "$2" = TouchKeyboard.m ]; then xcrun clang "${flags[@]}" -w -fobjc-arc -DPIANO_OSK_HOST_TEST -DTOUCH_KEYBOARD_ID='"none"' -DTOUCH_KEYBOARD_PRODUCT='"none"' -DPROGRAM="\"$dir/TouchKeyboard.m\"" \
    touch_keyboard.m "$out/TouchBoard.o" "$out/TouchAssist.o" -framework AppKit -framework ApplicationServices -framework Carbon -framework InputMethodKit -framework IOKit -framework QuartzCore -o "$dir/faulty"
  elif [[ $2 = Touch*.m || $3 = *'k->'* ]]; then xcrun clang "${flags[@]}" -w -fobjc-arc -DPIANO_OSK_HOST_TEST -DTOUCH_KEYBOARD_ID='"none"' -DTOUCH_KEYBOARD_PRODUCT='"none"' -DPROGRAM="\"$dir/TouchKeyboard.m\"" \
    touch_keyboard.m "$dir/TouchBoard.m" "$dir/TouchAssist.m" -framework AppKit -framework ApplicationServices -framework Carbon -framework InputMethodKit -framework IOKit -framework QuartzCore -o "$dir/faulty"
  else daemon "$dir" "$dir/faulty" -w; fi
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
  # The AppKit tests drive real hold timers. Concurrent windows can miss a hold before reaching the fault.
  if [[ $2 = Touch*.m || $3 = *'k->'* ]]; then
    finish
    find_fault "$@" "$count"
    return
  fi
  find_fault "$@" "$count" &
  jobs+=($!)
  [ "${#jobs[@]}" -lt 4 ] || finish
}
echo 'faults put in:'
fault 'W-243, clicking by resting turned on with each switch' piano-osk.m 'gUa.setEnabled(on, dwellEnabled(), true, true)' 'gUa.setEnabled(on, true, true, true)'
fault "the sister port's constant, the user's choice turned off" piano-osk.m 'gUa.setEnabled(on, dwellEnabled(), true, true)' 'gUa.setEnabled(on, false, true, true)'
fault "clicking by resting turned off because of the earlier watcher's marks" piano-osk.m 'if (any) CFPref' 'if (any) gUa.setEnabled(gUa.isEnabled(), false, true, true); if (any) CFPref'
fault "the earlier watcher's marks stay" piano-osk.m 'CFPreferencesSetAppValue(old[i], NULL, OWN_DOMAIN);' ''
fault 'the marks written again at every login' piano-osk.m 'if (!value) continue;' 'if (!value) value = CFRetain(kCFBooleanTrue);'
pinyin='for (id s in CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyInputSourceID: @"com.apple.inputmethod.SCIM"}, true)))'
fault 'Pinyin added to every account' piano-osk.m 'if (!gUa.ready || !gActive) return;' "if (!gUa.ready || !gActive) return; $pinyin TISEnableInputSource((__bridge TISInputSourceRef)s);"
fault 'Pinyin taken from an account that has it' piano-osk.m 'if (!gUa.ready || !gActive) return;' "if (!gUa.ready || !gActive) return; $pinyin TISDisableInputSource((__bridge TISInputSourceRef)s);"
fault 'nothing looks after the login window' piano-osk.m 'settle(left - 1);' ''
fault 'the looks do not end' piano-osk.m 'settle(left - 1);' 'settle(left);'
fault "another user's touch keyboard taken for this session's" piano-osk.m '&& strcmp(info->serial, user) == 0' '&& user[0]'
fault 'a stylus taken for a keyboard' OskPolicy.h 'primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&' ''
fault "the tablet's own keyboards taken for external ones" OskPolicy.h 'return !builtIn &&' 'return'
fault "PianoDwc3's USB debug keyboard without Built-In taken for an external one" OskPolicy.h '!osk_is_internal_keyboard_device(product, vendorId, productId)' 'true'
fault 'physical keyboard does not put touch keyboard in manual mode' OskPolicy.h 'if (now.keyboard || now.coverUnknown)' 'if (now.coverUnknown)'
fault 'the login keyboard opens before the cover reports' OskPolicy.h 'if (now.keyboard || now.coverUnknown)' 'if (now.keyboard)'
fault 'the touch keyboard stays up beside a physical one while locked' OskPolicy.h 'now.loginOrLocked ? OSK_ALWAYS : OSK_AUTO' 'OSK_ALWAYS'
fault 'system keyboard opens before PianoTouchKeyboard has 5 s to show' OskPolicy.h '(works || now.waiting)' 'works'
fault 'locked screen without a visible touch keyboard gets no fallback' OskPolicy.h 'now.touchSeen || !now.loginOrLocked' 'true'
fault 'screenshot keys at login do not switch to the system keyboard' OskPolicy.h 'if (now.systemAsked && now.loginOrLocked)' 'if (false)'
fault 'a mouse click raises the desktop touch keyboard' OskPolicy.h 'k->up || !k->pointer' 'true'
fault 'closed on the lock screen it does not come back' OskPolicy.h 'else if (wanted == OSK_ON || wanted' 'else if (wanted'
fault 'the black system keyboard pre-spawns behind a dark panel' OskPolicy.h 'now.displayOff ||' ''
fault 'the black system keyboard spawns during the display-dim grace period' OskPolicy.h '&& !now.lockNeedsInput' '&& false'
fault 'a space that comes after the next letter' TouchHands.h 'touch_flush(h, &q);
    h->kind = holds' 'h->kind = holds'
fault 'the space before the trackpad stays in the text' TouchHands.h 'if (!touch_space_waits(h)) touch_add(&q, touch_down(&h->state, key));' 'touch_add(&q, touch_down(&h->state, key));'
fault 'the letter stays beside its accented form' TouchHands.h '{{kTouchDelete, 0}}' '{{kTouchSpace, 0}}'
fault 'the shift of the letter falls on the dead key' TouchKeys.h 's->now.modifiers = strokes[i].modifiers, out' 's->now.modifiers |= strokes[i].modifiers, out'
fault 'a modifier tapped twice sends no second press' TouchKeys.h 'touch_set(s, &s->now.modifiers, modifier, false, &out);' ''
fault 'a key smaller than a finger' TouchKeys.h '4, 4, "arrow.right"}, {kTouchHide, kTouchNoCode, 4, 5,' '4, 6, "arrow.right"}, {kTouchHide, kTouchNoCode, 4, 3,'
fault 'a refused switch taken for done' piano-osk.m 'return applied;' 'return true;'
fault 'the tries do not end' piano-osk.m 'if (gTries) --gTries;' ''
fault 'the tries go on after the switch took' piano-osk.m 'gUnconfirmed = !fitSystemKeyboard("again");' 'fitSystemKeyboard("again");'
fault 'the tries for the only keyboard end' piano-osk.m '(!gTries && gSystem.wanted != OSK_ON)' '!gTries'
fault 'the later tries as often as the first' piano-osk.m 'gTries ? kTryAfter : kLaterTryAfter' 'kTryAfter'
fault 'a failed synchronization taken for an answer' piano-osk.m 'return known;' 'return true;'
fault 'a session behind another one goes on' piano-osk.m '|| !gActive' ''
fault 'its tries go on too' piano-osk.m 'else gUnconfirmed = false;' ''
fault 'the lock not looked at on waking' piano-osk.m 'gLocked |= locked;' 'gLocked = locked;'
fault 'a lock forgotten on waking' piano-osk.m 'gLocked |= locked;' ''
fault 'a held finger wakes the lock screen again' OskPolicy.h '|| wasDown ||' '||'
fault 'a key release array usage 0 wakes a dark screen' OskPolicy.h 'usage >= OSK_HID_USAGE_KEY_A' 'usage >= 0'
fault 'the power key wakes an already lit lock screen' OskPolicy.h 'osk_wake_try(wake, displayOff, nowNs)' 'osk_wake_try(wake, wakeGeneral, nowNs)'
fault 'wake HID devices stay open on the lit unlocked desktop' piano-osk.m 'return gRunning && gActive && (gDisplayOff || gLocked || atLoginWindow());' 'return gRunning && gActive;'
fault 'a touch leaves a power assertion behind' piano-osk.m 'IOPMAssertionRelease(assertion);' '(void)assertion;'
fault 'the cover not looked at on waking' piano-osk.m 'refreshCoverAttached();
    drainHid' 'drainHid'
fault 'touches taken while asleep or in another session' TouchKeyboard.m 'for (TouchBoard *board in boards) board.deaf = YES;' ''
fault 'the keyboard slides away over another session' TouchKeyboard.m 'for (TouchBoard *board in boards) board.deaf = YES;
    [self takeAway];' 'for (TouchBoard *board in boards) board.deaf = YES; [self letGo]; [self settleAfter:0];'
fault 'up on waking onto a locked screen in manual mode' TouchKeyboard.m 'if (screenIsLocked() && rise.mode != OSK_ALWAYS) rise.up = false;' ''
fault 'holding the hide key does not split the keyboard' TouchKeyboard.m 'split = !split;' ''
fault 'the keys drawn again each time the keyboard comes up' TouchKeyboard.m 'if (NSEqualRects(panel.frame, rounded)) return;' ''
fault 'the keys drawn again because AppKit rounds the frame' TouchKeyboard.m 'NSEqualRects(panel.frame, rounded)' 'NSEqualRects(panel.frame, at)'
fault 'a one-point move down lost to rounding' TouchKeyboard.m 'floor(at.origin.y)' 'ceil(at.origin.y)'
fault 'the hidden half laid out with the whole keyboard' TouchKeyboard.m 'if (halves) {
                at.' 'if (true) {
                at.'
fault 'mouse click not recorded as pointer before focus entry' TouchKeyboard.m 'else if (!self->looks) osk_pressed(&self->rise, true);' ''
fault 'screenshot keys type shortcut while screen is locked' TouchKeyboard.m 'if (focus.away || screenIsLocked()) return;' ''
fault 'the login window has the selection bar and the pill' TouchKeyboard.m 'getuid() >= kTouchFirstUserId' 'true'
fault 'the selection bar over a lock screen it was started behind' TouchKeyboard.m 'if (screenIsLocked()) [touchAssist setSessionAway:YES];' ''
finish
echo "$count of $count found"

# At rest nothing of the keyboard runs: no timer that repeats, no display link, no layer that draws itself.
# Only the daemon may declare one-shot touch activity. The harness checks its release.
bash ../build.sh "$out/built" 2> /dev/null
app=$out/built/PianoTouchKeyboard.app
for program in "$out/built/piano-osk" "$app/Contents/MacOS/PianoTouchKeyboard"; do
  if { nm -u "$program"; strings -a "$program"; } |
    awk -v name="${program##*/}" 'name != "piano-osk" || !/^_IOPMAssertion(DeclareUserActivity|Release)$/' |
    grep -E 'IOPMAssertion|beginActivityWithOptions|performActivityWithOptions|UpdateSystemActivity|caffeinate'; then
    echo "FAIL: ${program##*/} can keep the tablet awake" >&2; exit 1
  fi
done
if { nm -u "$app/Contents/MacOS/PianoTouchKeyboard"; strings -a "$app/Contents/MacOS/PianoTouchKeyboard"; } |
  grep -E 'NSTimer|scheduledTimer|CVDisplayLink|CADisplayLink|displayLinkWith|dispatch_source_set_timer|NSSound|AudioServices|sharingType'; then
  echo 'FAIL: PianoTouchKeyboard has a timer, a sound or a window that hides from recordings' >&2; exit 1
fi
codesign --verify --strict "$app"
[ "$(lipo -archs "$out/built/piano-osk")" = "arm64e" ]
[ "$(lipo -archs "$app/Contents/MacOS/PianoTouchKeyboard")" = "arm64e" ]
codesign -d --entitlements - --xml "$app" 2> /dev/null | grep -q com.apple.developer.hid.virtual.device
codesign -d --entitlements - --xml "$app" 2> /dev/null | grep -q com.apple.private.SkyLight.accessibility.ui
codesign -d --entitlements - --xml "$app" 2> /dev/null | grep -q kTCCServiceAccessibility
codesign -d --entitlements - --xml "$app" 2> /dev/null | grep -q kTCCServiceListenEvent
codesign -d --entitlements - --xml "$out/built/piano-osk" 2> /dev/null | grep -q com.apple.private.accessibility.visuals
codesign -d --entitlements - --xml "$out/built/piano-osk" 2> /dev/null | grep -q kTCCServiceListenEvent
for language in en zh-Hans; do plutil -lint -s "$app/Contents/Resources/$language.lproj/InfoPlist.strings"; done
# The names the build gives the programs and those the system reads are the same.
strings -a "$out/built/piano-osk" | grep -qx "$(plutil -extract CFBundleExecutable raw "$app/Contents/Info.plist")"
strings -a "$app/Contents/MacOS/PianoTouchKeyboard" | grep -qx "$(plutil -extract CFBundleIdentifier raw "$app/Contents/Info.plist")"
strings -a "$app/Contents/MacOS/PianoTouchKeyboard" | grep -q '_Connection'
echo 'osk host suite passed'
