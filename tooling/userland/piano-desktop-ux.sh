#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-desktop-ux: the safe desktop-UX daemons and agents, loaded unless disabled (owner 2026-12-02, Gates 5/6 of the
# 2026-12-02 Apple-ecosystem audit). On piano none of the jobs below is ever disabled by our policy — piano-boot-quiet's
# buckets do not list them, install.sh does not turn them off, no k27-deny-exec entry names them — they are simply never
# launched (absent from the pad2 daemon list). This unit gives them the stock-Mac treatment: launchctl bootstrap
# for one whose job file exists and which launchd has not loaded. Their job files carry no Disabled key, so a label launchd
# lists as disabled was switched off by somebody (launchctl disable) and stays off. Until 2026-12-27 every boot ran launchctl
# enable over that choice.
#
#   system LaunchDaemon (gamepads, REA Gate 5):
#     com.apple.GameController.gamecontrollerd  USB/BT gamepads (GCController); BT pads wait for Bluetooth bring-up
#   gui/UID LaunchAgents (Game Mode + Stage Manager / Notification Center / Focus, REA Gate 6):
#     com.apple.GamePolicyAgent                 Game Mode's policy agent (a gui agent, not a system daemon)
#     com.apple.WindowManager.agent             Stage Manager / Spaces — its plist file is com.apple.WindowManager.plist:
#                                               the live launchd label and the plist file name are not the same string
#     com.apple.usernoted                       Notification Center
#     com.apple.chronod                         Focus modes and the widgets core (owner policy: kept on, like weatherd)
#
# Each entry names its launchd label and its plist file separately (label:plist-stem): print addresses the label,
# bootstrap the exact plist path, so a label that differs from its file name (WindowManager) still resolves cleanly.
#
# All five are event-driven user-facing services with no idle timer of their own; the genuinely noisy or broken jobs
# (passd, mobileactivationd, xprotectd, fairplayd and the rest) stay where the policies have them
# (docs/userland.md, the boot quiet policy).
# A job whose plist is missing is skipped with a log line, never an error: the label list is what a stock macOS 27.x
# ships, and a system update that renames one must not fail the boot run.
# Kill switch: the file /private/var/db/piano-userland/desktop-ux/off makes a run change nothing.
# launchd loads the GUI agents itself at each login; here they are bootstrapped only when the GUI domain of UID (the tablet
# account, 501) already exists (a run while the owner is logged in).
# Modes (root): no argument = the boot run; --status (the labels' states, no change).
# Installed by the userland pipeline (configs/userland.toml unit piano-desktop-ux) as
# /usr/local/libexec/piano-desktop-ux with /Library/LaunchDaemons/com.unixnu.piano-desktop-ux.plist.
set -u
R=${PIANO_USERLAND_ROOT:-}
D=$R/private/var/db/piano-userland/desktop-ux
CLEAN_STAMP=$D/clean-desktop-v100
OSK_STAMP=$D/clean-osk-v110
NOCHOWN=${PIANO_USERLAND_NOCHOWN:-0}
[ -z "$R" ] || NOCHOWN=1
# label:plist-stem, one entry a line; the plist is $R/System/Library/LaunchDaemons/<stem>.plist (system) resp.
# $R/System/Library/LaunchAgents/<stem>.plist (gui)
SYSENTRIES='com.apple.GameController.gamecontrollerd:com.apple.GameController.gamecontrollerd'
GUIENTRIES='com.apple.GamePolicyAgent:com.apple.GamePolicyAgent
com.apple.WindowManager.agent:com.apple.WindowManager
com.apple.usernoted:com.apple.usernoted
com.apple.chronod:com.apple.chronod'
UXUID=${PIANO_DESKTOP_UX_UID:-501}

say() {
  logger -t piano-desktop-ux "$*" 2>/dev/null
  [ -d "$D" ] && printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$D/log" 2>/dev/null
  return 0
}

own_file() {   # path, uid, gid, mode
  chmod "$4" "$1" || return 1
  [ "$NOCHOWN" = 1 ] || chown "$2:$3" "$1" || return 1
}

ensure_dir() {   # dir, uid, gid, mode
  [ -d "$1" ] && return 0
  if [ "$NOCHOWN" = 1 ]; then install -d -m "$4" "$1"
  else install -d -o "$2" -g "$3" -m "$4" "$1"; fi
}

seed_clean_desktop_user() {   # uid, gid, home (relative to $R)
  prefs="$R$3/Library/Preferences"
  ensure_dir "$R$3/Library" "$1" "$2" 700 || return 1
  ensure_dir "$prefs" "$1" "$2" 700 || return 1

  lw="$prefs/com.apple.loginwindow.plist"
  tmp="$lw.piano-new"
  rm -f "$tmp"
  if [ -f "$lw" ]; then cp -p "$lw" "$tmp" || return 1
  else /usr/bin/plutil -create binary1 "$tmp" || return 1; fi
  /usr/bin/plutil -replace TALLogoutSavesState -bool NO "$tmp" &&
    /usr/bin/plutil -replace LoginwindowLaunchesRelaunchApps -bool NO "$tmp" &&
    own_file "$tmp" "$1" "$2" 600 && mv -f "$tmp" "$lw" || { rm -f "$tmp"; return 1; }

  gp="$prefs/.GlobalPreferences.plist"
  tmp="$gp.piano-new"
  rm -f "$tmp"
  if [ -f "$gp" ]; then cp -p "$gp" "$tmp" || return 1
  else /usr/bin/plutil -create binary1 "$tmp" || return 1; fi
  /usr/bin/plutil -replace NSQuitAlwaysKeepsWindows -bool NO "$tmp" &&
    own_file "$tmp" "$1" "$2" 600 && mv -f "$tmp" "$gp" || { rm -f "$tmp"; return 1; }

  # Keep Siri / Apple Intelligence background daemons idle unless the user explicitly enabled Siri.
  ap="$prefs/com.apple.assistant.support.plist"
  if [ ! -f "$ap" ]; then
    tmp="$ap.piano-new"
    rm -f "$tmp"
    /usr/bin/plutil -create binary1 "$tmp" &&
      /usr/bin/plutil -replace "Assistant Enabled" -bool NO "$tmp" &&
      own_file "$tmp" "$1" "$2" 600 && mv -f "$tmp" "$ap" || rm -f "$tmp"
  fi

  for bh in "$prefs"/ByHost/com.apple.loginwindow.*.plist; do
    [ -f "$bh" ] || continue
    case $bh in *.piano-new) continue ;; esac
    if /usr/bin/plutil -type TALAppsToRelaunchAtLogin "$bh" > /dev/null 2>&1; then
      tmp="$bh.piano-new"
      rm -f "$tmp"
      cp -p "$bh" "$tmp" &&
        /usr/bin/plutil -remove TALAppsToRelaunchAtLogin "$tmp" &&
        own_file "$tmp" "$1" "$2" 600 && mv -f "$tmp" "$bh" || { rm -f "$tmp"; return 1; }
    fi
  done

  if [ -z "$R" ] && launchctl print "gui/$1" > /dev/null 2>&1; then
    /usr/bin/sudo -u "#$1" /usr/bin/defaults write com.apple.loginwindow TALLogoutSavesState -bool false > /dev/null 2>&1 || true
    /usr/bin/sudo -u "#$1" /usr/bin/defaults write com.apple.loginwindow LoginwindowLaunchesRelaunchApps -bool false > /dev/null 2>&1 || true
    /usr/bin/sudo -u "#$1" /usr/bin/defaults write -g NSQuitAlwaysKeepsWindows -bool false > /dev/null 2>&1 || true
    /usr/bin/sudo -u "#$1" /usr/bin/defaults -currentHost delete com.apple.loginwindow TALAppsToRelaunchAtLogin > /dev/null 2>&1 || true
  fi
  say "uid $1: clean empty desktop defaults seeded (Resume/TAL off, relaunch list cleared)"
}

# One-time v1.0.0 clean-desktop seeding for installed/upgraded systems: turn off loginwindow TAL / Resume and clear queued
# relaunch apps once per install so upgrades open an empty desktop, while keeping any later choice the user makes.
seed_clean_desktop() {
  [ -e "$CLEAN_STAMP" ] && return 0
  users_dir="$R/private/var/db/dslocal/nodes/Default/users"
  [ -d "$users_dir" ] || return 0
  seeded=0
  failed=0
  for f in "$users_dir"/*.plist; do
    [ -f "$f" ] || continue
    u=$(/usr/bin/plutil -extract uid.0 raw -o - "$f" 2>/dev/null) || continue
    [ "$u" -ge 501 ] 2>/dev/null || continue
    h=$(/usr/bin/plutil -extract home.0 raw -o - "$f" 2>/dev/null) || continue
    case $h in ''|/var/empty|/private/var/empty) continue ;; esac
    [ -d "$R$h" ] || continue
    gid=$(/usr/bin/plutil -extract gid.0 raw -o - "$f" 2>/dev/null) || gid=20
    if seed_clean_desktop_user "$u" "$gid" "$h"; then
      seeded=$((seeded + 1))
    else
      say "uid $u: clean desktop seeding failed"
      failed=1
    fi
  done
  if [ "$seeded" -gt 0 ] && [ "$failed" -eq 0 ]; then
    : > "$CLEAN_STAMP"
  fi
}

remove_plist_keys() {   # plist, uid, gid, mode, keys...
  p=$1; u=$2; g=$3; m=$4; shift 4
  [ -f "$p" ] || return 0
  changed=0
  for k; do
    if /usr/bin/plutil -type "$k" "$p" > /dev/null 2>&1; then changed=1; break; fi
  done
  [ "$changed" = 1 ] || return 0
  tmp="$p.piano-new"
  rm -f "$tmp"
  cp -p "$p" "$tmp" || return 1
  for k; do
    if /usr/bin/plutil -type "$k" "$tmp" > /dev/null 2>&1; then
      /usr/bin/plutil -remove "$k" "$tmp" || { rm -f "$tmp"; return 1; }
    fi
  done
  own_file "$tmp" "$u" "$g" "$m" && mv -f "$tmp" "$p" || { rm -f "$tmp"; return 1; }
}

# One-time v1.1.0 upgrade cleanup: v1.0.0 used macOS's black Accessibility Keyboard at loginwindow and lock screen;
# PianoTouchKeyboard now serves all three. Clear lingering virtualKeyboardOnOff / AssistiveControl AccessibilityEnabled
# and loginwindow accessibilitySettings once so upgraded tablets never flash the old black keyboard, while preserving
# dwellEnabled, reduceTransparency and any later choice the user makes.
retire_legacy_osk() {
  [ -e "$OSK_STAMP" ] && return 0
  users_dir="$R/private/var/db/dslocal/nodes/Default/users"
  [ -d "$users_dir" ] || return 0
  seeded=0
  failed=0
  remove_plist_keys "$R/Library/Preferences/com.apple.loginwindow.plist" 0 0 644 accessibilitySettings || failed=1
  remove_plist_keys "$R/private/var/root/Library/Preferences/com.apple.universalaccess.plist" 0 0 600 \
    virtualKeyboardOnOff virtualKeyboardEnabledByAccessibility || failed=1
  remove_plist_keys "$R/private/var/root/Library/Preferences/com.apple.AssistiveControl.plist" 0 0 600 \
    AccessibilityEnabled || failed=1
  for f in "$users_dir"/*.plist; do
    [ -f "$f" ] || continue
    u=$(/usr/bin/plutil -extract uid.0 raw -o - "$f" 2>/dev/null) || continue
    [ "$u" -ge 501 ] 2>/dev/null || continue
    h=$(/usr/bin/plutil -extract home.0 raw -o - "$f" 2>/dev/null) || continue
    case $h in ''|/var/empty|/private/var/empty) continue ;; esac
    [ -d "$R$h" ] || continue
    gid=$(/usr/bin/plutil -extract gid.0 raw -o - "$f" 2>/dev/null) || gid=20
    seeded=$((seeded + 1))
    remove_plist_keys "$R$h/Library/Preferences/com.apple.universalaccess.plist" "$u" "$gid" 600 \
      virtualKeyboardOnOff virtualKeyboardEnabledByAccessibility || failed=1
    remove_plist_keys "$R$h/Library/Preferences/com.apple.AssistiveControl.plist" "$u" "$gid" 600 \
      AccessibilityEnabled || failed=1
    if [ -z "$R" ] && launchctl print "gui/$u" > /dev/null 2>&1; then
      /usr/bin/sudo -u "#$u" /usr/bin/defaults delete com.apple.universalaccess virtualKeyboardOnOff > /dev/null 2>&1 || true
      /usr/bin/sudo -u "#$u" /usr/bin/defaults delete com.apple.universalaccess virtualKeyboardEnabledByAccessibility > /dev/null 2>&1 || true
      /usr/bin/sudo -u "#$u" /usr/bin/defaults delete com.apple.AssistiveControl AccessibilityEnabled > /dev/null 2>&1 || true
    fi
  done
  if [ -z "$R" ] && [ "$seeded" -gt 0 ]; then
    /usr/bin/defaults delete /Library/Preferences/com.apple.loginwindow accessibilitySettings > /dev/null 2>&1 || true
    /usr/bin/defaults delete com.apple.universalaccess virtualKeyboardOnOff > /dev/null 2>&1 || true
    /usr/bin/defaults delete com.apple.universalaccess virtualKeyboardEnabledByAccessibility > /dev/null 2>&1 || true
    /usr/bin/defaults delete com.apple.AssistiveControl AccessibilityEnabled > /dev/null 2>&1 || true
  fi
  if [ "$seeded" -gt 0 ] && [ "$failed" -eq 0 ]; then
    : > "$OSK_STAMP"
    say "retired lingering v1.0.0 Accessibility Keyboard defaults (PianoTouchKeyboard serves login, lock and desktop)"
  fi
}

disabled() {   # domain, label. No answer counts as no: launchd itself refuses to bootstrap a disabled job
  launchctl print-disabled "$1" 2>/dev/null | grep -Fq "\"$2\" => disabled"
}

load_one() {   # domain, label, plist path
  [ -f "$3" ] || { say "$2: no job file at $3; skipped"; return 0; }
  launchctl print "$1/$2" > /dev/null 2>&1 && { say "$2 already loaded in $1"; return 0; }
  disabled "$1" "$2" && { say "$2: disabled in $1; left as it is"; return 0; }
  if launchctl bootstrap "$1" "$3" > /dev/null 2>&1; then
    say "$2 bootstrapped into $1"
  else
    say "$2: bootstrap into $1 failed; launchd loads it when the domain next starts"
  fi
}

state_of() {   # domain, label
  if launchctl print "$1/$2" > /dev/null 2>&1; then echo loaded
  elif disabled "$1" "$2"; then echo disabled
  else echo not-loaded; fi
}

apply() {
  for e in $SYSENTRIES; do
    load_one system "${e%%:*}" "$R/System/Library/LaunchDaemons/${e#*:}.plist"
  done
  for e in $GUIENTRIES; do
    l=${e%%:*}
    if launchctl print "gui/$UXUID" > /dev/null 2>&1; then
      load_one "gui/$UXUID" "$l" "$R/System/Library/LaunchAgents/${e#*:}.plist"
    else
      say "$l: no gui/$UXUID session; it loads at the next login"
    fi
  done
}

case "${1:-}" in
  '') ;;
  --status)
    echo "kill switch $( [ -e "$D/off" ] && echo on || echo off); gui uid $UXUID"
    for e in $SYSENTRIES; do
      l=${e%%:*}
      echo "$l $(state_of system "$l") (system)"
    done
    for e in $GUIENTRIES; do
      l=${e%%:*}
      echo "$l $(state_of "gui/$UXUID" "$l") (gui/$UXUID)"
    done
    echo "== log"; tail -n "${2:-20}" "$D/log" 2>/dev/null
    exit 0 ;;
  *) echo 'usage: piano-desktop-ux [--status [N]]' >&2; exit 2 ;;
esac

if [ -e "$D/off" ]; then
  say "kill switch ($D/off): nothing changed"
  exit 0
fi
mkdir -p "$D" 2>/dev/null || { echo "piano-desktop-ux: cannot create $D" >&2; exit 1; }
seed_clean_desktop
retire_legacy_osk
apply
say "done (pid $$): the desktop UX daemons and agents looked after (Game Mode, gamepads, Stage Manager, Notification Center, Focus)"
