#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos image/{seed_settings.py,disabled-jobs,project-links.sh} at
# 8ba1bacd308cd8c9f370867ffa0f331450a854c4, adapted for Piano (NOTICE.full-updates-1227.md).
#
# piano-update-notices: no badge, notice or download for a macOS update. macOS updates need Apple's personalised boot, which this
# tablet cannot take: a new macOS comes with a new system image. com.apple.SoftwareUpdateNotificationManager, an agent of each
# account's session, decides on the badge and posts the notices, and softwareupdated downloads the update beforehand.
# softwareupdated itself keeps running: it also fetches XProtect's and the other security data. The App Store updates apps by its own
# service and its own preference (com.apple.commerce).
#
# PianoHelper runs this as root once per boot, on a new Data store and on an installed one alike:
#   - the software update settings, once per Data store. A stock Mac has these four keys set to true without anybody choosing it, so
#     the first run turns the two for macOS updates off whatever they say. What is set in System Settings afterwards stands.
#     AutomaticCheckEnabled is not among them: macOS 27 deletes it.
#   - the agent's override, for every account that has none. An override that is there stays, `launchctl enable` included.
set -u
JOB=com.apple.SoftwareUpdateNotificationManager
PREFS=/Library/Preferences/com.apple.SoftwareUpdate
DB=/private/var/db/com.apple.xpc.launchd
SEEDED=/private/var/db/piano-userland/update-settings-seeded

say() { /usr/bin/logger -t piano-update-notices "$*"; }

# set_key KEY true|false: through cfprefsd, every other key of the file kept.
set_key() {
  /usr/bin/defaults write "$PREFS" "$1" -bool "$2" || { say "$1: write failed"; return 1; }
  say "$1: $2"
}

seed_settings() {
  for key in AutomaticDownload AutomaticallyInstallMacOSUpdates; do
    [ "$(/usr/bin/defaults read "$PREFS" "$key" 2> /dev/null)" = 0 ] || set_key "$key" false || return 1
  done
  # Security data is on unless somebody turned it off.
  for key in ConfigDataInstall CriticalUpdateInstall; do
    /usr/bin/defaults read "$PREFS" "$key" > /dev/null 2>&1 || set_key "$key" true || return 1
  done
  : > "$SEEDED"
}

# An account's session reads its overrides from disabled.<uid>.plist when launchd creates it, and launchctl changes only the overrides
# of a domain that exists (gui/<uid> and user/<uid> share them). At boot, before anybody has logged in, the entry goes into the file.
silence() {
  file=$DB/disabled.$1.plist
  for domain in "gui/$1" "user/$1"; do
    /bin/launchctl print "$domain" > /dev/null 2>&1 || continue
    overrides=$(/bin/launchctl print-disabled "$domain") || return 1
    case $overrides in
      *"\"$JOB\" => enabled"* | *"\"$JOB\" => false"*) return 0 ;;
      *"\"$JOB\" => "*) ;;
      *)
        /bin/launchctl disable "$domain/$JOB" || return 1
        say "$domain/$JOB: disabled" ;;
    esac
    # A session that was there first has the agent loaded.
    if /bin/launchctl print "gui/$1/$JOB" > /dev/null 2>&1; then
      /bin/launchctl bootout "gui/$1/$JOB" || say "gui/$1/$JOB: stays loaded until the next login"
    fi
    return 0
  done
  /usr/libexec/PlistBuddy -c "Print :$JOB" "$file" > /dev/null 2>&1 && return 0
  /usr/libexec/PlistBuddy -c "Add :$JOB bool true" "$file" > /dev/null || return 1
  say "$JOB: disabled for uid $1 from its next login"
}

rc=0
[ -e "$SEEDED" ] || seed_settings || rc=1
for home in /Users/*; do
  uid=$(/usr/bin/stat -f %u "$home" 2> /dev/null) && [ "$uid" -ge 501 ] || continue
  silence "$uid" || { say "$JOB: uid $uid not changed"; rc=1; }
done
exit "$rc"
