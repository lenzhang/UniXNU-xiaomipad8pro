#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# store-state.sh [UID]: the launchd jobs an App Store install goes through, read only (UID: the desktop user, default 501).
#
#   job DOMAIN LABEL on|off|held|unloaded|no-file
#     on        launchd offers its services (a job that runs on demand is on without a process)
#     off       launchd's override database disables it: a lookup fails at once
#     held      disabled, yet loaded: a lookup is accepted and may never be answered
#     unloaded  not disabled and not loaded: its session has not reached it, or something removed it
#     no-file   this macOS has no such job
#   apps ...  the line of piano-store-apps --check, when that program is installed
#   store-state: on=N off=N held=N unloaded=N no-file=N
#
# Exit status 0 when every job is on, 1 when one is off, held or unloaded, 75 when launchd did not answer. The labels come from
# macOS's own job files; the last group is what the entitlements of App Store.app, appstored and appstoreagent name besides.
# No account, app name, process argument or log is read.
set -u
R=${PIANO_USERLAND_ROOT:-}
U=${1:-501}
case "$U" in ''|*[!0-9]*) echo 'usage: store-state.sh [UID]' >&2; exit 64 ;; esac
APPS=$R/usr/local/libexec/piano-store-apps

SYSTEM='com.apple.appstored com.apple.storereceiptinstaller com.apple.installcoordinationd com.apple.appinstalld
com.apple.installd com.apple.system_installd com.apple.coreservices.launchservicesd com.apple.lsd
com.apple.nsurlsessiond_privileged:com.apple.nsurlsessiond com.apple.apsd com.apple.akd'
AGENTS='com.apple.appstoreagent com.apple.appstorecomponentsd com.apple.storekitagent com.apple.storeaccountd
com.apple.storedownloadd com.apple.storeassetd com.apple.storeuid com.apple.storelegacy com.apple.commerce
com.apple.amsaccountsd com.apple.amsondevicestoraged com.apple.accountsd com.apple.akd com.apple.nsurlsessiond'
NAMED_SYSTEM='com.apple.fairplayd com.apple.fairplaydeviceidentityd com.apple.mobileactivationd'
NAMED_AGENTS='com.apple.amsengagementd com.apple.ap.promotedcontentd'

on=0 off=0 held=0 unloaded=0 nofile=0
ask() { LC_ALL=C launchctl "$@" 2> /dev/null; }

domain() {   # DOMAIN DIRECTORY LABEL[:FILE]...   (FILE: where the job file is not named after its label)
  d=$1; files=$R/System/Library/$2; shift 2
  overrides=$(ask print-disabled "$d") || { echo "store-state: launchd does not answer for $d" >&2; exit 75; }
  for entry in "$@"; do
    l=${entry%%:*}
    if ask print "$d/$l" > /dev/null; then loaded=1; else loaded=0; fi
    disabled=$(printf '%s\n' "$overrides" | awk -v k="\"$l\"" '$1 == k {print ($3 ~ /^(true|disabled)/)}')
    if [ ! -f "$files/${entry#*:}.plist" ] && [ "$loaded" = 0 ]; then state=no-file; nofile=$((nofile + 1))
    elif [ "${disabled:-0}" = 1 ] && [ "$loaded" = 1 ]; then state=held; held=$((held + 1))
    elif [ "${disabled:-0}" = 1 ]; then state=off; off=$((off + 1))
    elif [ "$loaded" = 1 ]; then state=on; on=$((on + 1))
    else state=unloaded; unloaded=$((unloaded + 1)); fi
    echo "job $d $l $state"
  done
}

# shellcheck disable=SC2086 # the lists are words
domain system LaunchDaemons $SYSTEM $NAMED_SYSTEM
# shellcheck disable=SC2086
domain "gui/$U" LaunchAgents $AGENTS $NAMED_AGENTS
# LaunchServices answers per user: root asks inside the desktop user's session.
if [ ! -x "$APPS" ]; then :
elif [ "$(id -u)" = 0 ] && [ "$U" != 0 ]; then echo "apps $(launchctl asuser "$U" sudo -n -u "#$U" "$APPS" --check)"
else echo "apps $("$APPS" --check)"; fi
echo "store-state: on=$on off=$off held=$held unloaded=$unloaded no-file=$nofile"
[ $((off + held + unloaded)) = 0 ]
