#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host unit & build verification tests for piano-sleepd:
#   1. SleepPolicy.h and SleepHolders.h pure policy unit tests (ASan + UBSan)
#   2. piano-sleepd.c daemon state-machine & plist integration tests (ASan + UBSan)
#   3. The installed daemon's display callbacks with a kernel address as the message argument (ASan + UBSan)
#   4. Installed arm64e binary compiles warning-free, carries zero test hooks or forbidden strings,
#      and com.unixnu.piano-sleepd.plist validates cleanly.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d /tmp/piano-sleepd-host.XXXXXX)
trap 'rm -rf "$out"' EXIT

flags=(-std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

echo "1. SleepPolicy.h and SleepHolders.h unit tests"
xcrun clang "${flags[@]}" sleep_policy_host.c -o "$out/sleep_policy_host"
"$out/sleep_policy_host"
xcrun clang "${flags[@]}" sleep_holders_host.c -o "$out/sleep_holders_host"
"$out/sleep_holders_host"

echo "2. piano-sleepd daemon state-machine & plist host tests"
xcrun clang "${flags[@]}" -DPIANO_SLEEPD_HOST_TEST ../piano-sleepd.c sleepd_daemon_host.c \
  -framework CoreFoundation -framework IOKit -o "$out/sleepd_daemon_host"
"$out/sleepd_daemon_host"

echo "3. Display interest callbacks"
xcrun clang "${flags[@]}" interest_callback_host.c -framework CoreFoundation -framework IOKit -o "$out/interest_callback_host"
"$out/interest_callback_host"

echo "4. Installed arm64e LaunchDaemon binary & plist verification"
plutil -lint ../com.unixnu.piano-sleepd.plist > /dev/null
xcrun clang -std=c11 -arch arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror \
  ../piano-sleepd.c -framework CoreFoundation -framework IOKit -o "$out/piano-sleepd"
[ "$(lipo -archs "$out/piano-sleepd")" = "arm64e" ] || { echo "FAIL: expected arm64e slice"; exit 1; }
strings "$out/piano-sleepd" > "$out/strings.txt"
if grep -qE 'sleepd_test_|PIANO_SLEEPD_HOST_TEST' "$out/strings.txt"; then
  echo "FAIL: installed piano-sleepd binary carries test symbols"
  exit 1
fi
for sym in AutoDeepSleepOnDisplayOff piano-display-power NativeGopDisplay PianoDpu IODisplayWrangler IOUSBHostDevice; do
  grep -qF "$sym" "$out/strings.txt" || { echo "FAIL: missing expected symbol $sym"; exit 1; }
done
"$out/piano-sleepd" --check > "$out/check.txt"
grep -q '^AutoDeepSleepOnDisplayOff=' "$out/check.txt"
echo "run-sleepd-host: ok"
