#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: userland/menubar/build.py. Compile and populate the bundle before Piano's existing seal.
set -euo pipefail
app=${1:?PianoMonitor.app path}
panel=$(cd "$(dirname "$0")" && pwd)
monitor=$(dirname "$panel")
root=$(cd "$monitor/../../.." && pwd)
startup="$root/userland/piano-startup-disk/Sources/StartupDiskCore"
objects="$app.objects"
resources="$app/Contents/Resources"
mkdir -p "$objects" "$app/Contents/MacOS" "$resources/en.lproj" "$resources/zh-Hans.lproj"
files=()
# The feedback inbox's address, a constant of the app (tooling/feedback/README.md). Empty: the app saves bundles and sends none.
endpoint=$(tr -d '[:space:]' < "$root/tooling/feedback/endpoint")
[[ -z "$endpoint" || "$endpoint" =~ ^https://[A-Za-z0-9.-]+$ ]] || { echo "tooling/feedback/endpoint: not an https address" >&2; exit 1; }
printf 'let kPianoFeedbackEndpoint = "%s"\n' "$endpoint" > "$objects/PianoFeedbackEndpoint.swift"
for name in Registry Prefs Profile SystemMetrics Controls BootSwitch UpdateChecker MenuBarRenderer main; do
  files+=("$objects/$name.o")
  xcrun clang -target arm64e-apple-macos26.0 -O2 -fobjc-arc -fblocks -fmodules -Wall -Wextra \
    -c "$panel/$name.m" -o "$objects/$name.o"
done
files+=("$objects/PianoTouchLockClient.o")
xcrun clang++ -target arm64e-apple-macos26.0 -O2 -std=c++17 -fobjc-arc -Wall -Wextra \
  -c "$monitor/TouchLock/PianoTouchLockClient.mm" -o "$objects/PianoTouchLockClient.o"
xcrun swiftc -j 2 -O -target arm64e-apple-macos26.0 -enable-bare-slash-regex \
  -import-objc-header "$panel/PianoPanel.h" "$monitor/"{PianoMonitorApp,MonitorCore,LoginItems}.swift \
  "$panel/"{PanelBoot,PianoServices,TabletUpdate,PianoReading,PianoControlCenterCore,PianoControlCenterStore,PianoPanelView,PianoSettingsParts,PianoPen,PianoSettingsPages,PianoSettingsWindow}.swift \
  "$monitor/Onboarding/"{PianoOnboardingCore,PianoOnboardingAnimations,PianoOnboardingViews}.swift "$monitor/FaceUnlock/"{PianoFaceClient,PianoFaceView}.swift \
  "$monitor/Feedback/"{PianoLogSanitizer,PianoDiagCore,PianoLogRecorder,PianoPictureLog,PianoCommunity,PianoFeedbackClient,PianoFeedbackView}.swift "$objects/PianoFeedbackEndpoint.swift" \
  "$monitor/TouchLock/"{PianoTouchLockModel,PianoTouchLockView}.swift "$monitor/../piano-unlock/Plugin/"{PianoLockScreenPolicyCore,PianoPatternGridView,PianoPinPadView}.swift \
  "$monitor/../piano-torch/"TorchCommands.swift "$startup/"{BootFlagBridge,BootTargetProbe}.swift "${files[@]}" \
  -lc++ -framework AppKit -framework CoreFoundation -framework CoreGraphics -framework CoreServices -framework QuartzCore \
  -framework ApplicationServices -framework IOKit -framework ServiceManagement -framework SystemConfiguration \
  -o "$app/Contents/MacOS/PianoMonitor"
cp "$panel/AppIcon.icns" "$panel/status-profile.json5" "$panel/xiaohongshu-avatar.png" "$panel/follow-xiaohongshu.png" "$resources/"
ver=$(tr -d '\r\n' < "$root/VERSION")
commit=$(git -C "$root" rev-parse --short=10 HEAD 2>/dev/null || true)
if [ -n "$commit" ]; then
  printf '%s\ncommit=%s\n' "$ver" "$commit" > "$resources/VERSION"
else
  printf '%s\n' "$ver" > "$resources/VERSION"
fi
for locale in en zh-Hans; do
  cp "$panel/$locale.lproj/Localizable.strings" "$resources/$locale.lproj/"
done
cat "$panel/NOTICE.full-panelui-1227.md" "$monitor/../piano-unlock/NOTICE" "$panel/LICENSE" > "$resources/NOTICE"
