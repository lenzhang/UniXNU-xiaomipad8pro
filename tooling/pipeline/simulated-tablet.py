#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""simulated-tablet.py TOOL ARGS...: the harness tool TOOL of a tablet whose state is the file PAD_STATE (test-pad.py). It answers the
questions it knows, notes an UNKNOWN for any other, and never runs what it is sent: nothing here can reach a device or change this Mac."""
import base64
import json
import os
import re
import sys
from pathlib import Path

GATE = ('storage', 'wifi-P0-state', 'wifi-P1-known-positive', 'wifi-P6-download', 'th-i-limits')


def simulate(name, args):
    path = Path(os.environ['PAD_STATE'])
    s = json.loads(path.read_text())
    fault = s['fault']

    def leave(code=0):
        path.write_text(json.dumps(s))
        sys.exit(code)

    def event(text):
        s['events'].append(text)

    def boot(kernel, ram):
        s.update(kernel=kernel, ram=ram, fastboot=False, session=s['session'] + 1, desktop=False)
        event(f"boot {kernel}{' ram' if ram else ''}")

    if name == 'fastboot':
        if args[2] == 'devices':
            if s.get('ram_resets') and s.get('ram'):
                s.update(fastboot=True, ram=False)
            print(f'{args[1]}\tfastboot' if s['fastboot'] else '')
        elif args[2] == 'reboot' and s['fastboot'] and fault != 'stuck':
            boot(s['disk'], False)
        elif args[2] == 'boot':
            boot('OTHER' if fault == 'wrong-kernel' else 'NEW', True)
        leave()
    if name == 'console':
        if 'reset fastboot' in args and fault != 'no-bootloader':
            event('to fastboot')
            s['fastboot'] = True
        leave()
    if name == 'login':
        event(f'login {args[2]}')
        s['desktop'] = not (fault == 'no-desktop' and s['kernel'] == 'NEW')
        leave()
    if name == 'chain':
        event(f'chain {args[0]}')
        s['disk'] = 'OLD' if fault != 'chain' else s['disk']
        leave(fault == 'chain')
    if name == 'r94.sh':
        assert os.environ['SESSION_PID'] == '77'
        for row in args[3:]:
            event(row)
            names = {'wifi:P0,P6': GATE[1:4], 'sleep': ['sleep-R5-all-back'], 'wifi:SCHK': ['wifi-P5-after-sleep']}.get(row, GATE if ',' in row else [row])
            for one in names:
                print(f"ROW {'FAIL' if one == fault else 'PASS'} {one}: simulated")
        s['desktop'] = True
        leave()
    if name == 'sleepnet.sh':
        event(f'timed wake {args[1]}')
        print('NET-ON' if fault != 'no-net' else 'no answer')
        leave()
    if name != 'pssh':
        leave()
    options, positional, i = [], [], 0
    while i < len(args):
        if args[i] == '-o' and i + 1 < len(args):
            options += args[i:i + 2]
            i += 2
        elif args[i].startswith('-') and not positional:
            options.append(args[i])
            i += 1
        else:
            positional.append(args[i])
            i += 1
    s.setdefault('pssh_options', []).append(options)
    if s['fastboot']:
        leave(255)
    command = positional[1]
    coded = re.search(r'echo (\S+) \| /usr/bin/base64 -D', command)
    if coded:
        sys.stdin.read()
        command = base64.b64decode(coded[1]).decode()
    on = s['desktop']
    if 'echo "kernel $(sysctl' in command:
        print(f"kernel {s['kernel']} {int(s['ram'])}\ncpus {7 if fault == 'cpu' else 8} of 8\nstage {s['stage']}\nws-after 3\nws-reports 0\n"
              f"panics {int(fault == 'panic')}\nreports 40\nws-text {int(fault != 'no-lsof')}\nplugins NativeAdrenoMetal6.bundle/Contents/MacOS/ \n"
              "gpu-lines 9\nrefused 0\nfaults 0\nrecoveries 0")
    elif 'grep -c piano-reset-after=' in command:
        if not (fault == 'silent' and s['ram']):
            print(s['kernel'], int(s['ram']), *([7 if fault == 'cpu' else 8] if 'activecpu' in command else []))
    elif command == 'sysctl -n kern.uuid':
        print(s['kernel'])
    elif command == 'sysctl -n kern.bootsessionuuid':
        print(s['session'])
    elif command == 'sysctl -n hw.activecpu':
        print(7 if fault == 'cpu' else 8)
    elif command.startswith('stat -f %u /dev/console'):
        print(f"{501 if on else 0}\n{int(on)}\n{int(on)}")
    elif 'piano_audio_amps' in command:
        print(f"usable {'0x0' if fault == 'sound' else '0xf'} lost 0x0 starts {s['starts']} failed 0 tries")
    elif 'afplay' in command:
        s['starts'] += 0 if fault == 'sound' else 5
        print('PLAYED')
    elif 'piano_dpu_idle_state' in command:
        print('display=off' if fault == 'display' else 'display=on')
    elif command == 'shasum -a 256 /private/var/piano/userland/SHA256SUMS':
        print(f"{s['stage']}  SHA256SUMS")
    elif 'mktemp -d' in command:
        print('/private/tmp/piano-ul-s36p92.Ab12Cd34')
    elif command.startswith('tar -xpf - -C'):
        sys.stdin.buffer.read()
        event('spool')
    elif 'revert-userland-kit.sh' in command:
        event('userland')
        s['stage'] = 'a' * 64
    elif '/sbin/shutdown -r now' in command:
        boot(s['disk'], False)
    elif 'DiagnosticReports' in command:
        print(int(fault == 'panic'))
    elif not re.match(r'/bin/sync|pmset displaysleepnow|sysctl -n machdep.piano_last_console_tail', command):
        event(f'UNKNOWN {command[:80]}')
    leave()


if __name__ == '__main__':
    simulate(sys.argv[1], sys.argv[2:])
