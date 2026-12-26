#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""Run the real airportd-kick script with host-only replacements for tablet commands.

The parsed native switch covers a compiled default or clipped boot line.
The helper requires live airportd adoption even after a delayed interface.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

source = Path(__file__).resolve().parent / 'piano-airportd-kick.sh'
BOOT_UUID = '11111111-2222-3333-4444-555555555555'

with tempfile.TemporaryDirectory(prefix='airportd-kick-host-') as tmp:
    tmp = Path(tmp)
    state = tmp / 'state'
    state.mkdir()
    (state / 'receipt').write_text('stale\n')
    for name in ('sysctl', 'ioreg', 'launchctl', 'logger', 'sleep'):
        stub = tmp / name
        stub.write_text(f'''#!/bin/sh
printf '%s %s\\n' "${{0##*/}}" "$*" >> "$KICK_CALLS"
case "${{0##*/}}" in
sysctl)
  case "$*" in
    '-n kern.bootargs') printf '%s\\n' "$KICK_BOOTARGS";;
    '-n kern.bootsessionuuid') printf '%s\\n' '{BOOT_UUID}';;
    '-n machdep.piano_wifi_apple80211') printf '%s\\n' "$KICK_APPLE80211";;
    '-n machdep.piano_wifi_native_boot')
      if [ "$KICK_LATE" = 1 ] && ! [ -f "$KICK_PUBLISHED" ]; then touch "$KICK_PUBLISHED"; exit 1; fi
      printf '%s\\n' "$KICK_NATIVE_BOOT";;
    *) exit 1;;
  esac;;
ioreg)
  KICK_IOREG_CALLS=$(( $(cat "$KICK_IOREG_COUNT" 2>/dev/null || echo 0) + 1 ))
  echo $KICK_IOREG_CALLS > "$KICK_IOREG_COUNT"
  if [ "$KICK_IOREG_CALLS" -lt "$KICK_ANSWER_AT" ] 2>/dev/null; then exit 0; fi
  if [ "$1 $2 $3 $4" = '-l -r -c PianoWifi80211' ] && [ "$5" = '-d' ] && [ "$6" = 2 ]; then
    [ "$KICK_ANSWERING" = 1 ] || exit 0
    echo '"piano-wifi-apple80211-answering" = "'"$KICK_BSD"'"'
    echo '"BSD Name" = "'"$KICK_BSD"'"'
  elif [ "$6" = 1 ]; then
    if [ -s "$KICK_ADOPT_FILE" ]; then echo '"piano-wifi-airportd-adopted" = '"$(cat "$KICK_ADOPT_FILE")"
    elif [ -n "$KICK_ADOPTED" ]; then echo '"piano-wifi-airportd-adopted" = '"$KICK_ADOPTED"
    fi
  fi;;
launchctl)
  case "$1 $2" in
    'print system/com.apple.airportd') [ -n "$KICK_AIRPORTD" ] && echo "pid = $KICK_AIRPORTD";;
    kickstart*) echo "kicked $*" >> "$KICK_KICKS"; echo "$KICK_AIRPORTD" > "$KICK_ADOPT_FILE";;
  esac;;
sleep) ;;
logger) ;;
*) exit 0;;
esac
exit 0''')
        stub.chmod(0o755)
    script = source.read_text()
    for a, b in (('/usr/sbin/sysctl', 'sysctl'), ('/usr/sbin/ioreg', 'ioreg'),
                 ('/bin/launchctl', 'launchctl'), ('/usr/bin/logger', 'logger'),
                 ('/bin/date +%T', 'echo 12:00:00'),
                 ('/bin/cat', 'cat'), ('/usr/bin/mktemp', 'mktemp'),
                 ('/bin/mv', 'mv'), ('/bin/rm', 'rm'),
                 ('/usr/bin/grep', 'grep'), ('/usr/bin/sed', 'sed'), ('/usr/bin/head', 'head'),
                 ('/usr/bin/awk', 'awk'), ('/dev/console', '/dev/null'),
                 ('/usr/local/libexec/piano-wifi-join >> /private/var/log/piano-wifi-join.log 2>&1', '''sh -c 'echo join >> "$KICK_KICKS"' '''),
                 ('/var/run/piano-airportd-kick', str(state / 'receipt'))):
        assert a in script, a
        script = script.replace(a, b)
    runner = tmp / 'piano-airportd-kick.sh'
    runner.write_text(script)

    def run(bootargs='', answering=0, answer_at=1, apple80211='', native_boot='', bsd='en0',
            airportd='', adopted='', late=False):
        # Start the simulated clock at the old cutoff instead of spawning 600 shells.
        runner.write_text(script.replace('i=0', 'i=600') if late else script)
        (state / 'receipt').write_text('stale\n')
        (state / 'adopted').write_text('')
        for name in ('calls', 'kicks', 'ioreg-count'):
            (state / name).write_text('')
        env = dict(os.environ, PATH=f"{tmp}:{os.environ.get('PATH', '')}",
                   KICK_CALLS=str(state / 'calls'), KICK_LATE=str(int(late)),
                   KICK_PUBLISHED=str(state / 'published'), KICK_HELPER=str(state / 'helper'), KICK_KICKS=str(state / 'kicks'),
                   KICK_IOREG_COUNT=str(state / 'ioreg-count'), KICK_BOOTARGS=bootargs,
                   KICK_ANSWERING=str(answering), KICK_ANSWER_AT=str(answer_at),
                   KICK_APPLE80211=apple80211, KICK_NATIVE_BOOT=native_boot, KICK_BSD=bsd,
                   KICK_AIRPORTD=airportd, KICK_ADOPTED=adopted, KICK_ADOPT_FILE=str(state / 'adopted'))
        result = subprocess.run(['/bin/sh', str(runner)], env=env, text=True, capture_output=True, timeout=60)
        calls = (state / 'calls').read_text().splitlines()
        kicks = [line for line in (state / 'kicks').read_text().splitlines() if line]
        receipt = (state / 'receipt').read_text().strip()
        return result, calls, kicks, receipt

    def probes(calls):
        return sum(1 for line in calls if line.startswith('ioreg '))

    flag = 'piano-wifi-native-boot=1'
    for off in ('piano-wifi=0', 'piano-wifi-apple80211=0', 'piano-wifi-native-boot=0'):
        r, calls, kicks, receipt = run(bootargs=off)
        assert r.returncode == 0 and calls == ['sysctl -n kern.bootargs'] and not kicks, (r.returncode, calls)
    for clipped in ('', 'piano-wifi-quiet=1 foo=bar', 'xpiano-wifi-native-boot=0'):
        r, calls, kicks, receipt = run(bootargs=clipped, answering=1, apple80211='1', native_boot='1',
                                       airportd='420', adopted='420')
        assert r.returncode == 0 and receipt == BOOT_UUID and len(kicks) == 1, (calls, kicks)
    r, calls, kicks, receipt = run(answering=1, apple80211='1', native_boot='1', late=True,
                                   airportd='420', adopted='420')
    assert r.returncode == 0 and receipt == BOOT_UUID and 'sleep 10' in calls, calls
    assert kicks == ['join'], kicks

    r, calls, kicks, receipt = run(bootargs=f'launch {flag} now', answering=1, answer_at=3,
                                   apple80211='1', native_boot='1', airportd='420', adopted='420')
    assert r.returncode == 0 and probes(calls) == 4, (r.returncode, probes(calls), r.stderr[-400:])
    assert not any('com.apple.airportd' in line for line in kicks), kicks   # adoption succeeded: no kick needed
    assert any(line == 'join' for line in kicks), kicks
    assert receipt == BOOT_UUID, receipt

    # The driver answers but says native_boot=0: leave before the wait, the
    # airportd untouched. A running airportd that failed adoption is kicked.
    r, calls, kicks, receipt = run(bootargs=flag, answering=1, apple80211='1', native_boot='0')
    assert r.returncode == 0 and probes(calls) == 0 and not kicks and receipt == 'stale', (calls, kicks)
    r, calls, kicks, receipt = run(bootargs=flag, answering=1, apple80211='1', native_boot='1',
                                   airportd='420', adopted='17')
    assert r.returncode == 0 and any('kickstart -k system/com.apple.airportd' in line for line in kicks), kicks
    assert receipt == BOOT_UUID, receipt

print('airportd-kick gate: all passed')
