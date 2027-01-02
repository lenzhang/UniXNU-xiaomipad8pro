#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-wifi-rejoin: the Wi-Fi menu's two bad moments (W-645), without touching the screen: a leave in the middle of a scan, a scan
# and the join after it; and, with "first", the first look after quiet minutes. On the tablet, as root, over USB (Wi-Fi goes away in
# every round of the leaves), joined to the saved network macOS lists first, its menu closed.
#   sudo bash piano-wifi-rejoin.sh [ROUNDS [QUIET]]     default 3 rounds, 12 s apart: about a minute
#   sudo bash piano-wifi-rejoin.sh 10 150               the whole row, 30 minutes: each leave meets a list older than two minutes
#   sudo bash piano-wifi-rejoin.sh first [ROUNDS [QUIET]]   default one round after 150 quiet seconds, three minutes: when how
#     many networks are there, and the ping to the router during the scan beside one without a scan
# It needs piano-cwscan beside it. Counts and times only: no name of a network is printed.
set -u
MODE=leave
if [ "${1:-}" = first ]; then MODE=first; shift; set -- "${1:-1}" "${2:-150}"; fi
case "${1:-3}${2:-12}" in *[!0-9]*) sed -n '3,10p' "$0" | cut -c3-; exit 64 ;; esac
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

if [ "$MODE" = first ]; then
  ROUTER=$(ipconfig getoption "$IF" router)
  pings() {   # ten seconds, ten a second
    ping -b "$IF" -i 0.1 -c 100 -t 12 "$ROUTER" 2>/dev/null |
      awk -F'[ =/]+' '/packet loss/ { for (i = 1; i <= NF; i++) if ($i ~ /%/) loss = $i } /^round-trip/ { avg = $7; max = $8 }
                      END { printf "%s lost, %s ms on average, %s ms at most\n", loss, avg, max }'
  }
  quick=0
  for round in $(seq 1 "$ROUNDS"); do
    sleep "$QUIET"
    echo "round $round: ping without a scan: $(pings)"
    { pings > /tmp/piano-wifi-first.$$; } &
    said=$("$TOOL" first 40)
    wait
    printf '%s\n' "$said" | sed -n -e '/interfaces/d' -e '/power/d' -e "s/^piano-cwscan: /round $round: /p"
    echo "round $round: ping during the scan: $(cat /tmp/piano-wifi-first.$$)"; rm -f /tmp/piano-wifi-first.$$
    # from two on: one alone can be the joined network
    ms=$(printf '%s\n' "$said" | sed -n 's/^piano-cwscan: \([0-9]*\) network(s) heard after \([0-9]*\) ms$/\1 \2/p' |
      awk '$1 > 1 { print $2; exit }')
    [ "${ms:-99999}" -le 1000 ] && quick=$((quick + 1))
  done
  if [ "$quick" = "$ROUNDS" ]; then echo "PASS: networks around within 1000 ms in $quick of $ROUNDS"
  else echo "FAIL: networks around within 1000 ms in $quick of $ROUNDS"; exit 1; fi
  exit 0
fi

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
