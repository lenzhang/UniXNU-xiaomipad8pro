#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos image/project-links.sh (972bd2b8372e9a31748e6fb1c43c2ed0f07f5545), adapted: NOTICE.md here.
# piano-setup-pages: once macOS is set up, every account goes straight to its desktop.
# Setup Assistant shows its pages again to a new account and after a change of macOS, and the one for the Apple Account does not
# let go while the tablet is online. It skips them if the managed preference below names them; macOS empties that folder at every
# start, but for a file with the uchg flag. Run once a boot by PianoHelper (docs/startup-jobs.md), so an updated tablet gets it too.
#   - Setup not finished (no .AppleSetupDone): Setup Assistant has to run, all of it. Nothing is written.
#   - Pages somebody else set (a file that is not ours, or a configuration profile for the same domain) are theirs. Our flagged
#     file would keep a profile's out, so it goes when one arrives.
# --remove: takes our file away (install.sh, when the kit no longer has this unit).
# Host tests: PIANO_USERLAND_ROOT stands for /; profiles, chflags and logger come from PATH.
set -u
umask 022   # Setup Assistant reads the file as the account
R=${PIANO_USERLAND_ROOT:-}
finished=$R/private/var/db/.AppleSetupDone
domain=com.apple.SetupAssistant.managed
pages="$R/Library/Managed Preferences/$domain.plist"
skip='<plist version="1.0"><dict><key>SkipSetupItems</key><array><string>All</string></array></dict></plist>'

say() {
  echo "piano-setup-pages: $*"
  logger -t piano-setup-pages "$*" 2> /dev/null || true
}
ours() { [ -f "$pages" ] && [ "$(cat "$pages")" = "$skip" ]; }
profile() { profiles show -type configuration -output stdout-xml 2> /dev/null | grep -qF "$domain"; }

case ${1:-} in
  '') why=
    if [ ! -e "$finished" ]; then why='setup is not finished'
    elif profile; then why='a configuration profile sets them'; fi ;;
  --remove) why='the unit is removed' ;;
  *) echo 'usage: piano-setup-pages [--remove]' >&2; exit 64 ;;
esac
if [ -n "$why" ]; then
  if ours; then
    chflags nouchg "$pages" && rm -f "$pages" || { say "$pages could not be removed"; exit 1; }
    say "Setup Assistant's pages are its own again: $why"
  fi
  exit 0
fi
if ! ours; then
  if [ -e "$pages" ]; then say 'the pages are set by somebody else: left alone'; exit 0; fi
  mkdir -p "${pages%/*}" && printf '%s\n' "$skip" > "$pages" || { say "$pages could not be written"; exit 1; }
  say 'accounts skip the pages of Setup Assistant'
fi
# Also on a file of ours that a power cut left without its flag. macOS may empty the folder just now: PianoHelper runs a failed step again.
chflags uchg "$pages" || { say "$pages could not be flagged"; exit 1; }
