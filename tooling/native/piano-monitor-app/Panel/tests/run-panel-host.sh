#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# From the composed desktop tree. No signing, NSApplication, live probe, daemon or GUI.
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
for t in format_test version_test geometry; do
  nice -n 19 xcrun clang -std=c11 -I. "tests/$t.c" -o "$work/$t"
  nice -n 19 "$work/$t"
done
nice -n 19 python3 -B tests/localization_test.py
nice -n 19 python3 -B tests/restart_route.py "$work"
for locale in en zh-Hans; do nice -n 19 plutil -lint "$locale.lproj/Localizable.strings"; done
app="$work/PianoMonitor.app"
nice -n 19 bash compile-panel.sh "$app"
cp "$app/Contents/Resources/"{VERSION,status-profile.json5} "$work/"
objects=("$app.objects/"*.o)
frameworks=(-framework AppKit -framework CoreServices -framework QuartzCore -framework ApplicationServices -framework IOKit
            -framework ServiceManagement -framework SystemConfiguration)
nice -n 19 xcrun clang -fmodules -fobjc-arc -fblocks -I. tests/panel_events.m "${objects[@]}" \
  "${frameworks[@]}" -o "$work/events"
nice -n 19 "$work/events"
# The upstream AppKit window test is compile-only in headless runs.
nice -n 19 xcrun clang -fmodules -fobjc-arc -fblocks -I. -fsyntax-only tests/popover_test.m
nice -n 19 xcrun swiftc -j 2 -enable-bare-slash-regex -import-objc-header PianoPanel.h \
  "$monitor/"{MonitorCore,LoginItems}.swift PanelBoot.swift PianoServices.swift PianoActions.swift \
  "$monitor/../piano-torch/"{TorchCommands,TorchPanel}.swift tests/actions.swift \
  "$startup/"{BootFlagBridge,BootTargetProbe}.swift "${objects[@]}" "${frameworks[@]}" -o "$work/actions"
nice -n 19 "$work/actions"
