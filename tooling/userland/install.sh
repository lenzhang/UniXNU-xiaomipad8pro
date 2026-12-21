#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-userland install.sh: puts the userland staged next to it (manifest.tsv, files/) in place on the tablet's macOS, as root
# (docs/userland.md section 5). tooling/userland/stage.py copies it into the Data seed with the files and adds
#   sh /private/var/piano/userland/install.sh --boot
# to the seed's boot job, so every boot from that seed runs it; a live update runs it with --live (docs/userland.md section 7).
#
#   install.sh [--boot|--live]   install what differs, load the jobs that are on, restart the loaded jobs whose files changed
#   install.sh --check           change nothing: every file against the manifest (sha256, owner, mode) and every job's state;
#                                exit status 1 on any difference
#
# Rules:
#   - A staged file whose sha256 is not the manifest's is not installed (a torn copy); its unit counts as failed.
#   - A file is replaced only when its bytes differ, by install -S (a new file renamed over the old one: a running program keeps
#     its pages). Owner and mode are set as the manifest says, also on an unchanged file.
#   - A job that is on (default_on in configs/userland.toml) is loaded (launchctl bootstrap) when it is not; when the owner turned
#     it off (launchctl disable), launchd refuses the bootstrap and it stays off. A job that is off has Disabled in its plist (written
#     by stage.py) and is never loaded here; `launchctl enable system/<label>` (an agent: gui/<uid>/<label>) turns it on for good.
#   - A loaded job whose files changed is restarted (kickstart -k; bootout, wait for exit, and bootstrap when its plist changed).
#   - Agents go to the console user's session. PianoSupport also updates every running Aqua session and the login window.
#     If a domain is absent, launchd starts the installed version when that session opens.
#   - A missing directory is made one level at a time, every level 0755 root:wheel (install -d -m 755 a/b/c sets c only; a and b took the
#     caller's umask: the layer apply runs with 077, which left v13.1y7's PianoMicNS.driver/ at 0700 and the HAL plug-in unreadable for
#     coreaudiod's driver service). Every directory of a plugin bundle (/Library/GPUBundles/<x>.bundle/..., /Library/Audio/Plug-Ins/HAL/
#     <x>.driver/..., /Library/PreferencePanes/<x>.prefPane/..., /Applications/PianoTabletSettings.app/...: from the bundle root down to the
#     file) is made 0755 root:wheel when it is not, also on an unchanged file;
#     --check reports such a directory.
#   - A receipt-tracked file dropped from the manifest is retired if unchanged.
#     A still-staged .bundle keeps its staged layout. Saved originals from partial retirement are restored when that bundle drops out.
#     A changed file within a signed bundle blocks retirement and leaves the prior receipt in place.
#   - Extra entries in a staged signed .bundle are moved to a private sibling quarantine before sealing the receipt.
#   - kind link (LT-B3, gpu/cryptex2): DEST is a symbolic link; the staged file holds its absolute target (no newline) and the
#     sha256 column is that target's. It is made as DEST.piano-link and renamed over DEST (mv -fh: a regular file there, ours or a
#     kept one, is replaced; a running program keeps its mapping). Set the link's owner and mode 0755 without following it.
#     --check verifies that metadata and compares the target string; a file row whose DEST is a symlink replaces the link.
#   - A file already there that this installer did not put in place (not in its receipt: the base seed's Metal plugin, an owner's
#     own file) is copied to $STATE/prev/<its path> before it is taken over (replaced, or adopted with the same bytes), once; when the
#     manifest no longer lists it, that copy is put back instead of the file being removed (docs/data-store.md section 9). A file
#     whose copy cannot be made is not taken over.
#   - piano-swap-vm (docs/swap.md) changes more than files: after the file receipt its step adds the APFS VM volume to the macOS
#     pool once (one attempt: Data not mounted, diskutil not answering or a volatile Data volume leaves it to the job, which
#     has the time); --check compares its record of this boot with the mount and vm.swapfileprefix; dropped from the manifest,
#     its fallback prefix of this boot is undone before its files go, and the volume stays.
# SIGHUP is ignored: run through the USB root shell, a restart of pianousb-shell ends that shell but not this script.
# Lines go to stdout (the boot job's: the kernel log with stderr-log=1), the system log (logger -t piano-userland) and
# /private/var/db/piano-userland/last.txt.
#
# Host tests (tooling/userland/test-stage.py): PIANO_USERLAND_ROOT is a directory standing for /, PIANO_USERLAND_NOCHOWN=1 leaves
# owners alone (a user cannot chown to root), launchctl and logger come from PATH.
# Match POSIX globbing and word splitting when invoked directly with zsh.
if [ -n "${ZSH_VERSION:-}" ]; then emulate sh; fi
set -u
trap '' HUP
MODE=${1:---boot}
case "$MODE" in --boot|--live|--check|--check-retirements) ;;
  *) echo "usage: install.sh [--boot|--live|--check|--check-retirements]" >&2; exit 2 ;; esac
R=${PIANO_USERLAND_ROOT:-}
HERE=$(cd "$(dirname "$0")" && pwd)
S=${PIANO_USERLAND_STAGE:-$HERE}
STATE=$R/private/var/db/piano-userland
NOCHOWN=${PIANO_USERLAND_NOCHOWN:-0}
TAB=$(printf '\t')
NL='
'
LOG=
FAILED=0
BUNDLE_FAILED=0
NATIVE_METAL_SYSTEM_BUNDLE='/Library/Application Support/MetalDrivers/NativeAdrenoMetal.bundle'
CHANGED=' '
PLIST_CHANGED=' '
PASSD_KEEP=0
PASSD=/usr/local/libexec/piano-passd-policy
LOGIN_JOB_DIR=/Applications/PianoMonitor.app/Contents/Library/LaunchAgents
PASSD_AGENT=$LOGIN_JOB_DIR/com.unixnu.piano-passd-policy.plist
FIRST_LOGIN=/usr/local/libexec/piano-first-login
MONITOR_BUNDLE_ID=com.unixnu.piano-monitor
USER_APP_RECEIPT=$STATE/retired-user-apps.tsv
BOOT_QUIET_KEEP=0
BOOT_QUIET_LABEL=com.unixnu.piano-boot-quiet
BOOT_QUIET=/usr/local/libexec/piano-boot-quiet.sh
BOOT_QUIET_DAEMON=/Library/LaunchDaemons/$BOOT_QUIET_LABEL.plist
SWAP_VM=/usr/local/libexec/piano-swap-vm
SWAP_VM_LABEL=com.unixnu.piano-swap-vm
SWAP_VM_DAEMON=/Library/LaunchDaemons/$SWAP_VM_LABEL.plist
STARTUP_LIST=/usr/local/libexec/piano-startup-retired.tsv
STARTUP_BIN=/usr/local/libexec/PianoSupport
STARTUP_BACKUP=$STATE/startup-legacy
STARTUP_RESTART=$STATE/startup-restart
STARTUP_TRANSITION=$R/Library/Preferences/com.unixnu.piano.startup-transition
STARTUP_CHOICES=$R/Library/Preferences/com.unixnu.piano.startup-migrated
STARTUP_SYSTEM=com.unixnu.piano-system-support
STARTUP_AQUA=com.unixnu.piano-session-support
STARTUP_LOGINWINDOW=com.unixnu.piano-loginwindow-support
MONITOR_APP=/Applications/PianoMonitor.app

# piano-swap-vm's step in the installer's root. A host test (NOCHOWN 1: a scratch root, a user who is not root) also
# hands it the test's commands; on the tablet the step takes its own. It prints the step's line and returns its status.
swap_vm() {
  if [ "$NOCHOWN" = 1 ]; then
    PIANO_SWAPVM_ROOT=$R PIANO_SWAPVM_PATH=$PATH PIANO_SWAPVM_ASROOT=1 PIANO_SWAPVM_WAIT=0 sh "$R$SWAP_VM" "$1"
  else
    PIANO_SWAPVM_ROOT=$R PIANO_SWAPVM_WAIT=0 sh "$R$SWAP_VM" "$1"
  fi
}

# The passd policy changes persistent launchd state as well as files. Revert it
# BEFORE removing either of its files. A failed revert retains the whole unit
# and its receipt, including when gui/501 is absent, for a safe retry at login.
passd_revert() {
  [ -f "$STATE/receipt.tsv" ] || return 0
  want=$(awk -F '\t' -v p="$PASSD" '$9 == p {print $7}' "$STATE/receipt.tsv")
  [ -n "$want" ] || return 0
  if ! placed file "$R$PASSD" "$want"; then
    say 'passd policy: rollback helper missing or changed; unit and receipt kept'; return 1
  fi
  sh "$R$PASSD" --remove
}

boot_quiet_revert() {
  # Block automatic apply across reboot while a failed retirement is pending.
  quiet_state=$STATE/boot-quiet
  if ! safe_parents /private/var/db/piano-userland/boot-quiet/retiring ||
     ! mkdir -p "$quiet_state" || ! chmod 700 "$quiet_state" ||
     [ -L "$quiet_state/retiring" ] || ! : > "$quiet_state/retiring"; then
    say 'boot quiet: could not record retirement; policy and files kept'
    return 1
  fi
  # Stop the waiter before reverting its policy, including a pre-login apply.
  if ! quiet_unload=$(bootout_if_loaded "system/$BOOT_QUIET_LABEL" 2>&1); then
    say "boot quiet: could not unload the job; policy and files kept: $quiet_unload"
    return 1
  fi
  if [ ! -f "$quiet_state/receipt.tsv" ] && [ ! -f "$quiet_state/powernap.orig" ] &&
     [ ! -f "$quiet_state/policy.lock" ]; then return 0; fi
  if ! safe_parents "$BOOT_QUIET" || ! placed file "$R$BOOT_QUIET" "$1"; then
    say 'boot quiet: rollback helper missing or changed; policy and files kept'
    return 1
  fi
  sh "$R$BOOT_QUIET" --rollback
}

say() {
  echo "piano-userland: $*"
  logger -t piano-userland "$*" 2> /dev/null || true
  LOG="$LOG$*
"
}

write_last_log() {
  { date -u '+%Y-%m-%dT%H:%M:%SZ' 2> /dev/null; printf '%s' "$LOG"; } > "$STATE/last.txt.new" &&
    mv -f "$STATE/last.txt.new" "$STATE/last.txt"
}

sum() {
  if command -v shasum > /dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
  elif command -v openssl > /dev/null 2>&1; then openssl dgst -sha256 -r "$1" | cut -d' ' -f1
  else echo unknown; fi
}

# lsum LINK: the sha256 of a symbolic link's target string (what a link row's sha256 column holds); "none" when LINK is not a link
lsum() {
  [ -L "$1" ] || { echo none; return; }
  # Preserve trailing newlines in the target itself. Strip readlink's one output newline.
  lt=$(readlink "$1" && printf '.') || return 1
  lt=${lt%.}
  lt=${lt%"$NL"}
  if command -v shasum > /dev/null 2>&1; then printf '%s' "$lt" | shasum -a 256 | cut -d' ' -f1
  elif command -v openssl > /dev/null 2>&1; then printf '%s' "$lt" | openssl dgst -sha256 -r | cut -d' ' -f1
  else echo unknown; fi
}

# placed KIND DEST WANT: 0 when DEST is in place as the row says (a link with that target; a regular file, not a link, with those bytes)
placed() {
  if [ "$1" = link ]; then [ -L "$2" ] && [ "$(lsum "$2")" = "$3" ]
  else [ -f "$2" ] && [ ! -L "$2" ] && [ "$(sum "$2")" = "$3" ]; fi
}

valid_rows() {
  awk -F '\t' '
    function path(s) {
      sub(/^(files\/[a-z0-9-]+(\/pad-install)?)?\/Library\/Application Support\/MetalDrivers\/NativeAdrenoMetal\.bundle\//, "/NativeAdrenoMetal.bundle/", s)
      return s ~ /^[A-Za-z0-9._+@\/-]+$/ && s !~ /(^|\/)\.{1,2}(\/|$)|\/\/|\/$/
    }
    /^#/ || /^$/ { next }
    NF != 10 || $1 !~ /^[a-z0-9][a-z0-9-]*$/ || $2 !~ /^(file|link|daemon|agent)$/ || $3 !~ /^[01]$/ ||
      $4 !~ /^0[0-7][0145][0145]$/ || $5 !~ /^[a-z_][a-z0-9_]*$/ || $6 !~ /^[a-z_][a-z0-9_]*$/ ||
      length($7) != 64 || $7 ~ /[^0-9a-f]/ || !path($8) || (index($8, "files/" $1 "/") != 1 &&
        !(($2 == "agent" || $2 == "daemon") && $8 == "files/pad-install" $9 &&
          $9 == "/Library/" ($2 == "agent" ? "LaunchAgents/" : "LaunchDaemons/") $10 ".plist")) ||
      !path($9) || $9 !~ /^\/(usr\/local\/|Library\/|Applications\/|private\/var\/(piano\/(bluetooth-path1|npu-dsp|direct-pure)|ngpu\/(addons|app-library))\/)/ ||
      $10 !~ /^[A-Za-z0-9._+-]+$/ || seen[tolower($9)]++ { bad = 1 }
    END { exit bad }' "$1"
}

fingerprint() {
  if [ -L "$1" ]; then printf 'link %s\n' "$(lsum "$1")"
  elif [ -f "$1" ]; then printf 'file %s\n' "$(sum "$1")"
  else return 1; fi
}

# The owner and mode a file has: "user:group mode" (mode in octal, as the manifest writes it, e.g. 0755).
has() {
  stat -f '%Su:%Sg 0%Lp' "$1" 2> /dev/null
}

loginwindow_domain() {
  local print_rc=0
  LC_ALL=C launchctl print gui/0 >/dev/null 2>&1 || print_rc=$?
  # Some launchd versions refuse to print the LoginWindow domain even when
  # bootstrap can reach it. Try it when the console is still owned by root.
  case "$print_rc" in
    0) echo gui/0 ;;
    125) if [ "$(stat -f %u "$R/dev/console" 2>/dev/null)" = 0 ]; then echo gui/0; fi ;;
  esac
  return 0
}

domain_of() {   # domain_of KIND: system, gui/<uid> of the console user, or nothing (an agent with nobody logged in)
  if [ "$1" = daemon ]; then echo system; return; fi
  case "${2:-}" in
    com.unixnu.piano-osk-watch-loginwindow|com.unixnu.piano-rotated-loginwindow|"$STARTUP_LOGINWINDOW")
      loginwindow_domain
      return ;;
  esac
  u=$(stat -f %u "$R/dev/console" 2> /dev/null || echo 0)
  if [ "$u" != 0 ]; then echo "gui/$u"
  elif [ "${2:-}" = com.unixnu.piano-osk-watch ]; then
    loginwindow_domain   # already at LoginWindow during first install
  fi
}

loaded() { launchctl print "$1/$2" > /dev/null 2>&1; }

local_login_accounts() {
  [ -n "$R" ] || dscl . -list /Users UniqueID
}

# Include the login window, the default account, the console user, and other local accounts.
retirement_gui_domains() {
  {
    printf '%s\n' gui/0 gui/501
    domain_of agent "$1"
    printf '%s\n' "$2" | awk '$NF ~ /^[0-9]+$/ && $NF >= 501 && $NF < 60000 {printf "gui/%d\n", $NF}'
  } | awk 'NF && !seen[$0]++'
}

startup_gui_candidates() {
  local accounts processes
  accounts=$(local_login_accounts) || return 1
  # Fast-switched local users and logged-in directory users may both be
  # absent from /dev/console. Probe only UIDs that can have an Aqua domain.
  processes=
  if [ -z "$R" ]; then processes=$(/bin/ps -axo uid=) || return 1; fi
  {
    printf '%s\n' gui/0 gui/501
    domain_of agent "$STARTUP_AQUA"
    printf '%s\n' "$accounts" "$processes" | awk '$NF ~ /^[0-9]+$/ && $NF >= 501 {print "gui/" $NF}'
  } | awk 'NF && !seen[$0]++'
}

startup_aqua_domains() {
  local candidates domain rc detail
  candidates=$(startup_gui_candidates) || return 1
  for domain in $candidates; do
    [ "$domain" != gui/0 ] || continue
    rc=0
    detail=$(LC_ALL=C launchctl print "$domain" 2>&1) || rc=$?
    if [ "$rc" -eq 0 ]; then
      printf '%s\n' "$domain"
    elif ! launchctl_print_absent "$rc" "$detail"; then
      return 1
    fi
  done
}

launchctl_print_absent() {
  case "$1:$2" in
    3:*|113:*|125:*|*"Could not find service "*|*"Could not find domain "*|*"Domain does not support specified action"*) return 0 ;;
    *) return 1 ;;
  esac
}

# bootout_if_loaded SERVICE [PLIST]: the optional path identifies a loose Aqua job.
bootout_if_loaded() {
  local out rc bootout_path bootout_error bootout_wait
  rc=0
  out=$(LC_ALL=C launchctl print "$1" 2>&1) || rc=$?
  if [ "$rc" -ne 0 ]; then
    launchctl_print_absent "$rc" "$out" && return 0
    printf '%s\n' "$out" >&2
    return 1
  fi
  if [ "$#" -eq 2 ]; then
    bootout_path=$(printf '%s\n' "$out" | awk '$1 == "path" && $2 == "=" {print $3; exit}')
    [ "$bootout_path" = "$2" ] || return 0
  fi
  # A one-shot job may exit between print and bootout. Verify the final state
  # even when bootout reports ESRCH or returns successfully.
  bootout_error=$(LC_ALL=C launchctl bootout "$1" 2>&1 >/dev/null)
  bootout_wait=$(wait_for_bootout "$1") && return 0
  printf '%s\n' "${bootout_error:+$bootout_error: }$bootout_wait"
  return 1
}

# launchd can keep the old instance registered after bootout returns.
wait_for_bootout() {
  local print_rc
  elapsed=0
  while :; do
    if detail=$(LC_ALL=C launchctl print "$1" 2>&1 >/dev/null); then
      if [ "$elapsed" -eq 10 ]; then
        printf 'previous instance still present after waiting 10 s\n'
        return 1
      fi
    else
      print_rc=$?
      launchctl_print_absent "$print_rc" "$detail" && return 0
      printf 'could not confirm the previous instance exited (launchctl print exit %s%s)\n' "$print_rc" "${detail:+: $detail}"
      return 1
    fi
    sleep 1
    elapsed=$((elapsed + 1))
  done
}

# Check every candidate domain before retiring a receipt-tracked agent.
bootout_receipt_agent() {
  local accounts domains gui detail
  accounts=$(local_login_accounts) ||
    { say "$1: could not enumerate local login accounts"; return 1; }
  domains=$(retirement_gui_domains "$2" "$accounts")
  for gui in $domains; do
    if ! detail=$(bootout_if_loaded "$gui/$2" 2>&1); then
      say "$1: rollback bootout in $gui failed: $detail"
      return 1
    fi
  done
}

# launchd may still be completing the removal when the label first disappears.
bootstrap_after_bootout() {
  local bootstrap_rc
  retries=0
  while :; do
    detail=$(LC_ALL=C launchctl bootstrap "$@" 2>&1 >/dev/null) && return 0
    bootstrap_rc=$?
    case "$bootstrap_rc:$detail" in
      5:*|36:*|*"In progress"*|*"in progress"*|*"Input/output error"*|*EIO*)
        if [ "$retries" -lt 3 ]; then
          sleep 1
          retries=$((retries + 1))
          continue
        fi ;;
    esac
    printf 'launchctl bootstrap exit %s after %s retries%s\n' "$bootstrap_rc" "$retries" "${detail:+: $detail}"
    return "$bootstrap_rc"
  done
}

ours() { [ -f "$STATE/receipt.tsv" ] && cut -f9 "$STATE/receipt.tsv" | grep -qxF "$1"; }

safe_parents() {
  parent=${1%/*}
  while [ -n "$parent" ]; do
    [ ! -L "$R$parent" ] || return 1
    parent=${parent%/*}
  done
}

# keep DEST DST: before the first take-over of a file this installer did not put in place, a copy of it in $STATE/prev/DEST (cp -p:
# its owner, mode and times). Never replaced once made: it is the file of before.
keep() {
  [ -e "$2" ] || [ -L "$2" ] || return 0
  ! ours "$1" || return 0
  saved=$STATE/prev$1
  stamp=$STATE/prev-sha256$1
  before=$(fingerprint "$2") || return 1
  case "$before" in *unknown|*' ') return 1 ;; esac
  if [ -e "$saved" ] || [ -L "$saved" ]; then
    kept=$(fingerprint "$saved") || return 1
    if [ -f "$stamp" ]; then [ "$(cat "$stamp")" = "$kept" ] && return 0; return 1; fi
    [ "$kept" = "$before" ] || return 1
  else
    [ ! -e "$stamp" ] || return 1
    if [ -L "$2" ]; then cpflags=-pPR; else cpflags=-p; fi
    mkdir -p "$(dirname "$saved")" && cp $cpflags "$2" "$saved.new" &&
      [ "$(fingerprint "$saved.new")" = "$before" ] && mv -fh "$saved.new" "$saved" || return 1
  fi
  mkdir -p "$(dirname "$stamp")" && printf '%s\n' "$before" > "$stamp.new" && mv -fh "$stamp.new" "$stamp" || return 1
  say "$1: the file in place was not installed by this installer: kept as $STATE/prev$1 (back when the manifest drops it)"
}

disabled() { launchctl print-disabled "$1" 2> /dev/null | grep -Eq "\"$2\" => (disabled|true)"; }

# mkdirs DIR: DIR and every missing parent, one level at a time, each 0755 (root:wheel)
mkdirs() {
  [ -d "$1" ] && return 0
  mkdirs "$(dirname "$1")" || return 1
  if [ "$NOCHOWN" = 1 ]; then install -d -m 755 "$1"; else install -d -o root -g wheel -m 755 "$1"; fi
}

# bundle_dirs DEST: the directories of DEST's plugin bundle, from DEST's parent up to the bundle root (none outside a bundle)
bundle_dirs() {
  case "$1" in /Library/GPUBundles/*.bundle/*|/Library/Audio/Plug-Ins/HAL/*.driver/*|/Library/PreferencePanes/*.prefPane/*|/Applications/PianoTabletSettings.app/*|/Applications/PianoMonitor.app/*) ;; *) return 0 ;; esac
  bd=$(dirname "$1")
  while [ "$bd" != / ]; do
    echo "$bd"
    case "${bd##*/}" in *.bundle|*.driver|*.prefPane|PianoTabletSettings.app|PianoMonitor.app) return 0 ;; esac
    bd=$(dirname "$bd")
  done
}

# bundle_fix DEST: every directory of DEST's plugin bundle 0755 root:wheel (repaired and logged; --check: reported). 1 when one is not.
bundle_fix() {
  bf=0
  while IFS= read -r bdir; do
    [ -n "$bdir" ] && [ -d "$R$bdir" ] || continue
    if [ "$NOCHOWN" = 1 ]; then bnow=$(has "$R$bdir" | cut -d' ' -f2); bexp=0755
    else bnow=$(has "$R$bdir"); bexp='root:wheel 0755'; fi
    [ "$bnow" = "$bexp" ] && continue
    if [ "$MODE" = --check ]; then say "$bdir: $bnow, a plugin bundle directory is $bexp"; bf=1; continue; fi
    if [ "$NOCHOWN" = 1 ]; then chmod 755 "$R$bdir"; else chown root:wheel "$R$bdir" && chmod 755 "$R$bdir"; fi ||
      { say "$bdir: could not be made $bexp"; bf=1; continue; }
    say "$bdir: directory $bnow -> $bexp (a plugin bundle directory)"
  done <<EOF
$(bundle_dirs "$1")
EOF
  return "$bf"
}

staged_signed_bundles() {
  awk -F '\t' '!/^#/ && $2 == "file" && match(tolower($9), /\.bundle\/contents\/_codesignature\/coderesources$/) {
    root=substr($9, 1, RSTART+length(".bundle")-1)
    if (!seen[tolower(root)]++) roots[++count]=root
  }
  END {
    for (i=1; i<=count; i++) {
      # An outer staged seal already covers its nested bundle entries.
      parent=tolower(roots[i])
      while (sub(/\/[^\/]+$/, "", parent) && !seen[parent]) {}
      if (!seen[parent]) print roots[i]
    }
  }' "$S/manifest.tsv"
}

verify_bundle_seal() {
  if ! safe_parents "$1/Contents" || ! /usr/bin/codesign --verify --deep --strict "$R$1"; then
    say "$1: bundle seal verification failed; prior receipt kept"
    FAILED=1
    BUNDLE_FAILED=1
  fi
}

verify_bundle_seals() {
  while IFS= read -r signed_bundle; do
    [ -n "$signed_bundle" ] && verify_bundle_seal "$signed_bundle"
  done <<EOF
$SIGNED_BUNDLES
EOF
  # The system bundle can also exist in the base independently of the staged overlay.
  case "$NL$SIGNED_BUNDLES$NL" in *"$NL$NATIVE_METAL_SYSTEM_BUNDLE$NL"*) return ;; esac
  if [ -e "$R$NATIVE_METAL_SYSTEM_BUNDLE" ] || [ -L "$R$NATIVE_METAL_SYSTEM_BUNDLE" ]; then
    verify_bundle_seal "$NATIVE_METAL_SYSTEM_BUNDLE"
  fi
}

# Move a whole unmatched subtree, without following links or overwriting an earlier quarantine.
move_bundle_extra() {
  local relative outer parent saved
  relative=${1#"$R$bundle/"}
  if [ -z "$quarantine" ]; then
    outer=${bundle%%.[bB][uU][nN][dD][lL][eE]/*}
    parent=$R${outer%/*}/.piano-bundle-quarantine
    [ ! -L "$parent" ] && { [ -d "$parent" ] || mkdir -m 700 "$parent"; } || return 1
    quarantine=$(mktemp -d "$parent/${bundle##*/}.XXXXXXXX") || return 1
    quarantine_device=$(stat -f %d "$quarantine") || return 1
  fi
  saved=$quarantine/$relative
  # mv can fall back to copy-and-remove across volumes. Quarantine requires a rename.
  [ "$(stat -f %d "$1")" = "$quarantine_device" ] && mkdir -p "${saved%/*}" &&
    mv -fh "$1" "$saved" || return 1
  say "${1#"$R"}: quarantined unmanifested bundle entry at ${saved#"$R"}"
}

walk_bundle_extras() {
  local entry relative
  for entry in "$1"/* "$1"/.[!.]* "$1"/..?*; do
    [ -e "$entry" ] || [ -L "$entry" ] || continue
    relative=${entry#"$R$bundle/"}
    case "$relative" in
      *"$NL"*) ;; # Manifest paths cannot contain newlines.
      *)
        if [ -d "$entry" ] && [ ! -L "$entry" ]; then
          case "$layout" in *"$NL$relative/$NL"*)
            walk_bundle_extras "$entry" || return 1
            continue ;;
          esac
        else
          case "$layout" in *"$NL$relative$NL"*) continue ;; esac
        fi ;;
    esac
    if ! move_bundle_extra "$entry"; then
      say "${entry#"$R"}: could not quarantine unmanifested bundle entry; prior receipt kept"
      return 1
    fi
  done
}

quarantine_bundle_extras() {
  local bundle layout quarantine quarantine_device rows
  # Before payload writes, receipt and pending members are still managed by the retirement/recovery pass.
  # After retirement, only the staged layout belongs inside the sealed bundle.
  if [ "$1" = before-install ]; then
    set --
    for rows in receipt.tsv pending.tsv; do
      [ ! -f "$STATE/$rows" ] || set -- "$@" "$STATE/$rows"
    done
  else
    set --
  fi
  while IFS= read -r bundle; do
    [ -n "$bundle" ] || continue
    safe_parents "$bundle/Contents" || { say "$bundle: symbolic link in bundle path; prior receipt kept"; return 1; }
    [ -d "$R$bundle" ] || continue
    layout=$(awk -F '\t' -v prefix="$bundle/" '!/^#/ && index($9, prefix) == 1 {
      path=substr($9, length(prefix)+1)
      print path
      while (sub(/\/[^\/]+$/, "", path)) print path "/"
    }' "$S/manifest.tsv" "$@") || return 1
    layout=$NL$layout$NL
    quarantine=
    walk_bundle_extras "$R$bundle" || return 1
  done <<EOF
$SIGNED_BUNDLES
EOF
}

check_bundle_retirements() {
  [ -f "$STATE/receipt.tsv" ] || return 0
  retirements=$(awk -F '\t' 'FILENAME == ARGV[1] { keep[tolower($9)]=1; next }
    !/^#/ && tolower($9) ~ /\.bundle\// && !keep[tolower($9)] { print $2 "\t" $7 "\t" $9 }' \
    "$S/manifest.tsv" "$STATE/receipt.tsv") ||
    { say 'could not check signed-bundle retirements; prior receipt kept'; FAILED=1; return 1; }
  while IFS=$TAB read -r kind want dest; do
    [ -n "$dest" ] || continue
    if ! safe_parents "$dest" ||
       { { [ -e "$R$dest" ] || [ -L "$R$dest" ]; } && ! placed "$kind" "$R$dest" "$want"; }; then
      say "$dest: changed signed-bundle retirement refused; prior receipt kept"
      FAILED=1
    fi
  done <<EOF
$retirements
EOF
  return "$FAILED"
}

# Stage publication takes the same lock as receipt updates. Read the manifest only after acquiring it.
if [ "$MODE" != --check ]; then
  safe_parents /private/var/db/piano-userland && [ ! -L "$STATE" ] || { say 'installer state has a symbolic link in its path'; exit 1; }
  mkdir -p "$STATE" || exit 1
  if [ "${PIANO_USERLAND_LOCK_HELD:-}" != "$STATE/install.lock" ]; then
    exec 9>> "$STATE/install.lock"
  fi
  /usr/bin/lockf -s -t 0 9 || { say 'installer state is unavailable or another install is active'; exit 1; }
fi
[ -f "$S/manifest.tsv" ] || { say "no manifest at $S/manifest.tsv"; exit 1; }
valid_rows "$S/manifest.tsv" || { say 'manifest has malformed or duplicate rows'; exit 1; }
SIGNED_BUNDLES=$(staged_signed_bundles) || exit 1
# Use the outermost .bundle and preserve the manifest's path spelling.
STAGED_BUNDLES=$(LC_ALL=C awk -F '\t' '!/^#/ && match($9, /\.[bB][uU][nN][dD][lL][eE]\//) {
  root=substr($9, 1, RSTART+RLENGTH-2)
  if (!seen[root]++) print root
}' \
  "$S/manifest.tsv") || exit 1

in_staged_bundle() {
  local bundle
  while IFS= read -r bundle; do
    [ -n "$bundle" ] || continue
    case "$1" in "$bundle"/*) return 0 ;; esac
  done <<EOF
$STAGED_BUNDLES
EOF
  return 1
}

# A persistent policy and its rollback require both files from one coherent unit.
policy_unit_on() {
  awk -F '\t' -v unit="$1" -v helper="$2" -v job="$3" -v kind="$4" -v consolidated="$5" '
  # An excluded passd service still has its inactive resource in the app seal.
  unit == "piano-passd-policy" && $1 == "piano-monitor-app" && $9 == job && $2 == "file" && $3 == 0 && $10 == "-" {next}
  $1 == unit || $9 == helper || $9 == job {
    if (NF != 10 || $1 != unit || $3 !~ /^[01]$/ || $5 != "root" || $6 != "wheel")
      bad = 1
    if ($9 == helper && $2 == "file" && $4 == "0755" && $10 == "-") {
      helpers++; on = $3
    } else if ($9 == job && $2 == kind && $4 == "0644" && ((kind == "file" && $10 == "-") || (kind != "file" && $10 == "com.unixnu." unit))) {
      jobs++; job_on = $3
    } else bad = 1
  }
  END {
    if (bad || ((helpers || jobs) && (helpers != 1 ||
        (consolidated ? jobs != 0 : (jobs != 1 || on != job_on))))) exit 1
    if (helpers) print on
  }' "$S/manifest.tsv"
}
passd_kind="file"
if awk -F '\t' '$9 == "/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist" {found=1} END {exit !found}' "$S/manifest.tsv"; then
  PASSD_AGENT=/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist
  passd_kind=agent
fi
startup_row=$(awk -F '\t' -v dest="$STARTUP_LIST" '$9 == dest {print $7, $8}' "$S/manifest.tsv")
startup_paths=
if [ -n "$startup_row" ]; then
  startup_sha=${startup_row%% *}
  startup_source=$S/${startup_row#* }
  placed file "$startup_source" "$startup_sha" || { say 'startup retirement list failed read-back'; exit 1; }
  startup_paths=$(awk -F '\t' -v bundle="$LOGIN_JOB_DIR" '
    $1 == "system" {print $1, $2, "/Library/LaunchDaemons/" $2 ".plist"}
    $1 == "loginwindow" || $1 == "aqua" {print $1, $2, "/Library/LaunchAgents/" $2 ".plist"}
    $1 == "aqua" {print $1, $2, bundle "/" $2 ".plist"}
  ' "$startup_source") || exit 1
fi
startup_system=$(awk -F '\t' -v label="$STARTUP_SYSTEM" '$2 == "daemon" && $10 == label {print 1}' "$S/manifest.tsv")
passd_on=$(policy_unit_on piano-passd-policy "$PASSD" "$PASSD_AGENT" "$passd_kind" 0) ||
  { say 'passd policy: incomplete or invalid unit; hook refused'; exit 1; }
boot_quiet_on=$(policy_unit_on piano-boot-quiet "$BOOT_QUIET" "$BOOT_QUIET_DAEMON" daemon "${startup_system:-0}") ||
  { say 'boot quiet: incomplete or invalid unit; hook refused'; exit 1; }
swap_vm_on=$(policy_unit_on piano-swap-vm "$SWAP_VM" "$SWAP_VM_DAEMON" daemon "${startup_system:-0}") ||
  { say 'swap vm: incomplete or invalid unit; hook refused'; exit 1; }

startup_stop() {
  local scope="$1" name="$2" domains="${3:-}" domain detail
  if [ "$scope" = system ]; then
    domains=system
  elif [ -z "$domains" ]; then
    domains=$(startup_gui_candidates) || return 1
  fi
  for domain in $domains; do
    if ! detail=$(bootout_if_loaded "$domain/$name" 2>&1); then
      say "$name: bootout in $domain failed: $detail"
      return 1
    fi
  done
}

startup_stop_legacy() {
  local scope name path domains previous=
  domains=$(startup_gui_candidates) || return 1
  while read -r scope name path; do
    [ "$name" != "$previous" ] || continue
    startup_stop "$scope" "$name" "$domains" || return 1
    previous=$name
  done <<EOF
$startup_paths
EOF
}

startup_stop_supervisors() {
  startup_stop system "$STARTUP_SYSTEM" && startup_stop aqua "$STARTUP_AQUA" &&
    startup_stop loginwindow "$STARTUP_LOGINWINDOW"
}

startup_retire() {
  local scope name path saved bad=0
  [ -n "$startup_paths" ] || return 0
  while read -r scope name path; do
    [ -e "$R$path" ] || [ -L "$R$path" ] || continue
    if [ "$MODE" = --check ]; then
      say "$path: legacy startup definition still present"
      bad=1
      continue
    fi
    safe_parents "$path" || return 1
    case "$path" in
      "$MONITOR_APP/"*) say "$path: a replacement sealed Piano Monitor is required"; return 1 ;;
    esac
    if ours "$path"; then
      # Rollback reads these definitions from the saved stage.
      rm -f "$R$path" || return 1
    else
      saved=$STARTUP_BACKUP$path
      mkdir -p "$(dirname "$saved")" || return 1
      if [ "$(fingerprint "$saved")" != "$(fingerprint "$R$path")" ]; then
        # Commit the backup before the unlink, even across mounted volumes.
        rm -f "$saved.new" && cp -pPR "$R$path" "$saved.new" &&
          [ "$(fingerprint "$saved.new")" = "$(fingerprint "$R$path")" ] &&
          mv -fh "$saved.new" "$saved" || return 1
      fi
      startup_sync "$STARTUP_BACKUP" && rm -f "$R$path" || return 1
    fi
    say "$name: retired $path"
  done <<EOF
$startup_paths
EOF
  return "$bad"
}

# The release rollback uses this same installer with the preceding stage.
# Receipt-managed plists come from that stage. Restore legacy out-of-receipt
# copies when the target does not already supply either form of the job.
startup_restore_overlays() {
  local scope name path saved domain
  [ -z "$startup_paths" ] && [ -f "$STARTUP_BACKUP/paths" ] || return 0
  awk -F '\t' 'FNR == NR {split($0, fields, " "); old[fields[3]]=1; next}
    $9 in old {found=1} END {exit !found}' "$STARTUP_BACKUP/paths" "$S/manifest.tsv" || return 0
  while read -r scope name path; do
    saved=$STARTUP_BACKUP$path
    [ -e "$saved" ] || [ -L "$saved" ] || continue
    # Only the rollback archive can supply members of the sealed app.
    case "$path" in "$LOGIN_JOB_DIR/"*) continue ;; esac
    if awk -F '\t' -v p="$path" -v m="$LOGIN_JOB_DIR/$name.plist" -v l="$name" '
      $9 == p || $9 == m || $10 == l {found=1} END {exit !found}' "$S/manifest.tsv"; then
      continue
    fi
    safe_parents "$path" || return 1
    if [ -e "$R$path" ] || [ -L "$R$path" ]; then
      [ "$(fingerprint "$R$path")" = "$(fingerprint "$saved")" ] || return 1
    else
      mkdirs "$(dirname "$R$path")" && cp -pPR "$saved" "$R$path.piano-prev" &&
        mv -fh "$R$path.piano-prev" "$R$path" || return 1
    fi
    case "$scope:$path" in
      system:*) domain=system ;;
      *) domain=$(domain_of agent "$name") ;;
    esac
    if [ -n "$domain" ] && ! disabled "$domain" "$name"; then
      loaded "$domain" "$name" || bootstrap_after_bootout "$domain" "$R$path" || return 1
    fi
  done < "$STARTUP_BACKUP/paths"
}

# A cold boot chooses the legacy path if it exists, otherwise the supervisor.
# In this boot, keep newly launched supervisors idle during the handoff. A stale
# boot UUID lets a later boot select from the durable definitions immediately.
startup_begin() {
  local boot
  boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid) && [ -n "$boot" ] || return 1
  safe_parents /Library/Preferences/com.unixnu.piano.startup-transition &&
    mkdirs "$R/Library/Preferences" && rm -f "$STARTUP_TRANSITION.new" &&
    printf '%s\n' "$boot" > "$STARTUP_TRANSITION.new" &&
    chmod 0644 "$STARTUP_TRANSITION.new" && mv -fh "$STARTUP_TRANSITION.new" "$STARTUP_TRANSITION" &&
    startup_stop_supervisors
}

startup_sync() { "$R$STARTUP_BIN" sync-volume "$1"; }

# Build the complete destination seal while the predecessor executable and
# all its BundleProgram resources still resolve together at the live path.
startup_stage_monitor() {
  local unit kind on mode owner group want staged dest label dst
  awk -F '\t' -v p="$MONITOR_APP/" 'index($9,p)==1 {found=1} END {exit !found}' "$S/manifest.tsv" || return 0
  safe_parents "$MONITOR_APP/Contents" && safe_parents /Applications/.piano-startup-stage/entry || return 1
  startup_monitor=$R/Applications/.piano-startup-stage/PianoMonitor.app
  mkdirs "$R/Applications" && mkdir -p "${startup_monitor%/*}" && chmod 0700 "${startup_monitor%/*}" &&
    rm -rf "$startup_monitor" || return 1
  while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
    case "$dest" in "$MONITOR_APP/"*) ;; *) continue ;; esac
    dst=$startup_monitor${dest#"$MONITOR_APP"}
    [ "$kind" = file ] && placed file "$S/$staged" "$want" &&
      mkdirs "${dst%/*}" && keep "$dest" "$R$dest" || return 1
    if [ "$NOCHOWN" = 1 ]; then install -m "$mode" "$S/$staged" "$dst"
    else install -o "$owner" -g "$group" -m "$mode" "$S/$staged" "$dst"; fi &&
      placed file "$dst" "$want" || return 1
  done < "$S/manifest.tsv"
  /usr/bin/codesign --verify --strict "$startup_monitor"
}

startup_publish_monitor() {
  [ -n "$startup_monitor" ] || return 0
  startup_sync "$startup_monitor" || return 1
  if [ -d "$R$MONITOR_APP" ]; then
    "$R$STARTUP_BIN" exchange "$startup_monitor" "$R$MONITOR_APP" || return 1
  else
    mv -fh "$startup_monitor" "$R$MONITOR_APP" || return 1
  fi
  startup_sync "$R/Applications"
}

# Keep only the fields shared by the choice migration and the installed
# Login Items check. In particular, never log UUIDs or other apps' records.
startup_btm() {
  local dump
  dump=$(LC_ALL=C sfltool dumpbtm) || return 1
  printf '%s\n' "$dump" | LC_ALL=C awk '
    function record( id) {
      id=identifier
      sub(/^(0x[0-9a-fA-F]+|[0-9]+)[.]/,"",id)
      if (url ~ /PianoMonitor[.]app\/Contents\/Library\/LaunchAgents\/|^Contents\/Library\/LaunchAgents\//) {
        id=url; sub(/^.*\//,"",id); sub(/[.]plist\/?$/,"",id)
      }
      if (id ~ /^com[.]unixnu[.]piano[A-Za-z0-9_.-]*$/ && type != "")
        print uid, id, type, enabled && allowed ? "enabled" : "blocked"
      identifier=url=type=""; enabled=allowed=0
    }
    /^[[:space:]]*Records for UID -?[0-9]+/ {
      if (stores) record()
      stores++; uid=$4; sub(/:.*/,"",uid); next
    }
    /^[[:space:]]*#[0-9]+:[[:space:]]*$/ {record(); next}
    {sub(/^[[:space:]]*/,"")}
    /^Identifier:/ {identifier=$2}
    /^URL:/ {url=$2}
    /^Type: legacy daemon/ {type="daemon"}
    /^Type: legacy agent/ {type="loose-agent"}
    /^Type: agent[[:space:]]/ {type="bundled-agent"}
    /^Type: app[[:space:]]/ {type="app"}
    /^Disposition:/ {
      enabled=($0 ~ /[\[,][[:space:]]*enabled[,\]]/)
      allowed=($0 ~ /[\[,][[:space:]]*allowed[,\]]/)
    }
    END {record(); if (!stores) exit 1}'
}

startup_user_app() {
  launchctl asuser "$1" sudo -H -u "#$1" "$R$MONITOR_APP/Contents/MacOS/PianoMonitor" --login-status
}

startup_override_list() {
  local domain=$1 detail rc=0
  detail=$(LC_ALL=C launchctl print-disabled "$domain" 2>&1) || rc=$?
  if [ "$rc" -ne 0 ]; then
    launchctl_print_absent "$rc" "$detail" && [ "$domain" != system ]
    return
  fi
  printf '%s\n' "$detail" | awk '$2 == "=>" {
    gsub(/"/,"",$1); sub(/[,;]$/,"",$3)
    if ($3 ~ /^(disabled|true)$/) print $1, "disabled"
    else if ($3 ~ /^(enabled|false)$/) print $1, "enabled"
  }'
}

startup_snapshot_choices() {
  local domains live domain uid scope job_scope name path bundle loose overrides status state btm
  [ ! -f "$STARTUP_CHOICES" ] || return 0
  domains=$(startup_gui_candidates) && live=$(startup_aqua_domains) || return 1
  btm=
  if [ -z "$R" ]; then btm=$(startup_btm) || return 1; fi
  rm -f "$STARTUP_CHOICES.new" || return 1
  for domain in system $domains; do
    status=
    uid=${domain#gui/}
    case "$domain" in
      system) scope=system; overrides=$(startup_override_list system) || return 1 ;;
      gui/0)
        scope=loginwindow
        overrides=$(startup_override_list gui/0) || return 1
        if [ -z "$overrides" ]; then overrides=$(startup_override_list user/0) || return 1; fi ;;
      *)
        scope=aqua
        overrides=$(startup_override_list "$domain") || return 1
        if [ -z "$overrides" ]; then overrides=$(startup_override_list "user/$uid") || return 1; fi
        if [ -d "$R$LOGIN_JOB_DIR" ]; then
          case "$NL$live$NL" in *"$NL$domain$NL"*)
            status=$(startup_user_app "$uid") || return 1 ;;
          *)
            if launchctl print "user/$uid" > /dev/null 2>&1; then
              status=$(startup_user_app "$uid") || return 1
            fi ;;
          esac
        fi ;;
    esac
    while read -r job_scope name path; do
      [ "$job_scope" = "$scope" ] || continue
      # Handle each Aqua label once, taking a usable loose definition into
      # account even if its bundled form was deliberately left unregistered.
      case "$path" in "$LOGIN_JOB_DIR/"*) continue ;; esac
      bundle=$R$LOGIN_JOB_DIR/$name.plist
      loose=$R$path
      [ -f "$loose" ] || { [ "$scope" = aqua ] && [ -f "$bundle" ]; } || continue
      state=$(printf '%s\n' "$overrides" | awk -v n="$name" '$1==n {print $2; exit}')
      if [ "$state" != disabled ]; then
        if [ -f "$loose" ] && { [ "$state" = enabled ] ||
          [ "$(/usr/bin/plutil -extract Disabled raw -o - "$loose" 2>/dev/null)" != true ]; }; then
          state=enabled
        elif [ "$scope" = aqua ] && [ -f "$bundle" ]; then
          state=$(printf '%s\n' "$status" | awk -v n="$name.plist" '$1==n {sub(/^status=/,"",$2); print $2; exit}')
          if [ -z "$state" ]; then
            state=$(printf '%s\n' "$btm" | awk -v u="$uid" -v n="$name" '
              $1==u && $2==n && $3=="bundled-agent" {print ($4=="enabled" ? 1 : 2); exit}')
          fi
          case "$state" in 1) state=enabled ;; 2) state=pending ;; *) state=unregistered ;; esac
        else
          state=default-off
        fi
      fi
      printf '%s %s %s\n' "$domain" "$name" "$state" || return 1
    done <<EOF
$startup_paths
EOF
  done > "$STARTUP_CHOICES.new" || return 1
  chmod 0644 "$STARTUP_CHOICES.new" && mv -fh "$STARTUP_CHOICES.new" "$STARTUP_CHOICES"
}

startup_check_btm() {
  local records domains domain status main= expected report
  records=$(startup_btm) && domains=$(startup_aqua_domains) || return 1
  if [ -x "$R$MONITOR_APP/Contents/MacOS/PianoMonitor" ]; then
    for domain in $domains; do
      status=$(startup_user_app "${domain#gui/}") || return 1
      if printf '%s\n' "$status" | grep -Eq '^main status=[12]$'; then
        main="$main ${domain#gui/}"
      fi
    done
  fi
  expected=$(awk -F '\t' -v app="$LOGIN_JOB_DIR/" -v aqua="$STARTUP_AQUA" -v active="${domains:+1}" '
    $2 == "daemon" && $10 ~ /^com[.]unixnu[.]piano/ {print $10, "daemon", $3}
    $2 == "agent" && $10 ~ /^com[.]unixnu[.]piano/ {print $10, "loose-agent", ($10 == aqua && !active ? 0 : $3)}
    index($9,app)==1 {label=$9; sub(/^.*\//,"",label); sub(/[.]plist$/,"",label); print label, "bundled-agent", 0}
  ' "$S/manifest.tsv") || return 1
  report=$(printf '%s\n' "$records" | BTM_EXPECTED="$expected" BTM_LEGACY="$startup_paths" awk -v main="$main" '
    BEGIN {
      n=split(ENVIRON["BTM_EXPECTED"],lines,"\n")
      for (i=1;i<=n;i++) {
        split(lines[i],fields," ")
        key=fields[1] SUBSEP fields[2]
        known[key]=1
        if (fields[3]==1) required[key]=fields[1] " (" fields[2] ")"
      }
      n=split(ENVIRON["BTM_LEGACY"],lines,"\n")
      for (i=1;i<=n;i++) {split(lines[i],fields," "); retired[fields[2]]=1}
      n=split(main,users," ")
      for (i=1;i<=n;i++) if (users[i]!="") monitor[users[i]]=1
    }
    NF {
      key=$2 SUBSEP $3
      if ($2 in retired) {print "retired record " $2 " in UID " $1; next}
      if (key in known) {
        if (seen[$1,key]++) print "duplicate record " $2 " in UID " $1
        if ($3!="daemon" || $1==-2) delete required[key]
      } else if (($3=="daemon" || $3=="loose-agent") &&
                 $2!="com.unixnu.pianosnap" && $2!="com.unixnu.piano-userland-bootstrap") {
        print "unexpected legacy record " $2 " in UID " $1
      }
      if ($2=="com.unixnu.piano-monitor" && $3=="app") delete monitor[$1]
    }
    END {
      for (key in required) print "missing " required[key]
      for (uid in monitor) print "missing PianoMonitor app in UID " uid
    }') || return 1
  if [ -n "$report" ]; then
    while IFS= read -r line; do say "Login Items verification: $line"; done <<EOF
$report
EOF
    return 1
  fi
}

startup_restore_choices() {
  local domain name state btm=
  [ -f "$STARTUP_CHOICES" ] || return 0
  if [ -z "$R" ]; then btm=$(startup_btm) || return 1; fi
  while read -r domain name state; do
    case "$domain:$state" in
      gui/[1-9]*:pending|gui/[1-9]*:unregistered)
        # Keep an existing pending SM record in charge of approval. If there
        # is no such record, fail closed before the old job can be published.
        if [ "$state" = pending ] && printf '%s\n' "$btm" | awk -v u="${domain#gui/}" -v n="$name" '
          $1==u && $2==n && $3=="bundled-agent" && $4=="blocked" {found=1} END {exit !found}'; then
          continue
        fi
        LC_ALL=C launchctl disable "user/${domain#gui/}/$name" || return 1
        say "$name: preserved the prior Aqua opt-out in $domain" ;;
    esac
  done < "$STARTUP_CHOICES"
}

startup_restore_pending() {
  local domains domain status name pending
  [ -f "$STARTUP_CHOICES" ] && [ -x "$R$MONITOR_APP/Contents/MacOS/PianoMonitor" ] || return 0
  domains=$(startup_aqua_domains) || return 1
  for domain in $domains; do
    pending=$(awk -v d="$domain" '$1==d && $3=="pending" {print $2}' "$STARTUP_CHOICES") || return 1
    [ -n "$pending" ] || continue
    status=$(startup_user_app "${domain#gui/}") || return 1
    for name in $pending; do
      # After the old bundle is back, SM can see its native pending record
      # even on systems where dumpbtm omits embedded items.
      if printf '%s\n' "$status" | grep -qxF "$name.plist status=2" &&
         disabled "$domain" "$name"; then
        LC_ALL=C launchctl enable "user/${domain#gui/}/$name" || return 1
      fi
    done
  done
}

startup_finish() {
  if [ "$startup_direction" = upgrade ]; then
    # Both the fallback definitions and their executable must reach durable
    # storage before any old definition can disappear.
    startup_sync "$R/usr/local/libexec" && startup_sync "$R/Library" &&
      startup_sync "$STATE" && startup_publish_monitor &&
      startup_retire && startup_stop_legacy && startup_sync "$R/Library" || return 1
  else
    startup_publish_monitor && startup_restore_pending && startup_restore_overlays &&
      startup_sync "$R/Library" && startup_sync "$STATE" || return 1
    rm -f "$STARTUP_CHOICES" || return 1
  fi
  if [ -n "$startup_monitor" ]; then rm -rf "$startup_monitor" || return 1; fi
  rm -f "$STARTUP_TRANSITION"
}

startup_direction=
startup_monitor=
if [ -n "$startup_paths" ]; then
  while read -r scope name path; do
    if [ -e "$R$path" ] || [ -L "$R$path" ]; then startup_direction=upgrade; break; fi
  done <<EOF
$startup_paths
EOF
  [ ! -f "$STARTUP_TRANSITION" ] || startup_direction=upgrade
elif [ -x "$R$STARTUP_BIN" ] && { [ -f "$R$STARTUP_LIST" ] || [ -f "$STARTUP_TRANSITION" ]; }; then
  startup_direction=rollback
fi

if [ "$MODE" != --check ]; then
  for rows in receipt.tsv pending.tsv; do
    if [ -e "$STATE/$rows" ]; then
      valid_rows "$STATE/$rows" || { say "$rows has malformed or duplicate rows"; exit 1; }
    fi
  done
  # Check before any payload write or receipt recovery. A rollback emitter
  # can also use this while holding the lock, before activating an old stage.
  check_bundle_retirements || exit "$FAILED"
  [ "$MODE" != --check-retirements ] || exit 0
  if [ -n "$startup_direction" ]; then
    if [ "$startup_direction" = upgrade ]; then
      safe_parents /private/var/db/piano-userland/startup-legacy/paths &&
        mkdir -p "$STARTUP_BACKUP" && chmod 0700 "$STARTUP_BACKUP" &&
        printf '%s\n' "$startup_paths" > "$STARTUP_BACKUP/paths.new" &&
        mv -fh "$STARTUP_BACKUP/paths.new" "$STARTUP_BACKUP/paths" || exit 1
    fi
    startup_begin || { say 'startup job handoff could not begin'; exit 1; }
    if [ "$startup_direction" = upgrade ]; then
      startup_snapshot_choices || { say 'startup job handoff could not capture legacy choices'; exit 1; }
    else
      startup_restore_choices && startup_sync "$STATE" ||
        { say 'startup job handoff could not restore legacy choices'; exit 1; }
    fi
  fi
  quarantine_bundle_extras before-install || { write_last_log; exit 1; }
  : > "$STATE/receipt.tsv.new" || exit 1
  if [ -f "$STATE/pending.tsv" ]; then
    # Recover files from an interrupted pass before accepting a different manifest.
    while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
      case "$unit" in ''|'#'*) continue ;; esac
      safe_parents "$dest" || continue
      placed "$kind" "$R$dest" "$want" || continue
      printf '%s\n' "$unit$TAB$kind$TAB$on$TAB$mode$TAB$owner$TAB$group$TAB$want$TAB$staged$TAB$dest$TAB$label" >> "$STATE/receipt.tsv.new" || exit 1
    done < "$STATE/pending.tsv"
    if [ -f "$STATE/receipt.tsv" ]; then
      awk -F '\t' 'FILENAME == ARGV[1] {seen[tolower($9)]=1; next} !seen[tolower($9)]' \
        "$STATE/receipt.tsv.new" "$STATE/receipt.tsv" > "$STATE/previous.tsv.new" || exit 1
      cat "$STATE/previous.tsv.new" >> "$STATE/receipt.tsv.new" || exit 1
    fi
    mv -fh "$STATE/receipt.tsv.new" "$STATE/receipt.tsv" || exit 1
  fi
  : > "$STATE/pending.tsv" || exit 1
  : > "$STATE/receipt.tsv.new" || exit 1
fi

receipt_row() {
  printf '%s\n' "$unit$TAB$kind$TAB$on$TAB$mode$TAB$owner$TAB$group$TAB$want$TAB$staged$TAB$dest$TAB$label"
}

mark_pending() {
  if [ -n "$startup_direction" ]; then
    # Publish complete rows so the recovery pass never reads a partial append.
    { cat "$STATE/pending.tsv" && receipt_row; } > "$STATE/pending.tsv.write" &&
      mv -fh "$STATE/pending.tsv.write" "$STATE/pending.tsv" || exit 1
  else
    receipt_row >> "$STATE/pending.tsv" || exit 1
  fi
}

restore_saved_original() {
  local sig
  sig=$(fingerprint "$original") || return 1
  case "$sig" in *unknown|*' ') return 1 ;; esac
  if [ -e "$stamp" ] && [ "$(cat "$stamp")" != "$sig" ]; then return 1; fi
  if [ "$1" = deferred ] && { [ -e "$dst" ] || [ -L "$dst" ]; }; then
    # An interrupted restore may already have put the original back.
    [ "$(fingerprint "$dst")" = "$sig" ] || return 1
  else
    mkdirs "$(dirname "$dst")" && rm -f "$dst.piano-prev" &&
      cp -pPR "$original" "$dst.piano-prev" && [ "$(fingerprint "$dst.piano-prev")" = "$sig" ] &&
      mv -fh "$dst.piano-prev" "$dst" && [ "$(fingerprint "$dst")" = "$sig" ] || return 1
  fi
  printf '%s\n' "$dest" >> "$STATE/retired.tsv.new" || exit 1
  say "$dest: no longer in the manifest: the file it had replaced is back"
}

restore_original() {
  if [ -n "$startup_paths" ] && printf '%s\n' "$startup_paths" | awk -v p="$dest" '$3 == p {found=1} END {exit !found}'; then
    rm -f "$dst"
    return
  fi
  # A replacement seal describes the new layout. Keep saved originals in prev
  # for rollback, since restoring them into the updated bundle would break its seal.
  case "$dest" in *.[bB][uU][nN][dD][lL][eE]/*)
    while IFS= read -r signed_bundle; do
      [ -n "$signed_bundle" ] || continue
      case "$dest" in "$signed_bundle"/*)
        rm -f "$dst" || return 1
        say "$dest: retired from the signed bundle"
        return 0 ;;
      esac
    done <<EOF
$SIGNED_BUNDLES
EOF
  esac
  # Keep the snapshot in prev while the kit still stages the bundle.
  if in_staged_bundle "$dest"; then
    rm -f "$dst" || return 1
    say "$dest: retired from the staged bundle (no longer in its layout)"
    return 0
  fi
  case "$dest" in /Library/LaunchAgents/com.unixnu.piano-*.plist)
    if { [ "${dest##*/}" = com.unixnu.piano-monitor.plist ] && [ -f "$R$FIRST_LOGIN" ]; } ||
       [ -f "$R$LOGIN_JOB_DIR/${dest##*/}" ]; then
      # A taken-over copy may itself be the old login agent. Keep its original
      # snapshot for rollback without putting a second definition back in Aqua.
      rm -f "$dst" || return 1
      say "$dest: retired in favor of Piano Monitor"
      return 0
    fi ;;
  esac
  original=$STATE/prev$dest
  stamp=$STATE/prev-sha256$dest
  # A file this installer took over in Piano's own namespace was an earlier Piano overlay's copy (hand-deployed before the
  # receipt existed), never Apple's or the owner's: a dropped row removes it, as a row it installed itself (r5u9z pad2: putting
  # back the 12-02 copy of the retired piano-lw-quiet relaunched it at boot). Apple ships no com.unixnu.* job and nothing under
  # /usr/local. The snapshot in $STATE/prev stays, as for the retired Aqua agents above.
  case "$dest" in
    /Library/LaunchDaemons/com.unixnu.piano-*.plist|/Library/LaunchAgents/com.unixnu.piano-*.plist|/usr/local/libexec/piano-*|/usr/local/bin/piano-*)
      if [ -e "$original" ] || [ -L "$original" ] || [ -e "$stamp" ]; then
        rm -f "$dst" || return 1
        say "$dest: removed (no longer in the manifest; the copy it had replaced was an earlier Piano overlay's, kept in $STATE/prev)"
        return 0
      fi ;;
  esac
  if [ -e "$original" ] || [ -L "$original" ] || [ -e "$stamp" ]; then
    restore_saved_original tracked
  else
    rm -f "$dst" || return 1
    say "$dest: removed (no longer in the manifest)"
  fi
}

restore_deferred_bundle_originals() {
  local paths managed saved_path dest dst original stamp
  [ -d "$STATE/prev-sha256" ] || return 0
  paths=$(cd "$STATE/prev-sha256" && LC_ALL=C find -P . -path '*.[bB][uU][nN][dD][lL][eE]/*' -type f -print) || return 1
  [ -n "$paths" ] || return 0
  set -- "$S/manifest.tsv" "$STATE/receipt.tsv.new"
  [ ! -f "$STATE/receipt.tsv" ] || set -- "$@" "$STATE/receipt.tsv"
  managed=$(cut -f9 "$@") || return 1
  while IFS= read -r saved_path; do
    case "$saved_path" in ./*) dest=${saved_path#.} ;; *) continue ;; esac
    case "$NL$managed$NL" in *"$NL$dest$NL"*) continue ;; esac
    in_staged_bundle "$dest" && continue
    dst=$R$dest
    original=$STATE/prev$dest
    stamp=$STATE/prev-sha256$dest
    case "$dest" in *.new)
      # Skip a temporary stamp from a save that had not published it yet.
      if [ ! -e "$original" ] && [ ! -L "$original" ] && [ ! -e "${stamp%.new}" ] &&
         { [ -e "${original%.new}" ] || [ -L "${original%.new}" ]; }; then continue; fi ;;
    esac
    if ! safe_parents "$dest" || ! restore_saved_original deferred; then
      say "$dest: rollback failed; saved original kept for retry"
      FAILED=1
    fi
  done <<EOF
$paths
EOF
}

# A smaller/older layer may retire the owner bundle. It must still exist when
# its per-user SM services are unregistered. Live revert performs the same step.
if [ "$MODE" != --check ] && ours "$FIRST_LOGIN" && ! cut -f9 "$S/manifest.tsv" | grep -qxF "$FIRST_LOGIN"; then
  first_want=$(awk -F '\t' -v file="$FIRST_LOGIN" '$9 == file {print $7}' "$STATE/receipt.tsv")
  if ! safe_parents "$FIRST_LOGIN" || ! placed file "$R$FIRST_LOGIN" "$first_want"; then
    say 'first-login rollback helper missing or changed; receipt kept'; exit 1
  fi
  "$R$FIRST_LOGIN" --revert || exit 1
fi

# 1. Files.
if [ "$MODE" != --check ] && [ -n "$startup_direction" ]; then
  startup_stage_monitor || { say 'startup job handoff could not stage Piano Monitor'; exit 1; }
fi
for startup_phase in payload supervisors; do
while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
  case "$unit" in ''|'#'*) continue ;; esac
  case "$label" in
    "$STARTUP_SYSTEM"|"$STARTUP_AQUA"|"$STARTUP_LOGINWINDOW") [ "$startup_phase" = supervisors ] || continue ;;
    *) [ "$startup_phase" = payload ] || continue ;;
  esac
  src=$S/$staged
  dst=$R$dest
  case "$dest" in "$MONITOR_APP/"*)
    if [ -n "$startup_monitor" ]; then
      mark_pending
      if ! placed "$kind" "$dst" "$want"; then CHANGED="$CHANGED$unit "; fi
      continue
    fi ;;
  esac
  safe_parents "$dest" || { say "$dest: symbolic link in destination directory"; FAILED=1; continue; }
  if [ "$MODE" = --check ] && [ "$kind" = link ]; then
    if [ ! -L "$dst" ]; then say "$dest: not a symbolic link ($unit)"; FAILED=1; continue; fi
    now=$(has "$dst")
    link_mode=${now#* }
    [ "$link_mode" = 0755 ] || { say "$dest: link mode $link_mode, expected 0755 ($unit)"; FAILED=1; }
    got=$(lsum "$dst")
    [ "$got" = "$want" ] || { say "$dest: link target SHA-256 $got differs from the manifest ($unit)"; FAILED=1; }
    link_owner=${now%% *}
    if [ "$NOCHOWN" != 1 ] && [ "$link_owner" != "$owner:$group" ]; then
      say "$dest: link owner $link_owner, the manifest's $owner:$group ($unit)"; FAILED=1
    fi
    continue
  fi
  if [ "$MODE" = --check ]; then
    if [ -L "$dst" ]; then say "$dest: a symbolic link, the manifest's is a file ($unit)"; FAILED=1; continue; fi
    if [ ! -f "$dst" ]; then say "$dest: missing ($unit)"; FAILED=1; continue; fi
    got=$(sum "$dst")
    [ "$got" = "$want" ] || { say "$dest: sha256 $got, the manifest's $want ($unit)"; FAILED=1; }
    if [ "$NOCHOWN" = 1 ]; then now=$(has "$dst" | cut -d' ' -f2); exp=$mode
    else now=$(has "$dst"); exp="$owner:$group $mode"; fi
    [ "$now" = "$exp" ] || { say "$dest: $now, the manifest's $exp ($unit)"; FAILED=1; }
    bundle_fix "$dest" || FAILED=1
    continue
  fi
  if [ ! -f "$src" ]; then say "$dest: the staged file $staged is missing: $unit not installed"; FAILED=1; continue; fi
  got=$(sum "$src")
  if [ "$got" != "$want" ]; then
    say "$dest: the staged file's sha256 is $got, not the manifest's $want (a torn copy?): $unit not installed"
    FAILED=1
    continue
  fi
  dir=$(dirname "$dst")
  mkdirs "$dir" || { say "$dest: its directory could not be made: $unit not installed"; FAILED=1; continue; }
  if [ "$kind" = link ]; then
    target=$(cat "$src")
    case "$target" in /*) ;; *) say "$dest: link target $target is not absolute: $unit not installed"; FAILED=1; continue ;; esac
    if placed link "$dst" "$want"; then
      keep "$dest" "$dst" || { say "$dest: no verified copy of the existing link could be kept"; FAILED=1; continue; }
      mark_pending
      now=$(has "$dst")
      if [ "$NOCHOWN" != 1 ] && [ "${now%% *}" != "$owner:$group" ]; then
        if chown -h "$owner:$group" "$dst"; then say "$dest: link owner -> $owner:$group"; else FAILED=1; fi
      fi
      if [ "${now#* }" != 0755 ]; then
        if chmod -h 0755 "$dst"; then say "$dest: link mode -> 0755"; else say "$dest: could not set link mode"; FAILED=1; fi
      fi
      continue
    fi
    if [ -d "$dst" ] && [ ! -L "$dst" ]; then say "$dest: a directory is there: link not installed ($unit)"; FAILED=1; continue; fi
    keep "$dest" "$dst" || { say "$dest: no copy of what it replaces could be kept: link not installed ($unit)"; FAILED=1; continue; }
    mark_pending
    rm -f "$dst.piano-link"
    if ln -s "$target" "$dst.piano-link" && { [ "$NOCHOWN" = 1 ] || chown -h "$owner:$group" "$dst.piano-link"; } &&
       chmod -h 0755 "$dst.piano-link" && placed link "$dst.piano-link" "$want" && mv -fh "$dst.piano-link" "$dst"; then
      say "$dest: link -> $target"
      CHANGED="$CHANGED$unit "
    else
      rm -f "$dst.piano-link"; say "$dest: link install failed ($unit)"; FAILED=1
    fi
    continue
  fi
  bundle_fix "$dest" || FAILED=1
  if [ -f "$dst" ] && [ ! -L "$dst" ] && cmp -s "$src" "$dst"; then
    keep "$dest" "$dst" || { say "$dest: no copy of the file in place could be kept: not taken over ($unit)"; FAILED=1; continue; }
    mark_pending
    if [ "$NOCHOWN" = 1 ]; then now=$(has "$dst" | cut -d' ' -f2); exp=$mode
    else now=$(has "$dst"); exp="$owner:$group $mode"; fi
    if [ "$now" != "$exp" ]; then
      if [ "$NOCHOWN" = 1 ]; then chmod "$mode" "$dst"; else chown "$owner:$group" "$dst" && chmod "$mode" "$dst"; fi ||
        { say "$dest: could not set owner/mode"; FAILED=1; continue; }
      say "$dest: owner/mode $now -> $exp"
    fi
    continue
  fi
  keep "$dest" "$dst" || { say "$dest: no copy of the file it replaces could be kept: not installed ($unit)"; FAILED=1; continue; }
  mark_pending
  if [ "$dest" = "$STARTUP_BIN" ]; then
    # Journal the restart before replacing the shared executable. A retry
    # must restart the domains even if their installed bytes now match.
    : > "$STARTUP_RESTART" || exit 1
  fi
  rm -f "$dst.piano-new" || { FAILED=1; continue; }
  # Installation, read-back and rename share the same failure cleanup.
  # shellcheck disable=SC2015
  if [ "$NOCHOWN" = 1 ]; then install -m "$mode" "$src" "$dst.piano-new"; else install -o "$owner" -g "$group" -m "$mode" "$src" "$dst.piano-new"; fi &&
    placed "$kind" "$dst.piano-new" "$want" && mv -fh "$dst.piano-new" "$dst" ||
    { rm -f "$dst.piano-new"; say "$dest: install failed ($unit)"; FAILED=1; continue; }
  say "$dest: installed (sha256 ${want%"${want#????????????????}"})"
  CHANGED="$CHANGED$unit "
  case "$kind" in daemon|agent) PLIST_CHANGED="$PLIST_CHANGED$unit " ;; esac
done < "$S/manifest.tsv"

  [ "$startup_phase" = payload ] || break
  if [ "$MODE" != --check ] && { [ -n "$startup_paths" ] || [ -n "$startup_direction" ]; } && [ "$FAILED" != 0 ]; then
    write_last_log
    exit 1
  fi
  if [ "$MODE" = --check ]; then
    startup_retire || FAILED=1
    if [ -f "$STARTUP_TRANSITION" ]; then say 'startup job handoff pending'; FAILED=1; fi
  elif [ "$startup_direction" = upgrade ] && ! startup_stop_legacy; then
    say 'startup job retirement incomplete'
    write_last_log
    exit 1
  fi
  [ -n "$startup_paths" ] || break
done
if [ "$MODE" != --check ] && [ -n "$startup_direction" ]; then
  if [ "$FAILED" != 0 ] || ! startup_finish; then
    say 'startup job retirement incomplete'
    write_last_log
    exit 1
  fi
fi

# A removed policy must restore its persistent state before losing its files.
if [ -z "$passd_on" ] && [ "$MODE" != --check ]; then
  passd_revert || { FAILED=1; PASSD_KEEP=1; }
fi
if [ -z "$boot_quiet_on" ] && [ "$MODE" != --check ] && ours "$BOOT_QUIET"; then
  boot_quiet_want=$(awk -F '\t' -v p="$BOOT_QUIET" '$9 == p {print $7}' "$STATE/receipt.tsv")
  boot_quiet_revert "$boot_quiet_want" || { FAILED=1; BOOT_QUIET_KEEP=1; }
fi
# The swap unit's fallback is a sysctl of this boot, undone while its helper is still in place; it is never a failed install
# (the kernel's default prefix is back at the next boot). Its volume stays: docs/swap.md.
if [ -z "$swap_vm_on" ] && [ "$MODE" != --check ] && ours "$SWAP_VM"; then
  swap_vm --rollback
fi

# 2. Verify installed bytes, keeping earlier receipt rows for failed updates or restores.
if [ "$MODE" != --check ]; then
  : > "$STATE/retired.tsv.new" || exit 1
  while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
    case "$unit" in ''|'#'*) continue ;; esac
    if placed "$kind" "$R$dest" "$want"; then receipt_row >> "$STATE/receipt.tsv.new" || exit 1
    else FAILED=1; fi
  done < "$STATE/pending.tsv"

  if [ -f "$STATE/receipt.tsv" ]; then
    while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
      case "$unit" in ''|'#'*) continue ;; esac
      if cut -f9 "$STATE/receipt.tsv.new" | grep -qixF "$dest"; then continue; fi
      if cut -f9 "$S/manifest.tsv" | grep -qixF "$dest" ||
         { [ "$unit" = piano-passd-policy ] && [ "$PASSD_KEEP" = 1 ]; } ||
         { [ "$unit" = piano-boot-quiet ] && [ "$BOOT_QUIET_KEEP" = 1 ]; }; then
        receipt_row >> "$STATE/receipt.tsv.new" || exit 1
        continue
      fi
      dst=$R$dest
      if ! safe_parents "$dest"; then
        say "$dest: symbolic link in rollback directory; receipt kept"
        receipt_row >> "$STATE/receipt.tsv.new" || exit 1
        FAILED=1
        case "$dest" in *.bundle/*) BUNDLE_FAILED=1 ;; esac
        continue
      fi
      if [ -e "$dst" ] || [ -L "$dst" ]; then
        if ! placed "$kind" "$dst" "$want"; then
          case "$dest" in
            *.bundle/*)
              say "$dest: changed signed-bundle retirement refused; prior receipt kept"
              FAILED=1
              BUNDLE_FAILED=1 ;;
            *) say "$dest: no longer in the manifest, but changed since it was installed: left" ;;
          esac
          continue
        fi
      fi
      # Some released overlay receipts described these legacy jobs as files.
      # A login-window instance can also still be loaded beside the Aqua instance.
      old_label=
      case "$dest" in /Library/LaunchAgents/com.unixnu.piano-*.plist)
        old_label=${dest##*/}; old_label=${old_label%.plist}
        if ! bootout_receipt_agent "$dest" "$old_label"; then
          receipt_row >> "$STATE/receipt.tsv.new" || exit 1
          FAILED=1
          continue
        fi ;;
      esac
      d=
      case "$kind" in
        daemon) d=system ;;
        agent) [ "$label" = "$old_label" ] || d=$(domain_of "$kind" "$label") ;;
      esac
      if [ -n "$d" ] && ! detail=$(bootout_if_loaded "$d/$label" 2>&1); then
        say "$dest: rollback bootout in $d failed: $detail"
      elif restore_original; then continue; fi
      say "$dest: rollback failed; receipt and saved original kept"
      receipt_row >> "$STATE/receipt.tsv.new" || exit 1
      FAILED=1
      case "$dest" in *.bundle/*) BUNDLE_FAILED=1 ;; esac
    done < "$STATE/receipt.tsv"
  fi
  if [ "$BUNDLE_FAILED" = 0 ]; then
    # Partial retirement dropped the receipt row. Discover those saved originals
    # from their fingerprints, including saves made by earlier installers.
    restore_deferred_bundle_originals || { say 'could not read saved bundle originals'; FAILED=1; }
    quarantine_bundle_extras after-retirement || { FAILED=1; BUNDLE_FAILED=1; }
  fi
  verify_bundle_seals
  [ "$BUNDLE_FAILED" = 0 ] || { write_last_log; exit "$FAILED"; }
  mv -fh "$STATE/receipt.tsv.new" "$STATE/receipt.tsv" || exit 1
  rm -f "$STATE/pending.tsv" "$STATE/previous.tsv.new" || exit 1
  while IFS= read -r dest; do
    rm -f "$STATE/prev$dest" "$STATE/prev-sha256$dest" || FAILED=1
  done < "$STATE/retired.tsv.new"
  rm -f "$STATE/retired.tsv.new" || exit 1
else
  verify_bundle_seals
fi

# Install/check only after the file receipt is written in the installer tree:
# an interrupted first install must not leave an override with no file receipt.
# With a GUI this is synchronous; without one, prepare for the Aqua agent.
if [ -n "$passd_on" ]; then
  passd_valid=1
  while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
    [ "$unit" = piano-passd-policy ] || continue
    placed "$kind" "$R$dest" "$want" || passd_valid=0
  done < "$S/manifest.tsv"
  if [ "$passd_valid" != 1 ]; then say 'passd policy: incomplete unit; hook refused'; FAILED=1
  elif [ "$MODE" != --check ] && ! ours "$PASSD"; then say 'passd policy: file receipt missing; hook refused'; FAILED=1
  elif [ "$passd_on" = 0 ]; then
    if [ "$MODE" != --check ]; then sh "$R$PASSD" --remove || FAILED=1; fi
  elif [ "$MODE" = --check ]; then sh "$R$PASSD" --check || FAILED=1
  else
    # The policy drops to UID 501. The boot hook's umask can leave its
    # parent root-only even when the policy directory itself is owned by 501.
    if chmod a+x "$STATE"; then sh "$R$PASSD" --install || FAILED=1
    else say 'passd policy: state parent is not searchable; hook refused'; FAILED=1; fi
  fi
fi

# piano-swap-vm adds a volume to the macOS pool, more than files, so its step runs after the file receipt (docs/swap.md).
# The step makes one attempt: Data not mounted, diskutil not answering, a volatile Data volume (exit 3) is left to its job,
# which has the time. Anything else it refuses, or a --check whose record differs from the mount and the prefix, is a failure.
if [ -n "$swap_vm_on" ]; then
  swap_vm_valid=1
  while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
    [ "$unit" = piano-swap-vm ] || continue
    placed "$kind" "$R$dest" "$want" || swap_vm_valid=0
  done < "$S/manifest.tsv"
  if [ "$swap_vm_valid" != 1 ]; then say 'swap vm: incomplete unit; step refused'; FAILED=1
  elif [ "$MODE" != --check ] && ! ours "$SWAP_VM"; then say 'swap vm: file receipt missing; step refused'; FAILED=1
  else
    if [ "$MODE" = --check ]; then swap_vm_step=--check; else swap_vm_step=--install; fi
    swap_vm_line=$(swap_vm "$swap_vm_step")
    swap_vm_rc=$?
    [ -z "$swap_vm_line" ] || printf '%s\n' "$swap_vm_line"
    case "$swap_vm_rc:$swap_vm_step" in
      0:*) ;;
      3:--check) say 'swap vm: PENDING no result of this boot yet (its job runs once a boot)' ;;
      3:*) ;;
      *) say "swap vm: ${swap_vm_step} exit ${swap_vm_rc}: ${swap_vm_line#piano-swap-vm: }"; FAILED=1 ;;
    esac
  fi
fi

# Older release overlays placed these jobs outside the installer's receipt.
# Retire only the verified final14/carried-layer bytes at their original paths.
retire_legacy_aqua_agents() {
  legacy_domains=
  while read -r suffix release_hash; do
    legacy_label=com.unixnu.piano-$suffix
    legacy_dest=/Library/LaunchAgents/$legacy_label.plist
    [ -e "$R$legacy_dest" ] || [ -L "$R$legacy_dest" ] || continue
    # A loose job this manifest installs itself is managed, not legacy (stage.py --keep-loose-agents: the r5u3 coexistence layout).
    cut -f9 "$S/manifest.tsv" | grep -qxF "$legacy_dest" && continue
    if [ "$suffix" != monitor ]; then
      cut -f9 "$S/manifest.tsv" | grep -qxF "$LOGIN_JOB_DIR/$legacy_label.plist" || continue
    fi
    if [ "$MODE" = --check ]; then
      say "$legacy_dest: legacy Aqua job still present"
      return 1
    fi
    if ! safe_parents "$legacy_dest" || ! placed file "$R$legacy_dest" "$release_hash"; then
      say "$legacy_dest: unrecognized legacy Aqua job kept"
      return 1
    fi
    if [ -z "$legacy_domains" ]; then
      legacy_users=$(local_login_accounts) ||
        { say "$legacy_dest: could not enumerate local login accounts"; return 1; }
      legacy_domains=$(retirement_gui_domains '' "$legacy_users")
    fi
    for legacy_gui in $legacy_domains; do
      # The same label can already be loaded from the bundle in another session.
      if ! detail=$(bootout_if_loaded "$legacy_gui/$legacy_label" "$legacy_dest" 2>&1); then
        say "$legacy_dest: bootout failed in $legacy_gui; will retry: $detail"
        return 1
      fi
    done
    rm "$R$legacy_dest" || { say "$legacy_dest: retirement failed; will retry"; return 1; }
    say "$legacy_dest: retired in favor of Piano Monitor"
  done <<'EOF'
aerial-idle-still f76b5e5127db2a3d1ecae51dd9cde8c85f82be3924ea1ab006ced50495f17c63
camera-default 52c844d2d85e3c1f6df4441900993002f6e4b60643062de7e27383121a2a4eb0
coreimage-compat 5a6eb6d790401d0778a2aebf04719f0f68fe53cff69a75ddedc4e2e724a2661a
coreimage-restore b0b75d38a54f5ed03c7e7edfb4d2090980c251939ecbd02f14ce81f7db201c4c
login-front 82f8382a296bf75064f71ae6fe40d006f281cb0f9f4e454ad82e60bd3390f083
monitor 3d1c690fb907c961febdec1f626ef6e13f0b0d76ce3cda20d5ad06cab568c679
osk-watch 8c90e7878dd73b4a2e3d93d07579249f4d9ff3ccae9515de1ae823cd5a8a2419
passd-policy 2a92c2c91bdeaa493a6f707efadb9754af2ad2b5facdf2a21f777de5e9402cbd
rotated 075e4819e4d47048ea1a20c1dff46613298066d5bbcf3cebb47825fac168ec3a
slim-session f6c3b904e8d50b1f703ae534714c0c91202302669df28fa217bde0cd582d495e
EOF
}

# LaunchServices can attribute the bundled agents to an old per-user copy instead of the sealed
# /Applications app. Retire only our bundle id, and keep a rootless-path receipt for a manual revert.
retire_stale_user_app() {
  console_uid=$(stat -f %u "$R/dev/console" 2>/dev/null) || return 0
  console_user=$(stat -f %Su "$R/dev/console" 2>/dev/null) || return 0
  [ "$console_uid" -ge 501 ] 2>/dev/null || return 0
  case "$console_user" in
    ''|*[!A-Za-z0-9._-]*) say 'Piano Monitor: invalid console user; stale per-user app kept'; return 1 ;;
  esac
  user_app=/Users/$console_user/Applications/PianoMonitor.app
  [ -d "$R$user_app" ] && [ ! -L "$R$user_app" ] || return 0
  user_id=$(/usr/bin/plutil -extract CFBundleIdentifier raw -o - "$R$user_app/Contents/Info.plist" 2>/dev/null) || return 0
  [ "$user_id" = "$MONITOR_BUNDLE_ID" ] || return 0
  if [ "$MODE" = --check ]; then
    say "$user_app: stale per-user Piano Monitor copy still present"
    return 1
  fi
  stamp=$(date -u '+%Y%m%dT%H%M%SZ') || return 1
  backup=/private/var/piano/PianoMonitor.app.$console_user.$stamp
  if [ -e "$R$backup" ] || [ -L "$R$backup" ]; then
    say "$backup: dated Piano Monitor backup already exists; per-user app kept"
    return 1
  fi
  if ! safe_parents "$user_app" || ! safe_parents "$backup" || ! mkdirs "$R/private/var/piano"; then
    say "$user_app: unsafe backup path; per-user app kept"
    return 1
  fi
  if ! mv "$R$user_app" "$R$backup"; then
    say "$user_app: could not move the stale per-user copy"
    return 1
  fi
  if ! printf '%s\n' "$user_app$TAB$backup$TAB""mv $backup $user_app" >> "$USER_APP_RECEIPT"; then
    mv "$R$backup" "$R$user_app" || say "$backup: receipt failed and automatic restore failed"
    return 1
  fi
  say "$user_app: stale per-user copy moved to $backup (revert in $USER_APP_RECEIPT)"
}

first_login_queued=0
if [ "$FAILED" = 0 ] && awk -F '\t' -v file="$FIRST_LOGIN" '$9 == file && $3 == 1 {seen=1} END {exit !seen}' "$S/manifest.tsv"; then
  if [ "$MODE" = --check ]; then first_mode=--check; else first_mode=--queue; fi
  if /usr/bin/codesign --verify --strict "$R/Applications/PianoMonitor.app"; then
    if retire_stale_user_app && retire_legacy_aqua_agents && "$R$FIRST_LOGIN" "$first_mode" "$S/manifest.tsv"; then
      first_login_queued=1
    else FAILED=1; fi
  else say 'Piano Monitor seal failed; first-login registration refused'; FAILED=1; fi
fi

# 3. Jobs. Both reads of the manifest below are read-only.
# shellcheck disable=SC2094
while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
  case "$kind" in daemon|agent) ;; *) continue ;; esac
  case "$label" in
    "$STARTUP_SYSTEM"|"$STARTUP_AQUA"|"$STARTUP_LOGINWINDOW")
      if [ "$MODE" != --check ] && [ "$FAILED" != 0 ]; then continue; fi ;;
  esac
  primary_domain=$(domain_of "$kind" "$label")
  if [ "$label" = "$STARTUP_LOGINWINDOW" ] && [ -z "$primary_domain" ] && loaded gui/0 "$label"; then
    primary_domain=gui/0
  fi
  domains=$primary_domain
  if [ "$label" = "$STARTUP_AQUA" ]; then
    if ! extra_domains=$(startup_aqua_domains); then
      say 'startup supervisor: could not enumerate active Aqua domains'
      FAILED=1
    else
      domains=$(printf '%s\n' "$primary_domain" "$extra_domains" | awk 'NF && !seen[$0]++')
    fi
  fi
  if [ -z "$primary_domain" ]; then
    [ "$on" = 1 ] && say "$label: an agent; nobody is logged in: the next login window or login loads it"
  fi
  for d in $domains; do
  if [ "$MODE" = --check ]; then
    if [ "$d" != "$primary_domain" ]; then
      if loaded "$d" "$label" || disabled "$d" "$label" || [ "$on" = 0 ]; then
        say "startup supervisor $label: verified in $d"
      else
        say "startup supervisor $label: missing in $d"
        FAILED=1
      fi
      continue
    fi
    if loaded "$d" "$label"; then say "$label: loaded in $d"
    elif [ "$on" = 1 ] && disabled "$d" "$label"; then say "$label: on in the manifest, turned off by the owner (launchctl disable)"
    # launchd removes a LaunchOnlyOnce job after its one run of the boot (launchctl print then fails), so "not loaded" is its normal state
    elif [ "$on" = 1 ] && [ "$(/usr/bin/plutil -extract LaunchOnlyOnce raw -o - "$R$dest" 2>/dev/null)" = true ]; then say "$label: a run-once job (LaunchOnlyOnce): launchd drops it after its run"
    elif [ "$on" = 1 ]; then say "$label: on in the manifest but not loaded in $d"; FAILED=1
    else say "$label: off (launchctl enable $d/$label turns it on)"; fi
    continue
  fi
  if ! safe_parents "$dest" || ! placed "$kind" "$R$dest" "$want"; then
    say "$label: job file failed read-back"; FAILED=1; continue
  fi
  if [ "$unit" = piano-boot-quiet ]; then
    boot_quiet_want=$(awk -F '\t' -v p="$BOOT_QUIET" '$9 == p {print $7}' "$S/manifest.tsv")
    if ! safe_parents "$BOOT_QUIET" || ! placed file "$R$BOOT_QUIET" "$boot_quiet_want" || ! ours "$BOOT_QUIET" || ! ours "$dest"; then
      say 'boot quiet: incomplete install; job refused'
      FAILED=1
      continue
    fi
    if [ "$boot_quiet_on" = 0 ]; then
      boot_quiet_revert "$boot_quiet_want" || FAILED=1
      continue
    fi
    if [ -f "$STATE/boot-quiet/retiring" ]; then
      if ! rm -f "$STATE/boot-quiet/retiring"; then
        say 'boot quiet: could not clear retirement; job refused'
        FAILED=1
        continue
      fi
      CHANGED="$CHANGED$unit " # reapply if launchd loaded the disabled waiter before the install
    fi
  fi
  case "$CHANGED" in *" $unit "*) changed=1 ;; *) changed=0 ;; esac
  case "$label" in
    "$STARTUP_SYSTEM"|"$STARTUP_AQUA"|"$STARTUP_LOGINWINDOW")
      if [ -f "$STARTUP_RESTART" ]; then changed=1; fi ;;
  esac
  if loaded "$d" "$label"; then
    case "$label:$changed" in
      "$STARTUP_SYSTEM:0"|"$STARTUP_AQUA:0"|"$STARTUP_LOGINWINDOW:0")
        if [ "$CHANGED" != ' ' ] && launchctl print "$d/$label" 2>/dev/null |
          awk '$1 == "pid" && $2 == "=" && $3 > 0 {found=1} END {exit !found}'; then
          launchctl kill SIGUSR1 "$d/$label" || { say "$label: task refresh failed"; FAILED=1; }
        fi ;;
    esac
    [ "$changed" = 1 ] || continue
    case "$PLIST_CHANGED" in
      *" $unit "*)
        launchctl bootout "$d/$label" 2>/dev/null
        if ! detail=$(wait_for_bootout "$d/$label"); then
          say "$label: bootout in $d incomplete: $detail"; FAILED=1
        elif detail=$(bootstrap_after_bootout "$d" "$R$dest"); then say "$label: reloaded in $d (its job file changed)"
        elif bootstrap_rc=$?; [ "$d" = gui/0 ] && launchctl_print_absent "$bootstrap_rc" "$detail"; then
          say "$label: login window unavailable; the next login window loads it"
        elif [ "$on" = 0 ] || disabled "$d" "$label"; then say "$label: off now: booted out of $d"
        else say "$label: bootstrap in $d failed after the bootout: $detail"; FAILED=1; fi ;;
      *) if launchctl kickstart -k "$d/$label" > /dev/null 2>&1; then say "$label: restarted in $d (its files changed)"
         else say "$label: kickstart -k in $d failed"; FAILED=1; fi ;;
    esac
    continue
  fi
  [ "$on" = 1 ] || continue
  if disabled "$d" "$label"; then say "$label: turned off by the owner (launchctl disable): left off"; continue; fi
  if detail=$(LC_ALL=C launchctl bootstrap "$d" "$R$dest" 2>&1 >/dev/null); then say "$label: loaded in $d"
  elif bootstrap_rc=$?; [ "$d" = gui/0 ] && launchctl_print_absent "$bootstrap_rc" "$detail"; then
    say "$label: login window unavailable; the next login window loads it"
  else say "$label: launchctl bootstrap $d failed${detail:+: $detail}"; FAILED=1; fi
  done
done < "$S/manifest.tsv"

if [ -f "$STARTUP_RESTART" ]; then
  if [ "$MODE" = --check ]; then
    say 'startup supervisor: shared executable restart pending'
    FAILED=1
  elif [ "$FAILED" = 0 ]; then
    rm -f "$STARTUP_RESTART" || FAILED=1
  fi
fi

if [ "$MODE" = --check ] && [ -n "$startup_paths" ] && [ -z "$R" ]; then
  startup_check_btm || { say 'Login Items verification failed'; FAILED=1; }
fi

# Complete registration for an existing Aqua session before returning from a
# live install. Accounts without a GUI domain stay queued for the launchd job.
if [ "$MODE" = --live ] && [ "$FAILED" = 0 ] && [ "$first_login_queued" = 1 ]; then
  PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" "$R$FIRST_LOGIN" --run-live ||
    { say 'Piano Monitor live registration or launch failed'; FAILED=1; }
fi

result=ok
[ "$FAILED" = 0 ] || result=failed
say "$MODE done: $result (changed:${CHANGED% })"
if [ "$MODE" != --check ]; then write_last_log; fi
exit "$FAILED"
