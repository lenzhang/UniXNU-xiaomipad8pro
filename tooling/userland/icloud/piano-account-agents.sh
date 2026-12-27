#!/bin/sh
# shellcheck disable=SC3043 # local is supported by macOS sh and dash.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos image/{project-links.sh,disabled-jobs} at
# 8ba1bacd308cd8c9f370867ffa0f331450a854c4, adapted for Piano (NOTICE.md next to this file).
#
# piano-account-agents: iCloud's and Find My's agents are on in every account's session from its start. Run as root by PianoHelper
# once per boot. The Data seed of the virtual machine era switched them off in launchd's overrides of the first account.
#
# launchd reads an account's overrides from disabled.<uid>.plist when it creates the session, and launchctl can only change the
# overrides of a domain that exists. So the entry is written into that file before anybody logs in, and given to launchd as well
# when the session is already up. An app that is opened first thing then finds the services; given back after the login, it would
# keep a dead connection until the next one.
#
# The seed switched SEED off together, and nothing else ever did: a table with all five off is the seed's, any other table is the
# user's and stays. What is given back is recorded for each account before the first change, so a run that was cut is finished at the
# next boot, and a job the user switches off afterwards stays off. --rollback puts the seed's entries back for good.
set -u
umask 077
DB=/private/var/db/com.apple.xpc.launchd
STATE=/private/var/db/piano-userland/account-agents
SEED='com.apple.bird com.apple.mediastream.mstreamd com.apple.findmy.findmylocateagent com.apple.findmymacmessenger
com.apple.icloud.findmydeviced.findmydevice-user-agent'
# The seed's too, but given back by hand on one tablet: they do not tell whose table it is.
JOBS="com.apple.photolibraryd com.apple.cloudphotod $SEED"
tab=$(printf '\t')

say() { /usr/bin/logger -t piano-account-agents "$*"; }

entry() { /usr/libexec/PlistBuddy -c "Print :$2" "$DB/disabled.$1.plist" 2>/dev/null; }   # UID LABEL: true (off), false (on) or nothing

override() {   # UID LABEL true|false
  local file domain verb
  file=$DB/disabled.$1.plist
  case $(entry "$1" "$2") in
    "$3") ;;
    true|false) /usr/libexec/PlistBuddy -c "Set :$2 $3" "$file" >/dev/null || return 1 ;;
    *) /usr/libexec/PlistBuddy -c "Add :$2 bool $3" "$file" >/dev/null || return 1 ;;
  esac
  # gui/<uid> and user/<uid> share the overrides; either one means that launchd has read the file already.
  verb=enable; [ "$3" = false ] || verb=disable
  for domain in "gui/$1" "user/$1"; do
    /bin/launchctl print "$domain" >/dev/null 2>&1 || continue
    /bin/launchctl "$verb" "$domain/$2" || return 1
    [ "$domain" = "gui/$1" ] || return 0
    if /bin/launchctl print "$domain/$2" >/dev/null 2>&1; then
      [ "$3" = false ] || /bin/launchctl bootout "$domain/$2"
    elif [ "$3" = false ]; then
      /bin/launchctl bootstrap "$domain" "/System/Library/LaunchAgents/$2.plist" || say "$domain/$2: on; it loads at the next login"
    fi
    return 0
  done
}

record() {   # UID LABEL WORD
  /usr/bin/awk -F '\t' -v OFS='\t' -v label="$2" -v word="$3" '$1 == label { $2 = word } { print }' "$STATE/$1" > "$STATE/$1.new" &&
    /bin/mv -f "$STATE/$1.new" "$STATE/$1"
}

decide() {   # UID HOME: the record, one "LABEL<tab>open" for each job the seed has off; none for a table that is not the seed's
  local label old given=' '
  old="$2/Library/Application Support/com.unixnu.piano/icloud/restored.tsv"
  if [ -f "$old" ]; then
    # The login task of desk4 gave a part back as the user: LABEL, what it found, open|kept|restored|returned. A job it restored
    # that is off now was switched off since. After its --rollback, or where it kept what it found, nothing is due.
    given=$(/usr/bin/awk -F '\t' '$3 == "returned" { back = 1 } $3 == "open" { due = 1 }
      $3 == "restored" { due = 1; printf " %s ", $1 } END { exit back || !due }' "$old") || return 0
  else
    for label in $SEED; do [ "$(entry "$1" "$label")" = true ] || return 0; done
  fi
  for label in $JOBS; do
    case $given in *" $label "*) continue ;; esac
    [ "$(entry "$1" "$label")" != true ] || printf '%s\topen\n' "$label"
  done > "$STATE/$1.new" && /bin/mv -f "$STATE/$1.new" "$STATE/$1"
}

settle() {   # UID FROM WORD true|false: every job recorded as one of FROM gets the override and is recorded as WORD
  local label word failed=0
  while IFS=$tab read -r label word <&3; do
    case " $2 " in *" $word "*) ;; *) continue ;; esac
    if override "$1" "$label" "$4" && record "$1" "$label" "$3"; then say "uid $1: $label $3"
    else say "uid $1: $label could not be changed"; failed=1; fi
  done 3< "$STATE/$1"
  return "$failed"
}

case "${1:-}" in ''|--rollback) ;; *) echo 'usage: piano-account-agents [--rollback]' >&2; exit 64 ;; esac
/bin/mkdir -p "$STATE" || exit 1
# PianoHelper starts the boot tasks side by side, and piano-update-notices edits the same files: one at a time.
exec 9>> "${STATE%/*}/launchd-overrides.lock" && /usr/bin/lockf -s 9 || exit 1
rc=0
for home in /Users/*; do
  uid=$(/usr/bin/stat -f %u "$home" 2>/dev/null) && [ "$uid" -ge 501 ] || continue
  if [ -n "${1:-}" ]; then
    [ ! -f "$STATE/$uid" ] || settle "$uid" 'open restored' returned true || rc=1
    continue
  fi
  [ -f "$STATE/$uid" ] || decide "$uid" "$home" || rc=1
  [ ! -f "$STATE/$uid" ] || settle "$uid" open restored false || rc=1
done
exit "$rc"
