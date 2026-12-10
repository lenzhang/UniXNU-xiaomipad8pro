#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Run the real piano-login-front script against stand-ins for the commands it uses (nothing of the host is activated).

    python3 tooling/userland/piano-login-front/test-login-front.py [the script to test; default: the one beside this file]

The script's absolute tool paths are rewritten to the stand-ins (the control flow is the shipped one) and it runs with a
PATH that holds the stand-ins only: any other command fails into stderr and fails the test. sleep moves a clock file
instead of waiting and every call is recorded in order, so a command's time is the clock at its call. The stand-in pgrep
answers -x NAME against the process names and -f REGEX against the command lines of a process table laid out as on the
system volume: the boot progress UI is the process "Installer Progress" (a space; the launchd job com.apple.InstallerProgress,
/System/Library/CoreServices/Installer Progress.app/Contents/MacOS/Installer Progress), which neither
pgrep -x InstallerProgress nor pgrep -f InstallerProgress.app matches.

  a  the progress UI present for 20 s: no activation before it exits, one after, the log lines
  b  absent: the activation at the earliest allowed time (the Finder wait, then 6 s), as before this change
  c  still present at the limit: the activation anyway, and a log line that says the wait timed out
  d  the front application is not the Finder: the retries, the result of each attempt in the log
  e  nothing written but its own log: the command vocabulary, the calls made, the scratch directory unchanged
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
SOURCE = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else HERE / 'piano-login-front.sh'
PROGRESS = ('Installer Progress\t{a}\t{b}\t/System/Library/CoreServices/Installer Progress.app/Contents/MacOS/'
            'Installer Progress --showProgress')
FINDER = 'Finder\t{a}\t999999\t/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder'
# The script's absolute tool paths become the stand-ins' names; grep is a text filter and stays the host's.
TOOLS = {'/usr/bin/pgrep': 'pgrep', '/usr/bin/open': 'open', '/usr/bin/logger': 'logger', '/usr/bin/lsappinfo': 'lsappinfo',
         '/bin/date': 'date'}
ALLOWED_PATHS = set(TOOLS) | {'/usr/bin/grep'}
# What may stand outside quotes in the script: shell keywords, the command words, and these operands of them.
KEYWORDS = {'if', 'then', 'else', 'elif', 'fi', 'while', 'do', 'done', 'case', 'esac', 'in', 'exit', 'sleep'}
OPERANDS = {'Finder', 'InstallerProgress', 'piano-login-front', 'front'}
STATE = ('clock', 'calls', 'bad', 'log', 'live', 'front')   # the stand-ins' own files; nothing else may change
HEADER = '#!/bin/sh\n# A stand-in: it uses the host tools it reads with, never the command it stands for.\nPATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH\n'
STUBS = {
    'pgrep': r"""echo "pgrep $*" >> "$LF_CALLS"
[ "$1" = -xq ] || [ "$1" = -fq ] || { echo "pgrep $*" >> "$LF_BAD"; exit 64; }
now=$(/bin/cat "$LF_CLOCK")
/usr/bin/awk -F '\t' -v now="$now" '$2 <= now && now < $3' "$LF_TABLE" > "$LF_LIVE"
if [ "$1" = -xq ]; then /usr/bin/cut -f1 "$LF_LIVE" | /usr/bin/grep -qxF -- "$2"
else /usr/bin/cut -f4 "$LF_LIVE" | /usr/bin/grep -Eq -- "$2"; fi
""",
    'sleep': r"""echo "sleep $*" >> "$LF_CALLS"
case "$1" in ''|*[!0-9]*) echo "sleep $*" >> "$LF_BAD"; exit 64 ;; esac
echo $(( $(/bin/cat "$LF_CLOCK") + $1 )) > "$LF_CLOCK"
""",
    'open': r"""echo "open $*" >> "$LF_CALLS"
[ "$*" = '-a Finder' ] || { echo "open $*" >> "$LF_BAD"; exit 64; }
[ ! -f "$LF_OPEN_FAIL" ] || exit 1
""",
    'lsappinfo': r"""echo "lsappinfo $*" >> "$LF_CALLS"
[ "$*" = front ] || { echo "lsappinfo $*" >> "$LF_BAD"; exit 64; }
[ -s "$LF_FRONT" ] || exit 1
front=$(/usr/bin/head -n 1 "$LF_FRONT")
if [ -n "$(/usr/bin/sed -n '2p' "$LF_FRONT")" ]; then
  /usr/bin/sed '1d' "$LF_FRONT" > "$LF_FRONT.new" && /bin/mv "$LF_FRONT.new" "$LF_FRONT"
fi
if [ "$front" = com.apple.finder ]; then echo '"访达" ASN:0x0-0x1b01b: (in front) '
else echo '"Other" ASN:0x0-0x2002: (in front) '; fi
echo "    bundleID=\"$front\""
echo '    bundle path=[ NULL ] '
""",
    'date': r"""echo "date $*" >> "$LF_CALLS"
[ "$*" = '+%H:%M:%S' ] || { echo "date $*" >> "$LF_BAD"; exit 64; }
s=$(/bin/cat "$LF_CLOCK")
/usr/bin/printf '%02d:%02d:%02d\n' $((s / 3600)) $((s % 3600 / 60)) $((s % 60))
""",
    'logger': r"""echo "logger $*" >> "$LF_CALLS"
[ "$1 $2" = '-t piano-login-front' ] || { echo "logger $*" >> "$LF_BAD"; exit 64; }
shift 2
echo "$*" >> "$LF_LOG"
""",
}

failures = []


def hms(seconds):
    return f'{seconds // 3600:02d}:{seconds % 3600 // 60:02d}:{seconds % 60:02d}'


def report(ok, what, seen=''):
    print(('  ok    ' if ok else '  FAIL  ') + what + ('' if ok else f': got {seen}'), flush=True)
    if not ok:
        failures.append(what)


def setup(tmp, *, finder_at=0, progress=None, front=('com.apple.finder',), open_fail=False):
    """A directory with the stand-ins and the scenario; progress is (from, until) of the boot progress UI. Returns the environment."""
    for name, text in STUBS.items():
        (tmp / name).write_text(HEADER + text)
        (tmp / name).chmod(0o755)
    table = [FINDER.format(a=finder_at)]
    if progress:
        table.append(PROGRESS.format(a=progress[0], b=progress[1]))
    (tmp / 'table').write_text('\n'.join(table) + '\n')
    (tmp / 'front').write_text(''.join(line + '\n' for line in front))
    for name in STATE:
        (tmp / name).touch()
    (tmp / 'clock').write_text('0\n')   # the Finder is up at 0 s unless the scenario says otherwise
    if open_fail:
        (tmp / 'open-failed').touch()
    return {'PATH': str(tmp), **{'LF_' + key.upper(): str(tmp / name) for key, name in
                                (('clock', 'clock'), ('calls', 'calls'), ('bad', 'bad'), ('log', 'log'), ('live', 'live'),
                                 ('front', 'front'), ('table', 'table'), ('open_fail', 'open-failed'))}}


def run(shell, **scenario):
    """The script, run once in a fresh directory: what it did, with the clock (seconds since the Finder was up) at each call."""
    with tempfile.TemporaryDirectory(prefix='login-front-') as tmp:
        tmp = Path(tmp)
        env = setup(tmp, **scenario)
        script = SOURCE.read_text()
        for tool, stand_in in TOOLS.items():
            script = script.replace(tool, stand_in)
        (tmp / 'runner').write_text(script)
        before = {p.name: p.read_bytes() for p in tmp.iterdir()}
        try:
            result = subprocess.run([shell, str(tmp / 'runner')], env=env, text=True, capture_output=True, timeout=120)
        except subprocess.TimeoutExpired:
            return {'code': 'no exit within 120 s', 'stdout': '', 'stderr': '', 'opens': [], 'log': [], 'bad': '',
                    'calls': [], 'new': [], 'changed': []}
        after = {p.name: p.read_bytes() for p in tmp.iterdir()}
        calls, now = [], 0
        for call in (tmp / 'calls').read_text().splitlines():
            name, _, argument = call.partition(' ')
            if name == 'sleep':
                now += int(argument)
            calls.append((now, name, argument))
        return {'code': result.returncode, 'stdout': result.stdout, 'stderr': result.stderr,
                'opens': [t for t, name, _ in calls if name == 'open'],
                'log': [(t, argument.removeprefix('-t piano-login-front ')) for t, name, argument in calls if name == 'logger'],
                'bad': (tmp / 'bad').read_text(), 'calls': calls,
                'new': sorted(set(after) - set(before)), 'changed': sorted(n for n in before if before[n] != after.get(n))}


def summary(seen):
    log = [(hms(t), re.sub(r'^\d\d:\d\d:\d\d ', '', message)) for t, message in seen['log']]
    return (f'exit {seen["code"]}, the Finder activated at {seen["opens"]} s, the log {log}, stderr {seen["stderr"][:200]!r}, '
            f'stdout {seen["stdout"][:80]!r}, refused stand-in calls {seen["bad"][:120]!r}, new files {seen["new"]}, '
            f'changed {seen["changed"]}')


def common(label, seen, opens):
    """What holds in every scenario: when the activation comes, the log lines, and (e) at run time."""
    report(seen['code'] == 0 and not seen['stderr'] and not seen['stdout'] and not seen['bad'],
           f'{label}: exit 0, nothing on stdout or stderr, no stand-in refused its arguments', summary(seen))
    report(seen['opens'] == opens, f'{label}: the Finder is activated at {opens} s and at no other time', summary(seen))
    stamps = [re.fullmatch(r'piano-login-front: (\d\d:\d\d:\d\d) (.+)', message) for _, message in seen['log']]
    report(bool(stamps) and all(stamp and stamp[1] == hms(t) for stamp, (t, _) in zip(stamps, seen['log'])),
           f'{label}: every log line is tagged piano-login-front and carries its time', summary(seen))
    report({name for _, name, _ in seen['calls']} <= set(STUBS) and not seen['new'] and set(seen['changed']) <= set(STATE),
           f'{label}: (e) only the stand-ins ran, and only their own files changed', summary(seen))


def static(text):
    """(e) what the script can run at all: its tool paths and the bare words outside quotes are a closed set, no redirect."""
    functions = set(re.findall(r'(?m)^\s*([A-Za-z_]\w*)\(\)', text))
    code = '\n'.join(line for line in text.splitlines() if not line.lstrip().startswith('#'))
    quoted = re.findall(r'"[^"]*"|\'[^\']*\'', code)
    bare = re.sub(r'"[^"]*"|\'[^\']*\'', ' ', code)
    bare = re.sub(r'\$\(\(.*?\)\)|\$\{[^}]*\}|\$[\w*@#?]', ' ', bare)
    bare = re.sub(r'(?<![\w.$-])[A-Za-z_]\w*(?==)', ' ', bare)   # an assignment's target
    paths = set(re.findall(r'(?<![\w.$-])/(?:[\w.+-]+/)*[\w.+-]+', bare))
    words = set(re.findall(r'(?<![\w.$-])[A-Za-z_][\w-]*', re.sub(r'(?<![\w.$-])/(?:[\w.+-]+/)*[\w.+-]+', ' ', bare)))
    report(not paths - ALLOWED_PATHS, f'(e) the tools are {sorted(TOOLS)} and grep: no other path',
           sorted(paths - ALLOWED_PATHS))
    report(not words - KEYWORDS - OPERANDS - functions, '(e) the words outside quotes are shell keywords, four operands and the functions',
           sorted(words - KEYWORDS - OPERANDS - functions))
    report('>' not in code, '(e) no redirect: the shell itself writes no file')
    report(not any('$(' in part or '`' in part for part in quoted), '(e) no command substitution inside quotes: every command is scanned')


def stand_in_like_pgrep():
    """The stand-in answers as the host's pgrep does for a process named "Installer Progress" (seen 2026-12-10 on macOS 27.2.1)."""
    with tempfile.TemporaryDirectory(prefix='login-front-pgrep-') as tmp:
        tmp = Path(tmp)
        env = setup(tmp, progress=(0, 999999))
        for form, expected in (('-xq InstallerProgress', 1), ('-xq Installer Progress', 0), ('-xq com.apple.InstallerProgress', 1),
                               ('-fq InstallerProgress.app', 1), (r'-fq Installer Progress\.app/', 0), ('-xq Finder', 0)):
            code = subprocess.run([str(tmp / 'pgrep'), *form.split(' ', 1)], env=env, capture_output=True, text=True).returncode
            report(code == expected, f'the stand-in pgrep "{form}" exits {expected}', code)


def scenarios(shell):
    label = Path(shell).name
    seen = run(shell, progress=(0, 20))
    common(f'a  {label}: the progress UI runs for 20 s', seen, [20])
    report(len(seen['log']) == 2 and 'held back 20 s' in seen['log'][0][1] and 'attempt 1:' in seen['log'][-1][1]
           and 'the Finder is the front application' in seen['log'][-1][1],
           f'a  {label}: the log names the 20 s hold-back, then the one attempt and its result', summary(seen))
    common(f'a2 {label}: the 7.8 s window of the 2026-12-10 boot', run(shell, progress=(0, 8)), [8])
    seen = run(shell)
    common(f'b  {label}: no progress UI', seen, [6])
    report(len(seen['log']) == 1 and 'attempt 1:' in seen['log'][0][1] and 'the Finder is the front application' in seen['log'][0][1],
           f'b  {label}: one activation at the earliest time and one log line, as before', summary(seen))
    common(f'b2 {label}: no progress UI, the Finder up at 4 s', run(shell, finder_at=4), [10])
    common(f'b3 {label}: no progress UI, the Finder never up', run(shell, finder_at=999999), [96])
    seen = run(shell, progress=(0, 999999))
    common(f'c  {label}: the progress UI never exits', seen, [90])
    report(len(seen['log']) == 2 and 'timed out' in seen['log'][0][1],
           f'c  {label}: activated anyway and the log says the wait timed out', summary(seen))
    common(f'c2 {label}: the progress UI exits at the limit itself', run(shell, progress=(0, 90)), [90])
    seen = run(shell, front=('com.apple.loginwindow', 'com.apple.VisualStudio', 'com.apple.finder'))
    common(f'd  {label}: another application in front twice', seen, [6, 11, 16])
    attempts = [match[1] if (match := re.match(r'piano-login-front: \d\d:\d\d:\d\d (attempt \d):', message)) else message
                for _, message in seen['log']]
    report(attempts == ['attempt 1', 'attempt 2', 'attempt 3']
           and 'bundleID="com.apple.loginwindow"' in seen['log'][0][1] and 'not the Finder' in seen['log'][0][1]
           and 'the Finder is the front application' in seen['log'][2][1],
           f'd  {label}: three attempts 5 s apart, each with the application read in front', summary(seen))
    seen = run(shell, front=('com.apple.loginwindow',))
    common(f'd2 {label}: another application in front for good', seen, [6, 11, 16])
    report(len(seen['log']) == 4 and all('not the Finder' in message for _, message in seen['log'][:3])
           and 'given up' in seen['log'][3][1], f'd2 {label}: two retries, then one line that gives up', summary(seen))
    seen = run(shell, front=(), open_fail=True)
    common(f'd3 {label}: open fails and nothing is read in front', seen, [6, 11, 16])
    report(len(seen['log']) == 4 and all('exit 1' in message and 'no application' in message for _, message in seen['log'][:3]),
           f'd3 {label}: each attempt logs the failure of open and the empty read-back', summary(seen))
    common(f'd4 {label}: held back 12 s, then another application in front once',
           run(shell, progress=(0, 12), front=('com.apple.loginwindow', 'com.apple.finder')), [12, 17])


def main():
    static(SOURCE.read_text())
    stand_in_like_pgrep()
    shells = [shell for shell in ('/bin/sh', '/bin/dash') if Path(shell).exists()]
    for shell in shells:
        scenarios(shell)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s) ({SOURCE.name} under {", ".join(shells)})')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
