#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, with a user logged in: rate changes under a moving desktop, the time of the v1.3.7 panic "IOGMD: not wired for
# the IODMACommand" (W-570, GitHub #43). About 45 s. The pictures come from Mission Control, opened and closed once a second; the rate
# goes to 60 Hz and back through Low Power Mode's notification, which piano-panel-rate follows. No setting is saved.
# A kernel without the fix can panic here: save your work first.
#   bash lease-wiring.sh [ROUNDS (10, at most 12)]
set -u
rounds=${1:-10}
case $rounds in ''|*[!0-9]*) echo "usage: lease-wiring.sh [ROUNDS]" >&2; exit 2 ;; esac
[ "$rounds" -ge 1 ] && [ "$rounds" -le 12 ] || { echo "ROUNDS is 1 to 12" >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo "root only" >&2; exit 1; }
user=$(stat -f %Su /dev/console)
case $user in root|_*|'') echo "nobody is logged in" >&2; exit 1 ;; esac
uid=$(id -u "$user")
saver=com.apple.system.lowpowermode
before=$(notifyutil -g $saver | awk '{ print $NF }')
[ "$before" = 0 ] || { echo "Low Power Mode is on: switch it off first" >&2; exit 1; }
say() { notifyutil -s $saver "$1" > /dev/null; notifyutil -p $saver > /dev/null; }
trap 'say 0' EXIT
trap 'exit 130' INT TERM
mission() { launchctl asuser "$uid" sudo -n -u "$user" open -a "Mission Control"; }
hz() { ioreg -w0 -r -c NativeGopDisplay | awk -F'= ' '/"PianoRefreshHz"/ { print $2; exit }'; }
lease() { sysctl -n machdep.piano_gpu_busy | tr -d '\0' | awk '/^lease pages:/ { print $4 + 0, $6 + 0; exit }'; }
# The driver's own log line, about every 10 s while pictures arrive: swaps it gave back without showing them, since the start.
drops() { dmesg | awk '/NativeGopDisplay: swap-v2 driver=/ { for (i = 1; i <= NF; i++) if ($i ~ /^driver=/) n = substr($i, 8) } END { print n + 0 }'; }

read -r known compared <<< "$(lease)"
known=${known:-0} compared=${compared:-0}
dropped=$(drops)
rate=$(hz)
changes=0 i=0
while [ "$i" -lt "$rounds" ]; do
  for state in 1 0; do
    say $state; mission
    sleep 1.5
    now=$(hz)
    [ "$now" = "$rate" ] || changes=$((changes + 1))
    rate=$now
  done
  i=$((i + 1))
done
sleep 10   # the next log line
read -r known2 compared2 <<< "$(lease)"
compared=$((${compared2:-0} - compared))
leases=$((${known2:-0} - known + compared))
dropped=$(($(drops) - dropped))
echo "rate changes: $changes, now $rate Hz"
echo "swaps given back without being shown: $dropped"
echo "surfaces lent to the display: $leases, of them read page by page because their wiring was new: $compared"
if [ "$changes" = 0 ]; then echo "VOID: the rate never changed"; exit 3; fi
if [ "$leases" -le 0 ]; then echo "VOID: no surface was lent to the display"; exit 3; fi
if [ "$dropped" -le 0 ]; then echo "WEAK: no panic, but no swap was given back either"; exit 0; fi
echo "PASS: no panic with swaps given back while the GPU lent surfaces"
