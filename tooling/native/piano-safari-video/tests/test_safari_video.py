#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The probe in a made-up page (node), the tablet script with stand-ins, and the judgement of made-up runs. About 15 s."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(HERE))
sys.dont_write_bytecode = True
import judge  # noqa: E402

PAGE = '''
const fs = require("fs");
let clock = 1000000; Date.now = () => clock;
const timers = []; globalThis.setInterval = f => timers.push(f); globalThis.clearInterval = () => {};
class Video {
  constructor() { Object.assign(this, {currentTime: 5, readyState: 4, networkState: 1, paused: false, seeking: false, muted: false, loop: false,
    videoWidth: 1920, videoHeight: 1080, duration: 60, total: 0, calls: [], heard: {}, src: "https://secret.example/video"});
    this.buffered = {length: 1, start: () => 0, end: () => 30}; }
  addEventListener(name, f) { this.heard[name] = f; }
  requestVideoFrameCallback(f) { this.calls.push(f); }
  getVideoPlaybackQuality() { return {totalVideoFrames: this.total, droppedVideoFrames: 0}; }
  picture() { this.total++; for (const f of this.calls.splice(0)) f(); }
}
const video = new Video(), page = [video];
globalThis.window = globalThis; globalThis.document = {visibilityState: "visible", title: "secret", querySelectorAll: () => page, addEventListener: () => {}};
if ((0, eval)(fs.readFileSync(process.argv[2], "utf8")) !== "piano probe runs") process.exit(3);
const step = pictures => { clock += 250; if (!video.paused) video.currentTime += 0.25; for (let i = 0; i < pictures; i++) video.picture(); timers.at(-1)(); };
for (let i = 0; i < 8; i++) step(15);
for (let i = 0; i < 6; i++) step(0);                       // the clock runs, no picture
for (let i = 0; i < 4; i++) step(15);
video.currentTime = 0; video.heard.emptied(); video.heard.loadstart();
for (let i = 0; i < 8; i++) step(15);
const text = window.pianoProbe.text();
if (/secret/.test(text)) process.exit(4);
process.stdout.write(text);
'''

STAND_INS = {
    'id': 'if [ "${2:-}" = tester ]; then echo 501; elif [ "$1" = -u ]; then echo "${FAKE_UID:-0}"; fi',
    'stat': 'echo tester',
    'launchctl': 'shift 2; exec "$@"',
    'sudo': 'shift 3; exec "$@"',
    'open': 'echo "$2" >> "$FAKE/opened"',
    'osascript': '''last=${!#}
if [ -n "${REFUSE:-}" ]; then echo "You must enable 'Allow JavaScript from Apple Events'" >&2; exit 1; fi
case $last in *'text()') cat "$FAKE/page";; *) echo "piano probe runs";; esac''',
    'ps': 'echo "  721 Fri Jan  2 17:00:00 2027 /x/com.apple.WebKit.GPU"; echo "  1 Fri Jan  2 17:00:00 2027 /sbin/launchd"',
    'sysctl': '''for name in "$@"; do case $name in
machdep.piano_video_vt_state) echo "park-ms 500 frames-in 100 frames-out 98 errors 0 last-error stage 0";;
machdep.piano_video_direct_state) echo "mode 2 no-destination 7 installs 1";;
machdep.native_gop_flip_trace) echo "flip trace: head"; echo "#5 t=100.000000 complete=100.1 swap=1 base base=00000014 res=shown";;
-n) ;; *) echo "$name";; esac; done''',
}


def page(rows, events=()):
    """rows: (second, clock, pictures, seconds ahead)."""
    lines = ['probe 1 at=1000000 visibility=visible']
    lines += [(at, f'state v=1 t={t:.3f} shown={shown} total=0 dropped=0 ready=4 net=1 ahead={ahead} paused=0 seeking=0 muted=0 loop=0 size=1x1 length=60') for at, t, shown, ahead in rows]
    lines += [(at, f'event {name} v=1 t=0') for at, name in events]
    return '\n'.join([lines[0]] + [f'{int(at * 1000)} {text}' for at, text in sorted(lines[1:])]) + '\n'


def looks(feed, out, silent=lambda at: 0):
    return ''.join(f'=== at={1000 + at:.2f} ===\nframes-in {int(feed(at))} frames-out {int(out(at))} errors 0\nno-destination {int(silent(at))}\n'
                   for at in [i / 4 for i in range(41)])


def verdict(folder, rows, kernel, events=(), after='721 x /x/com.apple.WebKit.GPU'):
    folder = Path(tempfile.mkdtemp(dir=folder))
    (folder / 'page.txt').write_text(page(rows, events))
    (folder / 'kernel.txt').write_text(kernel)
    (folder / 'processes.txt').write_text(f'before 721 x /x/com.apple.WebKit.GPU\nafter {after}\n')
    return '\n'.join(judge.report(folder))


with tempfile.TemporaryDirectory() as base:
    base = Path(base)
    (base / 'page.js').write_text(PAGE)
    got = subprocess.run(['node', base / 'page.js', HERE / 'probe.js'], capture_output=True, text=True)
    assert got.returncode == 0, (got.returncode, got.stderr)
    (base / 'page').write_text(got.stdout)
    (base / 'node').mkdir()
    (base / 'node/page.txt').write_text(got.stdout)
    (base / 'node/kernel.txt').write_text(looks(lambda at: 60 * at, lambda at: 60 * at))
    (base / 'node/processes.txt').write_text('before 721 x /x/com.apple.WebKit.GPU\nafter 721 x /x/com.apple.WebKit.GPU\n')
    text = '\n'.join(judge.report(base / 'node'))
    assert 'for 1.5 s the picture stood still while the clock ran: the decoder went on' in text and 'the page loaded it again' in text, text
    assert text.count('stood still') == 1 and 'processes that ended: none' in text, text

    quarter = [i / 4 for i in range(41)]
    runs = [(at, 5 + at, int(60 * at), 20) for at in quarter]
    frozen = [(at, 5 + at, int(60 * (at if at < 4 else 4 if at < 6 else at - 2)), 20) for at in quarter]
    steady = lambda at: 60 * at                                                         # noqa: E731
    stuck = lambda at: 60 * (at if at < 4 else 4 if at < 6 else at - 2)                 # noqa: E731
    assert 'stood still' not in verdict(base, runs, looks(steady, steady))
    assert 'OURS, the decoder' in verdict(base, frozen, looks(steady, stuck))
    assert 'nothing was given to the decoder' in verdict(base, frozen, looks(stuck, stuck))
    assert 'decoded again from a key frame' in verdict(base, frozen, looks(steady, stuck, lambda at: steady(at) - stuck(at)))
    waits = lambda ahead: [(at, 5 + (at if at < 4 else at - 2), int(stuck(at)), ahead if at == 4 else 20) for at in quarter if not 4 < at < 6]  # noqa: E731
    assert 'the clock stood still: nothing was loaded ahead' in verdict(base, waits(0), looks(steady, steady))
    assert 'there was video loaded ahead' in verdict(base, waits(9), looks(steady, steady))
    again = [(at, 5 + at if at < 5 else at - 5, int(60 * at), 20) for at in quarter]
    assert 'without any event: WebKit' in verdict(base, again, looks(steady, steady))
    assert 'the page sought back' in verdict(base, again, looks(steady, steady), [(4.9, 'seeking')])
    assert 'com.apple.WebKit.GPU 721' in verdict(base, runs, looks(steady, steady), after='900 x /x/com.apple.WebKit.GPU')

    (base / 'bin').mkdir()
    for name, body in STAND_INS.items():
        (base / 'bin' / name).write_text('#!/bin/bash\n' + body + '\n')
        (base / 'bin' / name).chmod(0o755)

    def run(*arguments, **extra):
        environment = {**os.environ, 'FAKE': str(base), 'PATH': f'{base}/bin:{os.environ["PATH"]}', **extra}
        return subprocess.run(['/bin/bash', HERE / 'safari-video.sh', *arguments], env=environment, capture_output=True, text=True, timeout=60)

    done = run(base / 'run', '12', 'switch')
    assert done.returncode == 0, (done.stdout, done.stderr)
    found, pictures = judge.kernel((base / 'run/kernel.txt').read_text())
    assert len(found) > 10 and found[0][1:] == (100, 98, 7) and pictures == [0.1], (len(found), found[:1], pictures)
    assert (base / 'opened').read_text() == 'Finder\nSafari\n', 'Safari is in front again at the end'
    assert '721' in '\n'.join((base / 'run/processes.txt').read_text().splitlines()) and 'launchd' not in (base / 'run/processes.txt').read_text()
    assert 'stood still' in '\n'.join(judge.report(base / 'run'))
    assert run(base / 'run').returncode == 1, 'a folder with a run is not written over'
    refused = run(base / 'refused', '10', REFUSE='1')
    assert refused.returncode == 1 and 'Allow JavaScript from Apple Events' in refused.stderr and not (base / 'refused/kernel.txt').exists()
    assert run(base / 'x', '60').returncode == 2 and run(base / 'x', '10', 'other').returncode == 2
    assert run(base / 'x', '10', FAKE_UID='501').returncode == 1
print('PASS: the probe, the tablet script with stand-ins, and who stood still')
