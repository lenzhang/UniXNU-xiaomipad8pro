#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Take the HID report delivery points out of their kext sources for package/include/tests/hid_delivery_host.cpp.

    hid_delivery_sources.py OUT_DIR

Writes OUT_DIR/piano_touch_send_native.inc, piano_keyboard_send.inc, piano_keyboard_send_mt.inc and piano_dwc3_hid_send.inc: each
function's own text, from its head line to its closing brace, so the host test compiles what its kext compiles (the whole source
needs the kernel's headers). A head that is not in its file exactly once, or a body that does not close, fails: the test must never
run on a copy that drifted from the source it claims to test.

piano_keyboard_apply_cover.inc and piano_keyboard_release_all.inc are PianoKeyboard's power-change path (a display off, a system
sleep, a detach, a closing cover): what it posts at such a change, and whether that counts as user activity.
"""
import re
import sys
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[2]
FUNCTIONS = (
    ('piano_touch_send_native.inc', 'PianoTouch/PianoTouch.cpp',
     'bool PianoTouch::sendNative(const uint8_t *bytes, const NativeSource &source)'),
    ('piano_keyboard_send.inc', 'PianoKeyboard/PianoKeyboard.cpp',
     'IOReturn PianoKeyboard::send(Kind kind, const uint8_t *bytes, unsigned length, Origin origin)'),
    # The cover trackpad's multitouch frames (piano-keyboard-mt=1): the second device a trackpad touch leaves by.
    ('piano_keyboard_send_mt.inc', 'PianoKeyboard/PianoKeyboard.cpp',
     'void PianoKeyboard::sendMt(const CoverMtFrame &frame, uint64_t now, Origin origin)'),
    # The power changes (CoverPower.h steps) and the reports releaseAll makes for them.
    ('piano_keyboard_apply_cover.inc', 'PianoKeyboard/PianoKeyboard.cpp',
     'void PianoKeyboard::applyCover(CoverPower::Step step, const char *why)'),
    ('piano_keyboard_release_all.inc', 'PianoKeyboard/PianoKeyboard.cpp',
     'void PianoKeyboard::releaseAll()'),
    ('piano_dwc3_hid_send.inc', 'PianoDwc3/PianoDwc3.cpp',
     'bool hidSend(uint8_t kind, const uint8_t *bytes, unsigned length)'),
)
STRING = re.compile(r'"(?:[^"\\]|\\.)*"')
# The origin of a report the release path made: the only reports that skip the user-activity tickle (HidDescriptors.h Origin).
QUIET_ORIGIN = 'Origin::driver'
RELEASE_ALL = 'void PianoKeyboard::releaseAll()'
RELEASE_PATH = (RELEASE_ALL, 'void PianoKeyboard::releaseTouch()', 'void PianoKeyboard::releaseMt()')
COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/', re.S)


def function(source, head):
    """The function whose head line is `head`: from that line to the line closing its body."""
    lines = source.split('\n')
    starts = [i for i, line in enumerate(lines) if line == head]
    if len(starts) != 1:
        raise SystemExit(f'hid_delivery_sources: "{head}" is on {len(starts)} lines, expected exactly 1')
    first = starts[0]
    if first + 1 >= len(lines) or lines[first + 1] != '{':
        raise SystemExit(f'hid_delivery_sources: "{head}" is not followed by a brace on the next line')
    depth = 0
    for last in range(first + 1, len(lines)):
        bare = STRING.sub('""', lines[last]).split('//')[0]   # no string literal, no comment: braces count, nothing else does
        depth += bare.count('{') - bare.count('}')
        if last > first + 1 and depth == 0:
            return '\n'.join(lines[first:last + 1]) + '\n'
    raise SystemExit(f'hid_delivery_sources: "{head}" does not close')


def quiet_route(source):
    """The origin that skips the user-activity tickle is for releases alone: no report of the cover's is silenced with it."""
    code = COMMENT.sub('', source)
    written = code.count(QUIET_ORIGIN)
    inside = sum(COMMENT.sub('', function(source, head)).count(QUIET_ORIGIN) for head in RELEASE_PATH)
    if not inside or written != inside:
        raise SystemExit(f'hid_delivery_sources: "{QUIET_ORIGIN}" is written {written} times in the source, {inside} of them in '
                         'the release path. Only releases may skip the user-activity tickle')


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    for name, path, head in FUNCTIONS:
        source = (PACKAGE / path).read_text()
        heads = RELEASE_PATH if head == RELEASE_ALL else (head,)
        (out / name).write_text(''.join(function(source, h) for h in heads))
    quiet_route((PACKAGE / 'PianoKeyboard/PianoKeyboard.cpp').read_text())


if __name__ == '__main__':
    main()
