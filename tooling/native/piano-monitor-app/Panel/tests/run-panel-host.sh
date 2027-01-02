#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# From the composed desktop tree. No signing, live probe or daemon; the views are pressed in windows that are never on a screen.
# run-panel-host.sh [DIR [WALLPAPER]]   DIR: also write pictures of every page and state there
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
panel=$(dirname "$here")
monitor=$(dirname "$panel")
root=$(cd "$monitor/../../.." && pwd)
startup="$root/userland/piano-startup-disk/Sources/StartupDiskCore"
work=$(mktemp -d "$root/.monitor-panel.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
export TMPDIR="$work" CLANG_MODULE_CACHE_PATH="$work/clang" SWIFT_MODULECACHE_PATH="$work/swift"
cd "$panel"
for t in format_test version_test; do
  nice -n 19 xcrun clang -std=c11 -I. "tests/$t.c" -o "$work/$t"
  nice -n 19 "$work/$t"
done
nice -n 19 python3 -B tests/localization_test.py
nice -n 19 python3 -B tests/restart_route.py "$work"
for locale in en zh-Hans; do nice -n 19 plutil -lint "$locale.lproj/Localizable.strings"; done
app="$work/PianoMonitor.app"
nice -n 19 bash compile-panel.sh "$app"
cp "$app/Contents/Resources/"{VERSION,status-profile.json5,xiaohongshu-avatar.png,follow-xiaohongshu.png} "$work/"
objects=("$app.objects/"*.o)
frameworks=(-lc++ -framework AppKit -framework CoreServices -framework QuartzCore -framework ApplicationServices -framework IOKit
            -framework ServiceManagement -framework SystemConfiguration)
nice -n 19 xcrun clang -target arm64e-apple-macos26.0 -fmodules -fobjc-arc -fblocks -I. tests/panel_events.m "${objects[@]}" \
  "${frameworks[@]}" -o "$work/events"
nice -n 19 "$work/events"
nice -n 19 xcrun clang -target arm64e-apple-macos26.0 -fmodules -fobjc-arc -fblocks -Wall -Wextra -I. tests/panel_anchor.m "${objects[@]}" \
  "${frameworks[@]}" -o "$work/panel_anchor"
nice -n 19 "$work/panel_anchor"
# The tablet's watcher of an open panel: here only that it builds and finds none.
nice -n 19 xcrun clang -target arm64-apple-macos26.0 -fobjc-arc -Wall -Wextra tests/panel_still.m -framework AppKit -o "$work/panel_still"
still=0; nice -n 19 "$work/panel_still" 0.2 "no such app" || still=$?
[ "$still" = 2 ]
nice -n 19 xcrun clang -target arm64e-apple-macos26.0 -fmodules -fobjc-arc -fblocks -Wall -Wextra -I. tests/bar_width.m "$app.objects/MenuBarRenderer.o" "$app.objects/Registry.o" \
  "${frameworks[@]}" -o "$work/bar_width"
for language in zh-Hans en; do nice -n 19 "$work/bar_width" -AppleLanguages "($language)"; done
news="$work/News.app/Contents"   # a bundle: the list and the question have their texts from it
mkdir -p "$news/MacOS"
cp -R "$app/Contents/Resources" "$news/"
nice -n 19 xcrun clang -target arm64e-apple-macos26.0 -fmodules -fobjc-arc -fblocks -Wall -Wextra -I. tests/whats_new.m "${objects[@]}" \
  "${frameworks[@]}" -o "$news/MacOS/whats_new"
for language in zh-Hans en; do nice -n 19 "$news/MacOS/whats_new" "$root/docs/release-notes" -AppleLanguages "($language)"; done
nice -n 19 xcrun clang -target arm64e-apple-macos26.0 -fmodules -fobjc-arc -fblocks -Wall -Wextra -I. tests/scroll_control.m "$app.objects/"{Registry,Profile}.o \
  "${frameworks[@]}" -o "$work/scroll"
nice -n 19 "$work/scroll"
# The app without its main file, once for each of the two tests, side by side. A picture made without the window server loses what is below
# glass: the keys of the lock screen are flat in the test of the views.
for f in PianoPatternGridView PianoPinPadView; do sed 's/\.glassEffect(/.flatGlass(/' "$monitor/../piano-unlock/Plugin/$f.swift" > "$work/$f.swift"; done
sed 's/\.glassEffect(/.flatGlass(/' PianoControlCenterStore.swift > "$work/PianoControlCenterStore.swift"
compile() {   # OUT TEST DIRECTORY-OF-THE-KEYS DIRECTORY-OF-THE-STORE [OPTION]
  nice -n 19 xcrun swiftc -j 2 -target arm64e-apple-macos26.0 -enable-bare-slash-regex -import-objc-header PianoPanel.h ${5:-} \
    "$monitor/"{MonitorCore,LoginItems}.swift \
    {PanelBoot,PianoServices,TabletUpdate,PianoReading,PianoControlCenterCore,PianoPanelView,PianoSettingsParts,PianoPen,PianoSettingsPages,PianoSettingsWindow}.swift "$4/PianoControlCenterStore.swift" \
    "$monitor/Onboarding/"{PianoOnboardingCore,PianoOnboardingAnimations,PianoOnboardingViews}.swift "$monitor/FaceUnlock/"{PianoFaceClient,PianoFaceView}.swift \
    "$monitor/Feedback/"{PianoLogSanitizer,PianoDiagCore,PianoLogRecorder,PianoPictureLog,PianoCommunity,PianoFeedbackClient,PianoFeedbackView}.swift "$app.objects/PianoFeedbackEndpoint.swift" \
    "$monitor/TouchLock/"{PianoTouchLockModel,PianoTouchLockView}.swift "$monitor/../piano-unlock/Plugin/PianoLockScreenPolicyCore.swift" "$3/"{PianoPatternGridView,PianoPinPadView}.swift \
    "$monitor/../piano-torch/TorchCommands.swift" "tests/$2" "$startup/"{BootFlagBridge,BootTargetProbe}.swift "${objects[@]}" "${frameworks[@]}" -o "$1"
}
compile "$work/panel_ui" panel_ui_tests.swift "$work" "$work" -parse-as-library & ui=$!
compile "$work/actions" actions.swift "$monitor/../piano-unlock/Plugin" .
wait "$ui"
nice -n 19 "$work/actions"
nice -n 19 "$work/panel_ui"
if [ $# -gt 0 ]; then
  mkdir -p "$1"
  "$work/panel_ui" zh "$@" & zh=$!
  "$work/panel_ui" en "$@"
  for language in zh-Hans en; do "$news/MacOS/whats_new" "$root/docs/release-notes" "$1" -AppleLanguages "($language)"; done
  wait "$zh"
fi
nice -n 19 xcrun swiftc -j 2 -target arm64e-apple-macos26.0 -enable-bare-slash-regex \
  PianoControlCenterCore.swift "$monitor/Onboarding/PianoOnboardingCore.swift" tests/onboarding_cc_tests.swift \
  -framework AppKit -framework CoreFoundation -framework CoreGraphics -framework IOKit \
  -o "$work/onboarding_cc_tests"
nice -n 19 "$work/onboarding_cc_tests"
