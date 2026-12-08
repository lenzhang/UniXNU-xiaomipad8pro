#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-pmset-defaults: the recommended power timers (docs/policy.md section 7), held for each power source, unless the owner
# already set that source's timers. Installed as /usr/local/libexec/piano-pmset-defaults and run by the one-shot LaunchDaemon
# com.unixnu.piano-pmset-defaults (RunAtLoad, LaunchOnlyOnce: once per boot; a run with nothing to change writes nothing and
# logs nothing).
#
#   Battery Power: sleep 5 displaysleep 5 hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0   (5 min idle sleep, no hibernation)
#   AC Power:      sleep 0 displaysleep 15                                                   (plugged in never sleeps)
#
# displaysleep is the idle time in minutes before macOS puts the display dark (2026-12-09: 5 on battery, 15 on AC; before, 2
# and 10: a tablet lying idle went dark every 2 to 10 minutes). The system sleep policy is unchanged (5 min on battery, never
# on AC).
#
# "Already set by the owner": that source's dictionary in /Library/Preferences/com.apple.PowerManagement*.plist (powerd's settings,
# written on the first change from System Settings or pmset) holds a System Sleep Timer or a Display Sleep Timer other than the
# value this script wrote for it. Such a source is never touched, now or later.
# A source pmset does not offer yet (no "Battery Power" in pmset -g custom until PianoPower publishes the battery) is tried again at
# the next boot; a key pmset does not list for the source (e.g. standby on this model) is left out and said so.
# Sleep itself stays impossible until the kernel allows it (k27 0062's piano-sleep=1; the ADT keeps sleep-disabled), so on today's
# profile the battery's sleep timer is inert and only the display timers act.
#
# Idempotent: a source is settled when its state line is what this script would write today and powerd still holds the two
# timers that line names. Otherwise only the keys whose value differs are written (the new display timers after an update: never
# a timer whose value did not change), and a key pmset refused is left out of the line: the next boot tries it again. A run that
# sets something writes exactly one line to the system log, with the values it set.
#
# State: /private/var/db/piano-userland/pmset-defaults, one line per source: "battery applied sleep 5 displaysleep 5 ...[ left KEY ...]",
# the same for "ac", or "battery skipped <why>"; then "prefs <sha256>" of powerd's settings files after the last write.
# Lines go to the system log: log show --last 1h --predicate 'process == "logger"' | grep piano-pmset-defaults
# Host tests (tooling/userland/test-stage.py): PIANO_USERLAND_ROOT stands for /, pmset and logger come from PATH.
set -u
R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland
MARK=$STATE/pmset-defaults
PREFS=$R/Library/Preferences
BATTERY='sleep 5 displaysleep 5 hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0'
AC='sleep 0 displaysleep 15'

say() {
  echo "piano-pmset-defaults: $*"
  logger -t piano-pmset-defaults "$*" 2> /dev/null || true
}

prefs_sum() {   # the sha256 of powerd's settings files together, or "none"
  set -- "$PREFS"/com.apple.PowerManagement*.plist
  [ -e "$1" ] || { echo none; return; }
  cat "$@" | shasum -a 256 | cut -d' ' -f1
}

timer() {   # timer "Battery Power" "Display Sleep Timer": powerd's value for it, or nothing (not set for the source)
  for f in "$PREFS"/com.apple.PowerManagement*.plist; do
    [ -e "$f" ] || continue
    v=$(plutil -extract "$1.$2" raw -o - "$f" 2> /dev/null) && { printf '%s\n' "$v"; return 0; }
  done
  return 1
}

value() {   # value LINE KEY: the value an "applied KEY VALUE ..." state line holds for KEY ("?" left out; "": none)
  key=$2
  set -- ${1#applied }
  v=''
  while [ $# -ge 2 ] && [ "$1" != left ]; do
    [ "$1" = "$key" ] && v=$2
    shift 2
  done
  while [ $# -ge 1 ]; do
    [ "$1" = "$key" ] && v='?'
    shift
  done
  printf '%s\n' "$v"
}

# owned "Battery Power" LINE: powerd's two timers for the source are the ones this script wrote (LINE: the source's state line;
# none: nothing was written yet, so a timer there is the owner's). A value the owner changed: not ours, never touched again.
owned() {
  for key in sleep displaysleep; do
    case $key in sleep) k='System Sleep Timer' ;; displaysleep) k='Display Sleep Timer' ;; esac
    mine=$(value "$2" "$key")
    [ "$mine" != '?' ] || mine=''   # left out then: not set is still ours
    [ "$(timer "$1" "$k")" = "$mine" ] || return 1
  done
  return 0
}

state() {   # state battery: the source's line without its name, or ""
  [ -f "$MARK" ] || return 0
  grep "^$1 " "$MARK" | tail -1 | cut -d' ' -f2-
}

lines='' n=0
keep() {   # one state line, in order (no trailing newline until the file is written)
  if [ $n = 0 ]; then lines=$1; else lines="$lines
$1"; fi
  n=$((n + 1))
}

mkdir -p "$STATE"
custom=$(pmset -g custom 2> /dev/null)
report='' wrote=0
for source in battery ac; do
  case $source in battery) name='Battery Power' flag=-b list=$BATTERY ;; ac) name='AC Power' flag=-c list=$AC ;; esac
  line=$(state $source)
  case $line in skipped*) keep "$source $line"; continue ;; esac   # the owner's source: never touched, now or later
  section=$(printf '%s\n' "$custom" | awk -v s="$name:" '$0 == s {on = 1; next} /^[^ ]/ {on = 0} on')
  if [ -z "$section" ]; then
    report="$report; $name: not offered by pmset yet (pmset -g custom): tried again at the next boot"
    [ -z "$line" ] || keep "$source $line"
    continue
  fi
  if ! owned "$name" "$line"; then
    keep "$source skipped the owner's $name timers were there first"
    report="$report; $name: the owner's timers are set: left as they are"
    continue
  fi
  # the source's line as of now: the keys pmset lists with the value in force, the others left out. Written: only a key whose
  # value differs from the line's (already in powerd's settings). A key pmset refuses is left out of the line.
  new=applied set= kept= left= refused=
  set -- $list
  while [ $# -ge 2 ]; do
    if ! printf '%s\n' "$section" | grep -Eq "^ +$1 "; then
      left="$left $1"
    elif [ "$(value "$line" "$1")" = "$2" ]; then
      new="$new $1 $2"
      kept="$kept $1 $2"
    elif pmset "$flag" "$1" "$2" > /dev/null 2>&1; then
      new="$new $1 $2"
      set="$set $1 $2"
    else
      refused="$refused $1"
    fi
    shift 2
  done
  [ -z "$left" ] || new="$new left$left"
  [ -z "$set" ] || wrote=1
  keep "$source $new"
  [ -z "$set$refused" ] || report="$report; $name: set$set${kept:+ (already$kept)}${left:+; left out (not offered here):$left}${refused:+; pmset refused:$refused (tried again at the next boot)}"
done
if [ $wrote = 1 ]; then keep "prefs $(prefs_sum)"; else p=$(state prefs); [ -z "$p" ] || keep "prefs $p"; fi
if [ "$(cat "$MARK" 2> /dev/null)" != "$lines" ]; then
  [ -n "$lines" ] && printf '%s\n' "$lines" > "$MARK.new" && mv "$MARK.new" "$MARK"
fi
[ -z "$report" ] || say "${report#; }"
exit 0
