#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Select the renamed Aqua view agent during an interrupted startup hand-over.
# The first-login profile is the registration transaction: while it names the
# old bundled plist, that BTM registration is the runner; after it changes to
# the main-only/new-kit profile, the old registration is retired and this view
# job is the runner. Rollback uses the same rule in the opposite direction.
# A finished rollback keeps this view job for the accounts named in startup-kept:
# they have the task on, but the old bundled agent switched off in Login Items.
set -u
R=${PIANO_USERLAND_ROOT:-}
state=$R/private/var/db/piano-userland
old=$1
shift
case "$old" in
  com.unixnu.piano-osk-watch.plist|com.unixnu.piano-passd-policy.plist) ;;
  *) echo "piano-startup-aqua: unknown bundled agent $old" >&2; exit 64 ;;
esac
[ "$#" -gt 0 ] || exit 64
uid=$(/usr/bin/id -u) || exit 1
if /usr/bin/grep -qxF "agent $uid $old" "$state/startup-kept" 2>/dev/null; then exec "$@"; fi
if [ ! -f "$state/startup-handover" ]; then
  # The 92k layout (its supervisor is installed): the bundled agent runs for everybody else.
  if [ -f "$state/startup-kept" ] && [ -e "$R/usr/local/libexec/PianoSupport" ]; then exit 0; fi
  exec "$@"
fi
read -r direction session < "$state/startup-handover" || exit 1
case "$direction" in upgrade|rollback) ;; *) echo 'piano-startup-aqua: invalid hand-over journal' >&2; exit 1 ;; esac
profile=
fresh=0
for where in pending done failed; do
  file=$state/login-items/$where/$uid
  if [ -f "$file" ]; then
    # The installer opens the saved requests before its journal: one this account cannot read was queued since then, by the
    # layout the hand-over leads to.
    [ -r "$file" ] || { fresh=1; break; }
    if [ "$where" = failed ]; then profile=$(/usr/bin/tail -n +2 "$file"); else profile=$(/bin/cat "$file"); fi
    break
  fi
done
if [ "$fresh" = 1 ]; then
  if [ "$direction" = rollback ]; then registered=1; else registered=0; fi
elif [ -n "$profile" ]; then
  if printf '%s\n' "$profile" | /usr/bin/grep -qxF "$old"; then registered=1; else registered=0; fi
else
  # An interrupted upgrade starts with the bundled registration; an
  # interrupted rollback starts with the view registration. Never guess the
  # other way when no per-user profile has been durably written.
  [ "$direction" = upgrade ] && registered=1 || registered=0
fi
# A successful no-op is intentional: launchd must not retry beside the runner
# selected by the registration profile. The profile itself is changed by mv.
[ "$registered" -ne 0 ] || exec "$@"
exit 0
