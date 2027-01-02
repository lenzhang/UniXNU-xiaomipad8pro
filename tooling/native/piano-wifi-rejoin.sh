#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-wifi-rejoin: leave the Wi-Fi network in the middle of a scan, scan, join it again (W-645), without touching the screen. On
# the tablet, as root, over USB (Wi-Fi goes away in every round), joined to the saved network macOS lists first, its menu closed.
#   sudo bash piano-wifi-rejoin.sh [ROUNDS [QUIET]]     default 3 rounds, 12 s apart: about a minute
#   sudo bash piano-wifi-rejoin.sh 10 150               the whole row, 30 minutes: each leave meets a list older than two minutes
# It needs piano-cwscan beside it. Counts and times only: no name of a network is printed.
set -u
case "${1:-3}${2:-12}" in *[!0-9]*) sed -n '3,7p' "$0" | cut -c3-; exit 64 ;; esac
ROUNDS=${1:-3}; QUIET=${2:-12}
[ "$(id -u)" = 0 ] || { echo "run it as root"; exit 64; }
TOOL=$(cd "$(dirname "$0")" && pwd)/piano-cwscan
[ -x "$TOOL" ] || { echo "VOID: no piano-cwscan beside this script"; exit 2; }
IF=$(networksetup -listallhardwareports | awk '/^Hardware Port: Wi-Fi$/ { w = 1; next } w && /^Device: en/ { print $2; exit }')
IF=${IF:-en0}
NAME=$(networksetup -listpreferredwirelessnetworks "$IF" | sed -n '2s/^[[:space:]]*//p')
[ -n "$NAME" ] || { echo "VOID: no saved network"; exit 2; }

# An address and a router that answers, within $1 seconds.
online() {
  local end=$((SECONDS + $1)) router
  while [ $SECONDS -lt "$end" ]; do
    router=$(ipconfig getoption "$IF" router 2>/dev/null)
    if [ -n "$router" ] && ping -b "$IF" -c 1 -t 1 "$router" > /dev/null 2>&1; then return 0; fi
    sleep 0.5
  done
  return 1
}
online 3 || { echo "VOID: not on Wi-Fi before the first round"; exit 2; }

good=0
for round in $(seq 1 "$ROUNDS"); do
  sleep "$QUIET"
  said=$("$TOOL" leave 40)
  after=$(printf '%s\n' "$said" | sed -n 's/.*the scan after the leave: \([0-9]*\) network.*/\1/p')
  from=$SECONDS
  answer=$(networksetup -setairportnetwork "$IF" "$NAME" 2>&1)
  joined=no; online 15 && joined=yes
  printf '%s\n' "$said" | sed -n "s/^piano-cwscan: the scan/round $round: the scan/p"
  echo "round $round: joined again: $joined, $((SECONDS - from)) s${answer:+ (networksetup reported a problem)}"
  if [ "${after:-0}" -gt 0 ] && [ "$joined" = yes ]; then good=$((good + 1)); fi
  if [ "$joined" = no ]; then          # the next round needs the network: what the user did
    networksetup -setairportpower "$IF" off; sleep 2; networksetup -setairportpower "$IF" on
    online 40 || { echo "FAIL: not back after Wi-Fi off and on either"; exit 1; }
  fi
done
if [ "$good" = "$ROUNDS" ]; then echo "PASS: $good of $ROUNDS"; else echo "FAIL: $good of $ROUNDS"; exit 1; fi
