#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The touch lock window on this host: its model and its socket client against a piano-unlockd in the test's own process.
# run-touchlock-host.sh [DIR]   DIR: also write pictures of the pages there
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
monitor=$(cd "$here/../.." && pwd)
unlock="$monitor/../piano-unlock"
# No secret in a log, an argument or a file: this code names none of the ways to put one there.
if grep -nE '\b(NSLog|os_log|print|Logger|Process|posix_spawn|write\(to:)\b' "$monitor/TouchLock/"*.{swift,mm}; then
  echo "TouchLock/ logs, starts a program or writes a file" >&2; exit 1
fi
work=$(mktemp -d /tmp/piano-touchlock.XXXXXXXX)   # short: a socket's path has 103 bytes
trap 'rm -rf "$work"' EXIT
export CLANG_MODULE_CACHE_PATH="$work/clang" SWIFT_MODULECACHE_PATH="$work/swift"
nice -n 19 xcrun clang++ -target arm64e-apple-macos26.0 -std=c++17 -fobjc-arc -Wall -Wextra -Werror \
  -DPIANO_UNLOCK_SOCKET_DIR="\"$work\"" -c "$monitor/TouchLock/PianoTouchLockClient.mm" -o "$work/client.o"
nice -n 19 xcrun swiftc -j 2 -target arm64e-apple-macos26.0 -enable-bare-slash-regex -parse-as-library \
  -import-objc-header "$monitor/TouchLock/PianoTouchLockClient.h" \
  "$monitor/Panel/PianoControlCenterCore.swift" "$monitor/TouchLock/"{PianoTouchLockModel,PianoTouchLockView}.swift "$monitor/FaceUnlock/"{PianoFaceClient,PianoFaceView}.swift \
  "$unlock/Plugin/"{PianoLockScreenPolicyCore,PianoPatternGridView,PianoPinPadView}.swift "$here/touchlock_tests.swift" "$work/client.o" \
  -lc++ -framework AppKit -framework IOKit -o "$work/touchlock_tests"
"$work/touchlock_tests" "$work" "$@"
