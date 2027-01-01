#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-wifi-wake: how long Wi-Fi needs after a sleep (W-020). On the tablet, as root, joined to Wi-Fi; about a minute. The tablet
# sleeps once for 20 s (the kernel's own timer wakes it) and the time of each step after the wake is printed.
#   sudo bash piano-wifi-wake.sh             sleep and measure; run over Wi-Fi, ssh may end: read /private/var/tmp/piano-wifi-wake.txt
#   bash piano-wifi-wake.sh --log FILE       only the steps, from a kernel log saved before
# No name or address of a network is printed.
set -u
OUT=/private/var/tmp/piano-wifi-wake.txt

# The driver's lines after the last wake carry "[+N ms": N runs from the driver's start and stands still in a sleep.
steps() {
  LC_ALL=C awk '
    /begins \(the wake from a system sleep\)/ { at = stamp(); if (at == "") next; n = split("", t); last = at; seen = 1; joins = leaves = asked = 0; done = ""; next }
    !seen || done != "" { if (seen && / request leave serial /) late++; next }
    / request leave serial / { leaves++ }
    /SET20 accepted/ { asked++ }
    / level 4 begins/ { mark("power and PCIe link") }
    / level 5 begins/ { mark("firmware started") }
    / level 6 begins/ { mark("firmware ready (QMI, board data)") }
    / step 608: / { mark("radio set up") }
    / level 7 begins/ { mark("access point heard") }
    / step 704: / { joins++ }
    / level 7: the association answer: status 0/ { mark("associated") }
    /Wi-Fi is back: the port opened/ { mark("keys done, link up"); done = last - at }
    function stamp(  i, s) { i = index($0, "[+"); if (!i) return ""; s = substr($0, i + 2); return s + 0 }
    function mark(name,  now) { now = stamp(); if (now == "") return; line[++n] = sprintf("  %-34s %5d ms   (+%d)", name, now - at, now - last); last = now }
    END {
      if (!seen) { print "  no wake in this kernel log"; exit 1 }
      for (i = 1; i <= n; i++) print line[i]
      printf "  joins started %d, asked for by macOS %d, cut short by macOS %d before and %d after the link was up\n", joins, asked, leaves, late
      if (done == "") { print "  the link did not come up in this log"; exit 1 }
    }' "$1"
}
if [ "${1:-}" = --log ]; then steps "${2:?--log FILE}"; exit; fi
[ $# = 0 ] || { sed -n '3,7p' "$0" | cut -c3-; exit 64; }
[ "$(id -u)" = 0 ] || { echo "run it as root"; exit 64; }
IF=$(networksetup -listallhardwareports | awk '/^Hardware Port: Wi-Fi$/ { w = 1; next } w && /^Device: en/ { print $2; exit }')
IF=${IF:-en0}
ROUTER=$(ipconfig getoption "$IF" router 2>/dev/null)
[ -n "$ROUTER" ] || { echo "VOID: $IF has no address and router: join a Wi-Fi network first"; exit 2; }
ping -b "$IF" -c 3 -i 0.3 -t 3 "$ROUTER" > /dev/null 2>&1 || { echo "VOID: the router does not answer before the sleep"; exit 2; }

now() { zsh -fc 'zmodload zsh/datetime; printf "%.0f\n" $((EPOCHREALTIME * 1000))'; }
waked() { sysctl -n kern.waketime | sed -E 's/.*sec = ([0-9]+), usec = ([0-9]+).*/\1 \2/' | awk '{ printf "%d\n", $1 * 1000 + $2 / 1000 }'; }
measure() {
  local before wake="" address="" answer="" t; AWAKE=""
  before=$(waked)
  trap 'sysctl -w machdep.piano_sleep_max_next=0 > /dev/null 2>&1; [ -z "$AWAKE" ] || kill "$AWAKE" 2>/dev/null' EXIT
  sysctl -w machdep.piano_sleep_max_next=20 > /dev/null || { echo "VOID: this kernel takes no wake timer: not put to sleep"; return 2; }
  pmset sleepnow > /dev/null
  for _ in $(seq 1 450); do t=$(waked); [ "$t" = "$before" ] || { wake=$t; break; }; sleep 0.1; done
  [ -n "$wake" ] || { echo "VOID: the tablet did not sleep"; return 2; }
  caffeinate -i -t 40 & AWAKE=$!          # not back to sleep before the end
  # One ping at a time, bound to Wi-Fi: with no link or no address it fails at once.
  while t=$(now); [ $((t - wake)) -lt 20000 ]; do
    if ping -b "$IF" -c 1 -W 100 -t 1 "$ROUTER" > /dev/null 2>&1; then answer=$(($(now) - wake)); break; fi
    sleep 0.03
  done
  address=$(ipconfig getifaddr "$IF" > /dev/null 2>&1 && echo yes || echo no)
  sleep 4                                # what macOS does to the link afterwards
  dmesg > "$OUT.log"
  echo "after the radio's restart, which begins with the wake:"
  steps "$OUT.log"
  rm -f "$OUT.log"
  if ping -b "$IF" -c 3 -i 0.3 -t 3 "$ROUTER" > /dev/null 2>&1; then echo "  4 s later the router still answers"; else echo "  4 s later the router does NOT answer"; fi
  if [ -z "$answer" ]; then echo "FAIL: no answer from the router within 20 s of the wake (address: $address)"; return 1; fi
  if [ "$answer" -le 3000 ]; then echo "PASS: the router answered $answer ms after the wake (goal 3000)"; else echo "FAIL: the router answered $answer ms after the wake (goal 3000)"; return 1; fi
}
trap '' HUP PIPE                         # ssh over Wi-Fi ends with the sleep; the result is in the file
umask 077
(measure) > "$OUT" 2>&1; rc=$?
cat "$OUT" 2>/dev/null
exit $rc
