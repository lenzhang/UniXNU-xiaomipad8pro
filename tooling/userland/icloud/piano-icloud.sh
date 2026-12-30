#!/bin/sh
# shellcheck disable=SC3043 # local is supported by macOS sh and dash.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-icloud: at each desktop login, record whether what Calendar, iCloud Drive and Photos depend on is ready. README.md next
# to this file has the evidence. The jobs an old Data seed had off are given back before the session, by piano-account-agents.
#
# The readiness check only reads. It holds no account data: jobs, route, clock and push are fixed words. "ready" means that
# the local parts are up. Only a round trip with a second device shows that a service synchronizes.
#
# Runs as the user, a desktop task of PianoHelper. Modes: no argument (one login), --status (read now, write nothing).
set -u
umask 077
LC_ALL=C
export LC_ALL

DOMAIN=gui/$(id -u)
STATE="$HOME/Library/Application Support/com.unixnu.piano/icloud"
# What each service needs in the session.
ACCOUNT='com.apple.accountsd com.apple.akd'
CALENDAR='com.apple.calaccessd com.apple.dataaccess.dataaccessd'
DRIVE='com.apple.cloudd com.apple.FileProvider com.apple.bird'
PHOTOS='com.apple.cloudd com.apple.photolibraryd com.apple.cloudphotod'
NETWORK=State:/Network/Global/DNS   # configd has this key while a network with a name server is up
CLOCK_SLACK=300   # seconds; the bound of the regress row clock-wall-after-sync
waiter=''

say() { echo "piano-icloud: $*"; logger -t piano-icloud "$*" 2>/dev/null || :; }

uptime_s() {   # the boot time moves with a clock step, so the difference stays the uptime
  local boot
  boot=$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/^{ sec = \([0-9][0-9]*\),.*/\1/p')
  echo $(($(date +%s) - ${boot:-0}))
}

override() {   # TABLE LABEL: disabled, enabled or default
  printf '%s\n' "$1" | awk -v label="\"$2\"" '
    $1 == label && $2 == "=>" { state = ($3 ~ /^(true|disabled)/) ? "disabled" : "enabled" }
    END { print state ? state : "default" }'
}

job() {   # DOMAIN/LABEL: ok, disabled, not-loaded or respawning
  local out
  if out=$(launchctl print "$1" 2>/dev/null); then
    printf '%s\n' "$out" | awk '
      !state && /^[[:space:]]*state = / { state = $0 }
      /^[[:space:]]*last exit code = [1-9-]/ || /^[[:space:]]*last terminating signal = / { bad = 1 }
      END { print (state ~ /spawn scheduled/ && bad) ? "respawning" : "ok" }'
  elif [ "$(override "$(launchctl print-disabled "${1%/*}" 2>/dev/null)" "${1##*/}")" = disabled ]; then echo disabled
  else echo not-loaded; fi
}

jobs_of() {   # LABEL...: ok, or the first that is not, by name
  local label state
  for label in "$@"; do
    state=$(job "$DOMAIN/$label")
    [ "$state" = ok ] || { echo "$label:$state"; return; }
  done
  echo ok
}

clock() {   # ok, off, or unread when no time server answers
  local server
  server=$(awk '$1 == "server" { print $2; exit }' /etc/ntp.conf 2>/dev/null)
  sntp -t 5 "${server:-time.apple.com}" 2>/dev/null | awk -v slack="$CLOCK_SLACK" '
    $1 ~ /^[-+][0-9]+[.][0-9]+$/ && $2 == "+/-" { off = $1 < 0 ? -$1 : $1; word = off <= slack ? "ok" : "off" }
    END { print word ? word : "unread" }'
}

push() {   # apsd holds its connection open, or the state of its job
  local state
  state=$(job system/com.apple.apsd)
  [ "$state" = ok ] || { echo "$state"; return; }
  if nettop -m tcp -n -x -L 1 -J state -p apsd 2>/dev/null | grep -q ',Established,'; then echo connected
  else echo unconnected; fi
}

look() {   # reads everything once into $line; true when all of it is ready
  local network=waiting clock=unread push=unread account calendar drive photos word=ready
  if scutil -w "$NETWORK" -t 1 >/dev/null 2>&1; then network=ok; clock=$(clock); push=$(push); fi
  # shellcheck disable=SC2086 # lists of labels
  { account=$(jobs_of $ACCOUNT); calendar=$(jobs_of $CALENDAR); drive=$(jobs_of $DRIVE); photos=$(jobs_of $PHOTOS); }
  [ "$network $clock $push $account $calendar $drive $photos" = 'ok ok connected ok ok ok ok' ] || word=incomplete
  line="state=$word network=$network clock=$clock push=$push account=$account calendar=$calendar drive=$drive photos=$photos"
  [ "$word" = ready ]
}

store() { printf '%s\n' "$line elapsed=$(($(uptime_s) - started))" > "$STATE/status.new" && mv -f "$STATE/status.new" "$STATE/status"; }

pause() {   # a program that a stop of this task ends too
  local rc
  "$@" >/dev/null 2>&1 & waiter=$!
  wait "$waiter"; rc=$?
  waiter=''
  return "$rc"
}

look_apart() {   # look, which a stop ends at once: a shell runs its trap only after the program it waits for, and sntp alone may take 5 s
  local rc
  { look; rc=$?; printf '%s\n' "$line" > "$STATE/look"; exit "$rc"; } & waiter=$!
  wait "$waiter"; rc=$?
  waiter=''
  read -r line < "$STATE/look"
  rm -f "$STATE/look"
  return "$rc"
}

login() {
  local delay
  started=$(uptime_s)
  trap '[ -z "$waiter" ] || kill "$waiter" 2>/dev/null; exit 0' HUP INT TERM
  mkdir -p "$STATE" || return 1
  # timed sets a wrong clock, and apsd connects, some time after the network is up.
  for delay in 0 5 10 20 40 80 160 320; do
    [ "$delay" = 0 ] || pause sleep "$delay"
    look_apart && break
    store
    case "$line" in *' network=waiting '*)
      pause scutil -w "$NETWORK" -t 0 || { say 'cannot wait for the network'; return 1; } ;;
    esac
  done
  store
  say "$line"
}

case "${1:-}" in
  '') login ;;
  --status)
    look; rc=$?
    echo "$line"
    exit "$rc" ;;
  *) echo 'usage: piano-icloud [--status]' >&2; exit 2 ;;
esac
