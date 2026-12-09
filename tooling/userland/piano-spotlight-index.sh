#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-spotlight-index: the part of "Spotlight works on the installed system" that is ours (owner 2026-12-02). Once per boot it undoes
# the VM-era seed's launchd disable of the Spotlight indexers (stage-piano.sh's --disable-job put com.apple.metadata.mds, .index and
# .scan in the seed's disabled.plist; docs/boot-time.md section 4), so the indexers load. It writes no macOS setting of its own: since
# 2026-12-09 (defaults audit rows A20 and B1) it runs no `mdutil -i` at all. Whether a volume is indexed is macOS's and the owner's
# (System Settings > Siri & Spotlight, or `mdutil -i off|on VOLUME`); the earlier per-boot `mdutil -i on` for every volume that did not
# say "Indexing enabled" turned the owner's own `mdutil -i off` back on at the next boot on AC.
# Userland only, stock tools only (launchctl, mdutil, logger); nothing of macOS is replaced and no persistent override is ever written
# the other way (never a `launchctl disable`).
#
#   jobs   launchctl enable system/<label> for the three indexer labels, then launchctl bootstrap for one whose job file exists in
#          /System/Library/LaunchDaemons and which launchd has not loaded. enable persists in launchd's override database (the seed's
#          disable is cleared there); bootstrap starts it in the running system without a reboot. This part is the image's undo, not a
#          setting: once the seed no longer disables the indexers (B1: the seed is an input artifact, not in this tree) the unit becomes
#          a one-shot migration and goes.
#
# Kill switch: the file /private/var/db/piano-userland/spotlight-index/off makes a run change nothing.
# Until 2026-12-09 the unit also turned the volume flags on, deferred them on a battery boot to the marker init.deferred and let
# piano-battery-saver finish that. Nothing is deferred any more: a marker an earlier version left is dropped, never acted on.
# Modes (root): no argument = the boot run; --status (the labels', jobs' and volumes' states, no change; mdutil -s is a read).
# Installed by the userland pipeline (configs/userland.toml unit piano-spotlight-index) as
# /usr/local/libexec/piano-spotlight-index with /Library/LaunchDaemons/com.unixnu.piano-spotlight-index.plist.
set -u
R=${PIANO_USERLAND_ROOT:-}
D=$R/private/var/db/piano-userland/spotlight-index
DAEMONS=$R/System/Library/LaunchDaemons
LABELS='com.apple.metadata.mds com.apple.metadata.mds.index com.apple.metadata.mds.scan'
VOLUMES='/ /System/Volumes/Data'

say() {
  logger -t piano-spotlight-index "$*" 2>/dev/null
  [ -d "$D" ] && printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$D/log" 2>/dev/null
  return 0
}

enable_jobs() {
  for l in $LABELS; do
    if launchctl enable "system/$l" > /dev/null 2>&1; then
      say "jobs: $l enabled in launchd's override database"
    else
      say "jobs: $l: launchctl enable failed; left as it is"
      continue
    fi
    [ -f "$DAEMONS/$l.plist" ] || { say "jobs: $l: no job file in /System/Library/LaunchDaemons; nothing to load"; continue; }
    if launchctl print "system/$l" > /dev/null 2>&1; then
      say "jobs: $l already loaded"
    elif launchctl bootstrap system "$DAEMONS/$l.plist" > /dev/null 2>&1; then
      say "jobs: $l bootstrapped into the running system"
    else
      say "jobs: $l: bootstrap failed; it loads at the next boot (enabled)"
    fi
  done
}

case "${1:-}" in
  '') ;;
  --status)
    echo "kill switch $([ -e "$D/off" ] && echo on || echo off)"
    for l in $LABELS; do
      launchctl print "system/$l" > /dev/null 2>&1 && state=loaded || state=not-loaded
      echo "$l $state"
    done
    for v in $VOLUMES; do echo "$v: $(mdutil -s "$v" 2>/dev/null | tail -n 1 | tr -d '\t')"; done
    echo "== log"; tail -n "${2:-20}" "$D/log" 2>/dev/null
    exit 0 ;;
  *) echo 'usage: piano-spotlight-index [--status [N]]' >&2; exit 2 ;;
esac

if [ -e "$D/off" ]; then
  say "kill switch ($D/off): nothing changed"
  exit 0
fi
mkdir -p "$D" 2>/dev/null || { echo "piano-spotlight-index: cannot create $D" >&2; exit 1; }
enable_jobs
rm -f "$D/init.deferred" 2>/dev/null   # an earlier version's deferred init: the volume flags are not ours to turn on
say "done (pid $$): the Spotlight indexers enabled; the volumes' indexing flags not touched (macOS's and the owner's)"
