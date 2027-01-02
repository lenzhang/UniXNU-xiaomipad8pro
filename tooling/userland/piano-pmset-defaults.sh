#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-pmset-defaults: seed the AC idle timers, and Power Nap off on battery
# (docs/policy.md section 7). PianoHelper runs this once per boot. Leave both
# timers alone if either is already the owner's. Missing AC or refused keys can
# wait for the next run.
#
# Battery settings belong to the owner. The one exception is Power Nap, seeded
# once per Data volume where nobody has set it: with it on, powerd wakes a
# tablet on battery three times an hour (W-649). Whatever it reads later stays.
# Old battery lines recorded what we applied, not what was there before. Never
# infer a restore value from them, and seed nothing where there is one.
# AC Power Nap has its own one-time receipt in piano-boot-quiet.sh.
#
# State: "battery applied powernap 0" or "battery skipped ..."; "ac applied
# sleep 0 displaysleep 15" (or "left KEY ..." for absent keys), or "ac skipped
# ..."; then the prefs hash after the last write.
set -u
R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland
MARK=$STATE/pmset-defaults
PREFS=$R/Library/Preferences

say() {
  echo "piano-pmset-defaults: $*"
  logger -t piano-pmset-defaults "$*" 2> /dev/null || true
}

prefs_sum() {   # the sha256 of powerd's settings files together, or "none"
  set -- "$PREFS"/com.apple.PowerManagement*.plist
  [ -e "$1" ] || { echo none; return; }
  cat "$@" | shasum -a 256 | cut -d' ' -f1
}

timer() {   # timer "Display Sleep Timer" [SOURCE]: powerd's value for it, or nothing (not set for the source, AC Power)
  for f in "$PREFS"/com.apple.PowerManagement*.plist; do
    [ -e "$f" ] || continue
    v=$(plutil -extract "${2:-AC Power}.$1" raw -o - "$f" 2> /dev/null) && { printf '%s\n' "$v"; return 0; }
  done
  return 1
}

value() {   # value LINE KEY: absent and "left" keys have no recorded value.
  printf '%s\n' "$1" | awk -v key="$2" '
    $1 == "applied" {
      for (i = 2; i < NF && $i != "left"; i += 2)
        if ($i == key) print $(i + 1)
    }'
}

# A timer absent from our last receipt must still be unset in powerd's files.
owned() {
  for key in sleep displaysleep; do
    case $key in sleep) k='System Sleep Timer' ;; displaysleep) k='Display Sleep Timer' ;; esac
    mine=$(value "$1" "$key")
    [ "$(timer "$k")" = "$mine" ] || return 1
  done
  return 0
}

state() {   # state ac: the source's line without its name, or ""
  [ -f "$MARK" ] || return 0
  grep "^$1 " "$MARK" | tail -1 | cut -d' ' -f2-
}

section() {   # section "AC Power": its lines of pmset -g custom
  printf '%s\n' "$custom" | awk -v want="$1:" '
    /^[[:space:]]*[^:]+:[[:space:]]*$/ {sub(/^[[:space:]]*/, ""); sub(/[[:space:]]*$/, ""); on = $0 == want; next}
    on'
}

record() {   # the state file: the lines there are, in order, when they changed
  lines="${battery:+battery $battery
}${line:+ac $line
}${prefs:+prefs $prefs
}"
  [ -n "$lines" ] || return 0
  [ "$(cat "$MARK" 2> /dev/null)" != "${lines%?}" ] || return 0
  mkdir -p "$STATE" && printf '%s' "$lines" > "$MARK.new" && mv "$MARK.new" "$MARK"
}

# Power Nap on battery, after the timers: pmset may write a source's other values along with the one it was asked for.
battery_nap() {
  [ -z "$battery" ] && section "Battery Power" | grep -Eq '^[[:space:]]*powernap[[:space:]]' || return 0
  if [ -n "$theirs" ]; then
    battery="skipped Power Nap was set there first"
  elif pmset -b powernap 0 > /dev/null 2>&1; then
    battery="applied powernap 0"
    prefs=$(prefs_sum)
    say "Battery Power: set powernap 0"
  else
    say "Battery Power: pmset refused: powernap (tried again at the next boot)"
  fi
  record
}

line=$(state ac)
battery=$(state battery)
prefs=$(state prefs)
case $battery:$line in ?*:skipped*) exit 0 ;; esac
# Power Nap is somebody's when powerd's files have it for the battery and were written since our last write. Looked at before ours.
theirs=''
if [ -z "$battery" ] && timer DarkWakeBackgroundTasks "Battery Power" > /dev/null && [ "$(prefs_sum)" != "$prefs" ]; then theirs=1; fi
custom=$(pmset -g custom 2> /dev/null) || exit 1
case $line in skipped*) battery_nap; exit ;; esac
section=$(section "AC Power")
if [ -z "$section" ]; then
  say "AC Power: not offered by pmset yet (pmset -g custom): tried again at the next boot"
  exit 0
fi

report=''
if ! owned "$line"; then
  new="skipped the owner's AC Power timers were there first"
  report="AC Power: the owner's timers are set: left as they are"
else
  # Write only new or changed timers. Leave refused keys out for retry.
  new=applied set='' kept='' left='' refused=''
  set -- sleep 0 displaysleep 15
  while [ $# -ge 2 ]; do
    if ! printf '%s\n' "$section" | grep -Eq "^[[:space:]]*$1[[:space:]]"; then
      left="$left $1"
    elif [ "$(value "$line" "$1")" = "$2" ]; then
      new="$new $1 $2"
      kept="$kept $1 $2"
    elif pmset -c "$1" "$2" > /dev/null 2>&1; then
      new="$new $1 $2"
      set="$set $1 $2"
    else
      refused="$refused $1"
    fi
    shift 2
  done
  [ -z "$left" ] || new="$new left$left"
  [ -z "$set" ] || prefs=$(prefs_sum)
  [ -z "$set$refused" ] || report="AC Power: set$set${kept:+ (already$kept)}${left:+; left out (not offered here):$left}${refused:+; pmset refused:$refused (tried again at the next boot)}"
fi
line=$new
record || exit 1
[ -z "$report" ] || say "$report"
battery_nap
