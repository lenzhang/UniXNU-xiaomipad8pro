#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The on-screen keyboard's host tests: the rules and the keys (plain C), the daemon against stand-ins, the same with one fault put in
# at a time, the keyboard's layout, look and window, and the built programs. PICTURES=FOLDER keeps the pictures of the look. Nothing here reads or changes this Mac's settings, input sources or keyboards.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I../../piano-island -I../../piano-pen -DPIANO_ISLAND_HOST_TEST)
for test in osk_policy touch_keys; do
  xcrun clang++ -std=c++17 "${flags[@]}" "$test.cpp" -o "$out/$test"
  "$out/$test"
done
xcrun clang "${flags[@]}" -fobjc-arc touch_layout.m -framework Carbon -framework Foundation -o "$out/touch_layout"
"$out/touch_layout"
xcrun clang "${flags[@]}" -fobjc-arc -I.. pen_buttons.m -framework Foundation -framework IOKit -o "$out/pen_buttons"
"$out/pen_buttons"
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
# Two fingers sideways against AppKit's own swipe tracker. Without the trackpad's gestures beside the scroll the page must not turn.
xcrun clang "${flags[@]}" -fobjc-arc -DPIANO_OSK_HOST_TEST touch_swipe.m "$out/TouchAssist.o" \
  -framework AppKit -framework ApplicationServices -framework Carbon -framework IOKit -framework QuartzCore -o "$out/touch_swipe"
"$out/touch_swipe"
if defaults read -g AppleEnableSwipeNavigateWithScrolls 2>/dev/null | grep -qx 0; then :
elif "$out/touch_swipe" plain 2>/dev/null; then echo 'FAIL: the page turns without the gestures' >&2; exit 1; fi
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
fault 'the switch-off takes the choice of clicking by resting along' piano-osk.m 'CFPreferencesGetAppBooleanValue(CFSTR("dwellEnabled"), domain, NULL)' 'true'
fault 'and leaves it off' piano-osk.m 'CFPreferencesGetAppBooleanValue(CFSTR("dwellEnabled"), domain, NULL)' 'false'
fault "the system keyboard turned off again at every start" piano-osk.m 'if (CFPreferencesGetAppBooleanValue(SYSTEM_KEYBOARD_MARK, OWN_DOMAIN, NULL)) return;' ''
fault 'a refused switch-off marked as done' piano-osk.m 'if (!off) return;' ''
fault 'an answer that is not the server'"'"'s taken for one' piano-osk.m 'known && !enabled()' '!enabled()'
fault "Switch Control's keyboard turned off" piano-osk.m 'if (gSwitchControlEnabled && gSwitchControlEnabled()) return;' ''
fault 'a keyboard on the PIN page' OskPolicy.h '&& !now.pad' ''
fault 'no keyboard for the system password' piano-osk.m 'unlockPage() == OSK_PAGE_PAD' 'unlockPage() != OSK_PAGE_NONE'
fault "the page's word not looked at when it changes" piano-osk.m '(void)token;
        reconcile("unlock-page");' '(void)token;'
fault "the earlier watcher's marks stay" piano-osk.m 'CFPreferencesSetAppValue(old[i], NULL, OWN_DOMAIN);' ''
fault 'the marks written again at every login' piano-osk.m 'if (!value) continue;' 'if (!value) value = CFRetain(kCFBooleanTrue);'
pinyin='for (id s in CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyInputSourceID: @"com.apple.inputmethod.SCIM"}, true)))'
fault 'Pinyin added to every account' piano-osk.m 'if (!gRunning || !gActive) return;' "if (!gRunning || !gActive) return; $pinyin TISEnableInputSource((__bridge TISInputSourceRef)s);"
fault 'Pinyin taken from an account that has it' piano-osk.m 'if (!gRunning || !gActive) return;' "if (!gRunning || !gActive) return; $pinyin TISDisableInputSource((__bridge TISInputSourceRef)s);"
fault 'a stylus taken for a keyboard' OskPolicy.h 'primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&' ''
fault "the tablet's own keyboards taken for external ones" OskPolicy.h 'return !builtIn &&' 'return'
fault "PianoDwc3's USB debug keyboard without Built-In taken for an external one" OskPolicy.h '!osk_is_internal_keyboard_device(product, vendorId, productId)' 'true'
fault 'physical keyboard does not put touch keyboard in manual mode' OskPolicy.h 'if (!now.keyboard) return mode;' 'return mode;'
fault 'a keyboard in the next room keeps a locked tablet without one' OskPolicy.h 'mode == OSK_ALWAYS && !now.cover ? OSK_FINGER : OSK_HARDWARE' 'OSK_HARDWARE'
fault "a keyboard over the lock screen beside the cover's" OskPolicy.h ' && !now.cover' ''
fault 'a mouse that describes a keyboard taken for one' piano-osk.m 'if (!keyboard->letters || keyboard->typed) return false;' 'return false;'
fault "a receiver's mouse, an interface of its own, not seen" piano-osk.m 'gExternals[i].points && sameModel(&gExternals[i], keyboard)' 'gExternals[i].points && &gExternals[i] == keyboard'
fault "another maker's mouse takes a keyboard away" piano-osk.m 'gExternals[i].points && sameModel(&gExternals[i], keyboard)' 'gExternals[i].points'
fault 'the collections beside the first one not read' piano-osk.m 'info->points |= osk_points(page.unsignedIntValue, usage.unsignedIntValue);' ''
fault 'nobody listens for the first letter on the desktop' piano-osk.m 'external && isUnheard(external)' 'false'
fault 'a keyboard that has typed is listened to on the desktop' piano-osk.m 'external && isUnheard(external)' 'external && external->letters'
fault 'the first letter not kept for the next connection' piano-osk.m 'CFPreferencesSetAppValue((__bridge CFStringRef)typedKey(from), kCFBooleanTrue, OWN_DOMAIN);' ''
fault 'and kept for every device without a maker' piano-osk.m 'if (from->vendorId)' 'if (true)'
fault "the device closed in its own callback" piano-osk.m 'dispatch_async(dispatch_get_main_queue(), ^{ syncWakeDevices(); });' 'syncWakeDevices();'
fault "a mouse's copy button taken for typing" OskPolicy.h 'if (value) t->letter = false;' ''
fault "a mouse's digit taken for typing" OskPolicy.h 'usage > OSK_HID_USAGE_KEY_Z' 'usage > 0x28'
fault 'the login keyboard opens before the cover reports' OskPolicy.h 'now.switchControl || now.coverUnknown' 'now.switchControl'
fault 'a mouse click raises the desktop touch keyboard' OskPolicy.h 'k->up || !k->pointer' 'true'
fault "Switch Control's keyboard with ours" OskPolicy.h 'now.switchControl || now.coverUnknown' 'now.coverUnknown'
fault 'the lock screen taken for the desktop' OskPolicy.h 'if (!now.loginOrLocked) mode = now.byHand ? OSK_MANUAL : OSK_AUTO;' 'mode = now.byHand ? OSK_MANUAL : OSK_AUTO;'
fault 'the keyboard comes by itself though the user chose the icon' OskPolicy.h 'now.byHand ? OSK_MANUAL : OSK_AUTO' 'OSK_AUTO'
fault 'no keyboard for the password of the lock screen where the user chose the icon' OskPolicy.h 'if (now.switchControl || now.coverUnknown' 'if (now.byHand || now.switchControl || now.coverUnknown'
fault "the user's choice counts from the next login only" piano-osk.m 'readByHand();
            reconcile("by-hand");' 'reconcile("by-hand");'
fault "the user's choice forgotten at a restart" piano-osk.m 'readByHand();
        return;' 'return;'
fault 'a keyboard behind a dark panel' OskPolicy.h ' || now.displayOff' ''
fault 'a keyboard in the display-dim grace period' OskPolicy.h 'now.lockNeedsInput && ' ''
fault 'a session behind another one goes on' piano-osk.m '!gRunning || !gActive' '!gRunning'
fault 'a space that comes after the next letter' TouchHands.h 'touch_flush(h, &q);
    h->kind = holds' 'h->kind = holds'
fault 'the space before the trackpad stays in the text' TouchHands.h 'if (!touch_space_waits(h)) touch_add(&q, touch_down(&h->state, key));' 'touch_add(&q, touch_down(&h->state, key));'
fault 'the letter stays beside its accented form' TouchHands.h '{{kTouchDelete, 0}}' '{{kTouchSpace, 0}}'
fault 'a finger that rolls while it lifts types the second character' TouchHands.h 'rowHeight * 0.6f;
    return way > 30.0f ? way : 30.0f;' 'rowHeight * 0.2f;
    return way < 10.0f ? 10.0f : way > 18.0f ? 18.0f : way;'
fault "the floating keyboard takes a tap's roll for a pull" TouchHands.h 'return way > 30.0f ? way : 30.0f;' 'return way;'
fault 'a second finger on the same key makes a pull of the first' TouchBoard.m '![(NSObject *)finger isEqual:latest]' 'false'
fault 'a hand that rests on the keys stops the cursor' TouchBoard.m 'if (shown.kind != TOUCH_CURSOR) {' 'if (true) {'
# AppKit keeps the next finger from the other half since macOS 27 only: before it (GitHub's machines) there is nothing to find.
if [ "$(sw_vers -productVersion | cut -d. -f1)" -ge 27 ]; then
  fault 'a thumb on one half keeps the other half from the next finger' TouchBoard.m 'self.exclusiveGestureBehavior = NSViewExclusiveGestureBehaviorNotExclusive;' ';'
else echo '  skipped: a thumb on one half keeps the other half from the next finger (not before macOS 27)'; fi
fault 'a pinch with a finger on each half is none' TouchBoard.m 'if (_part == kTouchRightHalf && self.other)' 'if (false)'
fault 'a finger on the right half types on the left one' TouchBoard.m 'if (half != self) return [half press:finger point:[self point:p on:half] at:time];' ''
fault 'a finger whose window went away stays in the count' TouchBoard.m 'if (contactPoints[finger]) contactPoints' 'contactPoints'
fault 'the thumb on one space bar moves the cursor of the other' TouchBoard.m 'if (half) half->latest = nil;' ''
fault 'a key stays down after a pinch on the lock screen' TouchBoard.m '[deferredDownPoints removeObjectForKey:finger];
        [self lift:finger at:time];' '[deferredDownPoints removeObjectForKey:finger];'
fault 'the shift of the letter falls on the dead key' TouchKeys.h 's->now.modifiers = strokes[i].modifiers, out' 's->now.modifiers |= strokes[i].modifiers, out'
fault 'a modifier tapped twice sends no second press' TouchKeys.h 'touch_set(s, &s->now.modifiers, modifier, false, &out);' ''
fault 'a key smaller than a finger' TouchKeys.h '4, 4, "arrow.right"}, {kTouchHide, kTouchNoCode, 4, 5,' '4, 6, "arrow.right"}, {kTouchHide, kTouchNoCode, 4, 3,'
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
fault 'up on waking onto a locked screen in manual mode' TouchKeyboard.m 'if (screenIsLocked() && !osk_locked_mode(rise.mode)) rise.up = false;' ''
fault 'up where the text was when the focus came' TouchKeyboard.m 'if (raise && !shown && !osk_locked_mode(rise.mode)) [self readCaret];' ''
fault "the floating keyboard's place forgotten at a restart" TouchKeyboard.m 'hasFloatingFrame = !NSIsEmptyRect(floatingFrame);' ''
fault 'holding the hide key does not split the keyboard' TouchKeyboard.m 'split = !split;' ''
fault 'the keys drawn again each time the keyboard comes up' TouchKeyboard.m 'if (NSEqualRects(panel.frame, rounded)) return;' ''
fault 'the keys drawn again because AppKit rounds the frame' TouchKeyboard.m 'NSEqualRects(panel.frame, rounded)' 'NSEqualRects(panel.frame, at)'
fault 'a one-point move down lost to rounding' TouchKeyboard.m 'floor(at.origin.y)' 'ceil(at.origin.y)'
fault 'the hidden half laid out with the whole keyboard' TouchKeyboard.m 'if (halves) {
                at.' 'if (true) {
                at.'
fault 'the keyboard over the text that the finger found before the icon' TouchKeyboard.m ' || (byHand && rise.mode == OSK_MANUAL)' ''
fault 'the program in front disturbed by every touch where no keyboard is wanted' TouchKeyboard.m '(byHand && rise.mode == OSK_MANUAL)' 'rise.mode == OSK_MANUAL'
fault 'a small icon where it is the only way to the keyboard' TouchKeyboard.m 'byHand ? kByHandIcon : NSSquareStatusItemLength' 'NSSquareStatusItemLength'
fault 'mouse click not recorded as pointer before focus entry' TouchKeyboard.m 'else if (event.type == NSEventTypeLeftMouseDown && !self->looks) osk_pressed(&self->rise, true);' ''
fault 'a finger beside an empty field raises the keyboard' TouchKeyboard.m 'blank = !focusedFieldMissed(front, at)' 'blank = true'
fault 'a field too narrow for a finger taken for the one that is meant' TouchKeyboard.m 'frame.size.width, frame.size.height);' 'MAX(frame.size.width, TOUCH_LEAST_FIELD), frame.size.height);'
fault 'a field off the screen taken for one' TouchKeyboard.m 'return onScreen && ' 'return '
fault 'a stroke of the pen taken for a finger' TouchKeyboard.m '[self penTouched:event]' '[self touchedElsewhere]'
fault 'a stroke that brings the focus raises the keyboard' TouchKeyboard.m 'osk_pen_down(&pen, event.timestamp);
        osk_pressed(&rise, true);' 'osk_pen_down(&pen, event.timestamp);'
fault 'a tap of the pen that brings the focus raises nothing' TouchKeyboard.m 'osk_tapped(&rise);' 'osk_pressed(&rise, false);'
fault 'the caret that a drawing moved taken for a tap in the text' TouchKeyboard.m 'selectedKnown = NO;
        return;' 'return;'
fault 'a look from before the writing goes on in it' TouchKeyboard.m 'if (contact && contact != self->contacts) return;' ''
fault 'a tap of the pen does not know where the caret was' TouchKeyboard.m 'if (near && !focus.away && rise.mode == OSK_AUTO && !rise.up) [self readSelection];' ''
fault "the pen's button shows the keyboard over a locked screen" TouchKeyboard.m 'kPenActionKeyboard && !focus.away && !screenIsLocked()' 'kPenActionKeyboard'
fault 'screenshot keys type shortcut while screen is locked' TouchKeyboard.m 'if (focus.away || screenIsLocked()) return;' ''
fault 'the login window has the selection bar and the pill' TouchKeyboard.m 'getuid() >= kTouchFirstUserId' 'true'
fault 'the selection bar over a lock screen it was started behind' TouchKeyboard.m 'if (screenIsLocked()) [touchAssist setSessionAway:YES];' ''
fault 'the keyboard over the clock of our password page' TouchKeyboard.m ' && page != OSK_PAGE_PASSWORD' ''
fault "the keyboard stays at the bottom over Apple's login window" TouchKeyboard.m '(void)token;
        [self letGo];
        [self settleAfter:0];' '(void)token;'
fault 'a window without a field taken for an empty field' TouchKeyboard.m 'client.selectedRange.location < INT_MAX,' 'true,'
fault 'an empty field that tells no selection taken for none' TouchKeyboard.m 'NSHeight(line) > 0' 'false'
fault 'an empty field that tells no caret taken for none' TouchKeyboard.m 'client.selectedRange.location < INT_MAX,' 'false,'
fault 'a field that the finger finds in a UIKit program not seen' TouchKeyboard.m 'if (text != self->focus.takesText) {' 'if (false) {'
fault 'a window forgotten that entered before the field left' TouchKeyboard.m 'focus.client ? behindController : nil' 'nil'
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
