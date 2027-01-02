#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""passes-any.sh with stand-ins for the tablet's commands and for the driver, then passes.py on what it left. The
clock is a file that the script's own sleeps move, twenty times as fast as they say; the once-a-second poller's do not."""
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
import passes  # noqa: E402

NAMES = ('uche_vbif_rd_ch0', 'uche_vbif_rd_ch1', 'uche_vbif_wr_ch0', 'uche_vbif_wr_ch1', 'rb_3d_pixels', 'cp_always')
# 100 pictures a second of the script's time; WindowServer takes 3 ms of CPU and 4 ms of GPU for each, the film 1 and 2.
STAND_INS = {
    'id': 'echo 0',
    'sleep': '''/bin/sleep "$(echo "scale=4; $1 / 20" | bc)"
[ "$1" = 1 ] || { echo "$(cat "$FAKE/now") + $1" | bc > "$FAKE/now.new"; mv "$FAKE/now.new" "$FAKE/now"; }''',
    'date': 'case "$1" in +%s.%N) cat "$FAKE/now";; +%s) cut -d. -f1 "$FAKE/now";; *) exec /bin/date "$@";; esac',
    'sudo': 'if [ "$2" = _windowserver ]; then echo "$FAKE/server/"; else echo "$FAKE/user/"; fi',
    'dscl': 'echo "NFSHomeDirectory: $FAKE/home"',
    'plutil': '[ -n "${NO_BUNDLE:-}" ] && exit 1; echo test.film',
    'log': 'echo "WindowServer gpu-profile: ignored token"',
    'ps': '''n=$("$FAKE/bin/pictures")
case "$*" in
  "-axo pid=,comm=") echo "    1 /sbin/launchd"; echo "  222 /System/SkyLight/WindowServer"; echo "  333 $FAKE/Film Player.app/Contents/MacOS/Film Player";;
  "-o user= -p 333") echo "somebody  ";;
  "-o comm= -p 333") echo "$FAKE/Film Player.app/Contents/MacOS/Film Player";;
  *) echo "$n" | awk '{ printf "  222   1:%05.2f /System/SkyLight/WindowServer\\n  333   0:%05.2f /Film Player\\n", $1 * 0.003, $1 * 0.001 }';;
esac''',
    'pictures': 'echo "$(cat "$FAKE/now") * 100" | bc | cut -d. -f1',
    'sysctl': '''n=$("$FAKE/bin/pictures")
case "$2" in
  *dpu_direct_scanout) echo "hits=$n fallbacks=7 other=1";;
  *gpu_state) echo "at_us=$n lvl=3 mhz=525 cap=11 cap_mhz=1100 why=none";;
  *votes_state) echo "mode=1 mask=3 ddr_kbps=4257792 follow=1 display_avg_kbps=3280896";;
  *gpu_frames) echo "p row=1 pid=222 role=ws jobs=$n untimed=0 gpu_us=$((n * 4000)) name=WindowServer"
               echo "p row=2 pid=333 role=app jobs=$n untimed=0 gpu_us=$((n * 2000)) name=Film Player";;
  *) echo "busy_us $((n * 6000)) low_busy_us 0";;
esac''',
}


def cpu_capture():
    lines = ['gpuprof 2 program=x token=t set=cpu format=compact counters=', 'price scope_ns=15.0 blocking_ns=200.0 call_ns=9.0 passed_ns=2.0']
    for i in range(1, 4):      # the first second holds shaders being made: not to be counted
        lines.append(f'c {i} t_ms={i}000.0 dt_ms=1000.0 swaps=100 presents=0 proc_us={9_000_000 if i == 1 else 300_000} sys_us=1 instr=600000000 cycles=900000000 '
                     'wakeups=100 work_us=150000 items=100 scopes=1 blocking=1 calls=1 meter_us=2000 called.encoder=400/50000 called.wait=100/400000/10000 '
                     'queued.encode=200/100000 queued.state=800/50000 queued.kernel_wait=100/500000/30000 queued.client=100/20000/20000')
    return '\n'.join(lines + ['end reason=time passes=0 frames=300 dropped=0']) + '\n'


def gpu_capture():
    lines = ['gpuprof 2 program=x token=t set=cost format=compact counters=' + ','.join(f'{n}:0:0:0x0' for n in NAMES)]
    for i in range(50):
        at = round(i * 10_000 * 19.2)
        for j, (us, size, fs, fbf) in enumerate(((3000, '3000x2000', 'image', 2), (1000, '100x100', 'blur_h', 0))):
            lines.append(f'p {2 * i + j} t=1.0 begin={at + j * 60_000} why=coverage ms=1 layers=1 area=1x1+0+0 fbf={fbf} syncs={fbf} lrz=0 targets=c0:BGRA8Unorm:load:store:ubwc '
                         f'textures=0 m=sysmem s={size} d=4 ti=0 ft=0 ib=2 c=b0/r1 cu={us}.0 fe={i + 1} f={fs} v=0 r={us}.0,0,0,0,0,9,{us * 550}')
        lines.append(f'frame {i + 1} kind=swap fence={i + 1} t_ms=1.0')
    return '\n'.join(lines + ['end reason=time passes=100 frames=50 dropped=0']) + '\n'


def driver(places, stop, seen, mute):
    """Answers each new token once, as the driver does."""
    done = set()
    while not stop.is_set():
        for folder, name in places:
            switch = folder / f'piano-gpu-profile.{name}'
            try:
                text, mode = switch.read_text(), switch.stat().st_mode & 0o777
            except FileNotFoundError:
                continue
            key = dict(w.split('=') for w in text.split())
            if (name, key['token']) in done:
                continue
            assert mode == 0o644, oct(mode)
            done.add((name, key['token']))
            seen.append((name, key['set'], key['seconds']))
            if key['set'] != mute:
                (folder / f'{switch.name}.{key["token"]}.txt').write_text(cpu_capture() if key['set'] == 'cpu' else gpu_capture())
        time.sleep(0.005)


def run(*arguments, mute=None, interrupt=None, **extra):
    """(result, what the driver was asked, the places after it, the folder)."""
    root = Path(tempfile.mkdtemp(dir=base))
    places = [(root / 'server', 'WindowServer'), (root / 'user', 'nobody'), (root / 'home/Library/Containers/test.film/Data/tmp', 'Film_Player')]
    for folder, _ in places + [(root / 'bin', '')]:
        folder.mkdir(parents=True)
    (root / 'now').write_text('1000.0\n')
    for name, text in STAND_INS.items():
        (root / 'bin' / name).write_text('#!/bin/bash\n' + text + '\n')
        (root / 'bin' / name).chmod(0o755)
    environment = {**os.environ, 'FAKE': str(root), 'PATH': f'{root}/bin:{os.environ["PATH"]}', **extra}
    stop, seen = threading.Event(), []
    thread = threading.Thread(target=driver, args=(places, stop, seen, mute))
    thread.start()
    process = subprocess.Popen(['/bin/bash', HERE / 'passes-any.sh', root / 'out', *arguments], env=environment, text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
    try:
        if interrupt:
            limit = time.time() + 20
            while not any(s[1] == interrupt for s in seen) and time.time() < limit:
                time.sleep(0.01)
            os.killpg(process.pid, signal.SIGINT)
        output, errors = process.communicate(timeout=60)
    finally:
        stop.set()
        thread.join()
    left = [str(f) for folder, _ in places for f in folder.glob('piano-gpu-profile*')]
    assert not left, f'left behind: {left}\n{errors}'
    return process.returncode, output, errors, seen, root / 'out'


with tempfile.TemporaryDirectory() as base:
    code, output, errors, seen, out = run('16', 'Film Player')
    assert code == 0, (output, errors)
    assert seen == [('WindowServer', 'cpu', '6'), ('Film_Player', 'cpu', '6'), ('WindowServer', 'cost', '6'), ('Film_Player', 'cost', '6')], seen
    got = passes.report(out)
    text = '\n'.join(got)

    def need(what):
        assert what in text, f'{what!r} is not in\n{text}'

    need('as it is, again: ')
    need('as it is: 100.0 pictures a second; a picture: WindowServer CPU 3.00 ms, GPU 4.00 ms; Film_Player CPU 1.00 ms, GPU 2.00 ms')
    need('GPU clock voted 525 MHz (525 to 525, allowed 1100), DDR vote 4.26 GB/s')
    need('cost of measuring, the CPU meter on WindowServer\'s CPU time: +0.0 % a picture (the scene alone moved 0.0 %')
    need('cost of measuring, the GPU meter on its GPU time: +0.0 %')
    # 100 pictures a second, 3 ms: caller 0.5 + 0.1; the queues' 1.5 without the client's 0.2, of it 0.3 asleep in the kernel, 1.0 laid on encode and state.
    need('WindowServer, CPU: 3.00 ms a picture (100.0 pictures a second): in the Metal driver and its kernel calls 1.90 (63 %), outside of it 1.10; the meter itself about 0.02')
    need('   0.667   0.000   0.667      2.0  passes encoded')
    need('   0.100   0.100   0.000      1.0  waits for another thread')
    need('WindowServer: 4.00 ms a picture; passes 2.0 a picture')
    need('the GPU ran at 550 MHz inside the passes: at 1100 MHz the same work is about 2.00 ms')
    need('   3.00    1.0 a picture  WindowServer: large composites that read their own target')
    need('   1.00    1.0 a picture  Film_Player: blurs, by their shaders\' names')
    assert got[got.index('largest on the GPU, ms a picture:') + 1].split()[0] == '3.00', text
    assert 'passes encoded' in got[got.index('largest on the CPU, ms a picture:') + 1], text

    code, output, errors, seen, out = run('5', mute='cpu')
    assert code == 1 and '16 s is the least' in errors and 'NO cpu CAPTURE of WindowServer' in errors and 'ignored token' in errors, (code, errors)
    assert 'WindowServer: 4.00 ms a picture' in '\n'.join(passes.report(out))
    code, _, errors, seen, _ = run('99', interrupt='cpu')
    assert code == 130 and '48 s is the most' in errors and len(seen) == 1, (code, errors, seen)
    code, _, errors, seen, _ = run('16', 'Nothing')
    assert code == 1 and 'Nothing does not run' in errors and not seen, (code, errors)
    assert run('a')[0] == 2
print('PASS: the tablet script with stand-ins, its clean-up, and the CPU and GPU report')
