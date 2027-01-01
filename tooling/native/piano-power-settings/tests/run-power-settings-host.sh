#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Host tests of piano-power-settings (docs/policy.md section 13); nothing outside a temporary directory is written:
#   1. PowerSettingsModel.h and PowerSettingsPlist.h (power_settings_model_host.c, sanitizers)
#   2. the installed build compiles warning-free and carries none of the host-test hooks
#   3. the daemon built with its host hooks, run as a launchd job of this user (its own Mach service name): sysctl stand-in files,
#      a pmset stand-in; defaults at start, the plist watched (hand edits, a bad value, a deleted file), a missing sysctl retried,
#      the Mach service (get, set, bad key/value, a refused peer), the display-off counter (one pmset per rise, a failing pmset, a
#      reset, the served counter), --check, SIGTERM
#   4. the Lock Screen setting (A35 of the defaults audit): with PowerKeyShortPress=displayOff and a console user present the daemon
#      is started, applied and asked for a display-off request, and runs pmset alone: its log names no Lock Screen write, --check
#      prints no screen_lock line, and the installed build carries no path to com.apple.screensaver (section 2). The owner's setting
#      stands (until 2026-12-09 every start, apply, login and key press wrote "require password immediately" over it).
#   5. automatic brightness (a PianoBacklight stand-in file for piano-backlight-auto-requested): "on" against requested 1 writes nothing;
#      "off" is written at once, again after a "boot" (the driver back at 1), waits and retries while the driver has no automatic mode,
#      "on" again restores it; --check and the service show it.
#   6. the charge limit (a PianoPower stand-in file for the PianoCharge state "enabled stop resume revision"): off (the default) writes
#      nothing, even against a boot default with other thresholds; "on" sends the 6-key transaction once (the revision read, the stub
#      stores revision+1 as applied), waits while PianoPower is absent, is brought back by the retry and by a new daemon (a boot);
#      "off" sends enabled=0 once; a diverged kext is a --check MISMATCH.
#   7. the Dynamic Island (a stand-in for piano-update and a file for what this boot shows): a choice goes to the boot menu first and into
#      the plist only then, a refusal comes back with piano-update's own words and leaves the plist alone; a start that does not follow
#      the choice writes the menu again, one that does (or has no choice) writes nothing.
set -euo pipefail
# A value is searched with a here-string, never through a pipe: grep -q leaves at its first match, and with pipefail a printf that
# still writes then (Broken pipe) turns the match into a failure.
cd "$(dirname "$0")"
. ../../../k27/probe.sh
out=$(mktemp -d /tmp/pps-host-XXXXXX)
LABEL=
cleanup() {
  for l in "${LABELS[@]:-}"; do [ -n "$l" ] && launchctl bootout "gui/$(id -u)/$l" > /dev/null 2>&1 || true; done
  rm -rf "$out"
}
LABELS=()
trap cleanup EXIT
fail() {
  echo "FAIL: $*"
  [ -f "$out/log" ] && { echo '--- daemon log'; cat "$out/log"; }
  exit 1
}
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

echo '1. model and plist'
xcrun clang -std=c11 "${flags[@]}" power_settings_model_host.c -framework CoreFoundation -o "$out/model_host"
"$out/model_host"

echo '2. the installed build'
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror ../piano-power-settings.c -framework IOKit \
  -framework CoreFoundation -o "$out/piano-power-settings"
strings "$out/piano-power-settings" > "$out/installed-strings"
if probe_match "host-test hooks" grep -E 'PIANO_PS_|pps-host' "$out/installed-strings"; then fail 'the installed build carries a host-test hook'; fi
for s in machdep.piano_policy_lid_sleep_batt machdep.piano_policy_powerkey_action \
         machdep.piano_policy_display_sleep_served piano-policy-display-sleep-requests /usr/bin/pmset com.unixnu.piano.power-settings \
         /Library/Preferences/com.unixnu.piano.plist /bin/launchctl AppleARMBacklight piano-backlight-auto piano-backlight-auto-requested \
         AutomaticBrightness AutoDeepSleepOnDisplayOff DynamicIsland partially-occluded-display /usr/local/bin/piano-update \
         ChargeLimit PianoPower PianoCharge ChargeLimitEnabled ChargeConfigRevision ChargeTestInhibitSeconds HealthEnabled ConfigRevision \
         machdep.piano_bootflag piano-bootflag-write=1 bootflag-set "reserved for the Windows tile (once-/default-Windows), not offered yet"; do
  grep -qxF "$s" "$out/installed-strings" || fail "the installed build lacks $s"
done
# A35: the daemon has no path to the owner's Lock Screen setting: neither the preference tool, the domain nor its two keys is in the binary
for s in /usr/bin/defaults com.apple.screensaver askForPassword askForPasswordDelay; do
  if probe_match "$s in the installed build" grep -qxF "$s" "$out/installed-strings"; then
    fail "the installed build reaches the Lock Screen setting again ($s)"
  fi
done
echo '  ok    warning-free, no host hooks, the sysctl, property, service, plist and boot-flag names are there; no Lock Screen preference path'

echo '3. the daemon'
xcrun clang "${flags[@]}" -DPIANO_PS_HOST_TEST ../piano-power-settings.c -framework IOKit -framework CoreFoundation -o "$out/pps"
xcrun clang "${flags[@]}" xpc_client_host.c -o "$out/xpc_client"
SC=$out/sysctl PL=$out/plist/com.unixnu.piano.plist REQ=$out/requests LOG=$out/log
mkdir -p "$SC" "$out/plist"
printf '#!/bin/sh\necho "$@" >> %s/pmset.calls\necho "pmset $@" >> %s/order.log\nexit "${PMSET_RC:-0}"\n' "$out" "$out" > "$out/pmset"
printf '#!/bin/sh\necho "$@" >> %s/pmset.calls\necho "pmset $@" >> %s/order.log\nexit 3\n' "$out" "$out" > "$out/pmset-bad"
chmod 755 "$out/pmset" "$out/pmset-bad"
UIDF=$out/console.uid; echo 0 > "$UIDF"
for n in lid_sleep_batt powerkey_action display_sleep_served; do echo 9 > "$SC/machdep.piano_policy_$n"; done   # stale values
echo 0 > "$REQ"
: > "$LOG"
UID_=$(id -u)

start_daemon() {   # start_daemon LABEL SERVICE ADMIN_GID PMSET [RETRY_MS]
  local label=$1 service=$2 gid=$3 pmset=$4 retry=${5:-300}
  cat > "$out/$label.plist" << PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>$out/pps</string><string>--run</string></array>
<key>RunAtLoad</key><true/>
<key>MachServices</key><dict><key>$service</key><true/></dict>
<key>EnvironmentVariables</key><dict>
<key>PIANO_PS_PLIST</key><string>$PL</string><key>PIANO_PS_SERVICE</key><string>$service</string>
<key>PIANO_PS_SYSCTL_DIR</key><string>$SC</string><key>PIANO_PS_REQUESTS_FILE</key><string>$REQ</string>
<key>PIANO_PS_PMSET</key><string>$pmset</string><key>PIANO_PS_ADMIN_GID</key><string>$gid</string>
<key>PIANO_PS_RETRY_MS</key><string>$retry</string><key>PIANO_PS_LOGFILE</key><string>$LOG</string>
<key>PIANO_PS_CONSOLE_UID_FILE</key><string>$UIDF</string>
${EXTRA_ENV:-}</dict>
<key>StandardErrorPath</key><string>$out/$label.err</string>
</dict></plist>
PLIST
  LABELS+=("$label")
  launchctl bootstrap "gui/$UID_" "$out/$label.plist" 2> "$out/bootstrap.err" ||
    launchctl bootstrap "user/$UID_" "$out/$label.plist" 2>> "$out/bootstrap.err" ||
    { cat "$out/bootstrap.err"; fail "launchctl bootstrap of $label"; }
}
stop_daemon() { launchctl bootout "gui/$UID_/$1" 2> /dev/null || launchctl bootout "user/$UID_/$1" 2> /dev/null || true; }
dkill() { launchctl kill "$1" "gui/$UID_/$2" 2> /dev/null || launchctl kill "$1" "user/$UID_/$2"; }
sc() { cat "$SC/machdep.piano_policy_$1"; }
wait_for() {   # wait_for DESCRIPTION CMD...: within 6 s CMD succeeds
  local what=$1; shift
  for _ in $(seq 60); do
    if "$@" > /dev/null 2>&1; then echo "  ok    $what"; return 0; fi
    sleep 0.1
  done
  fail "never: $what"
}
logged() { grep -qF -- "$1" "$LOG"; }
calls() { if [ -f "$out/pmset.calls" ]; then wc -l < "$out/pmset.calls" | tr -d ' '; else echo 0; fi; }
client() { "$out/xpc_client" "$SERVICE" "$@"; }

SERVICE=com.unixnu.test.power-settings.$$
L1=com.unixnu.test.pps1.$$
start_daemon "$L1" "$SERVICE" 80 "$out/pmset"
# defaults: no plist at all
wait_for 'start: the defaults reach the sysctls (battery sleeps 1, key display off 1)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 1 ] && [ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
[ ! -e "$PL" ] || fail 'the daemon created the plist by itself'
logged 'start: LidCloseOnBattery = sleep: machdep.piano_policy_lid_sleep_batt 9 -> 1' || fail 'no change line for the first apply'
echo '  ok    no plist written without a set; the stale kernel values are logged as changed'
cli() { PIANO_PS_PLIST=$PL PIANO_PS_SYSCTL_DIR=$SC PIANO_PS_REQUESTS_FILE=$REQ PIANO_PS_LOGFILE=$LOG PIANO_PS_CONSOLE_UID_FILE=$UIDF "$out/pps" "$@"; }
cli --check > "$out/check1" || { cat "$out/check1"; fail '--check: not consistent'; }
for l in 'plist=absent (defaults)' 'LidCloseOnBattery=sleep' 'PowerKeyShortPress=displayOff' 'AutomaticBrightness=on' \
         'sysctl.machdep.piano_policy_lid_sleep_batt=1 wants 1' \
         'sysctl.machdep.piano_policy_powerkey_action=1 wants 1' 'consistent=yes'; do
  grep -qxF "$l" "$out/check1" || { cat "$out/check1"; fail "--check: no $l"; }
done
echo '  ok    --check: defaults, the kernel agrees'
echo 7 > "$SC/machdep.piano_policy_lid_sleep_batt"
if cli --check > "$out/check2"; then fail '--check passed with a wrong sysctl'; fi
grep -q 'MISMATCH' "$out/check2" && grep -qx 'consistent=no' "$out/check2" || fail '--check: no MISMATCH line'
echo '  ok    --check: a wrong sysctl is a MISMATCH, exit 1'
wait_for 'the daemon is told nothing, so it leaves the wrong sysctl until the next event (the retry only runs while one is missing)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 7 ]"
echo 1 > "$SC/machdep.piano_policy_lid_sleep_batt"

# the Mach service
get=$(client get) || fail "get: $get"
for l in ok=1 LidCloseOnBattery=sleep PowerKeyShortPress=displayOff AutomaticBrightness=on kernel=1; do
  grep -qxF "$l" <<< "$get" || { printf '%s\n' "$get"; fail "get: no $l"; }
done
echo '  ok    service get: the defaults, kernel 1'
set1=$(client set LidCloseOnBattery displayOff) || fail "set: $set1"
grep -qxF 'LidCloseOnBattery=displayOff' <<< "$set1" || fail 'set: the reply does not show the new value'
[ "$(sc lid_sleep_batt)" = 0 ] || fail 'set: the sysctl is not 0'
[ -f "$PL" ] || fail 'set: no plist'
[ "$(stat -f %Lp "$PL")" = 644 ] || fail "set: plist mode $(stat -f %Lp "$PL")"
plutil -lint "$PL" > /dev/null || fail 'set: the plist is not valid'
[ "$(/usr/libexec/PlistBuddy -c 'Print :LidCloseOnBattery' "$PL")" = displayOff ] || fail 'set: the plist value'
echo '  ok    service set: plist (0644, valid) and sysctl changed at once'
client set PowerKeyShortPress sleep > /dev/null || fail 'set key'
[ "$(sc powerkey_action)" = 0 ] || fail 'set PowerKeyShortPress sleep: sysctl'
[ "$(sc lid_sleep_batt)" = 0 ] || fail 'set PowerKeyShortPress sleep: the battery sysctl changed'
echo '  ok    service set: both settings, each its own sysctl'
before=$(shasum "$PL")
for bad in 'set Nope sleep' 'set LidCloseOnPower sleep' 'set LidCloseOnBattery hibernate' 'set LidCloseOnBattery' 'delete LidCloseOnBattery sleep' \
           'set AutomaticBrightness sleep' 'set LidCloseOnBattery off'; do
  # shellcheck disable=SC2086
  res=$(client $bad || true)
  grep -qxF 'ok=0' <<< "$res" || { printf '%s\n' "$res"; fail "refused request accepted: $bad"; }
  grep -q '^error=.' <<< "$res" || fail "no error text for: $bad"
done
[ "$(shasum "$PL")" = "$before" ] || fail 'a refused request changed the plist'
echo '  ok    service: a bad key, value, missing value and operation are refused with a message; the plist is untouched'

# the plist watched: a hand edit, a bad value, garbage, deletion
cat > "$PL" << 'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>LidCloseOnBattery</key><string>displayOff</string>
<key>PowerKeyShortPress</key><string>displayOff</string></dict></plist>
PLIST
wait_for 'a hand-written plist is applied (battery 0, key 1)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 0 ] && [ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
printf '%s' "$(cat "$PL")" | sed 's|<string>displayOff</string></dict>|<string>bogus</string></dict>|; s|<key>LidCloseOnBattery</key><string>displayOff|<key>LidCloseOnBattery</key><string>sleep|' > "$PL.new"
mv "$PL.new" "$PL"
wait_for 'an invalid value falls back to that key default (key display off 1), the valid ones stay (battery sleeps 1)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 1 ] && [ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
logged 'invalid: their defaults apply' || fail 'no log line for an invalid value'
echo 'garbage' > "$PL"
echo 5 > "$SC/machdep.piano_policy_powerkey_action"
wait_for 'a garbage plist: the defaults, logged' bash -c "[ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
logged 'is not a readable property list' || fail 'no log line for garbage'
client set PowerKeyShortPress sleep > /dev/null || fail 'set after garbage'
[ "$(sc powerkey_action)" = 0 ] || fail 'set after garbage'
rm -f "$PL"
wait_for 'a deleted plist: the defaults again (key display off 1)' bash -c "[ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
cli --set PowerKeyShortPress sleep > /dev/null || fail 'cli --set'
[ "$(sc powerkey_action)" = 0 ] || fail 'cli --set: sysctl'
sleep 0.5   # the change notification re-opens the watch
cp "$PL" "$PL.edit" && /usr/libexec/PlistBuddy -c 'Set :PowerKeyShortPress displayOff' "$PL.edit" && mv "$PL.edit" "$PL"
wait_for 'the daemon watches the plist that --set created (an edit that replaces the file is applied)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
/usr/libexec/PlistBuddy -c 'Set :PowerKeyShortPress sleep' "$PL"
wait_for 'an in-place edit of the plist is applied too (key sleeps 0)' bash -c "[ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 0 ]"
echo '  ok    --set (needs root outside the host test) writes the plist and applies'

# a missing sysctl is retried
rm -f "$SC/machdep.piano_policy_lid_sleep_batt"
client set LidCloseOnBattery displayOff > /dev/null || true
logged 'the kernel has no' || fail 'no log line for a missing sysctl'
echo 4 > "$SC/machdep.piano_policy_lid_sleep_batt"
wait_for 'a sysctl that appears later is set by the retry (battery display off 0)' bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 0 ]"

# display-off requests
echo 5 > "$SC/machdep.piano_policy_display_sleep_served"
c0=$(calls)
echo 1 > "$REQ"; dkill USR1 "$L1"
wait_for 'request 1: one pmset displaysleepnow, served 1' bash -c "[ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 1)) ] && [ \"\$(cat $SC/machdep.piano_policy_display_sleep_served)\" = 1 ]"
grep -qxF 'displaysleepnow' "$out/pmset.calls" || fail 'pmset arguments'
echo 4 > "$REQ"; dkill USR1 "$L1"
wait_for 'the counter jumped to 4 (two presses in one turn): one pmset, served 4' bash -c "[ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 2)) ] && [ \"\$(cat $SC/machdep.piano_policy_display_sleep_served)\" = 4 ]"
dkill USR1 "$L1"; sleep 0.5
[ "$(calls)" = $((c0 + 2)) ] || fail 'a signal with the same counter ran pmset again'
echo '  ok    the same counter does not run pmset again'
echo 0 > "$REQ"; dkill USR1 "$L1"; sleep 0.5
[ "$(calls)" = $((c0 + 2)) ] || fail 'a counter that went back ran pmset'
logged 'went back (4 -> 0)' || fail 'no reset line'
echo 1 > "$REQ"; dkill USR1 "$L1"
wait_for 'after the reset the baseline is 0: request 1 serves' bash -c "[ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 3)) ]"
get=$(client get)
grep -qxF 'requests=1' <<< "$get" && grep -qxF 'served=1' <<< "$get" || { printf '%s\n' "$get"; fail 'get: the counters'; }
echo '  ok    service get: requests and served counters'

# a failing pmset: no served write, the request is not retried
stop_daemon "$L1"
wait_for 'the first daemon is gone' bash -c "! launchctl print gui/$UID_/$L1 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L1 > /dev/null 2>&1"
echo 6 > "$REQ"
L2=com.unixnu.test.pps2.$$
start_daemon "$L2" "$SERVICE" 80 "$out/pmset-bad"
wait_for 'the second daemon answers' client get
c1=$(calls)
echo 7 > "$REQ"; dkill USR1 "$L2"
wait_for 'a failing pmset is logged as FAILED' logged 'pmset displaysleepnow FAILED (rc 3)'
[ "$(calls)" = $((c1 + 1)) ] || fail 'a failing pmset was retried or not run'
[ "$(sc display_sleep_served)" = 1 ] || fail 'served was written after a failing pmset'
echo '  ok    a failing pmset: logged, served not written, not retried (PianoPolicy sleeps the system after 2 s)'
# the baseline: 6 was there before the daemon: not replayed
[ "$(calls)" = $((c1 + 1)) ] && echo '  ok    a request counter already above 0 at start is the baseline, not replayed'

# SIGTERM
dkill TERM "$L2"
wait_for 'SIGTERM: "stopped" logged, the job gone' bash -c "grep -qF stopped $LOG"
stop_daemon "$L2"

# a peer that is not an administrator
SERVICE=com.unixnu.test.power-settings.denied.$$
L3=com.unixnu.test.pps3.$$
before=$(shasum "$PL")
start_daemon "$L3" "$SERVICE" 4242 "$out/pmset"
wait_for 'the third daemon answers (refusals)' bash -c "$out/xpc_client $SERVICE get | grep -qx 'ok=0'"
res=$(client get || true); grep -q '^error=not allowed' <<< "$res" || { printf '%s\n' "$res"; fail 'a non-admin get was not refused'; }
res=$(client set LidCloseOnBattery sleep || true); grep -qxF 'ok=0' <<< "$res" || fail 'a non-admin set was accepted'
[ "$(shasum "$PL")" = "$before" ] || fail 'a refused set changed the plist'
logged 'refused: not root or an administrator' || fail 'no refusal line'
echo '  ok    a peer that is neither root nor in the admin group: get and set refused, the plist untouched'
stop_daemon "$L3"

# the Lock Screen setting --------------------------------------------------------------------------------------------------
echo '4. the Lock Screen setting (A35): with PowerKeyShortPress=displayOff and a console user, the daemon runs pmset alone and reads no preference'
# The owner's "require password after sleep or screen saver begins" (com.apple.screensaver askForPassword, askForPasswordDelay) is
# System Settings' to set. Until 2026-12-09 a daemon start, every apply, a login and each key press wrote 1 and 0 over it, so "after
# 5 minutes" was "immediately" again at the next boot. The paths that wrote it are gone: the installed build carries neither the
# preference tool nor the domain nor its keys (section 2); here the daemon runs those same paths with a console user (uid 501) and
# the key on displayOff, and its log names no Lock Screen read or write.
cat > "$PL" << 'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>LidCloseOnBattery</key><string>sleep</string>
<key>PowerKeyShortPress</key><string>displayOff</string></dict></plist>
PLIST
echo 0 > "$UIDF"; : > "$LOG"
L4=com.unixnu.test.pps4.$$
start_daemon "$L4" "$SERVICE.l4" 80 "$out/pmset"
SERVICE=$SERVICE.l4
wait_for 'the L4 daemon answers' client get
echo 501 > "$UIDF"   # somebody logs in: the old daemon wrote both keys here (its slow retry)
sleep 0.8
client set LidCloseOnBattery displayOff > /dev/null || fail 'set'
client set LidCloseOnBattery sleep > /dev/null || fail 'set'
client set PowerKeyShortPress sleep > /dev/null || fail 'set key sleep'
client set PowerKeyShortPress displayOff > /dev/null || fail 'set key displayOff'
c0=$(calls)
base=$(cat "$REQ"); echo $((base + 1)) > "$REQ"; dkill USR1 "$L4"   # the power key: the old daemon wrote the keys before this pmset
wait_for 'the display-off request runs pmset once' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_display_sleep_served)\" = $((base + 1)) ] && [ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 1)) ]"
sleep 0.5
if probe_match "Lock Screen lines in the log" grep -q -e 'askForPassword' -e 'screen lock' -e 'require password' -e 'waits for a login' "$LOG"; then
  cat "$LOG"; fail 'the daemon logged a Lock Screen read or write'
fi
[ "$(calls)" = $((c0 + 1)) ] || fail 'an apply or the request ran pmset again'
echo '  ok    a start, a login, four applies and a key press with the key on displayOff and uid 501 logged in: pmset alone, no Lock Screen line'
cli --check > "$out/check4" || { cat "$out/check4"; fail '--check (lock)'; }
grep -qxF 'console_uid=501' "$out/check4" || { cat "$out/check4"; fail '--check: no console_uid'; }
if probe_match "Lock Screen lines in --check" grep -q -e '^screen_lock' -e 'askForPassword' "$out/check4"; then
  cat "$out/check4"; fail '--check reads or reports the Lock Screen setting'
fi
echo '  ok    --check: the console uid only, no screen_lock line'
stop_daemon "$L4"
wait_for 'the L4 daemon is gone' bash -c "! launchctl print gui/$UID_/$L4 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L4 > /dev/null 2>&1"

# automatic brightness ------------------------------------------------------------------------------------------------------------
echo '5. automatic brightness (AutomaticBrightness on|off -> PianoBacklight piano-backlight-auto, only where it differs)'
BL=$out/backlight; BLC=$BL.calls
blcalls() { if [ -f "$BLC" ]; then wc -l < "$BLC" | tr -d ' '; else echo 0; fi; }
rm -f "$PL"; echo 1 > "$BL"; : > "$LOG"; echo 0 > "$UIDF"
EXTRA_ENV="<key>PIANO_PS_BACKLIGHT_FILE</key><string>$BL</string>"
L6=com.unixnu.test.pps6.$$
start_daemon "$L6" "$SERVICE.l6" 80 "$out/pmset"
SERVICE=$SERVICE.l6
wait_for 'the L6 daemon answers' client get
sleep 0.5
[ "$(blcalls)" = 0 ] && [ "$(cat "$BL")" = 1 ] || fail 'the default (on) against requested 1 wrote piano-backlight-auto'
get=$(client get)
grep -qxF 'AutomaticBrightness=on' <<< "$get" || { printf '%s\n' "$get"; fail 'get: AutomaticBrightness=on'; }
echo '  ok    no plist, the driver in automatic mode: nothing written (the daily default costs no write)'
client set AutomaticBrightness off > "$out/set6" || { cat "$out/set6"; fail 'set AutomaticBrightness off'; }
grep -qxF 'AutomaticBrightness=off' "$out/set6" || fail 'set: the reply does not show off'
[ "$(cat "$BL")" = 0 ] && [ "$(blcalls)" = 1 ] && grep -qxF 'piano-backlight-auto=0' "$BLC" || fail 'off: piano-backlight-auto=0 not written once'
[ "$(/usr/libexec/PlistBuddy -c 'Print :AutomaticBrightness' "$PL")" = off ] || fail 'off: the plist value'
logged 'set: AutomaticBrightness = off: piano-backlight-auto-requested 1 -> 0' || fail 'no change line for off'
[ "$(plutil -convert json -o - "$PL")" = '{"AutomaticBrightness":"off"}' ] || fail "the plist holds more than the one choice made: $(plutil -p "$PL")"
echo '  ok    set off: the plist (that key alone), piano-backlight-auto=0 once, logged old -> new'
client set LidCloseOnBattery displayOff > /dev/null || fail 'set'
sleep 0.5
[ "$(blcalls)" = 1 ] || fail 'another setting rewrote piano-backlight-auto although the driver already agreed'
echo '  ok    other settings applied: the driver already manual, no second write'
PIANO_PS_BACKLIGHT_FILE=$BL cli --check > "$out/check6" || { cat "$out/check6"; fail '--check (backlight agrees)'; }
grep -qxF 'backlight.piano-backlight-auto-requested=0 wants 0' "$out/check6" || { cat "$out/check6"; fail '--check: no backlight line'; }
echo 1 > "$BL"   # the driver's automatic mode came back (the next boot; or piano-brightness-control --auto 1)
if PIANO_PS_BACKLIGHT_FILE=$BL cli --check > "$out/check7"; then fail '--check passed with the driver in automatic mode and the choice off'; fi
grep -qxF 'backlight.piano-backlight-auto-requested=1 wants 0 MISMATCH' "$out/check7" || { cat "$out/check7"; fail '--check: no backlight MISMATCH'; }
echo '  ok    --check: the driver state against the choice, a MISMATCH exits 1'
stop_daemon "$L6"
wait_for 'the L6 daemon is gone' bash -c "! launchctl print gui/$UID_/$L6 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L6 > /dev/null 2>&1"
: > "$LOG"
L7=com.unixnu.test.pps7.$$
start_daemon "$L7" "$SERVICE.l7" 80 "$out/pmset"
SERVICE=$SERVICE.l7
wait_for 'a new boot (driver requested 1, plist off): the daemon writes off at start' bash -c "[ \"\$(cat $BL)\" = 0 ]"
logged 'start: AutomaticBrightness = off: piano-backlight-auto-requested 1 -> 0' || fail 'no start line for off'
client set AutomaticBrightness on > /dev/null || fail 'set on'
[ "$(cat "$BL")" = 1 ] && [ "$(tail -1 "$BLC")" = 'piano-backlight-auto=1' ] || fail 'on: piano-backlight-auto=1 not written'
echo '  ok    off is brought back after a boot; on writes piano-backlight-auto=1'
client set AutomaticBrightness off > /dev/null || fail 'set off'
rm -f "$BL"; : > "$LOG"   # a boot whose PianoBacklight has no automatic mode (or is not there yet)
client set LidCloseOnBattery displayOff > /dev/null || fail 'set'
wait_for 'off without automatic mode: logged, waits' logged 'PianoBacklight has no automatic mode'
n=$(blcalls)
echo 1 > "$BL"
wait_for 'the driver appears with automatic mode: the slow retry writes off' bash -c "[ \"\$(cat $BL)\" = 0 ]"
[ "$(blcalls)" = $((n + 1)) ] || fail 'the retry wrote more than once'
sleep 1
[ "$(blcalls)" = $((n + 1)) ] || fail 'the retry kept writing after the driver agreed'
echo '  ok    without automatic mode "off" waits; once the driver is there the retry writes it once and stops'
client set AutomaticBrightness on > /dev/null || fail 'set on (restore)'
rm -f "$BL"; n=$(blcalls)
client set LidCloseOnBattery sleep > /dev/null || fail 'set'
sleep 0.5
[ "$(blcalls)" = "$n" ] && ! [ -e "$BL" ] || fail '"on" without automatic mode wrote something'
echo '  ok    "on" without automatic mode: nothing to do, no retry, no write'
stop_daemon "$L7"

# the OS switch's boot flag ---------------------------------------------------------------------------------------------------------
echo "6. the OS switch's boot flag (machdep.piano_bootflag: the root-only read, the kext's piano-bootflag-write gate, the 1..8 / 9-10 whitelist)"
BLF=$SC/machdep.piano_bootflag            # the raw byte the daemon reads and writes (the host stand-in for the SDAM byte)
BWR=$SC/piano-bootflag-write              # the piano-bootflag-write boot argument as the kext holds it (1 = writes allowed)
bval() { cat "$BLF" 2> /dev/null || echo absent; }
rm -f "$BLF" "$BWR"; : > "$LOG"
L8=com.unixnu.test.pps8.$$
start_daemon "$L8" "$SERVICE.bf" 80 "$out/pmset"
SERVICE=$SERVICE.bf
wait_for 'the boot-flag daemon answers' client get
# the flag sysctl is absent (PianoDwc3 not loaded): the read is -1, a write says it could not be read
get=$(client bootflag) || true
grep -qxF 'bootflag=-1' <<< "$get" || { printf '%s\n' "$get"; fail 'bootflag: absent byte is not -1'; }
grep -qxF 'bootflag=-1' <<< "$(client get)" || fail 'get: the boot flag is not reported'
res=$(client bootflag-set 1 || true)
grep -qxF 'ok=0' <<< "$res" && grep -qF 'could not be read' <<< "$res" || { printf '%s\n' "$res"; fail 'write with the flag absent is not READ_FAILED'; }
grep -qxF 'bfstatus=6' <<< "$res" || fail 'READ_FAILED status'
echo '  ok    the flag sysctl absent: the read is -1, a write reports the flag could not be read (PianoDwc3 absent)'
# the byte is ours, writes allowed: the read reports it, a valid request reaches it (the host writes the request number as the byte)
echo 0 > "$BLF"; echo 1 > "$BWR"
get=$(client bootflag) || fail 'read the byte'
grep -qxF 'bootflag=0' <<< "$get" || fail 'read: default macOS (0x00) not reported'
echo 0 > "$BLF"; res=$(client bootflag-set 2) || { printf '%s\n' "$res"; fail 'once-macos refused'; }
grep -qxF 'ok=1' <<< "$res" && grep -qxF 'bfstatus=0' <<< "$res" || { printf '%s\n' "$res"; fail 'once-macos: not ok'; }
[ "$(bval)" = 2 ] || fail 'once-macos: the request did not reach the byte'; logged 'bootflag request 2 from uid' || fail 'no log line for the write'
echo 0 > "$BLF"; client bootflag-set 7 > /dev/null || fail 'once-ubuntu refused'
[ "$(bval)" = 7 ] || fail 'once-ubuntu: the byte'; echo 0 > "$BLF"; client bootflag-set 4 > /dev/null || fail 'default-android refused'
[ "$(bval)" = 4 ] || fail 'default-android: the byte'; echo 0 > "$BLF"; client bootflag-set 8 > /dev/null || fail 'default-ubuntu refused'
[ "$(bval)" = 8 ] || fail 'default-ubuntu: the byte'; echo 0 > "$BLF"; client bootflag-set 3 > /dev/null || fail 'once-clear refused'
[ "$(bval)" = 3 ] || fail 'once-clear: the byte'; echo 0 > "$BLF"; client bootflag-set 6 > /dev/null || fail 'reset refused'
[ "$(bval)" = 6 ] || fail 'reset: the byte'
echo 0 > "$BLF"; client bootflag-set 11 > /dev/null || fail 'once-maint refused'
[ "$(bval)" = 11 ] || fail 'once-maint: the byte'
echo '  ok    the byte is ours and piano-bootflag-write=1: every request 1..8 and 11 reaches it (once, clear, default, reset, maint)'
# 9/10 reserved with the reserved note, the byte untouched; anything outside 1..8, 11 refused
before=$(cat "$BLF")
for r in 9 10; do
  res=$(client bootflag-set $r || true)
  grep -qxF 'ok=0' <<< "$res" && grep -qF 'reserved for the Windows tile' <<< "$res" || { printf '%s\n' "$res"; fail "$r: not the reserved note"; }
  grep -qxF 'bfstatus=1' <<< "$res" || fail "$r: not the RESERVED status"
done
[ "$(cat "$BLF")" = "$before" ] || fail 'a reserved request changed the byte'
logged 'reserved for the Windows tile' || fail 'no log line for a reserved request'
echo '  ok    9 and 10 (once-/default-Windows) refused with the reserved note, the byte untouched'
before=$(cat "$BLF")
for bad in 'bootflag-set' 'bootflag-set junk' 'bootflag-set 0' 'bootflag-set 12' 'bootflag-set -1' 'bootflag-set 1x'; do
  # shellcheck disable=SC2086
  res=$(client $bad || true)
  grep -qxF 'ok=0' <<< "$res" || { printf '%s\n' "$res"; fail "accepted: $bad"; }
  grep -q '^error=.' <<< "$res" || fail "no error text: $bad"
done
[ "$(cat "$BLF")" = "$before" ] || fail 'a refused request changed the byte'
echo '  ok    no request, a non-number, 0, 12, -1 and a trailing-junk number all refused; the byte untouched'
# the kext refuses every write when piano-bootflag-write=1 is not set: the exact hint
echo 0 > "$BLF"; echo 0 > "$BWR"
res=$(client bootflag-set 1 || true)
grep -qxF 'ok=0' <<< "$res" && grep -qF 'piano-bootflag-write=1' <<< "$res" || { printf '%s\n' "$res"; fail 'write-disabled hint missing'; }
grep -qxF 'bfstatus=3' <<< "$res" || fail 'not the WRITE_REFUSED status'
[ "$(bval)" = 0 ] || fail 'write-disabled: the byte changed'
rm -f "$BWR"
res=$(client bootflag-set 4 || true); grep -qF 'piano-bootflag-write=1' <<< "$res" || fail 'the hint is missing when the boot argument is absent'
echo '  ok    piano-bootflag-write=0 (or absent): the write refused with the exact piano-bootflag-write=1 hint, the byte untouched'
# a byte another writer owns: not ours to change
printf '85\n' > "$BLF"   # 0x55: neither the v2 0xE0 nor the v1 0xA0 family, and not the 0x00 baseline
echo 1 > "$BWR"
res=$(client bootflag-set 1 || true)
grep -qxF 'ok=0' <<< "$res" && grep -qF 'another writer owns the boot flag' <<< "$res" || { printf '%s\n' "$res"; fail 'foreign byte not refused'; }
grep -qxF 'bfstatus=4' <<< "$res" || fail 'not the FOREIGN status'
grep -qxF 'bootflag=85' <<< "$(client bootflag)" || fail 'the foreign byte is not reported'
echo '  ok    a byte another writer owns (0x55): FOREIGN, the byte is not ours to change (reported as 85)'
stop_daemon "$L8"
# a peer that is neither root nor an administrator cannot read or write the boot flag
SERVICE=com.unixnu.test.power-settings.bfdenied.$$
L9=com.unixnu.test.pps9.$$
echo 0 > "$BLF"; echo 1 > "$BWR"
start_daemon "$L9" "$SERVICE" 4242 "$out/pmset"
res=$(client bootflag || true); grep -q '^error=not allowed' <<< "$res" || { printf '%s\n' "$res"; fail 'a non-admin boot-flag read was not refused'; }
res=$(client bootflag-set 1 || true); grep -qxF 'ok=0' <<< "$res" && grep -q '^error=not allowed' <<< "$res" || fail 'a non-admin boot-flag write was accepted'
[ "$(bval)" = 0 ] || fail 'a refused boot-flag write changed the byte'
stop_daemon "$L9"
echo '  ok    a peer that is neither root nor admin: the boot-flag read and write both refused, the byte untouched'

# the charge limit -------------------------------------------------------------------------------------------------------------------
echo '7. the charge limit (ChargeLimit on|off -> PianoPower'"'"'s 6-key setProperties transaction, only where the published state differs)'
CH=$out/charge; CHC=$CH.calls
chcalls() { if [ -f "$CHC" ]; then wc -l < "$CHC" | tr -d ' '; else echo 0; fi; }
rm -f "$CH" "$CHC" "$PL"; : > "$LOG"
EXTRA_ENV="<key>PIANO_PS_CHARGE_FILE</key><string>$CH</string>"
L10=com.unixnu.test.pps10.$$
start_daemon "$L10" "$SERVICE.cl" 80 "$out/pmset"
SERVICE=$SERVICE.cl
wait_for 'the charge-limit daemon answers' client get
sleep 0.5
[ "$(chcalls)" = 0 ] && ! [ -e "$CH" ] || fail 'the default (off) without PianoPower wrote a transaction'
grep -qxF 'ChargeLimit=off' <<< "$(client get)" || fail 'get: ChargeLimit is not off'
PIANO_PS_CHARGE_FILE=$CH cli --check > "$out/check8" || { cat "$out/check8"; fail '--check: off without PianoPower must be consistent'; }
grep -qxF 'chargelimit.PianoCharge=absent wants off' "$out/check8" || { cat "$out/check8"; fail '--check: no chargelimit line'; }
echo '  ok    the default off without PianoPower: nothing written, no retry, --check consistent'
client set ChargeLimit on > "$out/set10" || { cat "$out/set10"; fail 'set ChargeLimit on'; }
grep -qxF 'ChargeLimit=on' "$out/set10" || fail 'set: the reply does not show on'
wait_for 'on without PianoPower: logged, waits' logged 'ChargeLimit = on, but PianoPower has no PianoCharge state yet'
n=$(chcalls)
printf '0 80 75 3\n' > "$CH"   # PianoPower appears (the kext's boot default: limit off, rev 3)
wait_for 'PianoPower appears: the retry sends the transaction once (rev 3, the stub stores revision+1)' \
  bash -c "[ \"\$(cat $CH)\" = '1 80 75 1 4' ]"
[ "$(chcalls)" = $((n + 1)) ] && grep -qxF 'enabled=1 stop=80 resume=75 mode=1 inhibit=0 rev=3' "$CHC" || { cat "$CHC"; fail 'the on transaction'; }
[ "$(/usr/libexec/PlistBuddy -c 'Print :ChargeLimit' "$PL")" = on ] || fail 'on: the plist value'
logged 'retry: ChargeLimit = on: PianoCharge enabled 0 -> 1 (stop 80, resume 75, rev 3)' || fail 'no change line for on'
sleep 0.6
[ "$(chcalls)" = $((n + 1)) ] || fail 'the retry kept writing after PianoPower agreed'
client set LidCloseOnBattery displayOff > /dev/null || fail 'set another key'
sleep 0.5
[ "$(chcalls)" = $((n + 1)) ] || fail 'another setting re-sent the charge transaction although PianoPower agreed'
echo '  ok    on: one transaction (enabled=1 stop=80 resume=75 mode=1 inhibit=0), idempotent afterwards'
client set ChargeLimit off > /dev/null || fail 'set ChargeLimit off'
wait_for 'off: the enabled=0 transaction once' bash -c "[ \"\$(cat $CH)\" = '0 80 75 1 5' ]"
[ "$(chcalls)" = $((n + 2)) ] && grep -qxF 'enabled=0 stop=80 resume=75 mode=1 inhibit=0 rev=4' "$CHC" || { cat "$CHC"; fail 'the off transaction'; }
echo '  ok    off: enabled=0 with the same full configuration (mode=1 preserved), revision bumped'
# stuck mode=0 repairs to mode=1 even when ChargeLimit is off
printf '0 80 75 0 6\n' > "$CH"; n=$(chcalls)
client set LidCloseOnBattery sleep > /dev/null || fail 'trigger apply for mode=0 repair'
wait_for 'stuck mode=0 repaired to mode=1 with off' bash -c "[ \"\$(cat $CH)\" = '0 80 75 1 7' ]"
[ "$(chcalls)" = $((n + 1)) ] && grep -qxF 'enabled=0 stop=80 resume=75 mode=1 inhibit=0 rev=6' "$CHC" || { cat "$CHC"; fail 'mode=0 repair transaction'; }
# a kext boot default with other thresholds still matches off: no transaction for it
printf '0 55 50 8\n' > "$CH"; n=$(chcalls); sleep 0.6
[ "$(chcalls)" = "$n" ] || fail 'a boot default with other thresholds cost a transaction for off'
PIANO_PS_CHARGE_FILE=$CH cli --check > "$out/check9" || { cat "$out/check9"; fail '--check: off against a foreign boot default'; }
grep -qxF 'chargelimit.PianoCharge=enabled=0 stop=55 resume=50 rev=8 wants off' "$out/check9" || { cat "$out/check9"; fail '--check: the chargelimit state line'; }
echo '  ok    off matches enabled=0 whatever the thresholds are (a boot default never costs a transaction)'
# the kext loses the limit (a PianoPower reload or reboot) while the choice is on: --check says MISMATCH, a new daemon re-applies
client set ChargeLimit on > /dev/null || fail 'set on again'
# the live daemon debounces the set (its apply lands about 300 ms later): let it settle against the
# foreign boot default first, then it is quiet (PianoPower agreed), so nothing rewrites the file while
# --check runs. Without this the daemon's own transaction (the revision bump) can land after the
# overwrite below and --check sees the state it already applied: a race, not a --check bug.
wait_for 'the on choice is re-applied against the boot default rev 8' \
  bash -c "[ \"\$(cat $CH)\" = '1 80 75 1 9' ]"
sleep 0.6
printf '0 80 75 1 11\n' > "$CH"   # the kext back at its boot default, rev 11
if PIANO_PS_CHARGE_FILE=$CH cli --check > "$out/check10"; then fail '--check passed with the kext off and the choice on'; fi
grep -qxF 'chargelimit.PianoCharge=enabled=0 stop=80 resume=75 rev=11 wants on MISMATCH' "$out/check10" || { cat "$out/check10"; fail '--check: no charge MISMATCH'; }
stop_daemon "$L10"
wait_for 'the L10 daemon is gone' bash -c "! launchctl print gui/$UID_/$L10 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L10 > /dev/null 2>&1"
: > "$LOG"; n=$(chcalls)
L11=com.unixnu.test.pps11.$$
start_daemon "$L11" "$SERVICE.cl2" 80 "$out/pmset"
SERVICE=$SERVICE.cl2
wait_for 'a new daemon (a boot): the start apply sends the transaction against rev 11' bash -c "[ \"\$(cat $CH)\" = '1 80 75 1 12' ]"
[ "$(chcalls)" = $((n + 1)) ] && grep -qxF 'enabled=1 stop=80 resume=75 mode=1 inhibit=0 rev=11' "$CHC" || { cat "$CHC"; fail 'the boot transaction'; }
logged 'start: ChargeLimit = on: PianoCharge enabled 0 -> 1 (stop 80, resume 75, rev 11)' || fail 'no start line'
sleep 0.6
[ "$(chcalls)" = $((n + 1)) ] || fail 'the new daemon kept writing after PianoPower agreed'
echo '  ok    a boot with the kext back at its default: the choice is applied once at start, then quiet'
stop_daemon "$L11"

# the Dynamic Island -----------------------------------------------------------------------------------------------------------------
echo '8. the Dynamic Island (DynamicIsland on|off -> piano-update island: the boot menu, then the plist)'
ISL=$out/island.shown UPD=$out/piano-update UPC=$out/piano-update.calls
printf '#!/bin/sh\necho "$*" >> %s\nif [ -e %s.refuse ]; then echo first; echo "piano-update: an update is being prepared: try again afterwards" >&2; exit 1; fi\necho "the Dynamic Island is on; $2 from the next restart on"\n' "$UPC" "$UPD" > "$UPD"
chmod 755 "$UPD"
upcalls() { if [ -f "$UPC" ]; then wc -l < "$UPC" | tr -d ' '; else echo 0; fi; }
rm -f "$PL"; : > "$LOG"; echo 1 > "$ISL"
EXTRA_ENV="<key>PIANO_PS_ISLAND_FILE</key><string>$ISL</string><key>PIANO_PS_UPDATE</key><string>$UPD</string>"
L12=com.unixnu.test.pps12.$$
start_daemon "$L12" "$SERVICE.isl" 80 "$out/pmset"
SERVICE=$SERVICE.isl
wait_for 'the island daemon answers' client get
grep -qxF 'DynamicIsland=on' <<< "$(client get)" || fail 'get: DynamicIsland is not on by default'
client set DynamicIsland off > "$out/set12" || { cat "$out/set12"; fail 'set DynamicIsland off'; }
grep -qxF 'DynamicIsland=off' "$out/set12" || { cat "$out/set12"; fail 'set: the reply does not show off'; }
[ "$(cat "$UPC")" = 'island off' ] || { cat "$UPC"; fail 'off: piano-update island off not run once'; }
[ "$(/usr/libexec/PlistBuddy -c 'Print :DynamicIsland' "$PL")" = off ] || fail 'off: the plist value'
client set LidCloseOnBattery displayOff > /dev/null || fail 'set'
sleep 0.5
[ "$(upcalls)" = 1 ] || fail 'another setting wrote the boot menu again'
echo '  ok    off: the boot menu once, then the plist; other settings leave the menu alone'
touch "$UPD.refuse"; before=$(shasum "$PL")
res=$(client set DynamicIsland on || true)
grep -qxF 'ok=0' <<< "$res" && grep -qxF 'error=piano-update: an update is being prepared: try again afterwards' <<< "$res" || { printf '%s\n' "$res"; fail 'a refusal is not told'; }
[ "$(shasum "$PL")" = "$before" ] || fail 'a refusal changed the plist'
grep -qxF 'DynamicIsland=off' <<< "$(client get)" || fail 'a refusal changed the answer'
rm -f "$UPD.refuse"
echo '  ok    a refusal: its reason in the answer, the choice stays'
stop_daemon "$L12"
wait_for 'the L12 daemon is gone' bash -c "! launchctl print gui/$UID_/$L12 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L12 > /dev/null 2>&1"
rm -f "$UPC"   # the next boot still has the island: macOS was installed anew
L13=com.unixnu.test.pps13.$$
start_daemon "$L13" "$SERVICE.2" 80 "$out/pmset"
SERVICE=$SERVICE.2
wait_for 'a start that does not follow the choice: the menu is written again' bash -c "[ \"\$(cat $UPC)\" = 'island off' ]"
stop_daemon "$L13"
wait_for 'the L13 daemon is gone' bash -c "! launchctl print gui/$UID_/$L13 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L13 > /dev/null 2>&1"
rm -f "$UPC"; echo 0 > "$ISL"
L14=com.unixnu.test.pps14.$$
start_daemon "$L14" "$SERVICE.3" 80 "$out/pmset"
SERVICE=$SERVICE.3
wait_for 'the daemon of a boot without the island answers' client get
sleep 0.5
[ "$(upcalls)" = 0 ] || fail 'a boot that follows the choice wrote the menu'
echo '  ok    a boot that follows the choice: nothing written'
stop_daemon "$L14"
PIANO_PS_UPDATE=$UPD PIANO_PS_ISLAND_FILE=$ISL cli --set DynamicIsland on > "$out/cli12" || { cat "$out/cli12"; fail 'cli --set DynamicIsland on'; }
[ "$(cat "$UPC")" = 'island on' ] && grep -qxF 'DynamicIsland=on' "$out/cli12" || { cat "$UPC" "$out/cli12"; fail 'cli --set DynamicIsland'; }
PIANO_PS_ISLAND_FILE=$ISL cli --check > "$out/check12" || true
grep -qxF 'island.shown=off' "$out/check12" || { cat "$out/check12"; fail '--check: no island line'; }
echo '  ok    --set DynamicIsland: the menu and the plist; --check tells what this boot has'

echo 'run-power-settings-host: ok'
