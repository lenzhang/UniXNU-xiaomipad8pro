#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""W-403 (v1.3.0): the ten feature rows and the regression rows of the batch, once, in under 120 seconds.

    python3 tooling/native/piano-gui-checks/verify_w403_batch.py --mock [--fault NAME]
    PIPE_SECRET=FILE python3 tooling/native/piano-gui-checks/verify_w403_batch.py --pad pad1 [--assume-locked] [--lock-owner TEXT] [--out DIR]

Live mode takes /tmp/PAD.lock unless the caller supplies --assume-locked or --lock-owner TEXT.
PIPE_PSSH (default /tmp/pssh.sh) is the ssh helper and PIPE_SECRET the file with the sudo password, as in tooling/pipeline/pad.sh; the password goes by stdin only.

Every row is a bash script that runs on the tablet and prints sections, and a grader that reads them here. --mock runs the same
scripts and the same graders over w403_mock_pad.py's simulated tablet, so only the tablet's answers are simulated.

PASS: measured and right. FAIL: measured and wrong, or the feature is not there. VOID: not measured, never counted as a pass.
Exit 0: every row PASS. 1: a FAIL. 3: no FAIL, but a VOID. 2: not started (arguments, lock).
"""
import argparse
import base64
from contextlib import contextmanager, ExitStack
import io
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import signal
import subprocess
import sys
import tarfile
import threading
import time

HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parents[2] / 'package/PianoVideo/tests/fixtures'
BUDGET_S = 115        # the whole run; the owner's limit is 120 s
END_RESERVE_S = 15    # of it, kept for the closing snapshot

# The interfaces the rows read. The W-403 lanes own these names: when one changes, this table is the only place to follow it.
CONTRACT = {
    'SLEEPD': '/usr/local/libexec/piano-sleepd',
    'SLEEPD_JOB': 'com.unixnu.piano-sleepd',
    'RATE_DOMAIN': 'com.unixnu.piano-panel-rate',
    'RATE_KEY': 'PreferredRefreshRate',
    'VDEC': '/usr/local/bin/vdec-probe',
    'CLIPS': '/private/tmp/piano-w403-clips',
    'UNLOCK_BUNDLE': '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle',
    'UNLOCK_PROCESS': 'piano-unlockd',
    'UNLOCK_JOB': 'com.unixnu.piano-unlockd',
    'UNLOCK_CHECK': '/usr/local/libexec/piano-unlock/restore_authdb.sh',
    'OSK_APP': '/Library/Input Methods/PianoTouchKeyboard.app',
    'OSK_PROCESS': 'PianoTouchKeyboard',
    'OSK_BUNDLE_ID': 'com.unixnu.inputmethod.touchkeyboard',
    'OSK_NOTIFY': 'com.unixnu.piano-osk.mode',
    'TOUCH_NATIVE': 'machdep.piano_touch_native',
    'WIFI_STATS': 'machdep.piano_wifi_tx_stats',
    'DIRECT_STATE': 'machdep.piano_video_direct_state',
    'GPU_RECOVERY': 'machdep.piano_gpu_recovery',
    'TOUCH_MODE': 'machdep.piano_touch_mode',
    'INPUT_ROTATION': 'machdep.piano_input_rotation',
    'KEYS_SWAPPED_AT': '0 270',  # package/PianoInput/VolumeOrientation.h: volumeSwappedForRotation
    'MONITOR_APP': '/Applications/PianoMonitor.app',
    'POWER_SETTINGS': '/usr/local/libexec/piano-power-settings',
}
OSK_MODES = ('docked', 'split', 'floating')
# name: (fixture, extra probe argument). 1080p and 4K of both codecs; 4K at 60, the rate W-403 P4 is about.
CLIPS = {
    'h264-1080': ('v8/high1080.mp4', ''),
    'hevc-1080': ('v9/main8-1080.mp4', ''),
    'h264-4k60': ('untimed-uhd/avc-60.mp4', ''),
    'hevc10-4k60': ('untimed-uhd/hevc10-60.mp4', '--x420'),
}
MIN_FPS = 60          # the display cadence of the fastest fixture: slower than this is not real-time 4K60
PINGS = 40
APPS = {'Preview': 'Preview', 'Photos': 'Photos', 'QuickTime': 'QuickTime Player'}

# --------------------------------------------------------------------------------------------------------- the tablet's side
# Sections, including command diagnostics and crash filenames, are private to the in-memory graders.
PRELUDE = r'''
exec </dev/null
set -o pipefail
export LC_ALL=C
CONSOLE=$(stat -f %u /dev/console)
sec() { # NAME COMMAND...: the output as a section, then its exit status
    local name=$1 rc; shift
    printf '\n@@%s\n' "$name"; "$@" 2>&1; rc=$?
    printf '\n@@rc %s %s\n' "$name" "$rc"
}
gui() { launchctl asuser "$CONSOLE" sudo -n -H -u "#$CONSOLE" -- "$@"; }
installed() { # Prefer the packaged path, then the same name in other installation directories.
    local path=$1 dir; shift
    if [ ! -e "$R$path" ]; then
        for dir; do
            if [ -e "$R$dir/${path##*/}" ]; then path="$dir/${path##*/}"; break; fi
        done
    fi
    printf '%s\n' "$path"
}
probe_path() { installed "$1" /usr/local/libexec /usr/local/bin /usr/local/sbin; }
read_mode() {
    sysctl -n "$1" 2>/dev/null | sed -nE 's/^[[:space:]]*([[:alnum:]_.-]+[[:space:]]*[:=][[:space:]]*)?([0-9]+)([[:space:]].*)?$/\2/p'
}
native() { # Omit the display UUID and other unrelated fields.
    sysctl -n "$TOUCH_NATIVE" | grep -Eio '(^|[[:space:],;])(published|errors|unbalanced)([[:space:]]*[:=][[:space:]]*|[[:space:]]+)[0-9]+'
}
job() { launchctl print "system/$1" | grep -Ei '^[[:space:]]*(state|last exit code)[[:space:]]*[:=]'; }
osk_mode() { # what PianoTouchKeyboard has written of its mode: two switches, both off (or never set) when docked
    local mode
    for mode in floating split; do
        case $(gui defaults read "$OSK_BUNDLE_ID" "$mode" 2>/dev/null) in
            1|[Yy][Ee][Ss]|[Tt][Rr][Uu][Ee]) echo "$mode"; return ;;
        esac
    done
    echo docked
}
restore() { :; }
# The script ends itself: a lost ssh connection must not leave the tablet in a mode a row was trying.
( sleep "$LIMIT.0" & s=$!; trap 'kill "$s"; exit' TERM; wait "$s"; kill -TERM $$ ) >/dev/null 2>&1 & WATCH=$!
finish() { restore >/dev/null 2>&1; kill "$WATCH" 2>/dev/null; }
trap finish EXIT
trap 'exit 124' HUP INT TERM PIPE
'''

SNAPSHOT = r'''
boot=$(sysctl -n kern.boottime | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
minutes=$((($(date +%s) - boot) / 60 + 1))    # BSD find takes no "@SECONDS" date
reports() {
    local d
    for d in "$R/Library/Logs/DiagnosticReports" "$R"/Users/*/Library/Logs/DiagnosticReports; do
        [ -d "$d" ] || continue
        find "$d" -maxdepth 1 -name '*.ips' -mmin "-$minutes" | sed 's|.*/|report |' || return 1
        echo "folder"
    done
}
gpu_log() { dmesg | awk '/PianoA830: /{n++} /GPU open refused/{r++} /SMMU fault: fsr/{f++} END {print "lines", n+0, "refused", r+0, "faults", f+0}'; }
sec session sysctl -n kern.bootsessionuuid
sec cpus sysctl -n hw.activecpu hw.ncpu
sec console echo "$CONSOLE"
sec windowserver pgrep -x WindowServer
sec finder pgrep -x Finder
sec keyboard pgrep -x "$OSK_PROCESS"
sec popups pgrep -x UserNotificationCenter
sec recovery sysctl -n "$GPU_RECOVERY"
sec gpu_log gpu_log
sec reports reports
sec touch_mode sysctl -n "$TOUCH_MODE"
sec rotation sysctl -n "$INPUT_ROTATION"
sec osk_mode osk_mode
'''

SCRIPTS = {
    'base': SNAPSHOT,
    'end': r'''
while read -r name file extra; do
    [ -n "$file" ] && rm -f "$R$CLIPS/$file"
done <<LIST
$CLIP_LIST
LIST
rmdir "$R$CLIPS" 2>/dev/null
''' + SNAPSHOT,
    'P1': r'''
SLEEPD=$(probe_path "$SLEEPD")
rate() {
    local r
    r=$(sysctl -n machdep.piano_dpu_panel_state 2>/dev/null | sed -nE 's/.*(^|[[:space:]])hz=([0-9.]+).*/\2/p')
    [ -n "$r" ] && { printf '%s\n' "$r"; return 0; }
    gui system_profiler SPDisplaysDataType | sed -nE 's/.*(@|Refresh Rate:)[[:space:]]*([0-9.]+)[[:space:]]*[Hh][Zz].*/\2/p'
}
sec binary test -x "$R$SLEEPD"
sec pid pgrep -x piano-sleepd
sec job job "$SLEEPD_JOB"
sec check "$R$SLEEPD" --check
caffeinate -i -t 8 </dev/null >/dev/null 2>&1 & held=$!
sleep 1
sec held "$R$SLEEPD" --check
kill "$held" 2>/dev/null; wait "$held" 2>/dev/null
sec preset gui defaults read "$RATE_DOMAIN" "$RATE_KEY"
sec rate rate
''',
    'P2': r'''
en=$(networksetup -listallhardwareports | awk '/^Hardware Port: Wi-Fi/{getline; if ($2 != "awdl0") {print $2; exit}}')
link() { ifconfig "$en" | sed -nE 's/^[[:space:]]*status: (.*)/\1/p'; }
restarts() { ioreg -r -d 1 -w0 -c PianoWifi | sed -nE 's/.*"piano-wifi-restarts"[[:space:]]*=[[:space:]]*"?([0-9]+).*/\1/p'; }
stats() { sysctl -n "$WIFI_STATS"; }
ping_gateway() {
    local gw; gw=$(route -n get -ifscope "$en" default | awk '/gateway:/{print $2}')
    [ -n "$gw" ] || return 1
    ping -c "$PINGS" -i 0.05 -s 1200 -q "$gw" | sed -nE 's/^([0-9]+) packets transmitted, ([0-9]+) packets received.*/sent \1 answered \2/p'
}
sec link link
sec restarts0 restarts
sec stats0 stats
sec ping ping_gateway
sleep 1
sec stats1 stats
sec restarts1 restarts
''',
    'P4': r'''
VDEC=$(probe_path "$VDEC")
decode() { [ -x "$R$VDEC" ] || return 127; gui "$R$VDEC" --require-hw "$@"; }
sec state_start sysctl -n "$DIRECT_STATE"
while read -r name file extra; do
    [ -n "$name" ] || continue
    sec "clip_$name" decode $extra "$R$CLIPS/$file"
    sec "state_$name" sysctl -n "$DIRECT_STATE"
done <<LIST
$CLIP_LIST
LIST
''',
    'P5': r'''
cores() { ioreg -r -d 1 -w0 -c AGXAccelerator | sed -nE 's/.*"gpu-core-count"[[:space:]]*=[[:space:]]*"?([0-9]+).*/\1/p'; }
sec cores cores
ours=()
restore() {
    local entry app pid
    for entry in "${ours[@]}"; do
        app=${entry#* } pid=${entry%% *}
        if pgrep -x "$app" | grep -qx "$pid"; then "$R/bin/kill" -TERM "$pid"; fi
    done
}
launch() {
    local pid
    pgrep -x "$1" >/dev/null && return
    gui open -a "$1" || return 1
    # Only close an unambiguous PID observed at launch. A replacement belongs to someone else.
    pid=$(pgrep -x "$1")
    if [[ $pid =~ ^[0-9]+$ ]]; then ours+=("$pid $1"); fi
}
sec open_Preview launch Preview
sec open_Photos launch Photos
sec open_QuickTime launch "QuickTime Player"
sleep 4
preview=$(pgrep -x Preview)
photos=$(pgrep -x Photos)
quicktime=$(pgrep -x "QuickTime Player")
sleep 5
alive() {
    local pid
    pid=$(pgrep -x "$1") || return 1
    if [ "$pid" = "$2" ]; then echo same; else echo restarted; fi
}
sec alive_Preview alive Preview "$preview"
sec alive_Photos alive Photos "$photos"
sec alive_QuickTime alive "QuickTime Player" "$quicktime"
''',
    'U1': r'''
rights() { local r; for r in system.login.console system.login.screensaver; do security authorizationdb read "$r" 2>/dev/null || return 1; done; }
fingerprint() { local t; t=$(rights) || return 1; [ -n "$t" ] && printf '%s' "$t" | cksum; }
unlock_job() { job "$UNLOCK_JOB" | grep -q . && job "$UNLOCK_JOB" || job com.unixnu.piano-system; }
sec bundle test -d "$R$UNLOCK_BUNDLE"
sec signed codesign --verify --strict "$R$UNLOCK_BUNDLE"
sec pid pgrep -x "$UNLOCK_PROCESS"
sec job unlock_job
sec rights0 fingerprint
UNLOCK_CHECK=$(installed "$UNLOCK_CHECK" /usr/local/libexec /usr/local/bin/piano-unlock)
sec check_there test -f "$R$UNLOCK_CHECK"
# Without --check this script puts the stock login back. It is only run when the installed copy knows the option.
check_known() { grep -Eq '^[[:space:]]*(case[[:space:]]+[^#]+[[:space:]]+in[[:space:]]+)?[(]?[[:space:]]*"?--check"?[[:space:]]*[)]' "$R$UNLOCK_CHECK"; }
sec check_known check_known
if check_known 2>/dev/null; then sec check bash "$R$UNLOCK_CHECK" --check; fi
sec rights1 fingerprint
''',
    'U2': r'''
OSK_APP=$(installed "$OSK_APP" /Applications /Applications/Utilities)
was=$(osk_mode)
# The notify state is the command (TouchMini.h, TouchModeCmd & PianoControlCenterCore.swift): 0 docked, 1 split, 2 floating.
ask() { gui notifyutil -s "$OSK_NOTIFY" "$1" -p "$OSK_NOTIFY" >/dev/null; }
code() { case $1 in split) echo 1 ;; floating) echo 2 ;; *) echo 0 ;; esac; }
restore() { ask "$(code "$was")"; }
sec pid0 pgrep -x "$OSK_PROCESS"
sec signed codesign --verify --strict "$R$OSK_APP"
for m in docked split floating; do
    sec "ask_$m" ask "$(code "$m")"
    for _ in 1 2 3 4 5; do
        sleep 0.5
        [ "$(osk_mode)" = "$m" ] && break
    done
    sec "mode_$m" osk_mode
    sec "pid_$m" pgrep -x "$OSK_PROCESS"
done
''',
    'U3': r'''
OSK_APP=$(installed "$OSK_APP" /Applications /Applications/Utilities)
helpers() { grep -aoE 'PianoTouchAssist|HandleCapture(View)?|PullPillStatus(View)?' "$R$OSK_APP/Contents/MacOS/PianoTouchKeyboard" | sort -u; }
trusted() { # both helpers read and press the front app's controls: either a TCC.db Accessibility row or private com.apple.private.tcc.allow entitlement
    local n=0
    n=$(sqlite3 -readonly "$R/Library/Application Support/com.apple.TCC/TCC.db" "SELECT count(*) FROM access WHERE
        service='kTCCServiceAccessibility' AND auth_value=2 AND (client='$OSK_BUNDLE_ID' OR client LIKE '%/PianoTouchKeyboard')" 2>/dev/null || echo 0)
    if [ "${n:-0}" -gt 0 ] 2>/dev/null; then echo "$n"; return 0; fi
    if codesign -d --entitlements - --xml "$R$OSK_APP" 2>/dev/null | grep -q '<string>kTCCServiceAccessibility</string>'; then
        echo 1; return 0
    fi
    echo 0
}
sec pid pgrep -x "$OSK_PROCESS"
sec helpers helpers
sec trusted trusted
sec native native
''',
    'U4': r'''
was=$(read_mode "$TOUCH_MODE") || was=
restore() { [ -n "$was" ] && sysctl "$TOUCH_MODE=$was"; }
trackpads() {
    ioreg -r -w0 -c AppleMultitouchDevice | grep -Ei '"Product"[[:space:]]*=' |
        grep -iv 'Keyboard Cover' | grep -Eic 'Piano.*(Multitouch|Trackpad)|Virtual.*Trackpad'
    true
}
sec was echo "$was"
[ -n "$was" ] || exit 0
n=0
for v in 0 1 0; do
    n=$((n + 1))
    sec "set$n" sysctl "$TOUCH_MODE=$v"
    sleep 1
    sec "get$n" sysctl -n "$TOUCH_MODE"
    sec "trackpads$n" trackpads
    sec "native$n" native
done
''',
    'U5': r'''
was=$(read_mode "$INPUT_ROTATION") || was=
restore() { [ -n "$was" ] && sysctl "$INPUT_ROTATION=$was"; }
# The sysctl gives only the angle; what it does to the keys is in the line the driver logs at each change of angle.
mapping() { dmesg | grep -niE 'PianoInput:.*rotation.*volume[[:space:]]+keys' | tail -4; }
sec was echo "$was"
sec log_was mapping
if [ -n "$was" ]; then
    # One angle first, so that each of the four below is a change and is logged.
    if [ "$was" = 0 ]; then sysctl "$INPUT_ROTATION=90"; else sysctl "$INPUT_ROTATION=0"; fi >/dev/null 2>&1
    for v in 0 90 180 270; do
        sec "set$v" sysctl "$INPUT_ROTATION=$v"
        sec "get$v" sysctl -n "$INPUT_ROTATION"
    done
    sleep 0.3
    sec log mapping
    sec bad sysctl "$INPUT_ROTATION=45"
    sec after_bad sysctl -n "$INPUT_ROTATION"
fi
''',
    'U6': r'''
POWER_SETTINGS=$(probe_path "$POWER_SETTINGS")
MONITOR_APP=$(installed "$MONITOR_APP" /Applications/Utilities /System/Applications)
owners() { ps -axo uid=,comm= | grep -E '(/|[[:space:]])PianoMonitor[[:space:]]*$' | awk '{print $1}'; }
login_agents() { # launchd jobs that would start the monitor at the login window
    local f
    for f in "$R"/Library/LaunchAgents/*.plist "$R$MONITOR_APP"/Contents/Library/LaunchAgents/*.plist; do
        [ -f "$f" ] && grep -q PianoMonitor "$f" && grep -q LoginWindow "$f" && echo "${f##*/}"
    done
    true
}
parts() { grep -aoE 'LiquidGlassControlCent(er|re)|PianoControlCent(er|re)|[Oo]nboarding' "$R$MONITOR_APP/Contents/MacOS/PianoMonitor" | sort -u; }
sockets() { # does the control centre know the socket the unlock daemon really serves?
    local f
    for f in "$R"/private/var/run/*piano-unlock*.sock; do
        [ -e "$f" ] || continue
        grep -aqF "/run/${f##*/}" "$R$MONITOR_APP/Contents/MacOS/PianoMonitor" && echo "known ${f##*/}" || echo "unknown ${f##*/}"
    done
}
sec owners owners
sec login_agents login_agents
sec signed codesign --verify --strict "$R$MONITOR_APP"
sec parts parts
sec sockets sockets
sec controls "$R$POWER_SETTINGS" --check
sec popups pgrep -x UserNotificationCenter
''',
}
LIMITS = {'base': 12, 'end': 14, 'P1': 25, 'P2': 20, 'P4': 40, 'P5': 30, 'U1': 20, 'U2': 20, 'U3': 12, 'U4': 20, 'U5': 14, 'U6': 15}
# Two lanes at once: the reads, and everything that uses the screen, the video core or an input mode, one after another.
LANES = (('P1', 'U1'), ('P4', 'P2', 'P5', 'U2', 'U3', 'U4', 'U5', 'U6'))


def script_for(step, limit, root='', path='/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin', extra=None):
    clip_list = '\n'.join(f'{name} {Path(file).name} {arg}'.rstrip() for name, (file, arg) in CLIPS.items())
    values = {'PATH': path, 'R': root, 'LIMIT': str(limit), 'PINGS': str(PINGS), 'CLIP_LIST': clip_list, **CONTRACT, **(extra or {})}
    return ''.join(f'{k}={shlex.quote(v)}\n' for k, v in values.items()) + 'export PATH\n' + PRELUDE + SCRIPTS[step]


def clips_tar():
    """The fixtures, flat, as the tar the tablet unpacks."""
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode='w', format=tarfile.USTAR_FORMAT) as tar:
        for file, _ in CLIPS.values():
            info = tarfile.TarInfo(Path(file).name)
            info.size, info.mode = (FIXTURES / file).stat().st_size, 0o644
            with open(FIXTURES / file, 'rb') as clip:
                tar.addfile(info, clip)
    return data.getvalue()


class Section(str):
    """A section's text, with the command's exit status."""
    rc = 0

    def number(self):
        found = re.match(r'(?:[\w.-]+\s*[:=]\s*)?(-?\d+(?:\.\d+)?)(?=\s|$|Hz)', self, re.I)
        return float(found[1]) if found else None


def parse_sections(text):
    out, name, lines = {}, None, []
    for line in text.replace('\r', '').split('\n'):
        done = re.fullmatch(r'@@rc (\S+) (\d+)', line)
        if done and done[1] == name:
            section = Section('\n'.join(lines).strip())
            section.rc = int(done[2])
            out[name], name = section, None
        elif line.startswith('@@') and not done:
            name, lines = line[2:], []
        elif name:
            lines.append(line)
    return out    # a section without its status was cut off: it is not evidence


# ---------------------------------------------------------------------------------------------------------- how it gets there
class SshPad:
    def __init__(self, pad, pssh, secret):
        self.pad, self.pssh, self.secret = pad, pssh, secret
        self.clips = CONTRACT['CLIPS'] + '-' + secrets.token_hex(8)
        self.children, self.guard, self.closed = set(), threading.Lock(), False

    def _run(self, command, data, timeout):
        options = ['-o', 'ConnectTimeout=8', '-o', 'ServerAliveInterval=4', '-o', 'ServerAliveCountMax=3']
        with self.guard:
            if self.closed:
                return None, ''
            child = subprocess.Popen([self.pssh, self.pad, *options, command], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, start_new_session=True)
            self.children.add(child)
        try:
            out, _ = child.communicate(data, timeout=timeout)
            return child.returncode, out.decode('utf-8', 'replace')
        except subprocess.TimeoutExpired:
            self._kill(child)
            out, _ = child.communicate()
            return None, out.decode('utf-8', 'replace')
        except BaseException:
            # On Ctrl-C during a snapshot, close() would otherwise miss this child.
            self._kill(child)
            child.wait()
            raise
        finally:
            with self.guard:
                self.children.discard(child)

    @staticmethod
    def _kill(child):
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    def close(self):
        with self.guard:
            self.closed = True
            for child in self.children:
                self._kill(child)

    def step(self, name, timeout):
        # The tablet's own limit ends first, so its restore has run when ssh is given up.
        packed = base64.b64encode(script_for(name, max(3, int(timeout) - 4), extra={'CLIPS': self.clips}).encode()).decode()
        command = f'sudo -S -p "" /bin/bash -c "$(echo {packed} | /usr/bin/base64 --decode)"'
        return self._run(command, Path(self.secret).read_bytes(), timeout)

    def put_clips(self, timeout):
        return self._run(f'mkdir {self.clips} && /usr/bin/tar -xf - -C {self.clips}', clips_tar(), timeout)[0] == 0


LOCK_ROOT = Path('/tmp')


class LockError(Exception):
    pass


@contextmanager
def defer_interrupt():
    # Deliver a pending Ctrl-C only once the lock can be released, or has been released.
    previous = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT})
    try:
        yield
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, previous)


@contextmanager
def pad_lock(lock, assume_locked=False, owner_text=None):
    owner = lock / 'owner'
    if assume_locked or owner_text is not None:
        if not lock.is_dir():
            raise LockError(f'{lock} is not held by the caller')
        if owner_text is not None:
            try:
                matches = owner_text.strip() and owner.read_text().strip() == owner_text.strip()
            except (OSError, UnicodeError):
                matches = False
            if not matches:
                raise LockError(f'{lock} owner does not match --lock-owner')
        yield
        return

    identity = None
    marker = f'W-403 PID {os.getpid()}\n'
    written = False
    try:
        with defer_interrupt():
            try:
                lock.mkdir()
            except FileExistsError:
                raise LockError(f'{lock} already held (use --assume-locked only if you hold it)') from None
            identity = lock.lstat()
            owner.write_text(marker)
            written = True
        yield
    finally:
        if identity is not None:
            with defer_interrupt():
                try:
                    if os.path.samestat(identity, lock.lstat()) and (not written or owner.read_text() == marker):
                        owner.unlink(missing_ok=True)
                        lock.rmdir()
                except FileNotFoundError:
                    pass  # The lock or its owner has already been removed.


# ------------------------------------------------------------------------------------------------------------------ the rows
class Missing(Exception):
    pass


class Steps(dict):
    """step -> sections; a section that was not captured raises Missing, which makes its row VOID."""
    def get_section(self, step, name):
        try:
            return self[step][name]
        except KeyError:
            raise Missing(f'{step}/{name} was not captured') from None


# Reports contain only runner-authored text, known states and numeric measurements.
# Never interpolate arbitrary sections (including filenames and stderr) into a row.
class Row:
    def __init__(self, key, title):
        self.key, self.title, self.failed, self.void, self.facts = key, title, [], [], []

    def need(self, ok, wrong):
        if not ok:
            self.failed.append(wrong)
        return bool(ok)

    def unmeasured(self, why):
        self.void.append(why)

    def fact(self, text):
        self.facts.append(text)

    @property
    def status(self):
        return 'FAIL' if self.failed else 'VOID' if self.void else 'PASS'

    @property
    def detail(self):
        return '; '.join(self.failed + self.void or self.facts)

    def report(self):
        return {'row': self.key, 'title': self.title, 'status': self.status, 'detail': self.detail}


def pairs(text):
    """Named settings with either separator and optional whitespace."""
    return dict(re.findall(r'([\w.-]+)[ \t]*[:=][ \t]*([^\s,;]+)', text))


def counters(text):
    """Named numeric fields, independent of order, extra fields and sysctl prefixes."""
    fields = re.findall(r'(?<![\w.-])([a-zA-Z][\w.-]*)(?:[ \t]*[:=][ \t]*|[ \t]+)(-?\d+(?:\.\d+)?)(?=[\s,;]|$)', text)
    return {key.lower().replace('_', '-'): float(value) if '.' in value else int(value) for key, value in fields}


def new_reports(d):
    names = [{line[7:] for line in d.get_section(step, 'reports').splitlines() if line.startswith('report ')} for step in ('base', 'end')]
    return sorted(names[1] - names[0])


def crashes_of(d, *processes):
    return [n for n in new_reports(d) if n.startswith(tuple(p + '-' for p in processes) + tuple(p + '_' for p in processes))]


def running(job):
    return re.search(r'^\s*state\s*[:=]\s*running\b', job, re.M | re.I)


def row_p1(d, r):
    s = lambda name: d.get_section('P1', name)
    r.need(s('pid').rc == 0, 'piano-sleepd is not running')
    r.need(running(s('job')), 'its LaunchDaemon is not running')
    if s('binary').rc or s('check').rc in (126, 127) or s('held').rc in (126, 127):
        r.unmeasured('piano-sleepd check binary unavailable')
    elif s('check').rc or s('held').rc:
        r.need(False, f'--check exits {s("check").rc}/{s("held").rc}')
    else:
        before, held = (pairs(s(n).lower()) for n in ('check', 'held'))
        switch = before.get('autodeepsleepondisplayoff')
        if switch not in ('on', 'off'):
            r.unmeasured('--check does not give the switch')
        r.need(before.get('display_power', '') == 'on', 'the lit display is read as off: it would sleep in use')
        r.need(held.get('blocking_activity', 'none') != 'none', 'a held caffeinate assertion does not block sleep')
        if switch in ('on', 'off'):
            r.fact(f'auto deep sleep {switch}, blocked by an assertion')
    live = s('rate').number()
    preset = s('preset').number() if s('preset').rc == 0 else None
    if live is None:
        r.unmeasured('the refresh rate was not read')
    elif preset is not None:
        r.need(abs(live - preset) <= 1, f'refresh preset {preset:g} Hz, the panel runs {live:g} Hz')
    if live is not None:
        r.fact(f'{live:g} Hz, preset {"not chosen" if preset is None else format(preset, "g")}')


def row_p2(d, r):
    s = lambda name: d.get_section('P2', name)
    if s('link').lower() != 'active':
        r.unmeasured('Wi-Fi has no link: turn it on and join before the run')
        return
    one, two = (counters(s(n)) for n in ('stats0', 'stats1'))
    names = {'en0-full', 'en0-down', 'queue-depth', 'submitted', 'completed', 'invalid'}
    grown = {k: two[k] - one[k] for k in names & one.keys() & two.keys()}
    if names - grown.keys():
        r.unmeasured('incomplete Wi-Fi TX counters')
    ping = re.fullmatch(r'sent (\d+) answered (\d+)', s('ping'))
    if ping:
        sent, answered = int(ping[1]), int(ping[2])
        r.need(answered >= sent * .95, f'the gateway answered {answered} of {sent}')
        if 'submitted' in grown:
            r.need(grown['submitted'] >= sent, f'only {grown["submitted"]} frames reached the TX ring for {sent} pings')
        r.fact(f'{answered}/{sent} pings')
    else:
        r.unmeasured('no ping result (no default gateway on Wi-Fi?)')
    if 'queue-depth' in two:
        r.need(two['queue-depth'] == 0, f'{two["queue-depth"]} frames still queued a second after the traffic')
    if {'submitted', 'completed'} <= grown.keys():
        open_before, open_after = one['submitted'] - one['completed'], two['submitted'] - two['completed']
        r.need(open_after <= max(open_before, 0) + 2, f'TX completions stall: {open_after} frames open, {open_before} before')
        r.fact(f'{grown["submitted"]} submitted, {grown["completed"]} completed')
    for key in ('en0-full', 'invalid', 'en0-down'):
        if key in grown:
            r.need(grown[key] == 0, f'{key} grew by {grown[key]}')
    r.need(s('restarts0') == s('restarts1'), 'the firmware restarted during the traffic')


def row_p4(d, r):
    before = counters(d.get_section('P4', 'state_start'))
    first = before
    for name in CLIPS:
        text = d.get_section('P4', f'clip_{name}')
        after = counters(d.get_section('P4', f'state_{name}'))
        v = counters(text)
        if text.rc in (126, 127):
            r.unmeasured('vdec-probe unavailable')
            return
        if text.rc or 'VDEC FAIL' in text:
            r.need(False, f'{name}: no decode (exit {text.rc})')
        if 'hw' in v:
            r.need(v['hw'] == 1, f'{name}: not hardware')
        if not {'hw', 'submitted', 'frames', 'errors', 'dropped', 'submit-errors', 'wall', 'first-frame'} <= v.keys():
            r.unmeasured(f'{name}: incomplete decode measurements')
        sent, frames = v.get('submitted'), v.get('frames')
        errors = v.get('errors', 0) + v.get('submit-errors', 0)
        if errors or v.get('dropped') or (sent is not None and frames is not None and frames != sent):
            r.need(False, f'{name}: {frames} of {sent} frames, {errors} errors, {v.get("dropped", 0)} dropped')
        if {'frames', 'wall', 'first-frame'} <= v.keys():
            steady = v['wall'] - v['first-frame'] / 1000
            fps = (frames - 1) / steady if frames > 1 and steady > 0 else 0
            r.need(fps >= MIN_FPS, f'{name}: {fps:.0f} fps, under {MIN_FPS}')
            r.fact(f'{name} {fps:.0f} fps')
        if not {'copied', 'direct'} <= before.keys() & after.keys():
            r.unmeasured(f'{name}: incomplete direct picture counters')
        if 'copied' in before and 'copied' in after:
            copied = after['copied'] - before['copied']
            r.need(copied == 0, f'{name}: {copied} pictures copied')
        if 'direct' in before and 'direct' in after and frames is not None:
            direct = after['direct'] - before['direct']
            r.need(direct >= frames, f'{name}: {direct} of {frames} direct')
        before = after
    for key in ('tlb-failures', 'leaked', 'refused-memory'):
        if key in first and key in before:
            delta = before[key] - first[key]
            r.need(delta == 0, f'{key} grew by {delta}')
        elif key != 'refused-memory' or key in first or key in before:
            r.unmeasured(f'{key} counter unavailable')
    if 'installs' in before and 'installs' in first:
        r.fact(f'mapping: {before["installs"] - first["installs"]} installs')
    if {'sync-us', 'direct'} <= first.keys() & before.keys():
        pictures = max(before['direct'] - first['direct'], 1)
        r.fact(f'{(before["sync-us"] - first["sync-us"]) / pictures:.0f} us sync a picture')
    if 'install-max-us' in before:
        r.fact(f'longest install {before["install-max-us"]} us')


def row_p5(d, r):
    s = lambda name: d.get_section('P5', name)
    cores = s('cores').number()
    r.need(cores is not None and cores > 0, 'AGXAccelerator has no gpu-core-count above 0')
    for key, process in APPS.items():
        r.need(s(f'open_{key}').rc == 0, f'{process} does not open')
        r.need(s(f'alive_{key}') == 'same', f'{process} did not stay up')
    crashed = crashes_of(d, *APPS.values())
    r.need(not crashed, f'{len(crashed)} new crash reports')
    r.fact(f'gpu-core-count {cores or 0:g}, {len(APPS)} apps up, {len(crashed)} reports')


def row_u1(d, r):
    s = lambda name: d.get_section('U1', name)
    if r.need(s('bundle').rc == 0, 'PianoUnlock.bundle is not installed'):
        r.need(s('signed').rc == 0, 'PianoUnlock.bundle is not validly signed')
    r.need(s('pid').rc == 0 and running(s('job')), 'piano-unlockd is not running')
    if r.need(s('check_there').rc == 0, 'restore_authdb.sh is not installed: no way back to the stock login'):
        if r.need(s('check_known').rc == 0, 'the installed restore_authdb.sh has no --check: not run, it would restore'):
            r.need(s('check').rc == 0, f'restore_authdb.sh --check exits {s("check").rc}')
    if s('rights0').rc or s('rights1').rc:
        r.unmeasured('the login rights were not read')
    else:
        r.need(s('rights0') == s('rights1'), '--check CHANGED the login rights')
        r.fact('bundle, daemon and way back in place; login rights unchanged by --check')


def row_u2(d, r):
    s = lambda name: d.get_section('U2', name)
    if not r.need(s('pid0').rc == 0, 'PianoTouchKeyboard is not running'):
        return
    r.need(s('signed').rc == 0, 'PianoTouchKeyboard is not validly signed')
    for mode in OSK_MODES:
        got = s(f'mode_{mode}')
        r.need(s(f'ask_{mode}').rc == 0 and got == mode, f'asked for {mode}, mode readback differs')
        r.need(s(f'pid_{mode}') == s('pid0'), f'the keyboard restarted at {mode}')
    crashed = crashes_of(d, CONTRACT['OSK_PROCESS'], 'piano-osk')
    r.need(not crashed, f'{len(crashed)} new crash reports')
    r.fact('docked, split and floating read back in one process')


def row_u3(d, r):
    s = lambda name: d.get_section('U3', name)
    r.need(s('pid').rc == 0, 'PianoTouchKeyboard, which carries the helpers, is not running')
    if s('helpers').rc == 2:
        r.unmeasured('keyboard executable unreadable')
    else:
        r.need('HandleCapture' in s('helpers'), 'the installed keyboard has no text selection helper')
        r.need('PullPillStatus' in s('helpers'), 'the installed keyboard has no three-finger fullscreen helper')
    if s('trusted').rc:
        r.unmeasured('its Accessibility grant was not read')
    else:
        r.need(s('trusted').number(), 'the keyboard has no Accessibility grant: both helpers do nothing')
    native = counters(s('native'))
    if 'published' not in native or 'errors' not in native:
        r.unmeasured('incomplete native touch counters')
    if 'published' in native:
        r.need(native['published'] == 1, 'the touch screen is not published')
    if 'errors' in native:
        r.need(native['errors'] == 0, 'nonzero touch report errors')
    r.fact('both helpers in the running keyboard and trusted, touch screen published; the gestures themselves need fingers')


def row_u4(d, r):
    s = lambda name: d.get_section('U4', name)
    if not r.need(s('was').number() is not None, f'{CONTRACT["TOUCH_MODE"]} is not there'):
        return
    for n, want in enumerate((0, 1, 0), 1):
        r.need(s(f'set{n}').rc == 0 and s(f'get{n}').number() == want, f'step {n}: asked for {want}, touch mode readback differs')
        pads = s(f'trackpads{n}').number()
        if want:
            r.need(pads, 'no virtual trackpad in the IORegistry in trackpad mode')
        else:
            published = counters(s(f'native{n}')).get('published')
            if published is None:
                r.unmeasured(f'step {n}: no native touch status')
            else:
                r.need(published == 1, f'step {n}: the touch screen is not published in direct touch')
    r.fact('0 -> 1 -> 0 read back, trackpad there in mode 1, touch screen back')


def row_u5(d, r):
    s = lambda name: d.get_section('U5', name)
    if not r.need(s('was').number() is not None, f'{CONTRACT["INPUT_ROTATION"]} is not there'):
        return
    for angle in (0, 90, 180, 270):
        text = s(f'get{angle}')
        r.need(s(f'set{angle}').rc == 0 and text.number() == angle, f'asked for {angle}, rotation readback differs')
    r.need(s('after_bad').number() == 270, '45 degrees was taken')
    log = re.findall(r'rotation\s+-?\d+(?:\s*degrees)?\s*->\s*(\d+)\b.*?volume\s+keys\s*[:=]?\s*(swapped|native)\b', s('log').lower())
    if s('log') == s('log_was') or [angle for angle, _ in log] != ['0', '90', '180', '270']:
        r.unmeasured('the driver did not log what each angle does to the keys')
        return
    swapped = ' '.join(angle for angle, state in log if state == 'swapped')
    r.need(swapped == CONTRACT['KEYS_SWAPPED_AT'],
           f'the keys are swapped at {swapped or "no angle"}, not at {CONTRACT["KEYS_SWAPPED_AT"]}')
    r.fact(f'keys swapped at {swapped}')


def row_u6(d, r):
    s = lambda name: d.get_section('U6', name)
    console = d.get_section('base', 'console')
    owners = s('owners').split()
    r.need(console in owners, 'PianoMonitor is not running for the console user')
    r.need(all(o == console for o in owners), 'a PianoMonitor runs outside the desktop session (login window)')
    r.need(not s('login_agents'), 'a login window job starts the monitor')
    r.need(s('signed').rc == 0, 'PianoMonitor.app is not validly signed')
    if s('parts').rc == 2:
        r.unmeasured('monitor executable unreadable')
    else:
        r.need(re.search(r'(LiquidGlass|Piano)ControlCent(er|re)', s('parts')), 'the installed PianoMonitor has no control centre')
        r.need('onboarding' in s('parts').lower(), 'the installed PianoMonitor has no onboarding')
        r.need('unknown' not in s('sockets'), 'the control centre uses an unknown unlock socket')
    if s('controls').rc in (126, 127):
        r.unmeasured('power settings check unavailable')
    else:
        r.need(s('controls').rc == 0 and pairs(s('controls').lower()).get('consistent') == 'yes',
               'the service behind the controls is not consistent')
    popups = [step for step in ('base', 'U6', 'end') if d.get_section(step, 'popups').rc == 0]
    r.need(not popups, f'UserNotificationCenter shows a dialog ({", ".join(popups)})')
    r.fact('monitor in the desktop session only, its power service answers, 0 dialogs; how it looks needs a picture')


def regression_system(d, r):
    b, e = (lambda name: d.get_section('base', name)), (lambda name: d.get_section('end', name))
    cpus = re.sub(r'hw\.(?:activecpu|ncpu)\s*[:=]\s*', '', e('cpus')).split()
    if len(cpus) >= 2 and all(v.isdecimal() for v in cpus[:2]):
        r.need(cpus[:2] == ['8', '8'], f'CPUs {cpus[0]} of {cpus[1]}')
    else:
        r.unmeasured('CPU counts were not read')
    r.need(b('session') and b('session') == e('session'), 'the tablet restarted during the run')
    r.need(e('windowserver').rc == 0 and b('windowserver') == e('windowserver'), 'WindowServer restarted')
    r.need(e('finder').rc == 0 and (e('console').number() or 0) >= 501, 'there is no desktop')
    r.fact('8 of 8 CPUs, one boot, one WindowServer, desktop up')


def regression_crashes(d, r):
    end = d.get_section('end', 'reports')
    if end.rc or d.get_section('base', 'reports').rc or 'folder' not in end.split('\n'):
        r.unmeasured('the report folder was not read')
        return
    fresh = new_reports(d)
    r.need(not fresh, f'{len(fresh)} new crash reports')
    panics = [line for line in end.splitlines() if 'panic' in line.lower()]
    r.need(not panics, f'{len(panics)} panic reports since the boot')
    r.fact('0 new crash reports, 0 panics since the boot')


def regression_gpu(d, r):
    recoveries = counters(d.get_section('end', 'recovery')).get('recoveries')
    if recoveries is None:
        r.unmeasured('GPU recovery counter unavailable')
    else:
        r.need(recoveries == 0, f'{recoveries} GPU recoveries this boot')
    text = d.get_section('end', 'gpu_log')
    log = counters(text)
    if text.rc or not log.get('lines') or not {'refused', 'faults'} <= log.keys():
        r.unmeasured('incomplete PianoA830 log counters')
    if log.get('refused') or log.get('faults'):
        r.need(False, f'{log.get("refused", "?")} refused opens, {log.get("faults", "?")} SMMU faults')
    r.fact('0 recoveries, refusals and SMMU faults')


def regression_restored(d, r):
    for name in ('touch_mode', 'rotation', 'osk_mode'):
        one, two = d.get_section('base', name), d.get_section('end', name)
        if name != 'osk_mode' and not (one.rc or two.rc):
            one, two = one.number(), two.number()
            if one is None or two is None:
                r.unmeasured(f'{name} could not be compared')
                continue
        r.need(one == two, f'{name} was not restored')
    r.fact('touch mode, key rotation and keyboard mode as before the run')


ROWS = (
    ('P1', 'auto deep sleep and refresh preset', ('P1',), row_p1),
    ('P2', 'Wi-Fi data path', ('P2',), row_p2),
    ('P4', 'hardware video decode', ('P4',), row_p4),
    ('P5', 'GPU core count, Preview, Photos, QuickTime', ('P5',), row_p5),
    ('U1', 'PIN and pattern unlock', ('U1',), row_u1),
    ('U2', 'on-screen keyboard modes', ('U2',), row_u2),
    ('U3', 'touch selection and three-finger fullscreen', ('U3',), row_u3),
    ('U4', 'direct touch and virtual trackpad', ('U4',), row_u4),
    ('U5', 'volume keys follow the rotation', ('U5',), row_u5),
    ('U6', 'PianoMonitor control centre', ('U6',), row_u6),
    ('R1', 'regression: system', (), regression_system),
    ('R2', 'regression: crashes and panics', (), regression_crashes),
    ('R3', 'regression: GPU', (), regression_gpu),
    ('R4', 'regression: modes put back', (), regression_restored),
)


def grade(steps, notes=None):
    steps, notes, out = Steps(steps), notes or {}, []
    for key, title, needs, grader in ROWS:
        row = Row(key, title)
        try:
            grader(steps, row)
        except Missing as missing:
            row.unmeasured(str(missing) + ''.join(f' ({notes[n]})' for n in needs if n in notes))
        out.append(row.report())
    return out


def collect(pad, budget=BUDGET_S, clock=time.monotonic):
    """Run every step on PAD. (step -> sections, step -> why it is incomplete, step -> seconds)"""
    start, steps, notes, seconds = clock(), {}, {}, {}

    def run(name, until):
        left = until - clock()
        if left < 5:
            notes[name] = 'no time left'
            return
        began = clock()
        try:
            code, text = pad.step(name, min(LIMITS[name], left))
        except OSError:
            notes[name] = 'could not run the transport helper'
            return
        steps[name], seconds[name] = parse_sections(text), round(clock() - began, 1)
        if code != 0:
            notes[name] = 'cut off by its time limit' if code in (None, 124) else f'the tablet answered {code}'

    def lane(names):
        for name in names:
            if name == 'P4':
                try:
                    uploaded = pad.put_clips(min(20, max(1, last - clock())))
                except OSError:
                    uploaded = False
                if not uploaded:
                    notes[name] = 'the clips did not reach the tablet'
                    continue
            run(name, last)

    last = start + budget - END_RESERVE_S
    run('base', last)
    if not steps.get('base'):      # nothing answers: no row can be measured, and a dead link needs no ten timeouts
        return steps, notes, seconds
    threads = [threading.Thread(target=lane, args=(names,), daemon=True) for names in LANES]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    run('end', start + budget)
    return steps, notes, seconds


def main(argv=None):
    p = argparse.ArgumentParser(description='W-403: ten feature rows and the regression rows, once')
    where = p.add_mutually_exclusive_group(required=True)
    where.add_argument('--mock', action='store_true', help='a simulated tablet on this machine')
    where.add_argument('--pad', choices=('pad1', 'pad2'), help='the installed system of this tablet')
    p.add_argument('--fault', action='append', default=[], help='with --mock: a fault of w403_mock_pad.FAULTS')
    p.add_argument('--assume-locked', action='store_true', help='reuse the caller-held lock without releasing it')
    p.add_argument('--lock-owner', help='reuse the caller-held lock after checking its owner text')
    p.add_argument('--out', type=Path, help='save result.json and result.md (summary and timings) in this new folder')
    a = p.parse_args(argv)
    if a.mock:
        from w403_mock_pad import FAULTS, MockPad
        unknown = set(a.fault) - set(FAULTS)
        if unknown:
            p.error(f'unknown fault {", ".join(sorted(unknown))}; known: {", ".join(sorted(FAULTS))}')
    else:
        if a.fault:
            p.error('--fault needs --mock')
        if os.environ.get('PIANO_TEST_NO_REAL_DEVICE') == '1':
            p.error('host-only mode is active (PIANO_TEST_NO_REAL_DEVICE)')
        secret = os.environ.get('PIPE_SECRET')
        if not secret or not Path(secret).is_file():
            p.error('PIPE_SECRET must name the file with the sudo password')
    with ExitStack() as stack:
        if a.mock:
            pad = MockPad(a.fault)
        else:
            try:
                stack.enter_context(pad_lock(LOCK_ROOT / f'{a.pad}.lock', a.assume_locked, a.lock_owner))
            except (LockError, OSError) as error:
                p.error(str(error))
            pad = SshPad(a.pad, os.environ.get('PIPE_PSSH', '/tmp/pssh.sh'), secret)
        stack.callback(pad.close)
        if a.out:
            a.out.mkdir(parents=True)
        began = time.monotonic()
        steps, notes, seconds = collect(pad)
    took = time.monotonic() - began
    rows = grade(steps, notes)
    for row in rows:
        print(f'ROW {row["status"]} {row["row"]} {row["title"]}: {row["detail"]}')
    for step, why in notes.items():
        print(f'NOTE step {step}: {why}')
    count = {s: sum(row['status'] == s for row in rows) for s in ('PASS', 'FAIL', 'VOID')}
    verdict = 'FAIL' if count['FAIL'] else 'VOID' if count['VOID'] else 'PASS'
    print(f'W403 {verdict} on {"the simulated tablet" if a.mock else a.pad}: ' + ', '.join(f'{n} {s}' for s, n in count.items())
          + f' in {took:.0f} s')
    if a.out:
        report = {'verdict': verdict, 'mock': a.mock, 'seconds': round(took, 1), 'rows': rows,
                  'step_seconds': seconds, 'incomplete': notes}
        (a.out / 'result.json').write_text(json.dumps(report, indent=1) + '\n')
        lines = [f'# W-403 {verdict} ({"mock" if a.mock else a.pad}, {took:.1f} s)', '']
        lines.extend(f'- **{r["row"]} {r["status"]}** {r["title"]} — {r["detail"]}' for r in rows)
        lines.extend(f'- {step} — {why}' for step, why in notes.items())
        (a.out / 'result.md').write_text('\n'.join(lines) + '\n')
    return {'PASS': 0, 'FAIL': 1, 'VOID': 3}[verdict]


if __name__ == '__main__':
    sys.exit(main())
