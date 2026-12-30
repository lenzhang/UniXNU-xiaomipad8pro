#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Build Xiaomi Pad 8 Pro (piano, macOS 27.3.1 arm64e) Liquid Glass PIN & 3x3 Pattern Unlock:
#   - piano-unlock-ctl   (arm64e CLI + event-driven Aqua Lock Screen grace-period watcher)
#   - piano-unlockd      (arm64e privileged LaunchDaemon / PianoHelper system service)
#   - PianoUnlock.bundle (arm64e AuthorizationPlugin loaded by SecurityAgentHelper-arm64)
#
# Usage:
#   bash tooling/native/piano-unlock/build.sh [OUT_DIR] [--force]

set -euo pipefail

SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SRC_DIR/../../.." && pwd)"
OUT_ARG="$REPO_ROOT/out/piano-unlock"
FORCE_BUILD=0

for arg in "$@"; do
  case "$arg" in
    --force) FORCE_BUILD=1 ;;
    *) OUT_ARG="$arg" ;;
  esac
done

mkdir -p "$OUT_ARG"
OUT_DIR="$(cd "$OUT_ARG" && pwd)"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
BUNDLE_DIR="$OUT_DIR/PianoUnlock.bundle"
STAMP_FILE="$OUT_DIR/.build.stamp"

INPUT_STAMP="$(
  {
    xcrun --sdk macosx clang++ --version 2>&1
    xcrun swiftc --version 2>&1
    printf 'sdk=%s\n' "$SDK"
    /usr/bin/shasum -a 256 \
      "$SRC_DIR/build.sh" \
      "$SRC_DIR/PianoUnlockClient.h" \
      "$SRC_DIR/PianoUnlockCore.h" \
      "$SRC_DIR/PianoUnlockSystem.h" \
      "$SRC_DIR/piano-unlockd.mm" \
      "$SRC_DIR/piano-unlock-ctl.mm" \
      "$SRC_DIR/Plugin/Info.plist" \
      "$SRC_DIR/Plugin/PianoUnlockBridge.h" \
      "$SRC_DIR/Plugin/PianoUnlockMechanism.mm" \
      "$SRC_DIR/Plugin/PianoLockScreenPolicyCore.swift" \
      "$SRC_DIR/Plugin/PianoPatternGridView.swift" \
      "$SRC_DIR/Plugin/PianoPinPadView.swift"
  } | /usr/bin/shasum -a 256 | awk '{print $1}'
)"

if [ "$FORCE_BUILD" -eq 0 ] && [ -f "$STAMP_FILE" ] && [ "$(cat "$STAMP_FILE")" = "$INPUT_STAMP" ] &&
   [ -x "$OUT_DIR/piano-unlock-ctl" ] && [ -x "$OUT_DIR/piano-unlockd" ] &&
   [ -x "$BUNDLE_DIR/Contents/MacOS/PianoUnlock" ] &&
   [ -f "$BUNDLE_DIR/Contents/Info.plist" ] &&
   [ -f "$BUNDLE_DIR/Contents/_CodeSignature/CodeResources" ] &&
   codesign --verify --strict "$BUNDLE_DIR" >/dev/null 2>&1; then
  exit 0
fi

WORK="$OUT_DIR/.objs"
cleanup_work() {
  rm -f "$WORK"/* 2>/dev/null || true
  rmdir "$WORK" 2>/dev/null || true
}
trap cleanup_work EXIT
cleanup_work
mkdir -p "$WORK"

CXX_FLAGS=(
  -arch arm64e
  -isysroot "$SDK"
  -mmacosx-version-min=26.0
  -std=c++17
  -fobjc-arc
  -O2
  -Wall
  -Wextra
  -Werror
  -I"$SRC_DIR"
  -I"$SRC_DIR/Plugin"
)

# 1. Build piano-unlock-ctl (arm64e)
xcrun --sdk macosx clang++ "${CXX_FLAGS[@]}" \
  "$SRC_DIR/piano-unlock-ctl.mm" \
  -framework AppKit \
  -framework ApplicationServices \
  -framework CoreGraphics \
  -framework Foundation \
  -framework OpenDirectory \
  -framework Security \
  -framework IOKit \
  -o "$OUT_DIR/piano-unlock-ctl"

# 2. Build piano-unlockd (arm64e)
xcrun --sdk macosx clang++ "${CXX_FLAGS[@]}" \
  "$SRC_DIR/piano-unlockd.mm" \
  -lbsm \
  -framework Foundation \
  -framework OpenDirectory \
  -framework Security \
  -framework IOKit \
  -framework CoreFoundation \
  -o "$OUT_DIR/piano-unlockd"

# 3. Build PianoUnlock.bundle (arm64e AuthorizationPlugin + SwiftUI Liquid Glass)
if [ -d "$BUNDLE_DIR" ]; then
  rm -f "$BUNDLE_DIR/Contents/MacOS/PianoUnlock" \
        "$BUNDLE_DIR/Contents/Info.plist" \
        "$BUNDLE_DIR/Contents/_CodeSignature/CodeResources"
  rmdir "$BUNDLE_DIR/Contents/MacOS" "$BUNDLE_DIR/Contents/_CodeSignature" "$BUNDLE_DIR/Contents" "$BUNDLE_DIR" 2>/dev/null || true
fi
mkdir -p "$BUNDLE_DIR/Contents/MacOS"

xcrun --sdk macosx clang++ "${CXX_FLAGS[@]}" \
  -c "$SRC_DIR/Plugin/PianoUnlockMechanism.mm" \
  -o "$WORK/PianoUnlockMechanism.o"

xcrun swiftc \
  -parse-as-library \
  -whole-module-optimization \
  -target arm64e-apple-macos26.0 \
  -sdk "$SDK" \
  -O \
  -module-name PianoUnlock \
  -emit-object \
  "$SRC_DIR/Plugin/PianoLockScreenPolicyCore.swift" \
  "$SRC_DIR/Plugin/PianoPatternGridView.swift" \
  "$SRC_DIR/Plugin/PianoPinPadView.swift" \
  -o "$WORK/PianoUnlockSwiftUI.o"

xcrun swiftc \
  -target arm64e-apple-macos26.0 \
  -sdk "$SDK" \
  -Xlinker -bundle \
  "$WORK/PianoUnlockMechanism.o" \
  "$WORK/PianoUnlockSwiftUI.o" \
  -framework Cocoa \
  -framework SwiftUI \
  -framework Combine \
  -framework ImageIO \
  -framework Security \
  -framework IOKit \
  -framework CoreFoundation \
  -Xlinker -lc++ \
  -o "$BUNDLE_DIR/Contents/MacOS/PianoUnlock"

install -m 0644 "$SRC_DIR/Plugin/Info.plist" "$BUNDLE_DIR/Contents/Info.plist"

# 4. Ad-hoc sign & verify strict seals (stage.py reads CDHashes from staged Mach-Os)
codesign --force --sign - --identifier com.unixnu.piano.unlock-ctl --pagesize 4096 "$OUT_DIR/piano-unlock-ctl" 2>/dev/null
codesign --force --sign - --identifier com.unixnu.piano.unlockd --pagesize 4096 "$OUT_DIR/piano-unlockd" 2>/dev/null
codesign --force --sign - --identifier com.unixnu.PianoUnlock --pagesize 4096 "$BUNDLE_DIR" 2>/dev/null

for target in "$OUT_DIR/piano-unlock-ctl" "$OUT_DIR/piano-unlockd" "$BUNDLE_DIR"; do
  codesign --verify --strict "$target"
done

printf '%s\n' "$INPUT_STAMP" > "$STAMP_FILE"
