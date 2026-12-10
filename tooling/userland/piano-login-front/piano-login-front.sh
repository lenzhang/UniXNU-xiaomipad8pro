#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-login-front: once at login, the Finder brought to the front. On the owner's Data the session could start with
# AccessibilityUIServer frontmost (an agent without menus), which keeps the menu bar off the screen until another app is activated
# (seen on the tablet 2026-11-13 01:38: the menu bar's windows offscreen with AccessibilityUIServer frontmost; activating the Finder
# put the menu bar back). Activating the Finder at login is what a normal login ends with anyway. LaunchServices only: no Apple
# events, so no automation prompt.
# After an install boot Apple's boot progress UI (the launchd job com.apple.InstallerProgress, the process "Installer Progress")
# is the session's only permitted front for about 8 s: a Finder activation inside that window is refused and the menu bar's item
# layer is never bound (2026-12-10). So the activation waits for that process to exit: never less than the 6 s of before, never
# more than 90 s after the Finder is up. Then the front application is read back and, unless it is the Finder, the activation is
# repeated twice. Every step is a line in the system log.
i=0
while [ $i -lt 90 ] && ! /usr/bin/pgrep -xq Finder; do sleep 1; i=$((i + 1)); done

progress_running() { /usr/bin/pgrep -xq 'Installer Progress' || /usr/bin/pgrep -xq InstallerProgress; }
log() { stamp=$(/bin/date '+%H:%M:%S'); /usr/bin/logger -t piano-login-front "piano-login-front: $stamp $*"; }

i=0
while [ $i -lt 90 ] && { [ $i -lt 6 ] || progress_running; }; do sleep 1; i=$((i + 1)); done
if progress_running; then
  log "the boot progress UI is still running ${i} s after the Finder came up: the wait for it timed out"
elif [ $i -gt 6 ]; then
  log "the Finder activation held back ${i} s until the boot progress UI exited"
fi

n=0
while [ $n -lt 3 ]; do
  n=$((n + 1))
  status=0
  /usr/bin/open -a Finder || status=$?
  sleep 2
  front=$(/usr/bin/lsappinfo front | /usr/bin/grep -m 1 'bundleID=')
  front=${front##* }
  if [ "$front" = 'bundleID="com.apple.finder"' ]; then
    log "attempt $n: open -a Finder exit $status; the Finder is the front application"
    exit 0
  fi
  log "attempt $n: open -a Finder exit $status; in front is ${front:-no application}, not the Finder"
  [ $n -lt 3 ] && sleep 3
done
log "3 attempts: the Finder is still not the front application, given up"
exit 0
