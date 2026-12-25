#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The boot installer queues the factory owner (even before Setup Assistant) and
# existing local login accounts. The system service runs this task only for a nonempty
# queue. All ServiceManagement calls run in the corresponding user's GUI domain.
# A request that fails is parked under failed/ with its time and exit code, so the
# queue empties; the next install or boot queues one new request for that account.
set -eu
umask 077
R=${PIANO_USERLAND_ROOT:-}
state=$R/private/var/db/piano-userland/login-items
app=$R/Applications/PianoMonitor.app
bin=$app/Contents/MacOS/PianoMonitor
fail() { echo "piano-first-login: $*" >&2; exit 1; }
mode=${1:---run}
case "$mode" in --queue|--run|--run-live|--check|--revert) ;; *) fail 'unknown operation' ;; esac
if [ "$mode" = --revert ] && [ ! -d "$state" ]; then exit 0; fi
if [ "$mode" = --check ]; then
    [ -d "$state/pending" ] || fail 'first-login queue missing'
else
    mkdir -p "$state/pending" "$state/done" "$state/started" "$state/failed" "$state/applied"
fi
# Serialize a launchd activation with a live layer swap. The synchronous installer
# path already holds fd 9 and calls us with the same lock identity.
install_lock=${state%/*}/install.lock
if { [ "$mode" = --run ] || [ "$mode" = --run-live ]; } && [ "${PIANO_USERLAND_LOCK_HELD:-}" != "$install_lock" ]; then
    exec 9>>"$install_lock"
    lockf -s -t 30 9 || fail 'installer busy'
fi
exec 8<"$state"
lockf -t 30 8 || fail 'queue busy'
accounts() {
    if [ -z "$R" ]; then
        records=$(dscl . -list /Users UniqueID) || return 1
        printf '%s\n' "$records" | awk '$NF ~ /^[0-9]+$/ && $NF >= 501 && $NF < 60000 && $1 !~ /^_/ {print $NF}'
    fi
    echo 501
}
user_app() {
    launchctl asuser "$uid" sudo -H -u "#$uid" "$bin" "$@"
}
# Use the Aqua account's authority and the full GUI command, excluding this
# bundle's CLI invocations and any same-named binary at an unrelated path.
menu_command='(/System/Volumes/Data)?/Applications/PianoMonitor[.]app/Contents/MacOS/PianoMonitor( -psn_[0-9_]+)?'
in_aqua() { launchctl asuser "$uid" sudo -H -u "#$uid" "$@"; }
menu_running() { in_aqua /usr/bin/pgrep -q -f -x -u "$uid" "$menu_command"; }
stop_menu_bar() {
    in_aqua /usr/bin/pkill -TERM -f -x -u "$uid" "$menu_command" || [ "$?" = 1 ] || return 1
    tries=0
    while :; do
        if menu_running; then
            [ "$tries" -lt 5 ] || return 1
        else
            [ "$?" = 1 ]
            return
        fi
        tries=$((tries + 1))
        sleep 1
    done
}
open_menu_bar() {
    in_aqua /usr/bin/open -g "$app" || return
    tries=0
    until menu_running; do
        [ "$tries" -lt 8 ] || return 1
        tries=$((tries + 1))
        sleep 1
    done
}
# The owner's choice from the time this step was a job of its own (docs/startup-jobs.md, "What is switched off").
switched_off() {
    grep -qxF "$1" "$R/Library/Preferences/com.unixnu.piano.startup-disabled" 2>/dev/null ||
        grep -Eq "^gui/$uid $1 (disabled|default-off|pending|unregistered)\$" "$R/Library/Preferences/com.unixnu.piano.startup-migrated" 2>/dev/null
}
ready() { launchctl print "gui/$uid" >/dev/null 2>&1; }
# park FILE UID WHAT CODE: launchd reruns this job while the queue directory is
# non-empty, so a request whose registration fails would repeat it every
# ThrottleInterval (15 s) for good. Keep the request under failed/ with the time
# and the exit code, report it once, and leave the queue empty. started/<uid>
# stays: a partially registered account is still reverted by --revert.
park() {
    if { printf 'failed %s exit %s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$4"; cat "$1"; } > "$state/failed/$2.new" &&
       mv -f "$state/failed/$2.new" "$state/failed/$2" && rm -f "$1"; then
        note="request parked in failed/$2 until the next install or boot"
    else
        note="could not write failed/$2; the request stays queued"
    fi
    echo "piano-first-login: $3 for uid $2 (exit $4); $note" >&2
    logger -t piano-first-login "$3 for uid $2 (exit $4); $note" 2> /dev/null || true
}
case "$mode" in
--queue|--check)
    manifest=${2:?manifest required}
    # A legacy row can be typed "file" in an old overlay. Refuse coexistence
    # even if launchd would allow two definitions of the same service.
    [ ! -e "$R/Library/LaunchAgents/com.unixnu.piano-monitor.plist" ] || fail 'legacy Monitor wrapper still present'
    # Only the menu-bar app itself is a login item (its own Launch at login switch). The agents sealed in its
    # Contents/Library/LaunchAgents are inert resources: the session helper and this worker do their tasks
    # (docs/startup-jobs.md), so a registration made by an earlier kit is undone here.
    desired=$(awk -F '\t' '$3 == 1 && $9 == "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor" {print "main"}' "$manifest")
    # Hash only bundle contents, so job flags and changes elsewhere do not
    # restart a menu-bar app whose installed bytes are already current.
    bundle=$(awk -F '\t' '$9 ~ /^\/Applications\/PianoMonitor\.app\/Contents\// {print $9, $7}' "$manifest" |
             LC_ALL=C sort | shasum -a 256) || fail 'cannot fingerprint installed bundle'
    bundle=${bundle%% *}
    if [ "$mode" = --check ]; then
        for f in "$state/pending"/* "$state/failed"/* "$state/done"/*; do
            [ -f "$f" ] || continue
            # An unfinished update outranks the last completed registration.
            case "$f" in
                "$state/done/"*) [ ! -f "$state/pending/${f##*/}" ] && [ ! -f "$state/failed/${f##*/}" ] || continue ;;
                "$state/failed/"*) [ ! -f "$state/pending/${f##*/}" ] || continue ;;
            esac
            # failed/<uid> starts with its "failed <time> exit <code>" line.
            case "$f" in "$state/failed/"*) queued=$(tail -n +2 "$f") ;; *) queued=$(cat "$f") ;; esac
            [ "$queued" = "$desired" ] || fail "stale profile: $f"
            case "$f" in "$state/pending/"*|"$state/failed/"*)
                # A parked failure reads as pending here on purpose: the installer
                # waits for this exact line and treats any other as a hard failure.
                uid=${f##*/}
                if ready; then fail "registration pending for uid $uid"; fi
                echo "Piano Monitor: queued for first login of uid $uid" ;;
            "$state/done/"*)
                uid=${f##*/}
                if ready; then
                    set -- --verify-login-items
                    while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done < "$f"
                    user_app "$@" || fail "registration check failed for uid $uid"
                fi ;;
            esac
        done
        [ -f "$state/done/501" ] || [ -f "$state/pending/501" ] || [ -f "$state/failed/501" ] ||
            fail 'owner has no registration or queued request'
        exit 0
    fi
    uids=$(accounts) || fail 'cannot enumerate login accounts'
    printf '%s\n' "$bundle" > "$state/bundle.new"
    mv -f "$state/bundle.new" "$state/bundle"
    for uid in $uids; do
        if [ -f "$state/done/$uid" ] && [ "$(cat "$state/done/$uid")" = "$desired" ] &&
           [ "$(cat "$state/applied/$uid" 2>/dev/null)" = "$bundle" ] &&
           [ ! -f "$state/started/$uid" ] && [ ! -f "$state/failed/$uid" ]; then
            rm -f "$state/pending/$uid"
            continue
        fi
        printf '%s\n' "$desired" > "$state/request.new"
        mv -f "$state/request.new" "$state/pending/$uid"
        rm -f "$state/failed/$uid"
    done ;;
--run|--run-live)
    bundle=$(cat "$state/bundle" 2>/dev/null) || bundle=
    failed=0
    for f in "$state/pending"/*; do
        [ -f "$f" ] || continue
        uid=${f##*/}
        ready || continue
        set -- --configure-login-items
        while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done < "$f"
        : > "$state/started/$uid"
        result=$(user_app "$@") || { park "$f" "$uid" 'registration failed' $?; failed=1; continue; }
        applied=$(cat "$state/applied/$uid" 2>/dev/null) || applied=
        # Wait until the configuration CLI exits before Launch Services looks
        # for a running app. Stop any old menu-bar instance before reopening.
        if { [ "$result" = main-enabled ] || { grep -qx main "$f" && menu_running; }; } &&
           { [ "$applied" != "$bundle" ] || ! grep -qx main "$state/done/$uid" 2>/dev/null; }; then
            if [ "$applied" != "$bundle" ]; then
                stop_menu_bar ||
                    { park "$f" "$uid" 'menu-bar reload failed' $?; failed=1; continue; }
            fi
            open_menu_bar ||
                { park "$f" "$uid" 'first open failed' $?; failed=1; continue; }
        fi
        printf '%s\n' "$bundle" > "$state/applied/$uid.new"
        mv -f "$state/applied/$uid.new" "$state/applied/$uid"
        mv -f "$f" "$state/done/$uid"
        # The passd policy needs this account's session, which an installer at boot does not have yet.
        if [ "$uid" = 501 ] && [ -f "$R/usr/local/libexec/piano-passd-policy" ] && ! switched_off com.unixnu.piano-passd-policy; then
            sh "$R/usr/local/libexec/piano-passd-policy" --install || true   # it logs and records its own failure
        fi
        rm -f "$state/started/$uid"
    done
    if [ "$mode" = --run-live ]; then exit "$failed"; fi ;;
--revert)
    for f in "$state/started"/* "$state/done"/*; do
        [ -f "$f" ] || continue
        uid=${f##*/}
        ready || fail "log in as uid $uid before reverting its registrations"
        user_app --revert-login-items || fail "unregister failed for uid $uid"
        rm -f "$state/done/$uid" "$state/started/$uid" "$state/applied/$uid"
    done
    rm -f "$state/pending/"* "$state/failed/"* ;;
esac
