#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# What piano-pen-pair decides (pen_pair_host.c); what it reads from the registry (pen_system_host.m); the program with its window over a made-up Bluetooth (pen_pair_app.m), one process for each
# scenario; both builds. Needs macOS on Apple silicon and a logged-in desktop: windows open and are clicked, about three minutes in all.
set -euo pipefail
[ "$(uname)" = Darwin ] || { echo "SKIP: needs macOS"; exit 0; }
P=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all "$P/pen_pair_host.c" -o "$T/host"
"$T/host"

flags=(-arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -fblocks -O1 -g -Wall -Wextra -Werror)
frameworks=(-framework AppKit -framework CoreBluetooth -framework IOKit)
xcrun clang "${flags[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all "$P/pen_pair_app.m" "${frameworks[@]}" -o "$T/app-test"
xcrun clang "${flags[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all "$P/pen_system_host.m" "${frameworks[@]}" -o "$T/system-host"
"$T/system-host"

failed=0
# scenario NAME EXIT-CODE RESULT [line that must be in the log | !line that must not]...
scenario() {
  local name=$1 want=$2 result=$3 code=0 log=$T/$1/PianoPenPair.log line bad=
  shift 3
  mkdir -p "$T/$name"
  PEN_PAIR_LOGS=$T/$name "$T/app-test" "$name" > "$T/$name/out" 2>&1 < /dev/null || code=$?
  [ "$code" = "$want" ] || bad="exit $code, not $want"
  grep -q "exit: code=$want reason=$result" "$log" || bad="$bad; no exit line with $result"
  [ "$(stat -f %Lp "$log")" = 600 ] || bad="$bad; the log is not private"
  if grep -qiE '([0-9a-f]{2}[:-]){5}[0-9a-f]{2}|[0-9a-f]{8}-[0-9a-f]{4}-' "$log"; then bad="$bad; an address or identifier in the log"; fi
  for line in "$@"; do
    case $line in
      !*) if grep -q -- "${line#!}" "$log"; then bad="$bad; has '${line#!}'"; fi;;
      *) grep -q -- "$line" "$log" || bad="$bad; lacks '$line'";;
    esac
  done
  if [ -n "$bad" ]; then failed=$((failed + 1)); echo "FAIL $name: $bad"; sed 's/^/    /' "$T/$name/out"; else echo "ok   $name"; fi
}
scenario good 0 done "user: agreed" "scan: begins" "phase: connect" "pairing: bonded" "missing=done" "!loop: returned" "!phase: dock"
scenario stray-stop 0 done "phase: connect" "pairing: bonded"
scenario app-stop 0 done "loop: returned" "phase: connect" "pairing: bonded"
scenario cancel-ask 6 cancelled "!scan: begins" "!phase: connect"
scenario nobody 6 no-answer "!scan: begins"
scenario cancel-scan 6 cancelled "scan: begins" "!phase: connect"
scenario scan 0 seen "found: by=address" "!phase: ask" "!phase: connect"
scenario connected-pen 0 seen "found: by=address live=0" "!found: by=name" "!phase: dock" "!phase: connect"
scenario scan-again 3 "radio, scan ended" "test: the window is still open"
scenario system 0 done "way=public" "wants_bond=1" "!pairing: requested"
scenario many-values 0 done "service: 1812 characteristics=6" "wants_bond=1" "pairing: bonded" "!a read waited"
scenario long-value 0 done "wants_bond=0 took=1" "wants_bond=1" "pairing: bonded" "!a read waited"
scenario held-read 0 done "a read waited" "phase: hid" "!wants_bond=1"
scenario late-bond 0 done "wants_bond=1" "pairing: bonded" "!pairing: no answer"
scenario never-bonds 4 pairing "wants_bond=1" "pairing: no answer" "in_phase=pair" "!pairing: bonded"
scenario no-agent 0 done "no agent of the known shape" "pairing: bonded"
scenario silent-agent 0 done "pairing: requested" "then: public way" "wants_bond=1" "pairing: bonded"
scenario agent-refuses 0 done "pairing: failed" "then: public way" "pairing: bonded"
scenario number 0 done "type=1 this_pen=1 answer=no" "then: public way"
scenario bond-already 4 hid "has a bond with this pen already" "lets go of the link" "missing=hid"
scenario no-question 4 no-question "no value of the pen needs one" "missing=pairing"
scenario no-connection 4 connection "attempt=3 then: public way" "attempt=3 then: give up" "missing=connection"
scenario try-again 0 done "attempt=3 then: give up" "pairing: bonded" "missing=done"
scenario no-hid 4 hid "missing=hid"
scenario no-driver 4 driver "missing=driver"
scenario another-pen 4 no-pen "another address" "!phase: connect"
scenario no-address 4 no-address "found: by=name" "!phase: connect"
scenario no-pen 4 no-pen "!phase: connect"
scenario no-dock 4 no-dock "phase: dock" "!phase: ask"
scenario denied 5 denied "!scan: begins"
scenario radio-off 3 radio "state=4"
scenario radio-resets 0 done "state=1" "attempt=2" "pairing: bonded"
scenario signal 143 "signal 15" "!loop: returned"
scenario terminal 0 done "terminal" "user: agreed" "pairing: bonded"
scenario terminal-no 6 cancelled "!user: agreed" "!phase: connect"
scenario terminal-nobody 6 no-answer "!user: agreed"
scenario terminal-early 6 no-answer "!user: agreed" "!scan: begins"
scenario terminal-signal 130 "signal 2" "!user: agreed"

xcrun clang "${flags[@]}" "$P/modal_loop.m" -framework AppKit -o "$T/modal"
"$T/modal" < /dev/null

bash "$P/../build.sh" app "$T/app" > /dev/null
bash "$P/../build.sh" image "$T/image" > /dev/null
codesign -d --entitlements - "$T/app/PianoPenPair.app" 2>/dev/null | grep -q com.apple && { echo "FAIL: the app has an entitlement"; exit 1; }
codesign -d --entitlements - "$T/image/piano-pen-pair" 2>/dev/null | grep -q kTCCServiceBluetoothAlways
tool=$T/app/PianoPenPair.app/Contents/MacOS/piano-pen-pair
code=0; "$tool" nonsense 2> /dev/null || code=$?
[ "$code" = 2 ]
code=0; "$tool" scan 5 2> /dev/null || code=$?
[ "$code" = 2 ]
# A Mac has no PianoPenCharger: the first stage is the one that is missing.
code=0; "$tool" status > "$T/status" || code=$?
[ "$code" = 4 ]
grep -q "dock: driver=0" "$T/status"
[ "$failed" = 0 ] || { echo "piano-pen-pair: $failed scenarios failed"; exit 1; }
echo "piano-pen-pair: passed"
