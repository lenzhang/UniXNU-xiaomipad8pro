#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The VBUS/session override against the USB-C port, with PianoDwc3.cpp's own functions: a stick gets its 5 V and host mode after a cold
start, a wake, the link watch, a computer and a charger; a computer always gets the debug channel. Then the same with a piece of the fix
taken out: the named cases must fail, and only they."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

FOLLOWS = '''      want = state == UsbcPresence::kHost;
'''
# v1.3.7: the override went off at a detach counted after the first look only, and every takeover set it again.
OLD_FOLLOWS = '''      if (state != UsbcPresence::kEmpty) want = true;
      else if (counted && UsbcPresence::detaches(word) != seen) want = false;
'''
TAKEOVER = '''    return on = want;
'''
OLD_TAKEOVER = '''    return on = want = true;
'''

WATCH = [('    if (!session) sinceMs = 0;\n    else if (!sinceMs)', '    if (!sinceMs)'), ('!armed || !session ||', '!armed ||')]

MUTATIONS = {
    'the behaviour up to v1.3.7': (
        {'UsbcPresence.h': [(FOLLOWS, OLD_FOLLOWS), (TAKEOVER, OLD_TAKEOVER)], 'UsbCold.h': WATCH},
        {'stick: cold start with an empty port', 'stick: after a wake', "stick: after the link watch's cold starts",
         'link watch: no cold start on an empty port', 'computer: UCSI gone on an empty port, 15 s'}),
    'no way back without UCSI': (
        {'UsbcPresence.h': [('if (nowUs >= until) {', 'if (false) {')]},
        {'computer: UCSI gone on an empty port, 15 s', 'computer: UCSI gone after a peripheral, 15 s'}),
    'off until UCSI answers': (
        {'UsbcPresence.h': [('  bool want = true; ', '  bool want = false;'), ('  bool on = true; ', '  bool on = false;')]},
        {'computer: UCSI never answers', 'stick: empty port read after the takeover', 'piano-usb-ucsi-detach=0: always on'}),
    'no guard for a live host': (
        {'UsbcPresence.h': [('if (!want && live) {', 'if (false) {')]},
        {'computer: a wrong status while it drives the bus'}),
    'the link watch does not ask for a partner': (
        {'UsbCold.h': WATCH},
        {'link watch: no cold start on an empty port'}),
}


def cut(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def run(package, changes):
    """The cases' verdicts, {name: passed}, with the given pieces of the headers exchanged."""
    with TemporaryDirectory(prefix='usbc-port-') as temp:
        for name, pairs in changes.items():
            text = (package / name).read_text()
            for old, new in pairs:
                assert text.count(old) == 1, f'{name}: {old!r} is there {text.count(old)} times'
                text = text.replace(old, new)
            Path(temp, name).write_text(text)
        driver = (package / 'PianoDwc3.cpp').read_text()
        Path(temp, 'port.inc').write_text(cut(driver, 'void followBudgets(', '\n// coldStart: UsbCold.h'))
        binary = Path(temp, 'usbc_port_host')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-I', temp, '-I', str(package),
                        '-I', str(package / '../PianoUsbHost'), '-I', str(package / '../include'), '-I', str(package / '../PianoPower'),
                        str(package / 'tests/usbc_port_host.cpp'), str(package / 'UsbIdentity.cpp'), '-o', str(binary)], check=True)
        out = subprocess.run([str(binary)], capture_output=True, text=True)
        verdicts = {line[5:]: line.startswith('ok') for line in out.stdout.splitlines()}
        assert verdicts and out.returncode == (0 if all(verdicts.values()) else 1), out.stdout + out.stderr
        return verdicts


def main():
    package = Path(__file__).resolve().parent.parent
    driver = (package / 'PianoDwc3.cpp').read_text()
    takeover = cut(driver, 'bool takeover(bool coldStart', '\n}\n')
    assert 'takeoverSession()' in takeover and 'sessionValid(' not in takeover, 'the takeover writes the override by the port'
    loop = driver[driver.index('void usbThread('):]
    assert loop.index('followPort(') < loop.index('gWatch.step('), 'the link watch counts from the override'
    assert 'gFollow.session()' in cut(loop, 'gWatch.step(', ';') and 'gFollow.dueUs()' in loop, 'the watch and the wait follow the port'

    verdicts = run(package, {})
    failed = [name for name, ok in verdicts.items() if not ok]
    assert not failed, f'failed: {failed}'
    for what, (changes, expected) in MUTATIONS.items():
        failed = {name for name, ok in run(package, changes).items() if not ok}
        assert failed == expected, f'{what}: failed {sorted(failed)}, expected {sorted(expected)}'
    print(f'usbc_port_host: {len(verdicts)} cases passed; {len(MUTATIONS)} mutations each fail their own cases')


if __name__ == '__main__':
    main()
