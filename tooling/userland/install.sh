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
#     by stage.py); `launchctl enable system/<label>` (an agent: gui/<uid>/<label>) turns it on for good, here as at boot.
#   - A loaded job whose files changed is restarted (kickstart -k; bootout, wait for exit, and bootstrap when its plist changed).
#   - Agents go to the console user's session. If it is absent, launchd starts the installed version when that session opens.
#   - Piano's own startup jobs (docs/startup-jobs.md) are files in the App-cryptex view that launchd reads at boot. This script never
#     loads, stops or disables one: a change of them takes effect at the next boot, and a changed program restarts only its own task.
#   - A missing directory is made one level at a time, every level 0755 root:wheel (install -d -m 755 a/b/c sets c only; a and b took the
#     caller's umask: the layer apply runs with 077, which left v13.1y7's PianoMicNS.driver/ at 0700 and the HAL plug-in unreadable for
#     coreaudiod's driver service). Every directory of a plugin bundle (/Library/GPUBundles/<x>.bundle/..., /Library/Audio/Plug-Ins/HAL/
#     <x>.driver/..., /Library/PreferencePanes/<x>.prefPane/..., /Applications/PianoTabletSettings.app/...,
#     /Library/Input Methods/PianoTouchKeyboard.app/...: from the bundle root down to the file) is made 0755
#     root:wheel when it is not, also on an unchanged file; --check reports such a directory.
#   - The graphics driver's files change first, and never where the running system sees them: in a copy of their folder, which takes the
#     folder's place in one rename. The next start has the whole new driver, WindowServer included (docs/startup-jobs.md; W-563).
#   - A receipt-tracked file dropped from the manifest is retired if unchanged.
#     A still-staged .bundle keeps its staged layout. Saved originals from partial retirement are restored when that bundle drops out.
#     A changed file within a signed bundle blocks retirement and leaves the prior receipt in place.
#   - Extra entries in a staged signed .bundle are moved to a private sibling quarantine before sealing the receipt.
#   - kind link (LT-B3, gpu/cryptex2): DEST is a symbolic link; the staged file holds its absolute target (no newline; relative only
#     for a framework's own link in RecognizeMe.app, bundle_link) and the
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
CAMERA_ACTIVATE=/usr/local/libexec/piano-camera-activate
MONITOR_BUNDLE_ID=com.unixnu.piano-monitor
USER_APP_RECEIPT=$STATE/retired-user-apps.tsv
BOOT_QUIET_KEEP=0
BOOT_QUIET=/usr/local/libexec/piano-boot-quiet.sh
SWAP_VM=/usr/local/libexec/piano-swap-vm
SETUP_PAGES=/usr/local/libexec/piano-setup-pages
SETUP_PAGES_KEEP=0
UNLOCK_RESTORE=/usr/local/libexec/piano-unlock/restore_authdb.sh
UNLOCK_KEEP=0
# The startup layout (docs/startup-jobs.md). VIEW is stage.py's GPU_APP_LIBRARY, VIEW_POINT the place kernel 0074 shows it at.
VIEW=/private/var/ngpu/app-library
VIEW_POINT=/System/Volumes/Preboot/Cryptexes/App/System/Library
VIEW_ALIAS=/System/Cryptexes/App/System/Library
# The graphics driver is in two folders of NGPU, addons and VIEW/Frameworks, and VIEW/FrameworksInOS has the link that tells the kernel
# its place is the OS cryptex (stage.py GPU_OS_LINKS). The kernel shows them to macOS from before launchd starts.
NGPU=/private/var/ngpu
DRIVER_NEXT=$NGPU.next      # the copy being changed
DRIVER_SHOWN=$NGPU.shown    # what the running system shows, when that is no longer NGPU
DRIVER_AT=$NGPU             # where this run finds the driver's files: NGPU, or DRIVER_NEXT once one of them has to change
DRIVER_RESTART=$STATE/driver-restart
DRIVER_KEEP=0
STARTUP_BIN=/usr/local/libexec/PianoHelper
STARTUP_SYSTEM=com.unixnu.piano-system
STARTUP_SESSION=com.unixnu.piano-session
STARTUP_PREVIOUS=$STATE/startup-previous
STARTUP_REBOOT=$STATE/startup-reboot-pending
STARTUP_CHOICES=$R/Library/Preferences/com.unixnu.piano.startup-migrated
STARTUP_OFF=$R/Library/Preferences/com.unixnu.piano.startup-disabled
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

# Nothing is deleted recursively here, and an old name of ours is not taken for a file: an earlier round may have left a folder
# under it (startup-choices.before on pad2, 2026-12-26). What is stale goes, by rename, into one dated folder that the log names.
ASIDE=$STATE/aside-$(date +%Y%m%d-%H%M%S)-$$
aside() {   # aside PATH...: files, links and folders alike
  local stale to n
  for stale; do
    [ -e "$stale" ] || [ -L "$stale" ] || continue
    to=$ASIDE/${stale##*/} n=1
    while [ -e "$to" ] || [ -L "$to" ]; do n=$((n + 1)); to=$ASIDE/${stale##*/}.$n; done
    mkdir -p "$ASIDE" && mv "$stale" "$to" || { say "${stale#"$R"}: could not be moved aside"; return 1; }
    say "${stale#"$R"}: stale, moved aside to ${to#"$R"}"
  done
}

drop() {   # drop PATH...: a file or link goes, a folder in its place is moved aside
  local item
  for item; do
    if [ -d "$item" ] && [ ! -L "$item" ]; then aside "$item" || return 1; else rm -f "$item" || return 1; fi
  done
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
      sub(/^(files\/pad-install)?\/Library\/Input Methods\/PianoTouchKeyboard\.app\//, "/PianoTouchKeyboard.app/", s)
      return s ~ /^[A-Za-z0-9._+@\/-]+$/ && s !~ /(^|\/)\.{1,2}(\/|$)|\/\/|\/$/
    }
    /^#/ || /^$/ { next }
    NF != 10 || $1 !~ /^[a-z0-9][a-z0-9-]*$/ || $2 !~ /^(file|link|daemon|agent)$/ || $3 !~ /^[01]$/ ||
      $4 !~ /^0[0-7][0145][0145]$/ || $5 !~ /^[a-z_][a-z0-9_]*$/ || $6 !~ /^[a-z_][a-z0-9_]*$/ ||
      length($7) != 64 || $7 ~ /[^0-9a-f]/ || !path($8) || (index($8, "files/" $1 "/") != 1 &&
        !(($2 == "agent" || $2 == "daemon") && $8 == "files/pad-install" $9 &&
          $9 == "/Library/" ($2 == "agent" ? "LaunchAgents/" : "LaunchDaemons/") $10 ".plist")) ||
      !path($9) || $9 !~ /^\/(usr\/local\/|Library\/|Applications\/|private\/etc\/bluetool\/|private\/var\/(piano\/(bluetooth-path1|npu-dsp|direct-pure)|ngpu\/(addons|app-library))\/)/ ||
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

# console_uid: the owner of /dev/console (0 when it cannot be read). Below 501 nobody is logged in: root (0) or a system account such
# as _windowserver (88), which owns the console at a login window whose compositor is not up (pad1 2026-12-23: gui/88 refused the
# bootstrap with 125 "Domain does not support specified action"). Such a uid never has an Aqua domain of its own.
console_uid() {
  cu=$(stat -f %u "$R/dev/console" 2> /dev/null) || cu=0
  case "$cu" in ''|*[!0-9]*) cu=0 ;; esac
  echo "$cu"
}

# The graphics driver (W-563). A view belongs to the folder it was mounted from, whatever that folder is called later (bindfs holds its
# vnode), and the kernel looks up NGPU by name at each start. So with the two folders' parent exchanged for a changed copy, everything
# that runs keeps the whole old driver, programs started later included, and the next start has the whole new one. Files replaced in
# place are another matter: bindfs goes on showing those it has shown before, next to new ones.
driver_file() {   # driver_file DEST
  case "$1" in "$NGPU"/addons/*|"$VIEW"/Frameworks/*|"$VIEW"/FrameworksInOS/*) return 0 ;; esac
  return 1
}

driver_shown() {   # driver_shown FOLDER: the running system shows the driver of this copy of NGPU
  # A bundle in it, not the folder: a kernel may mount a view at the folder itself, and the root of a view has a number of its own.
  local bundle shown
  for bundle in "$1"/app-library/Frameworks/*.bundle; do
    shown=$(stat -L -f %i "$R$VIEW_POINT/Frameworks/${bundle##*/}" 2> /dev/null) || continue
    [ "$(stat -f %i "$bundle" 2> /dev/null)" != "$shown" ] || return 0
  done
  return 1
}

driver_waits() {   # the next start has another driver than this one
  driver_shown "$R$DRIVER_SHOWN" || driver_shown "$R$DRIVER_NEXT"
}

driver_clean() {   # the copies of earlier runs go, but not the one the running system shows (a run may have ended right after the exchange)
  local copy
  [ -d "$R$NGPU" ] || return 0
  for copy in "$R$DRIVER_SHOWN" "$R$DRIVER_NEXT"; do
    { [ -e "$copy" ] || [ -L "$copy" ]; } && ! driver_shown "$copy" || continue
    rm -rf "$copy" || return 1
  done
  if [ -d "$R$DRIVER_NEXT" ]; then mv "$R$DRIVER_NEXT" "$R$DRIVER_SHOWN"; fi
}

driver_change() {   # driver_change DEST: DEST is about to change. Sets dst, and dir, to where that is done
  driver_file "$1" && [ "$startup_phase" = driver ] || return 0
  if [ "$DRIVER_AT" = "$NGPU" ]; then
    mkdirs "$R$NGPU" && driver_clean && cp -cRp "$R$NGPU" "$R$DRIVER_NEXT" ||
      { say 'graphics driver: no copy of its folder could be made'; return 1; }
    DRIVER_AT=$DRIVER_NEXT
  fi
  dst=$R$DRIVER_AT${1#"$NGPU"}
  dir=${dst%/*}
}

# Files the new driver no longer has. One that replaced somebody else's file is left to the receipt step, which puts that one back.
driver_retire() {
  local gone kind want dest dst dir
  [ -f "$STATE/receipt.tsv" ] || return 0
  gone=$(awk -F '\t' 'FILENAME == ARGV[1] {keep[tolower($9)]=1; next} !/^#/ && !keep[tolower($9)] {print $2 "\t" $7 "\t" $9}' \
    "$MANIFEST" "$STATE/receipt.tsv") || return 1
  while IFS=$TAB read -r kind want dest; do
    driver_file "$dest" || continue
    if [ -e "$STATE/prev$dest" ] || [ -L "$STATE/prev$dest" ] || [ -e "$STATE/prev-sha256$dest" ]; then in_staged_bundle "$dest" || continue; fi
    safe_parents "$dest" && placed "$kind" "$R$DRIVER_AT${dest#"$NGPU"}" "$want" || continue
    driver_change "$dest" && drop "$dst" || return 1
  done <<EOF
$gone
EOF
}

flush() {   # what was written so far is on the disk
  { [ -x "$R$STARTUP_BIN" ] && startup_sync; } || [ -n "$R" ] || sync
}

exchange() {   # exchange FOLDER FOLDER: both names in one step of the file system (renameatx_np with RENAME_SWAP)
  /usr/bin/perl -e 'exit(syscall(488, -2, $ARGV[0], -2, $ARGV[1], 2) == 0 ? 0 : 1)' "$1" "$2"
}

driver_finish() {   # driver_finish FAILED: the changed copy takes the folder's place, or goes
  [ "$DRIVER_AT" != "$NGPU" ] || return 0
  DRIVER_AT=$NGPU
  flush
  if [ "$1" != 0 ] || ! exchange "$R$DRIVER_NEXT" "$R$NGPU"; then
    rm -rf "$R$DRIVER_NEXT"
    say 'graphics driver: not changed, the one before stays whole'
    return 1
  fi
  # Cut before this start and only completed now: piano-update restarts once more.
  if [ "$MODE" = --boot ] && driver_waits; then /usr/sbin/sysctl -n kern.bootsessionuuid > "$DRIVER_RESTART"; fi
  flush
  driver_clean
}

domain_of() {   # domain_of KIND: system, gui/<uid> of the console user (uid 501 and up), or nothing (an agent with nobody logged in)
  if [ "$1" = daemon ]; then echo system; return; fi
  u=$(console_uid)
  if [ "$u" -ge 501 ]; then echo "gui/$u"; fi
}

loaded() { launchctl print "$1/$2" > /dev/null 2>&1; }

local_login_accounts() {
  [ -n "$R" ] || dscl . -list /Users UniqueID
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
    domain_of agent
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

# bootout_if_loaded SERVICE
bootout_if_loaded() {
  local out rc bootout_error bootout_wait
  rc=0
  out=$(LC_ALL=C launchctl print "$1" 2>&1) || rc=$?
  if [ "$rc" -ne 0 ]; then
    launchctl_print_absent "$rc" "$out" && return 0
    printf '%s\n' "$out" >&2
    return 1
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
# enabled DOMAIN LABEL: the owner turned it on (launchctl enable), which launchd puts before the plist's Disabled
enabled() { launchctl print-disabled "$1" 2> /dev/null | grep -Eq "\"$2\" => (enabled|false)"; }

# mkdirs DIR: DIR and every missing parent, one level at a time, each 0755 (root:wheel)
mkdirs() {
  [ -d "$1" ] && return 0
  mkdirs "$(dirname "$1")" || return 1
  if [ "$NOCHOWN" = 1 ]; then install -d -m 755 "$1"; else install -d -o root -g wheel -m 755 "$1"; fi
}

# bundle_dirs DEST: the directories of DEST's plugin bundle, from DEST's parent up to the bundle root (none outside a bundle)
bundle_dirs() {
  case "$1" in /Library/GPUBundles/*.bundle/*|/Library/Audio/Plug-Ins/HAL/*.driver/*|/Library/Security/SecurityAgentPlugins/*.bundle/*|/Library/Video/Plug-Ins/*.bundle/*|/Library/PreferencePanes/*.prefPane/*|/Applications/PianoCamera.app/*|/Applications/PianoTabletSettings.app/*|/Applications/PianoMonitor.app/*|/Applications/RecognizeMe.app/*|"/Library/Input Methods/PianoTouchKeyboard.app"/*) ;; *) return 0 ;; esac
  bd=$(dirname "$1")
  while [ "$bd" != / ]; do
    echo "$bd"
    case "${bd##*/}" in *.bundle|*.driver|*.prefPane|PianoCamera.app|PianoTabletSettings.app|PianoMonitor.app|RecognizeMe.app|PianoTouchKeyboard.app) return 0 ;; esac
    bd=$(dirname "$bd")
  done
}

# bundle_link DEST TARGET: a framework's own relative link inside the RecognizeMe add-on (Versions/Current -> B), or a
# sibling SONAME link in /usr/local/lib (libcdsprpc.so -> libcdsprpc.dylib). Without '..' and without a leading '/' it cannot
# leave its directory or framework; every other link target is absolute.
bundle_link() {
  case "$1" in
    /Applications/RecognizeMe.app/Contents/Frameworks/*.framework/*)
      case "/$2/" in *//*|*/./*|*/../*|/-*|*[!A-Za-z0-9._+/-]*) return 1 ;; esac
      return 0 ;;
    /usr/local/lib/*)
      case "$2" in ''|.*|*/*|*[!A-Za-z0-9._+-]*) return 1 ;; esac
      return 0 ;;
    *) return 1 ;;
  esac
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
  }' "$MANIFEST"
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
    }' "$MANIFEST" "$@") || return 1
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
    "$MANIFEST" "$STATE/receipt.tsv") ||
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
# Pack installs publish a merged file list under the same lock. The OS stage and its SHA256SUMS keep their identity.
MANIFEST=$S/manifest.tsv
if [ -f "$S/manifest.packs.tsv" ]; then MANIFEST=$S/manifest.packs.tsv; fi
[ -f "$MANIFEST" ] || { say "no manifest at $MANIFEST"; exit 1; }
valid_rows "$MANIFEST" || { say 'manifest has malformed or duplicate rows'; exit 1; }
SIGNED_BUNDLES=$(staged_signed_bundles) || exit 1
# Use the outermost .bundle and preserve the manifest's path spelling.
STAGED_BUNDLES=$(LC_ALL=C awk -F '\t' '!/^#/ && match($9, /\.[bB][uU][nN][dD][lL][eE]\//) {
  root=substr($9, 1, RSTART+RLENGTH-2)
  if (!seen[root]++) print root
}' \
  "$MANIFEST") || exit 1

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

# policy_unit_on UNIT HELPER [JOB KIND]: 1 or 0, the switch of a unit whose helper changes persistent state; nothing without the unit.
# It must be complete: the helper, and the job row when the unit has one (an earlier kit's passd policy; the others are tasks).
policy_unit_on() {
  awk -F '\t' -v unit="$1" -v helper="$2" -v job="${3:-}" -v kind="${4:-}" '
  $1 == unit || $9 == helper || (job != "" && $9 == job) {
    if (NF != 10 || $1 != unit || $3 !~ /^[01]$/ || $5 != "root" || $6 != "wheel")
      bad = 1
    if ($9 == helper && $2 == "file" && $4 == "0755" && $10 == "-") {
      helpers++; on = $3
    } else if (job != "" && $9 == job && $2 == kind && $4 == "0644" && ((kind == "file" && $10 == "-") || (kind != "file" && $10 == "com.unixnu." unit))) {
      jobs++; job_on = $3
    } else bad = 1
  }
  END {
    if (bad || ((helpers || jobs) && (helpers != 1 || jobs != (job != "") || (job != "" && on != job_on)))) exit 1
    if (helpers) print on
  }' "$MANIFEST"
}
# A stage of the PianoHelper layout has the system service's plist.
startup_new=$(awk -F '\t' -v p="$VIEW/LaunchDaemons/$STARTUP_SYSTEM.plist" '$9 == p {print 1}' "$MANIFEST")
passd_kind="file"
if [ -n "$startup_new" ]; then PASSD_AGENT=   # a task of PianoHelper
elif awk -F '\t' '$9 == "/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist" {found=1} END {exit !found}' "$MANIFEST"; then
  PASSD_AGENT=/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist
  passd_kind=agent
fi
passd_on=$(policy_unit_on piano-passd-policy "$PASSD" "$PASSD_AGENT" "$passd_kind") ||
  { say 'passd policy: incomplete or invalid unit; hook refused'; exit 1; }
boot_quiet_on=$(policy_unit_on piano-boot-quiet "$BOOT_QUIET") ||
  { say 'boot quiet: incomplete or invalid unit; hook refused'; exit 1; }
swap_vm_on=$(policy_unit_on piano-swap-vm "$SWAP_VM") ||
  { say 'swap vm: incomplete or invalid unit; hook refused'; exit 1; }

# Piano's startup layout (docs/startup-jobs.md): one system service, one session helper and the USB recovery shell, whose plists are
# in the App-cryptex view. An upgrade puts them there and moves the earlier definitions out of /Library; a rollback (the release's
# rollback runs this installer with the preceding stage) puts those back first. No job is loaded, stopped or disabled here: what
# runs now runs until the reboot. PianoHelper leaves a task alone while an earlier definition of it is on disk, so a boot after a
# cut at any step finds one owner per task.
startup_job() {   # startup_job DEST: a launchd definition of ours, in the view or where an earlier layout had it
  case "$1" in
    "$LOGIN_JOB_DIR"/com.unixnu.piano-*.plist) return 0 ;;
    "$VIEW"/LaunchDaemons/*.plist|"$VIEW"/LaunchAgents/*.plist) return 0 ;;
    /Library/LaunchDaemons/com.unixnu.piano-*.plist|/Library/LaunchAgents/com.unixnu.piano-*.plist) return 0 ;;
    /Library/LaunchDaemons/com.unixnu.pianousb-shell.plist|/Library/LaunchDaemons/org.droidvm.run.0.plist) return 0 ;;
  esac
  return 1
}

startup_on_disk() {   # the earlier definitions: sealed in Piano Monitor, in /Library, and the one-job-per-task layout's in the view
  local file
  for file in "$R$LOGIN_JOB_DIR"/*.plist "$R"/Library/LaunchDaemons/*.plist "$R"/Library/LaunchAgents/*.plist "$R$VIEW"/LaunchDaemons/*.plist "$R$VIEW"/LaunchAgents/*.plist; do
    { [ -e "$file" ] || [ -L "$file" ]; } && startup_job "${file#"$R"}" || continue
    cut -f9 "$MANIFEST" | grep -qxF "${file#"$R"}" || printf '%s\n' "${file#"$R"}"
  done
  return 0
}

startup_sync() { "$R$STARTUP_BIN" sync-volume "$R/Library"; }

startup_retire() {
  local path
  for path in $(startup_on_disk); do
    safe_parents "$path" && safe_parents "/private/var/db/piano-userland/startup-previous$path" &&
      mkdir -p "$STARTUP_PREVIOUS${path%/*}" && mv -fh "$R$path" "$STARTUP_PREVIOUS$path" ||
      { say "$path: could not be retired"; return 1; }
    say "$path: retired (its task runs from the App-cryptex view at the next boot)"
  done
}

# The definitions no manifest has (the seed's boot job, a hand-placed one) come back from the upgrade's copies.
startup_restore() {
  local saved path
  for saved in "$STARTUP_PREVIOUS"/Library/Launch*/*.plist; do
    [ -e "$saved" ] || [ -L "$saved" ] || continue
    path=${saved#"$STARTUP_PREVIOUS"}
    if [ -e "$R$path" ] || [ -L "$R$path" ] || cut -f9 "$MANIFEST" | grep -qxF "$path"; then continue; fi
    safe_parents "$path" && mkdirs "$R${path%/*}" && cp -pPR "$saved" "$R$path.piano-new" && mv -fh "$R$path.piano-new" "$R$path" ||
      { say "$path: could not be restored"; return 1; }
    say "$path: restored"
  done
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
      if (id ~ /^(com[.]unixnu[.]piano[A-Za-z0-9_.-]*|org[.]droidvm[.]run[.]0)$/ && type != "")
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

# What an earlier layout has switched off, and PianoHelper cannot see on its own, goes into the list that layout's supervisor
# already used for its tasks ("DOMAIN LABEL STATE" a line). The file as it was is kept for a rollback.
startup_choice() {   # startup_choice DOMAIN LABEL STATE
  # A newer explicit opt-out still counts beside a kit default. Keep the
  # original lines for rollback and avoid adding duplicates after a cut.
  if awk -v d="$1" -v n="$2" -v s="$3" '$1 == d && $2 == n &&
      ($3 == s || $3 == "disabled" || $3 == "pending") {found=1} END {exit !found}' "$STARTUP_CHOICES.new"; then return 0; fi
  case "$3" in
    unregistered|default-off) say "$2: earlier kit default in $1, recorded for rollback" ;;
    *) say "$2: $3 in $1: stays off" ;;
  esac
  printf '%s %s %s\n' "$1" "$2" "$3" >> "$STARTUP_CHOICES.new"
}

startup_record_choices() {
  local domains domain label overrides uid status btm state file scope requests=$STATE/login-items
  mkdirs "$R/Library/Preferences" && mkdir -p "$STARTUP_PREVIOUS" && drop "$STARTUP_CHOICES.new" || return 1
  if [ -f "$STARTUP_CHOICES" ]; then cp -p "$STARTUP_CHOICES" "$STARTUP_CHOICES.new"; else : > "$STARTUP_CHOICES.new"; fi || return 1
  if [ ! -f "$STARTUP_PREVIOUS/choices" ]; then
    cp -p "$STARTUP_CHOICES.new" "$STARTUP_PREVIOUS/choices.new" && mv -fh "$STARTUP_PREVIOUS/choices.new" "$STARTUP_PREVIOUS/choices" || return 1
  fi
  domains=$(startup_gui_candidates) || return 1
  for domain in system $domains; do
    uid=${domain#gui/}
    overrides=$(startup_override_list "$domain") || return 1
    if [ -z "$overrides" ] && [ "$domain" != system ]; then overrides=$(startup_override_list "user/$uid") || return 1; fi
    # Without that account's session, launchd's file for it.
    file=$R/private/var/db/com.apple.xpc.launchd/disabled.$uid.plist
    if [ -z "$overrides" ] && [ -f "$file" ]; then
      overrides=$(/usr/bin/plutil -p "$file" | awk '$2 == "=>" {gsub(/"/,"",$1); print $1, ($3 ~ /^(1|true)$/ ? "disabled" : "enabled")}') || return 1
    fi
    # The one-job-per-task layout kept every choice in launchd's own list: where that can be read, it is the current one.
    case "$domain" in system) scope=LaunchDaemons ;; *) scope=LaunchAgents ;; esac
    for file in "$R$VIEW/$scope"/com.unixnu.piano-*.plist; do
      { [ -f "$file" ] && [ -n "$overrides" ]; } || continue
      label=${file##*/}; label=${label%.plist}
      case "$domain:$label" in
        system:"$STARTUP_SYSTEM"|*:"$STARTUP_SESSION") continue ;;
        gui/0:*-loginwindow|system:*) ;;
        gui/0:*|*:*-loginwindow) continue ;;
      esac
      state=$(printf '%s\n' "$overrides" | awk -v n="$label" '$1 == n {print $2; exit}')
      label=${label%-aqua}
      if [ "$label" = com.unixnu.piano-wifi-join ]; then
        [ "$state" = disabled ] || continue
        label=com.unixnu.piano-airportd-kick   # its last step now
      fi
      awk -v d="$domain" -v n="$label" '!($1 == d && $2 == n)' "$STARTUP_CHOICES.new" > "$STARTUP_CHOICES.tmp" &&
        mv -fh "$STARTUP_CHOICES.tmp" "$STARTUP_CHOICES.new" || return 1
      if [ "$state" = disabled ]; then startup_choice "$domain" "$label" disabled || return 1; fi
    done
    # The jobs that stood beside the supervisor. The Wi-Fi join is the last step of the airportd-kick task now.
    case "$domain" in
      system)
        while read -r label scope; do
          [ -f "$R/Library/LaunchDaemons/$label.plist" ] || continue
          printf '%s\n' "$overrides" | grep -qxF "$label disabled" || continue
          startup_choice system "$scope" disabled || return 1
        done <<EOF
com.unixnu.piano-lw-quiet com.unixnu.piano-lw-quiet
com.unixnu.piano-power-settings com.unixnu.piano-power-settings
com.unixnu.piano-bluetooth-path1 com.unixnu.piano-bluetooth-path1
com.unixnu.piano-wifi-join com.unixnu.piano-airportd-kick
EOF
        continue ;;
      gui/0)
        label=com.unixnu.piano-osk-watch-loginwindow
        if [ -f "$R/Library/LaunchAgents/$label.plist" ] && printf '%s\n' "$overrides" | grep -qxF "$label disabled"; then
          startup_choice gui/0 "$label" disabled || return 1
        fi
        continue ;;
    esac
    # The two agents an earlier Piano Monitor registered. An account whose registration never ran has made no choice.
    [ -f "$requests/done/$uid" ] || [ -f "$requests/failed/$uid" ] || continue
    status=; btm=
    if launchctl print "user/$uid" > /dev/null 2>&1; then status=$(startup_user_app "$uid") || status=; fi
    if [ -z "$status" ] && [ -z "$R" ]; then btm=$(startup_btm) || btm=; fi
    for label in com.unixnu.piano-osk-watch com.unixnu.piano-passd-policy; do
      [ -f "$R$LOGIN_JOB_DIR/$label.plist" ] || continue   # retired by a run that was cut: its choice is in the list already
      grep -qxF "$label.plist" "$requests/done/$uid" "$requests/failed/$uid" 2>/dev/null || continue
      if printf '%s\n' "$overrides" | grep -qxF "$label disabled"; then state=disabled
      else
        state=$(printf '%s\n' "$status" | awk -v n="$label.plist" '$1 == n {sub(/^status=/,"",$2); print $2; exit}')
        [ -n "$state" ] || state=$(printf '%s\n' "$btm" | awk -v u="$uid" -v n="$label" '
          $1 == u && $2 == n && $3 == "bundled-agent" {print ($4 == "enabled" ? 1 : 2); exit}')
        case "$state" in 1) continue ;; 2) state=pending ;; *) state=unregistered ;; esac
      fi
      startup_choice "$domain" "$label" "$state" || return 1
    done
  done
  chmod 0644 "$STARTUP_CHOICES.new" && mv -fh "$STARTUP_CHOICES.new" "$STARTUP_CHOICES"
}

# Rollback: hand each choice back to what that layout reads. A single job knows only launchd's own switch; an agent that was not
# registered stays so (its account counts as done for the old kit); the list is the old one again.
startup_restore_choices() {
  local label file uid requests=$STATE/login-items
  for label in lw-quiet power-settings bluetooth-path1 wifi-join; do
    [ -f "$R/Library/LaunchDaemons/com.unixnu.piano-$label.plist" ] || continue
    file=$label
    [ "$label" != wifi-join ] || file=airportd-kick
    if grep -qxF "com.unixnu.piano-$file" "$STARTUP_OFF" 2>/dev/null && ! disabled system "com.unixnu.piano-$label"; then
      launchctl disable "system/com.unixnu.piano-$label" || return 1
      say "com.unixnu.piano-$label: switched off for the earlier layout too"
    fi
  done
  if [ -x "$R$FIRST_LOGIN" ] && cut -f9 "$MANIFEST" | grep -qxF "$FIRST_LOGIN"; then
    "$R$FIRST_LOGIN" --queue "$MANIFEST" || return 1
    for file in "$requests"/pending/*; do
      [ -f "$file" ] || continue
      uid=${file##*/}
      if [ -f "$STARTUP_CHOICES" ] && awk -v d="gui/$uid" '$1 == d && $3 ~ /^(unregistered|disabled)$/ &&
           $2 ~ /^com[.]unixnu[.]piano-(osk-watch|passd-policy)$/ {found=1} END {exit !found}' "$STARTUP_CHOICES"; then
        cp "$requests/bundle" "$requests/applied/$uid" && mv -f "$file" "$requests/done/$uid" || return 1
        say "Piano Monitor: the keyboard and Wallet agents of uid $uid stay unregistered"
      else
        drop "$file" || return 1   # the earlier kit queues it at the next boot
      fi
    done
  fi
  [ -f "$STARTUP_PREVIOUS/choices" ] || return 0
  if [ -s "$STARTUP_PREVIOUS/choices" ]; then
    cp -p "$STARTUP_PREVIOUS/choices" "$STARTUP_CHOICES.new" && mv -fh "$STARTUP_CHOICES.new" "$STARTUP_CHOICES"
  else drop "$STARTUP_CHOICES"; fi
}

# Without kernel 0074's view launchd never sees the new jobs, so nothing of the running layout may go.
startup_view_ready() {
  mount | grep -qF " on $VIEW_POINT " && return 0
  say 'startup layout: this boot has no App-cryptex view (kernel patch 0074 and sheng-gpu-addon=1); the startup jobs stay as they were'
  return 1
}

startup_mark_reboot() {
  /usr/sbin/sysctl -n kern.bootsessionuuid > "$STARTUP_REBOOT.new" && mv -fh "$STARTUP_REBOOT.new" "$STARTUP_REBOOT"
}

# The files of this stage are in place. Each step is on the disk before the next one starts.
startup_finish() {
  local file
  if [ "$startup_direction" = upgrade ]; then
    startup_sync && startup_retire || return 1
    if [ "$startup_pending" = 1 ]; then startup_mark_reboot || return 1; fi
    # Records of the one-job-per-task layout's installer: nothing reads them any more.
    aside "$STATE/startup-retired" "$STATE"/startup-choices.* "$STATE"/startup-handover* "$STATE/startup-kept" || return 1
  else
    startup_restore && startup_restore_choices && startup_sync || return 1
    for file in "$R$VIEW"/LaunchDaemons/com.unixnu.piano*.plist "$R$VIEW"/LaunchAgents/com.unixnu.piano*.plist; do
      cut -f9 "$MANIFEST" | grep -qxF "${file#"$R"}" || drop "$file" || return 1
    done
    startup_sync && aside "$STARTUP_PREVIOUS" && drop "$STARTUP_REBOOT" || return 1
  fi
  startup_sync
}

# --check of this layout, after the reboot that starts it.
startup_loaded_from_view() {   # startup_loaded_from_view DOMAIN LABEL
  local detail path
  detail=$(LC_ALL=C launchctl print "$1/$2" 2>&1) || { say "$2: not loaded in $1"; return 1; }
  path=$(printf '%s\n' "$detail" | awk '/^[[:space:]]*path = / {sub(/^[[:space:]]*path = /, ""); print; exit}')
  case "$path" in
    "$VIEW_ALIAS"/Launch*/"$2.plist"|"$VIEW_POINT"/Launch*/"$2.plist") say "$2: loaded in $1 from $path" ;;
    *) say "$2: loaded in $1 from ${path:-an unknown path}, not from the App-cryptex view"; return 1 ;;
  esac
}

startup_check() {
  local path domains domain uid bad=0
  for path in $(startup_on_disk); do say "$path: a startup job is still in place"; bad=1; done
  if [ "$startup_pending" = 1 ] && [ "$(cat "$STARTUP_REBOOT" 2>/dev/null)" = "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" ]; then
    say 'startup layout: in place, takes effect at the next boot'
    return "$bad"
  fi
  startup_loaded_from_view system "$STARTUP_SYSTEM" || bad=1
  startup_loaded_from_view system com.unixnu.pianousb-shell || bad=1
  domains=$(startup_aqua_domains) || { say 'startup layout: could not list the open sessions'; return 1; }
  if [ -z "$domains" ]; then say "$STARTUP_SESSION: an agent; nobody is logged in: the next login window or login loads it (deferred: console uid $(console_uid))"; fi
  for domain in $domains; do
    startup_loaded_from_view "$domain" "$STARTUP_SESSION" || bad=1
  done
  uid=${domains%%"$NL"*}; uid=${uid#gui/}
  "$R$STARTUP_BIN" tasks "${uid:-501}" | while read -r domain path; do say "task $domain: $path"; done
  # For information: macOS drops the record of a job that is gone in its own time. The regress row judges the records.
  if [ -z "$R" ]; then
    startup_btm | while read -r uid path domains; do say "Login Items: record of uid $uid: $path (${domains% *}, ${domains##* })"; done
  fi
  return "$bad"
}

startup_direction=
startup_pending=0
if [ -n "$startup_new" ]; then
  loaded system "$STARTUP_SYSTEM" || startup_pending=1
  [ -z "$(startup_on_disk)" ] || startup_direction=upgrade
elif [ -e "$R$VIEW/LaunchDaemons/$STARTUP_SYSTEM.plist" ] || [ -d "$STARTUP_PREVIOUS" ]; then
  startup_direction=rollback
fi
if [ -n "$startup_new" ] && [ "$startup_pending" = 0 ] && [ "$MODE" != --check ]; then drop "$STARTUP_REBOOT"; fi
if [ -z "$startup_new" ] && loaded system "$STARTUP_SYSTEM"; then startup_pending=1; fi
# This stage takes a DirectMetal pack out: until a restart the App-cryptex view goes on showing the pack's files.
if [ "$MODE" = --live ] && grep -q '^directmetal	' "$STATE/receipt.tsv" 2>/dev/null && ! grep -q '^directmetal	' "$MANIFEST"; then
  startup_mark_reboot || exit 1
fi

if [ "$MODE" != --check ]; then
  driver_clean || { say 'graphics driver: an earlier copy of its folder could not be removed'; exit 1; }
  # An installer that was cut while it added a row left half of it. The row comes before the file it is for, so that file is as it was.
  if [ -s "$STATE/pending.tsv" ] && [ -n "$(tail -c 1 "$STATE/pending.tsv")" ]; then
    say 'pending.tsv: its last row was cut; dropped'
    sed '$d' "$STATE/pending.tsv" > "$STATE/pending.tsv.write" && mv -fh "$STATE/pending.tsv.write" "$STATE/pending.tsv" || exit 1
  fi
  for rows in receipt.tsv pending.tsv; do
    if [ -e "$STATE/$rows" ]; then
      valid_rows "$STATE/$rows" || { say "$rows has malformed or duplicate rows"; exit 1; }
    fi
  done
  # Check before any payload write or receipt recovery. A rollback emitter
  # can also use this while holding the lock, before activating an old stage.
  check_bundle_retirements || exit "$FAILED"
  if [ "$MODE" = --check-retirements ]; then
    # Before a new stage replaces the one in place.
    if [ "$startup_direction" = upgrade ]; then startup_view_ready || exit 1; fi
    exit 0
  fi
  if [ "$startup_direction" = upgrade ] && ! startup_view_ready; then
    startup_direction=
    FAILED=1
  fi
  if [ "$startup_direction" = upgrade ]; then
    startup_record_choices || { say "the owner's startup choices could not be read; nothing changed"; exit 1; }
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
  # Publish complete rows so the recovery pass never reads a partial append.
  { cat "$STATE/pending.tsv" && receipt_row; } > "$STATE/pending.tsv.write" &&
    mv -fh "$STATE/pending.tsv.write" "$STATE/pending.tsv" || exit 1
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
    mkdirs "$(dirname "$dst")" && drop "$dst.piano-prev" &&
      cp -pPR "$original" "$dst.piano-prev" && [ "$(fingerprint "$dst.piano-prev")" = "$sig" ] &&
      mv -fh "$dst.piano-prev" "$dst" && [ "$(fingerprint "$dst")" = "$sig" ] || return 1
  fi
  printf '%s\n' "$dest" >> "$STATE/retired.tsv.new" || exit 1
  say "$dest: no longer in the manifest: the file it had replaced is back"
}

# leave_changed DEST: the owner replaced DEST after this installer did, and the manifest drops it. Theirs stays. The copy of the file
# from before moves aside under its own sha256: were it still in place, the next take-over would count DEST as saved and lose theirs.
leave_changed() {
  original=$STATE/prev$1
  if [ -e "$original" ] || [ -L "$original" ]; then
    sig=$(fingerprint "$original") || return 1
    mv -fh "$original" "$original.${sig##* }" || return 1
  fi
  rm -f "$STATE/prev-sha256$1"
}

restore_original() {
  # A replacement seal describes the new layout. Keep saved originals in prev
  # for rollback, since restoring them into the updated bundle would break its seal.
  case "$dest" in *.[bB][uU][nN][dD][lL][eE]/*)
    while IFS= read -r signed_bundle; do
      [ -n "$signed_bundle" ] || continue
      case "$dest" in "$signed_bundle"/*)
        drop "$dst" || return 1
        say "$dest: retired from the signed bundle"
        return 0 ;;
      esac
    done <<EOF
$SIGNED_BUNDLES
EOF
  esac
  # Keep the snapshot in prev while the kit still stages the bundle.
  if in_staged_bundle "$dest"; then
    drop "$dst" || return 1
    say "$dest: retired from the staged bundle (no longer in its layout)"
    return 0
  fi
  original=$STATE/prev$dest
  stamp=$STATE/prev-sha256$dest
  # A file this installer took over in Piano's own namespace was an earlier Piano overlay's copy (hand-deployed before the
  # receipt existed), never Apple's or the owner's: a dropped row removes it, as a row it installed itself (r5u9z pad2: putting
  # back the 12-02 copy of the retired piano-lw-quiet relaunched it at boot). Apple ships no com.unixnu.* job and nothing under
  # /usr/local. The snapshot in $STATE/prev stays.
  case "$dest" in
    /Library/LaunchDaemons/com.unixnu.piano-*.plist|/Library/LaunchAgents/com.unixnu.piano-*.plist|/usr/local/libexec/piano-*|/usr/local/bin/piano-*|/usr/local/lib/libcdsprpc.*|/usr/local/include/piano-fastrpc/*)
      if [ -e "$original" ] || [ -L "$original" ] || [ -e "$stamp" ]; then
        drop "$dst" || return 1
        say "$dest: removed (no longer in the manifest; the copy it had replaced was an earlier Piano overlay's, kept in $STATE/prev)"
        return 0
      fi ;;
  esac
  if [ -e "$original" ] || [ -L "$original" ] || [ -e "$stamp" ]; then
    restore_saved_original tracked
  else
    drop "$dst" || return 1
    say "$dest: removed (no longer in the manifest)"
  fi
}

restore_deferred_bundle_originals() {
  local paths managed saved_path dest dst original stamp
  [ -d "$STATE/prev-sha256" ] || return 0
  paths=$(cd "$STATE/prev-sha256" && LC_ALL=C find -P . -path '*.[bB][uU][nN][dD][lL][eE]/*' -type f -print) || return 1
  [ -n "$paths" ] || return 0
  set -- "$MANIFEST" "$STATE/receipt.tsv.new"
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
if [ "$MODE" != --check ] && ours "$FIRST_LOGIN" && ! cut -f9 "$MANIFEST" | grep -qxF "$FIRST_LOGIN"; then
  first_want=$(awk -F '\t' -v file="$FIRST_LOGIN" '$9 == file {print $7}' "$STATE/receipt.tsv")
  if ! safe_parents "$FIRST_LOGIN" || ! placed file "$R$FIRST_LOGIN" "$first_want"; then
    say 'first-login rollback helper missing or changed; receipt kept'; exit 1
  fi
  "$R$FIRST_LOGIN" --revert || exit 1
fi

# 1. Files.
failed_before=$FAILED
FAILED=0
for startup_phase in driver payload jobs; do
while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
  case "$unit" in ''|'#'*) continue ;; esac
  dst=$R$dest
  if driver_file "$dest"; then
    [ "$startup_phase" = driver ] || continue
    dst=$R$DRIVER_AT${dest#"$NGPU"}
  elif startup_job "$dest"; then [ "$startup_phase" = jobs ] || continue
  else [ "$startup_phase" = payload ] || continue; fi
  src=$S/$staged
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
  [ -d "$dir" ] || driver_change "$dest" || { FAILED=1; continue; }
  mkdirs "$dir" || { say "$dest: its directory could not be made: $unit not installed"; FAILED=1; continue; }
  if [ "$kind" = link ]; then
    target=$(cat "$src")
    case "$target" in /*) ;; *)
      bundle_link "$dest" "$target" ||
        { say "$dest: link target $target is not absolute: $unit not installed"; FAILED=1; continue; } ;;
    esac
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
    driver_change "$dest" || { FAILED=1; continue; }
    if [ -d "$dst" ] && [ ! -L "$dst" ]; then say "$dest: a directory is there: link not installed ($unit)"; FAILED=1; continue; fi
    keep "$dest" "$dst" || { say "$dest: no copy of what it replaces could be kept: link not installed ($unit)"; FAILED=1; continue; }
    mark_pending
    drop "$dst.piano-link"
    if ln -s "$target" "$dst.piano-link" && { [ "$NOCHOWN" = 1 ] || chown -h "$owner:$group" "$dst.piano-link"; } &&
       chmod -h 0755 "$dst.piano-link" && placed link "$dst.piano-link" "$want" && mv -fh "$dst.piano-link" "$dst"; then
      say "$dest: link -> $target"
      CHANGED="$CHANGED$unit "
    else
      drop "$dst.piano-link"; say "$dest: link install failed ($unit)"; FAILED=1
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
  driver_change "$dest" || { FAILED=1; continue; }
  keep "$dest" "$dst" || { say "$dest: no copy of the file it replaces could be kept: not installed ($unit)"; FAILED=1; continue; }
  mark_pending
  drop "$dst.piano-new" || { FAILED=1; continue; }
  # Installation, read-back and rename share the same failure cleanup.
  # shellcheck disable=SC2015
  if [ "$NOCHOWN" = 1 ]; then install -m "$mode" "$src" "$dst.piano-new"; else install -o "$owner" -g "$group" -m "$mode" "$src" "$dst.piano-new"; fi &&
    placed "$kind" "$dst.piano-new" "$want" && mv -fh "$dst.piano-new" "$dst" ||
    { drop "$dst.piano-new"; say "$dest: install failed ($unit)"; FAILED=1; continue; }
  say "$dest: installed (sha256 ${want%"${want#????????????????}"})"
  CHANGED="$CHANGED$unit "
  case "$kind" in daemon|agent) PLIST_CHANGED="$PLIST_CHANGED$unit " ;; esac
done < "$MANIFEST"

  if [ "$startup_phase" = driver ]; then
    if [ "$MODE" != --check ]; then
      driver_retire || FAILED=1
      driver_finish "$FAILED" || FAILED=1
      DRIVER_KEEP=$FAILED
    fi
    [ "$failed_before" = 0 ] || FAILED=1
  fi
  if [ "$startup_phase" = payload ] && [ "$MODE" != --check ] && [ -n "$startup_direction" ]; then
    if [ "$FAILED" != 0 ] || ! startup_sync; then
      say 'the startup layout stays as it was: a file it needs is not in place'
      write_last_log
      exit 1
    fi
  fi
done
if [ "$MODE" != --check ] && [ -n "$startup_direction" ]; then
  if [ "$FAILED" != 0 ] || ! startup_finish; then
    say 'the change of the startup layout is incomplete; the next run or boot continues it'
    write_last_log
    exit 1
  fi
  say "startup layout: $startup_direction complete$([ "$startup_pending" = 0 ] || echo ', takes effect at the next boot')"
fi

if driver_waits; then
  say 'graphics driver: the new one is in place and starts with the next restart; until then everything keeps the one before'
  # piano-update does not take this for an update without a restart.
  if [ "$MODE" != --check ]; then startup_mark_reboot || FAILED=1; fi
fi

# A removed policy must restore its persistent state before losing its files.
if [ -z "$passd_on" ] && [ "$MODE" != --check ]; then
  passd_revert || { FAILED=1; PASSD_KEEP=1; }
fi
if [ -z "$boot_quiet_on" ] && [ "$MODE" != --check ] && ours "$BOOT_QUIET"; then
  boot_quiet_want=$(awk -F '\t' -v p="$BOOT_QUIET" '$9 == p {print $7}' "$STATE/receipt.tsv")
  boot_quiet_revert "$boot_quiet_want" || { FAILED=1; BOOT_QUIET_KEEP=1; }
fi
if [ "$boot_quiet_on" = 1 ] && [ "$MODE" != --check ]; then drop "$STATE/boot-quiet/retiring" || FAILED=1; fi
# The managed file of Setup Assistant's pages has a flag that keeps it for good: its program takes it away.
if [ "$MODE" != --check ] && ours "$SETUP_PAGES" && ! cut -f9 "$MANIFEST" | grep -qxF "$SETUP_PAGES"; then
  setup_pages_want=$(awk -F '\t' -v p="$SETUP_PAGES" '$9 == p {print $7}' "$STATE/receipt.tsv")
  if ! safe_parents "$SETUP_PAGES" || ! placed file "$R$SETUP_PAGES" "$setup_pages_want" || ! sh "$R$SETUP_PAGES" --remove; then
    say 'setup pages: could not be given back; the unit is kept'
    FAILED=1; SETUP_PAGES_KEEP=1
  fi
fi
# While the login rule names PianoUnlock.bundle, taking the bundle away leaves a login window nobody can get through: the stock rule
# comes back first, or the unit stays. A scratch root never touches this Mac's own rule: its test hands over a security command.
if [ "$MODE" != --check ] && ours "$UNLOCK_RESTORE" && ! cut -f9 "$MANIFEST" | grep -qxF "$UNLOCK_RESTORE" &&
   { [ -z "$R" ] || [ -n "${PIANO_UNLOCK_SECURITY_BIN:-}" ]; }; then
  unlock_want=$(awk -F '\t' -v p="$UNLOCK_RESTORE" '$9 == p {print $7}' "$STATE/receipt.tsv")
  if ! safe_parents "$UNLOCK_RESTORE" || ! placed file "$R$UNLOCK_RESTORE" "$unlock_want" ||
     ! PIANO_UNLOCK_STATE_DIR="$R/private/var/db/piano-unlock" PIANO_UNLOCK_TEST_NONROOT="$NOCHOWN" \
       bash "$R$UNLOCK_RESTORE" --if-enabled --no-restart --keep-plugin; then
    say 'piano-unlock: the stock login rule could not be put back; the unit is kept'
    FAILED=1; UNLOCK_KEEP=1
  fi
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
      if cut -f9 "$MANIFEST" | grep -qixF "$dest" ||
         { [ "$DRIVER_KEEP" = 1 ] && driver_file "$dest"; } ||
         { [ "$unit" = piano-passd-policy ] && [ "$PASSD_KEEP" = 1 ]; } ||
         { [ "$unit" = piano-boot-quiet ] && [ "$BOOT_QUIET_KEEP" = 1 ]; } ||
         { [ "$unit" = piano-setup-pages ] && [ "$SETUP_PAGES_KEEP" = 1 ]; } ||
         { [ "$unit" = piano-unlock ] && [ "$UNLOCK_KEEP" = 1 ]; }; then
        receipt_row >> "$STATE/receipt.tsv.new" || exit 1
        continue
      fi
      dst=$R$dest
      # A retired startup job left /Library by a rename. Its processes run until the next boot, and so do the programs they may start.
      if [ -n "$startup_new" ] && startup_job "$dest"; then
        if [ -e "$dst" ] || [ -L "$dst" ]; then receipt_row >> "$STATE/receipt.tsv.new" || exit 1; fi
        continue
      fi
      case "$startup_pending:$dest" in 1:/usr/local/*)
        receipt_row >> "$STATE/receipt.tsv.new" || exit 1
        continue ;;
      esac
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
            *)
              if leave_changed "$dest"; then
                say "$dest: no longer in the manifest, but changed since it was installed: left"
              else
                say "$dest: changed since it was installed; its saved original could not be moved aside: receipt kept"
                receipt_row >> "$STATE/receipt.tsv.new" || exit 1
                FAILED=1
              fi ;;
          esac
          continue
        fi
      fi
      d=
      case "$kind" in
        daemon) d=system ;;
        agent) d=$(domain_of agent) ;;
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
  drop "$STATE/pending.tsv" "$STATE/previous.tsv.new" || exit 1
  while IFS= read -r dest; do
    drop "$STATE/prev$dest" "$STATE/prev-sha256$dest" || FAILED=1
  done < "$STATE/retired.tsv.new"
  drop "$STATE/retired.tsv.new" || exit 1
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
  done < "$MANIFEST"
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
  done < "$MANIFEST"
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

# Clean retired desktop bundles on upgrade (the white-icon standalone apps and the legacy Cover & Power preference pane; PianoRemote is
# held back for redesign, PianoCameraCapture is diagnostic-only), and mark PianoCamera.app (sysextd's container) hidden in Finder so
# /Applications shows only PianoMonitor.app while sysextd and System Settings keep PianoCamera.app and its AppIcon.icns.
clean_applications_dir() {
  local app
  for app in /Applications/PianoTabletSettings.app /Applications/PianoCameraCapture.app /Applications/PianoRemote.app /Library/PreferencePanes/PianoTablet.prefPane; do
    awk -F '\t' -v p="$app/" '!/^#/ && index($9, p) == 1 {found=1} END {exit !found}' "$MANIFEST" && continue
    [ -e "$R$app" ] || [ -L "$R$app" ] || continue
    if [ "$MODE" = --check ]; then
      say "$app: stale retired application bundle still present"
      FAILED=1
      continue
    fi
    if ! safe_parents "$app"; then
      say "$app: symbolic link in parent path; stale bundle kept"
      FAILED=1
      continue
    fi
    if [ -d "$R$app" ] && [ ! -L "$R$app" ]; then
      rmdir "$R$app/Contents/MacOS" "$R$app/Contents/Resources" "$R$app/Contents/_CodeSignature" \
            "$R$app/Contents" "$R$app" 2>/dev/null || true
    fi
    if [ -e "$R$app" ] || [ -L "$R$app" ]; then
      aside "$R$app" || { FAILED=1; continue; }
    else
      say "$app: retired application bundle directory removed"
    fi
  done
  if [ "$MODE" != --check ] && [ -d "$R/Applications/PianoCamera.app" ] && [ ! -L "$R/Applications/PianoCamera.app" ]; then
    if safe_parents /Applications/PianoCamera.app; then
      /usr/bin/chflags -h hidden "$R/Applications/PianoCamera.app" 2>/dev/null || true
    fi
  fi
}

clean_applications_dir

# Application DSP skeleton directory (/usr/local/lib/piano-dsp, root:admin 0775): PianoFastrpc's fourth library directory
# (PF_LIBDIR_APPS in PianoFastrpcPlan.h), writable by admin users for third-party / DirectInfer Hexagon skeletons.
ensure_piano_dsp_dir() {
  awk -F '\t' '!/^#/ && $1 == "piano-fastrpc-tools" && $3 == "1" {found=1} END {exit !found}' "$MANIFEST" || return 0
  local dsp_rel=/usr/local/lib/piano-dsp dsp_dir=$R/usr/local/lib/piano-dsp now exp
  if ! safe_parents "$dsp_rel" || [ -L "$dsp_dir" ]; then
    say "$dsp_rel: symbolic link in path; refused"
    FAILED=1
    return 1
  fi
  if [ "$NOCHOWN" = 1 ]; then exp=0775; else exp='root:admin 0775'; fi
  if [ "$MODE" = --check ]; then
    if [ ! -d "$dsp_dir" ]; then
      say "$dsp_rel: missing directory (piano-fastrpc-tools)"
      FAILED=1
      return 1
    fi
    if [ "$NOCHOWN" = 1 ]; then now=$(has "$dsp_dir" | cut -d' ' -f2); else now=$(has "$dsp_dir"); fi
    if [ "$now" != "$exp" ]; then
      say "$dsp_rel: $now, expected $exp (piano-fastrpc-tools)"
      FAILED=1
      return 1
    fi
    return 0
  fi
  if [ -e "$dsp_dir" ] && [ ! -d "$dsp_dir" ]; then
    say "$dsp_rel: occupied by a non-directory; refused"
    FAILED=1
    return 1
  fi
  mkdirs "$R/usr/local/lib" || { say "$dsp_rel: parent directory could not be made"; FAILED=1; return 1; }
  if [ ! -d "$dsp_dir" ]; then
    if [ "$NOCHOWN" = 1 ]; then install -d -m 0775 "$dsp_dir"; else install -d -o root -g admin -m 0775 "$dsp_dir"; fi ||
      { say "$dsp_rel: directory could not be created"; FAILED=1; return 1; }
    say "$dsp_rel: directory created ($exp)"
  fi
  if [ "$NOCHOWN" = 1 ]; then now=$(has "$dsp_dir" | cut -d' ' -f2); else now=$(has "$dsp_dir"); fi
  if [ "$now" != "$exp" ]; then
    if [ "$NOCHOWN" = 1 ]; then chmod 0775 "$dsp_dir"; else chown root:admin "$dsp_dir" && chmod 0775 "$dsp_dir"; fi ||
      { say "$dsp_rel: could not set $exp"; FAILED=1; return 1; }
    say "$dsp_rel: directory $now -> $exp"
  fi
}

ensure_piano_dsp_dir

first_login_queued=0
# A rollback has handed the registrations over already (startup_restore_choices).
if [ "$FAILED" = 0 ] && [ "$startup_direction" != rollback ] && { [ -n "$startup_new" ] || [ "$startup_pending" = 0 ]; } &&
   awk -F '\t' -v file="$FIRST_LOGIN" '$9 == file && $3 == 1 {seen=1} END {exit !seen}' "$MANIFEST"; then
  if [ "$MODE" = --check ]; then first_mode=--check; else first_mode=--queue; fi
  if /usr/bin/codesign --verify --strict "$R/Applications/PianoMonitor.app"; then
    if retire_stale_user_app && "$R$FIRST_LOGIN" "$first_mode" "$MANIFEST"; then
      first_login_queued=1
    else FAILED=1; fi
  else say 'Piano Monitor seal failed; first-login registration refused'; FAILED=1; fi
fi

# 3. Jobs. Both reads of the manifest below are read-only.
# shellcheck disable=SC2094
while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
  case "$kind" in daemon|agent) ;; *) continue ;; esac
  ! startup_job "$dest" || continue   # an earlier layout's startup job: launchd reads it at the next boot
  d=$(domain_of "$kind")
  if [ -z "$d" ]; then
    # Deferred, not failed: the job file and its receipt row stay in place, and launchd loads it when the next login window or
    # login opens that session (an install at a login window: the console uid is below 501).
    # The line's prefix is the one tooling/w49-ultimate-installer/pad_userland.py matches.
    [ "$on" = 1 ] &&
      say "$label: an agent; nobody is logged in: the next login window or login loads it (deferred: console uid $(console_uid))"
    continue
  fi
  if [ "$on" = 0 ] && [ "$unit" != piano-boot-quiet ] && enabled "$d" "$label"; then on=1; fi
  if [ "$MODE" = --check ]; then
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
  case "$CHANGED" in *" $unit "*) changed=1 ;; *) changed=0 ;; esac
  if loaded "$d" "$label"; then
    [ "$changed" = 1 ] || continue
    case "$PLIST_CHANGED" in
      *" $unit "*)
        launchctl bootout "$d/$label" 2>/dev/null
        if ! detail=$(wait_for_bootout "$d/$label"); then
          say "$label: bootout in $d incomplete: $detail"; FAILED=1
        elif detail=$(bootstrap_after_bootout "$d" "$R$dest"); then say "$label: reloaded in $d (its job file changed)"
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
  else say "$label: launchctl bootstrap $d failed${detail:+: $detail}"; FAILED=1; fi
done < "$MANIFEST"

# Changed programs: each helper restarts the tasks whose file changed and leaves the others alone.
if [ "$MODE" != --check ] && [ -n "$startup_new" ] && [ "$startup_pending" = 0 ]; then
  case "$CHANGED" in *' piano-helper '*) say 'startup layout: a changed helper or job file takes effect at the next boot' ;; esac
  if [ "$CHANGED" != ' ' ]; then
    if domains=$(startup_aqua_domains); then
      for d in "system/$STARTUP_SYSTEM" "gui/0/$STARTUP_SESSION" $(printf '%s\n' "$domains" | awk -v n="$STARTUP_SESSION" 'NF {print $1 "/" n}'); do
        launchctl print "$d" 2>/dev/null | awk '$1 == "pid" && $2 == "=" && $3 > 0 {found=1} END {exit !found}' || continue
        launchctl kill SIGUSR1 "$d" || { say "$d: could not refresh its tasks"; FAILED=1; }
      done
    else say 'startup layout: could not list the open sessions'; FAILED=1; fi
  fi
fi
if [ "$MODE" = --check ] && [ -n "$startup_new" ]; then startup_check || FAILED=1; fi

# Complete registration for an existing Aqua session before returning from a
# live install. Accounts without a GUI domain stay queued for the launchd job.
if [ "$MODE" = --live ] && [ "$FAILED" = 0 ] && [ "$first_login_queued" = 1 ] && [ "$startup_direction" != rollback ]; then
  PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" "$R$FIRST_LOGIN" --run-live ||
    { say 'Piano Monitor live registration or launch failed'; FAILED=1; }
fi

# Pre-stage and pre-trust the installed PianoCamera CMIO extension immediately on a real tablet install or live upgrade
# so opening Photo Booth or FaceTime right after a v1.1.0 update sees the cameras without a second reboot or approval dialog.
if [ -z "$R" ] && [ "$MODE" != --check ] && [ "$MODE" != --check-retirements ] && [ "$FAILED" = 0 ] &&
   [ "$startup_direction" != rollback ] &&
   awk -F '\t' -v file="$CAMERA_ACTIVATE" '$9 == file && $3 == 1 {seen=1} END {exit !seen}' "$MANIFEST" &&
   [ -x "$CAMERA_ACTIVATE" ]; then
  "$CAMERA_ACTIVATE" || say 'camera extension pre-trust deferred to boot task'
fi

if [ -z "$R" ] && [ "$MODE" != --check ] && [ "$MODE" != --check-retirements ] && [ "$FAILED" = 0 ] &&
   [ "$startup_direction" != rollback ]; then
  case "$CHANGED" in
    *' piano-diskarbitration '*)
      launchctl kickstart -k system/com.apple.diskarbitrationd >/dev/null 2>&1 || : ;;
  esac
fi

if [ -z "$R" ] && [ "$MODE" = --live ] && [ "$FAILED" = 0 ] && [ "$startup_direction" != rollback ] &&
   [ -x /usr/local/bin/piano-update ]; then
  (trap - TERM HUP INT; exec 9>&-; exec /usr/local/bin/piano-update housekeeping --delayed) >/dev/null 2>&1 &
fi

# An update restarts the tablet as soon as this ends.
if [ "$MODE" != --check ] && [ "$CHANGED" != ' ' ]; then flush; fi

result=ok
[ "$FAILED" = 0 ] || result=failed
say "$MODE done: $result (changed:${CHANGED% })"
if [ "$MODE" != --check ]; then write_last_log; fi
exit "$FAILED"
