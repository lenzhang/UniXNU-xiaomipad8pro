#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate/check the static startup-view regression row and its host fixtures.

The tablet runs the shell in checks.tsv, not this file. Keeping the explicit job
set and rule generator here lets the host test prove that the row cannot silently
lose a required label when a plist is added, removed, or renamed.
"""
import re

DAEMONS = (
    'airplay-420', 'airportd-kick', 'battery-saver', 'boot-quiet',
    'brightness-sync', 'data-concurrent', 'desktop-ux', 'first-login',
    'iconcache-sync', 'keepawake', 'keyboard-type', 'lw-quiet',
    'osk-first-boot', 'pmset-defaults', 'policy-agent', 'power-settings',
    'spotlight-index', 'spotlight-scope', 'still-wallpaper', 'swap-vm',
    'usbnet-address', 'wifi-controls', 'wifi-join', 'wifi-supplicant',
)
AQUA = (
    'aerial-idle-still', 'camera-default', 'coreimage-restore', 'login-front',
    'osk-watch-aqua', 'passd-policy-aqua', 'rotated', 'slim-session',
)
LOGINWINDOW = ('osk-watch-loginwindow', 'rotated-loginwindow')
ONCE = {
    'airplay-420', 'desktop-ux', 'iconcache-sync', 'keyboard-type',
    'pmset-defaults', 'spotlight-index', 'still-wallpaper', 'swap-vm',
}
BLUETOOTH = 'com.unixnu.piano-bluetooth-path1'
PREFIX = 'com.unixnu.piano-'
ALIAS = '/System/Cryptexes/App/System/Library'
CANONICAL = '/System/Volumes/Preboot/Cryptexes/App/System/Library'


def jobs():
    """(label, directory, domain kind, run-once) for every required view job."""
    rows = [(PREFIX + name, 'LaunchDaemons', 'system', name in ONCE) for name in DAEMONS]
    rows += [(PREFIX + name, 'LaunchAgents', 'aqua', False) for name in AQUA]
    rows += [(PREFIX + name, 'LaunchAgents', 'loginwindow', False) for name in LOGINWINDOW]
    return rows


def path(label, directory, prefix=ALIAS):
    return f'{prefix}/{directory}/{label}.plist'


def rule():
    """One positive clause per required label; Bluetooth is optional, never a substitute."""
    clauses = []
    for label, directory, domain, once in jobs():
        expected = '/System/(?:Cryptexes|Volumes/Preboot/Cryptexes)/App/System/Library/' + directory + '/' + re.escape(label) + r'\.plist'
        states = [expected, 'off-by-owner']   # launchctl disable: the owner's choice (install.sh --check names its reason)
        if once:
            states.append('complete')
        if domain in ('aqua', 'loginwindow'):
            states.append('deferred-' + domain)
        clauses.append(rf're ^job {re.escape(label)} (?:' + '|'.join(states) + ')$')
    clauses += [
        r'nore ^job \S+ (missing|wrong|/Library/)',
        r'nore ^job none',
        r'nore ^library (?!com\.unixnu\.pianousb-shell\.plist$)',
        r'nore ^btm (?!com\.unixnu\.pianousb-shell daemon (enabled|blocked)$|'
        r'com\.unixnu\.piano-monitor app (enabled|blocked)$|'
        r'com\.unixnu\.pianosnap \S+ (enabled|blocked)$|'
        r'com\.unixnu\.piano-userland-bootstrap \S+ (enabled|blocked)$|'
        r'\S+ bundled-agent blocked$)',
    ]
    return ' && '.join(clauses)


def evidence(prefix=ALIAS, *, once=False, aqua='loaded', loginwindow='loaded', bluetooth=False,
             omit=None, wrong=None, off=None, btm=()):
    """Host fixture in the report grammar; PREFIX can be the measured canonical path."""
    lines = []
    for label, directory, domain, run_once in jobs():
        if label == omit:
            continue
        selected = loginwindow if domain == 'loginwindow' else aqua if domain == 'aqua' else 'loaded'
        if selected == 'deferred':
            state = 'deferred-' + domain
        elif label == off:
            state = 'off-by-owner'
        elif once and run_once:
            state = 'complete'
        elif wrong == label:
            state = 'wrong /Library/' + directory + '/' + label + '.plist'
        else:
            state = path(label, directory, prefix)
        lines.append(f'job {label} {state}')
    if bluetooth:
        lines.append(f'job {BLUETOOTH} {path(BLUETOOTH, "LaunchDaemons", prefix)}')
    else:
        lines.append(f'optional {BLUETOOTH} absent')
    lines.append('library com.unixnu.pianousb-shell.plist')
    lines.extend(f'btm {label} {kind} {state}' for label, kind, state in btm)
    return '\n'.join(lines) + '\n'


def command():
    """The read-only tablet command stored literally in checks.tsv."""
    reports = []
    for label, directory, domain, _ in jobs():
        target = 'system' if domain == 'system' else 'gui/0' if domain == 'loginwindow' else 'gui/$u'
        reports.append(f'report {label} {directory} {target}')
    reports = '; '.join(reports)
    body = r'''u=$(/usr/bin/stat -f %u /dev/console); report() { l=$1; dir=$2; d=$3; alias=/System/Cryptexes/App/System/Library/$dir/$l.plist; canonical=/System/Volumes/Preboot/Cryptexes/App/System/Library/$dir/$l.plist; if [ "$d" = gui/0 ] && ! /bin/launchctl print gui/0 >/dev/null 2>&1; then echo "job $l deferred-loginwindow"; return; fi; if [ "$d" = "gui/$u" ] && [ "$u" -lt 501 ] 2>/dev/null; then echo "job $l deferred-aqua"; return; fi; out=$(/bin/launchctl print "$d/$l" 2>/dev/null); rc=$?; once=0; case "$rc" in 3|113|125) once=1;; esac; p=$(printf '%s\n' "$out" | /usr/bin/sed -n 's/^[[:space:]]*path = //p' | /usr/bin/head -1); case "$p" in "$alias"|"$canonical") echo "job $l $p" ;; *) if [ -z "$p" ] && /bin/launchctl print-disabled "$d" 2>/dev/null | /usr/bin/grep -F "\"$l\" " | /usr/bin/grep -Eq 'disabled|true'; then echo "job $l off-by-owner"; elif [ "$once" = 1 ] && [ "$(/usr/bin/plutil -extract LaunchOnlyOnce raw -o - "$alias" 2>/dev/null)" = true ]; then echo "job $l complete"; elif [ -n "$p" ]; then echo "job $l wrong $p"; else echo "job $l missing"; fi ;; esac; }; REPORTS; if [ -f /System/Cryptexes/App/System/Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist ]; then report com.unixnu.piano-bluetooth-path1 LaunchDaemons system; else echo 'optional com.unixnu.piano-bluetooth-path1 absent'; fi; for f in /Library/LaunchDaemons/com.unixnu.piano* /Library/LaunchAgents/com.unixnu.piano*; do [ ! -e "$f" ] || echo "library ${f##*/}"; done; /usr/bin/sfltool dumpbtm 2>&1 | /usr/bin/awk 'function record( id) { id=identifier; sub(/^(0x[0-9a-fA-F]+|[0-9]+)[.]/,"",id); if (url ~ /PianoMonitor[.]app\/Contents\/Library\/LaunchAgents\/|^Contents\/Library\/LaunchAgents\//) { id=url; sub(/^.*\//,"",id); sub(/[.]plist\/?$/,"",id) } if (id ~ /^com[.]unixnu[.]piano[A-Za-z0-9_.-]*$/ && type != "") print "btm", id, type, enabled && allowed ? "enabled" : "blocked"; identifier=url=type=""; enabled=allowed=0 } /^[[:space:]]*#[0-9]+:[[:space:]]*$/ {record(); next} {sub(/^[[:space:]]*/,"")} /^Identifier:/ {identifier=$2} /^URL:/ {url=$2} /^Type: legacy daemon/ {type="daemon"} /^Type: legacy agent/ {type="loose-agent"} /^Type: agent[[:space:]]/ {type="bundled-agent"} /^Type: app[[:space:]]/ {type="app"} /^Disposition:/ {enabled=($0 ~ /[\[,][[:space:]]*enabled[,\]]/); allowed=($0 ~ /[\[,][[:space:]]*allowed[,\]]/)} END {record()}';'''
    return 'sudo ' + body.replace('REPORTS', reports)
