#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# What piano-pen-pair decides (pen_pair_host.c); what it reads from the registry (pen_system_host.m); the whole program over a made-up
# Bluetooth (pen_pair_app.m), one process for each scenario, side by side; the build. No Bluetooth is touched. macOS on Apple silicon only.
set -euo pipefail
[ "$(uname)" = Darwin ] || { echo "SKIP: needs macOS"; exit 0; }
P=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
sane=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
flags=(-arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -fblocks "${sane[@]}" -framework Foundation -framework CoreBluetooth -framework IOKit)
xcrun clang -std=c11 "${sane[@]}" "$P/pen_pair_host.c" -o "$T/host"
xcrun clang "${flags[@]}" "$P/pen_system_host.m" -o "$T/system-host"
xcrun clang "${flags[@]}" "$P/pen_pair_app.m" -o "$T/app-test"
"$T/host"
"$T/system-host"

run() {   # NAME EXIT-CODE RESULT [line that must be in the log | !line that must not]...
  local name=$1 want=$2 result=$3 code=0 log=$T/$1/PianoPenPair.log line bad=
  shift 3
  mkdir -p "$T/$name"
  PEN_PAIR_LOGS=$T/$name "$T/app-test" "$name" > "$T/$name/out" 2>&1 < /dev/null || code=$?
  [ "$code" = "$want" ] || bad="exit $code, not $want"
  grep -q "exit: code=$want reason=$result" "$log" || bad="$bad; no exit line with $result"
  [ "$(stat -f %Lp "$log")" = 600 ] || bad="$bad; the log is not private"
  if grep -qiE '([0-9a-f]{2}[:-]){5}[0-9a-f]{2}|[0-9a-f]{8}-[0-9a-f]{4}-|02a1b2c3d4e5' "$log" "$T/$name/out"; then bad="$bad; an address or identifier in the log"; fi
  for line in "$@"; do
    case $line in
      !*) if grep -q -- "${line#!}" "$log"; then bad="$bad; has '${line#!}'"; fi;;
      *) grep -q -- "$line" "$log" || bad="$bad; lacks '$line'";;
    esac
  done
  if [ -n "$bad" ]; then echo "FAIL $name: $bad"; sed 's/^/    /' "$T/$name/out"; else echo "ok   $name"; fi
}
count=0
scenario() { count=$((count + 1)); run "$@" > "$T/$1.result" & }
# The yes through a pipe, as Piano Monitor gives it.
scenario good 0 done "agent=1 address=1" "user: agreed" "scan: begins" "phase: connect" "pairing: bonded" "missing=done" "!phase: dock"
scenario late-dock 0 done "phase: dock" "user: agreed" "pairing: bonded"
scenario swapped 6 swapped "scan: begins" "dock: another pen" "!phase: connect"
scenario half-address 0 done "the same pen" "!dock: another pen" "pairing: bonded"
scenario no-input 6 cancelled "!user: agreed" "!phase: connect"
scenario nobody 6 no-answer "!scan: begins"
scenario scan 0 seen "agent=1" "found: by=address" "!phase: ask" "!phase: connect"
scenario connected-pen 0 seen "found: by=address live=0" "!found: by=name" "!phase: dock" "!phase: connect"
scenario no-agent 4 no-agent "agent=0" "!phase: ask" "!phase: connect"
scenario silent-agent 4 pairing "pairing: requested" "no answer" "!pairing: bonded"
scenario agent-refuses 4 pairing "pairing: failed" "then: give up" "missing=pairing"
scenario number 4 pairing "type=1 this_pen=1 answer=no" "!pairing: bonded"
scenario bond-already 4 hid "has a bond with this pen already" "lets go of the link" "missing=hid"
scenario no-connection 4 connection "attempt=2 then: again" "attempt=3 then: give up" "missing=connection"
scenario no-hid 4 hid "missing=hid"
scenario no-driver 4 driver "missing=driver"
scenario another-pen 4 no-pen "another address" "!phase: connect"
scenario no-address 4 no-address "found: by=name" "!phase: connect"
scenario no-pen 4 no-pen "!phase: connect"
scenario no-dock 4 no-dock "phase: dock" "!phase: ask"
scenario denied 5 denied "authorization=0" "!scan: begins"
scenario radio-off 3 radio "state=4"
scenario radio-resets 0 done "state=1" "attempt=2" "pairing: bonded"
scenario signal 143 "signal 15" "result=cancelled"
scenario reader-gone 141 "signal 13" "result=cancelled"
# The radio setup of a Focus Pen Pro (PenKeep.h).
scenario keep 0 "the pen is gone" "radio setup: done" "!then:"
scenario keep-read 0 "the pen is gone" "radio setup: done" "!then:"
scenario keep-no-tap 0 "the pen is gone" "no answer about the double tap" "radio setup: done"
scenario keep-silent 0 "the pen is gone" "no answer to 31 in step 8" "waits for the pen's next connection" "!setup: done"
scenario keep-no-slot 0 "the pen is gone" "no free slot" "waits for the pen's next connection" "!setup: done"
scenario keep-no-service 0 "the pen is gone" "no setup service" "then: give up"
scenario keep-no-pen 0 "the pen is gone" "no connected pen found" "then: give up"
scenario keep-no-address 4 no-host-address "host_address=none"
scenario terminal 0 done "terminal" "user: agreed" "pairing: bonded"
scenario terminal-no 6 cancelled "!user: agreed" "!phase: connect"
scenario terminal-nobody 6 no-answer "!user: agreed"
scenario terminal-early 6 no-answer "!user: agreed" "!scan: begins"
scenario terminal-signal 130 "signal 2" "!user: agreed"
wait
cat "$T"/*.result
[ "$(cat "$T"/*.result | grep -c '^ok ')" = "$count" ] || { echo "piano-pen-pair: a scenario failed"; exit 1; }

tool=$(bash "$P/../build.sh" "$T/build" 2>/dev/null)
codesign -d --entitlements - "$tool" 2>/dev/null | grep -q kTCCServiceBluetoothAlways
# The program itself needs the trust cache; a copy without the entitlements shows its arguments and a Mac's status.
cp "$tool" "$T/plain"
codesign --force --sign - "$T/plain" 2>/dev/null
for wrong in "" nonsense "scan 5" "status 20" "keep 20" "pair 20 x"; do
  code=0; "$T/plain" $wrong 2>/dev/null || code=$?
  [ "$code" = 2 ] || { echo "FAIL: '$wrong' exits $code"; exit 1; }
done
code=0; "$T/plain" status > "$T/status" || code=$?
[ "$code" = 4 ] && grep -q "dock: driver=0" "$T/status"     # a Mac has no PianoPenCharger
echo "piano-pen-pair: $count scenarios, build and arguments passed"
