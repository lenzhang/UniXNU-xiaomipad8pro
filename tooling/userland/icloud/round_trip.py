#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The attended iCloud trial, on the Mac beside the tablet: says the next step, times it, keeps one word for its result.

    round_trip.py fixtures DIR    three disposable items: a calendar event, a text file, a picture
    round_trip.py run RECORD      asks the steps in order and writes RECORD (JSON) after each
    round_trip.py score RECORD    one verdict for each service

It talks to no device, account or network. Only done or not, milliseconds and a coarse error class are kept: an answer it does not
know is asked again and never stored. RECORD is an ACC1 record of tooling/userland/tests/service_readiness.py without the Store row.
"""
import argparse
import datetime
import json
from pathlib import Path
import secrets
import struct
import sys
import time
import zlib

CLASSES = ('offline', 'time', 'locked', 'denied', 'attestation', 'unsupported', 'unavailable', 'undelivered', 'mismatch', 'crash',
           'timeout', 'other')
STOPS = {'challenge': 'challenge_loop', 'security': 'security_change'}
SERVICES = ('calendar', 'drive', 'photos')
ITEMS = {'calendar': ('event.ics', 'change its title to end in "edited"', 'the title ends in "edited"'),
         'drive': ('note.txt', 'change its text to the line of note-edited.txt', 'it holds the line of note-edited.txt'),
         'photos': ('picture.png', 'rotate it once to the left', 'the white bar is no longer at the top')}
FACTS = (('attended_test_account', 'Is this the test account, never the main one, with its keeper at the tablet?'),
         ('non_adp', 'Is Advanced Data Protection off for it?'),
         ('policy_isolated', 'Is no other change of the service policy on trial?'),
         ('peer_consents', 'Does the holder of the second device agree to three disposable items?'))


def steps(service):
    """KEY, instruction. The first five are the round trip, the last three follow the restart."""
    name, edit, edited = ITEMS[service]
    return (
        ('create', f'Tablet, {service}: add {name}. Is it there?'),
        ('remote_read', f'Second device, {service}: does {name} appear?'),
        ('remote_edit', f'Second device, {service}: {edit}. Is it saved?'),
        ('delivered', f'Tablet, {service}: leave the app open and touch nothing. Does the change arrive by itself?'),
        ('return_read', f'Tablet, {service}: reopen the item. Is it right ({edited})?'),
        ('restart_read', f'Tablet, {service}: is the edited item still there and right?'),
        ('delete', f'Tablet, {service}: delete the item. Is it gone?'),
        ('remote_gone', f'Second device, {service}: does it disappear?'))


class Stop(Exception):
    pass


class Trial:
    def __init__(self, path):
        self.path = path
        self.record = dict(row='ACC1', controls_matched=False, safety_stop=False, challenge_loop=False, security_change=False)

    def save(self):
        self.path.write_text(json.dumps(self.record, indent=1, sort_keys=True) + '\n')

    def answer(self, question, words):
        while True:
            print(question, flush=True)
            line = sys.stdin.readline()
            if not line:
                raise EOFError
            reply = line.split()
            if reply and reply[0] in words and (len(reply) == 1 or reply[0] in ('fail', 'stop')):
                return reply

    def yes(self, question):
        return self.answer(question + '  [yes | no]', ('yes', 'no')) == ['yes']

    def step(self, question):
        """True, or the class of the failure; and how long it took."""
        begun = time.monotonic()
        while True:
            reply = self.answer(question + '  [ok | fail CLASS | stop challenge | stop security]', ('ok', 'fail', 'stop'))
            elapsed = round((time.monotonic() - begun) * 1000)
            if reply == ['ok']:
                return 'none', elapsed
            if reply[0] == 'stop' and reply[1:] and reply[1] in STOPS:
                self.record.update({'safety_stop': True, STOPS[reply[1]]: True})
                raise Stop
            if reply[0] == 'fail' and reply[1:] and reply[1] in CLASSES:
                return reply[1], elapsed
            print('CLASS: ' + ' '.join(CLASSES))

    def single(self, name, question):
        error, elapsed = self.step(question)
        self.record[name] = dict(complete=error == 'none', elapsed_ms=elapsed, error=error)
        self.save()
        return error == 'none'

    def part(self, service, wanted):
        """Asks the WANTED steps of SERVICE. A failure ends its checks; an item that was added is still deleted."""
        stage = self.record.setdefault(service, dict(complete=False, elapsed_ms=0, error='none'))
        for key, question in steps(service):
            if key not in wanted or not stage.get('create', key == 'create'):
                continue
            if stage['error'] not in ('none', 'undelivered') and key not in ('delete', 'remote_gone'):
                continue
            error, elapsed = self.step(question)
            stage[key] = error == 'none'
            stage['elapsed_ms'] += elapsed
            if stage['error'] == 'none':
                stage['error'] = error
            self.save()

    def run(self):
        record = self.record
        for name, question in FACTS:
            record[name] = self.yes(question)
        record['controls_matched'] = record['policy_isolated']
        print('On the tablet, as its user: /usr/local/libexec/piano-icloud --status')
        record['link_ok'] = self.yes('Does it say network=ok and push=connected?')
        record['clock_ok'] = self.yes('Does it say clock=ok?')
        self.save()
        if not all(record[name] for name, _ in FACTS):
            return
        if not self.single('login', 'Tablet: the keeper signs in. Is the password accepted?'):
            return
        if not self.single('two_factor', 'Tablet: the keeper enters the code. Is it accepted?'):
            return
        if not self.single('registration', 'Tablet: does System Settings list the account, with iCloud Drive, Photos and Calendars on?'):
            return
        for service in SERVICES:
            self.part(service, ('create', 'remote_read', 'remote_edit', 'delivered', 'return_read'))
        arrived = [s for s in SERVICES if record[s].get('delivered')]
        record['push'] = dict(complete=bool(arrived), received=bool(arrived), error='none' if arrived else 'undelivered',
                              elapsed_ms=sum(record[s]['elapsed_ms'] for s in SERVICES))
        self.single('restart', 'Tablet: restart, log in and read --status again. Is it ready, the account signed in?')
        for service in SERVICES:
            self.part(service, ('restart_read', 'delete', 'remote_gone'))
            stage = record[service]
            stage['complete'] = all(stage.get(key) is True for key, _ in steps(service))
        self.single('sign_out', 'Tablet: sign out, keep no copy. Is the account gone from System Settings, with no further prompt?')


def verdict(record, service):
    """PASS only for a whole round trip; OPEN when nothing decided it; the class of the first failure otherwise."""
    stage = record.get(service)
    if record.get('safety_stop'):
        return 'STOP'
    if not isinstance(stage, dict):
        return 'OPEN'
    if stage.get('error', 'none') != 'none':
        return f"FAIL {stage['error']}" if stage['error'] in CLASSES else 'FAIL other'
    return 'PASS' if stage.get('complete') is True and all(stage.get(key) is True for key, _ in steps(service)) else 'OPEN'


def picture(width=640, height=480):
    """A grey PNG with a white bar at the top, so that a turn shows."""
    rows = b''.join(b'\0' + (b'\xff' if y < height // 6 else b'\x60') * width for y in range(height))

    def chunk(kind, data):
        return struct.pack('!I', len(data)) + kind + data + struct.pack('!I', zlib.crc32(kind + data))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('!IIBBBBB', width, height, 8, 0, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))


def fixtures(folder):
    folder.mkdir(parents=True)
    tag = secrets.token_hex(4)
    day = datetime.date.today() + datetime.timedelta(days=1)
    event = ['BEGIN:VCALENDAR', 'VERSION:2.0', 'PRODID:-//piano//round trip//EN', 'BEGIN:VEVENT', f'UID:{tag}@piano.invalid',
             f'DTSTAMP:{day:%Y%m%d}T000000Z', f'DTSTART:{day:%Y%m%d}T120000', f'DTEND:{day:%Y%m%d}T121500',
             f'SUMMARY:piano test {tag}', 'END:VEVENT', 'END:VCALENDAR', '']
    (folder / 'event.ics').write_bytes('\r\n'.join(event).encode())
    (folder / 'note.txt').write_text(f'piano test {tag}\n')
    (folder / 'note-edited.txt').write_text(f'piano test {tag} edited\n')
    (folder / 'picture.png').write_bytes(picture())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=('fixtures', 'run', 'score'))
    parser.add_argument('path', type=Path)
    args = parser.parse_args()
    if args.command == 'fixtures':
        fixtures(args.path)
        return 0
    if args.command == 'run':
        trial = Trial(args.path)
        try:
            trial.run()
        except Stop:
            print('Stopped. Sign out on the tablet and delete what was added.')
        except (EOFError, KeyboardInterrupt):
            print('Ended early.')
        trial.save()
    record = json.loads(args.path.read_text())
    verdicts = [verdict(record, service) for service in SERVICES]
    for service, word in zip(SERVICES, verdicts):
        print(service, word)
    return 0 if verdicts == ['PASS'] * 3 else 1


if __name__ == '__main__':
    sys.exit(main())
