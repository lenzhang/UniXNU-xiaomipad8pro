# SPDX-License-Identifier: GPL-2.0-or-later
"""A simulated tablet for verify_w403_batch.py: the runner's own scripts, run here by bash against stand-in tools.

The scripts get a PATH with nothing but the stand-ins and a few text tools, and a root folder of their own, so a command that is not
simulated fails as "not found" and never reaches this machine. The process numbers are beyond every real one (PID_BASE), and the
scripts' /bin/kill is a stand-in too.
"""
import io
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tarfile
import tempfile
import threading

import verify_w403_batch as runner

PID_BASE = 90_000_000
TEXT_TOOLS = ('awk', 'bash', 'cat', 'cksum', 'date', 'find', 'grep', 'head', 'ln', 'mkdir', 'mv', 'rm', 'rmdir', 'sed', 'sort', 'tail', 'tr')

# One program for every stand-in: it answers by the name it is called with, from the files under $MOCK.
STANDIN = r'''#!/bin/bash
fault() { [ -e "$MOCK/fault/$1" ]; }
name=${0##*/}
case $name in
stat) cat "$MOCK/console" ;;
sleep) case $1 in *.0) ;; *) fault slow && set -- 3.0 ;; esac; case $1 in *.0) exec "$MOCK/real-sleep" "$1" ;; esac ;;   # naps are free, the scripts' watchdog (LIMIT.0) is real
launchctl)
    case $1 in
    asuser) shift 2; exec "$@" ;;
    print) cat "$MOCK/launchctl/${2#system/}" ;;
    *) exit 64 ;;
    esac ;;
sudo) while [ "$1" != -- ]; do shift; done; shift; exec "$@" ;;
sysctl)
    for a; do
        case $a in
        -n) ;;
        *=*)
            k=${a%%=*} v=${a#*=}
            [ -f "$MOCK/sysctl/$k" ] || { echo "sysctl: unknown oid '$k'"; exit 1; }
            case $k in
            machdep.piano_touch_mode)
                case $v in 0|1) ;; *) exit 1 ;; esac
                fault touch-mode-stuck || echo "$v" > "$MOCK/sysctl/$k"
                echo '    "Product" = "Piano Keyboard Cover Multitouch"' > "$MOCK/ioreg/AppleMultitouchDevice"
                echo '    "Product" = "External Trackpad"' >> "$MOCK/ioreg/AppleMultitouchDevice"
                [ "$v" = 0 ] || fault trackpad-absent ||
                    echo '    "Product" = "Piano Touch Multitouch"' >> "$MOCK/ioreg/AppleMultitouchDevice" ;;
            machdep.piano_input_rotation)
                fault rotation-refuses-restore && [ "$v" = 0 ] && [ "$(cat "$MOCK/sysctl/$k")" = 270 ] && exit 1
                case $v in 0|270) s=swapped ;; 90|180) s=native ;; *) exit 1 ;; esac
                fault rotation-ignored && s=native
                fault rotation-inverted && case $v in 0|270) s=native ;; *) s=swapped ;; esac
                p=$(cat "$MOCK/sysctl/$k")
                [ "$p" = "$v" ] || fault rotation-silent ||
                    echo "PianoInput: rotation $p -> $v degrees (machdep.piano_input_rotation): volume keys $s (upper/right = vol+)" >> "$MOCK/dmesg"
                echo "$v" > "$MOCK/sysctl/$k" ;;
            *) exit 1 ;;
            esac ;;
        *) cat "$MOCK/sysctl/$a" 2>/dev/null || { echo "sysctl: unknown oid '$a'"; exit 1; } ;;
        esac
    done ;;
pgrep) shift; [ -s "$MOCK/proc/$1" ] && cat "$MOCK/proc/$1" ;;
ps) cat "$MOCK/ps" ;;
open)
    app=$2
    fault photos-will-not-open && [ "$app" = Photos ] && exit 1
    echo $((90000500 + ${#app})) > "$MOCK/proc/$app"
    if fault preview-crash && [ "$app" = Preview ]; then
        rm -f "$MOCK/proc/$app"; : > "$MOCK/../Library/Logs/DiagnosticReports/Preview-2026-12-30-140000.ips"
    fi ;;
kill)
    for f in "$MOCK"/proc/*; do [ "$(cat "$f")" = "$2" ] && rm -f "$f" && echo "$f" >> "$MOCK/killed"; done ;;
ioreg) while [ "$1" != -c ]; do shift; done; cat "$MOCK/ioreg/$2" 2>/dev/null; exit 0 ;;
dmesg) cat "$MOCK/dmesg" ;;
defaults) [ "$1" = read ] && cat "$MOCK/defaults/$2/$3" 2>/dev/null ;;
notifyutil) # -s NAME CODE -p NAME
    case $3 in 0) m=docked ;; 1) m=split ;; 2) m=floating ;; *) exit 0 ;; esac
    fault osk-no-split && [ $m = split ] && exit 0
    fault osk-restarts && [ $m = floating ] && echo 90000999 > "$MOCK/proc/PianoTouchKeyboard"
    d=$MOCK/defaults/com.unixnu.inputmethod.touchkeyboard; mkdir -p "$d"; echo 0 > "$d/floating"; echo 0 > "$d/split"
    [ $m = docked ] || echo 1 > "$d/$m" ;;
codesign)
    if [ "$1" = -d ]; then exit 0; fi
    shift 2; [ -e "$1" ] && ! fault "unsigned-${1##*/}" ;;
security) cat "$MOCK/rights/$3" ;;
sqlite3) cat "$MOCK/tcc" ;;
caffeinate) trap 'kill "$s"; rm -f "$MOCK/held"; exit' TERM; "$MOCK/real-sleep" 8 & s=$!; : > "$MOCK/held"; wait "$s"; rm -f "$MOCK/held" ;;
system_profiler) cat "$MOCK/displays" ;;
networksetup) printf 'Hardware Port: Wi-Fi\nDevice: en0\n' ;;
ifconfig) cat "$MOCK/ifconfig" ;;
route) echo '    gateway: gateway.invalid' ;;
ping)
    cp=$2
    if fault wifi-loss; then got=$((cp - 9)); else got=$cp; fi
    echo "$cp packets transmitted, $got packets received, 0.0% packet loss"
    done=$cp; fault wifi-stall && done=3
    q=0; fault wifi-stall && q=$((cp - 3))
    echo "en0_queued=9 en0_full=0 en0_down=0 en0_size=0 queue_depth=$q submitted=$((1000 + cp)) completed=$((999 + done)) invalid=0 acked=990" \
        > "$MOCK/sysctl/machdep.piano_wifi_tx_stats"
    fault wifi-restart && echo '  "piano-wifi-restarts" = "2 restart(s): 1 at a wake"' > "$MOCK/ioreg/PianoWifi" ;;
piano-sleepd)
    # P1 asks twice, the second time with caffeinate started in the background just before: naps are free here, so wait for it.
    if [ -e "$MOCK/asked" ]; then
        for ((i = 0; i < 100; i++)); do [ -e "$MOCK/held" ] && break; "$MOCK/real-sleep" 0.05; done
    fi
    : > "$MOCK/asked"
    held=none; [ -e "$MOCK/held" ] && ! fault sleepd-ignores-assertions && held='caffeinate (90000042) caffeinate command-line tool'
    lit='on (gop=1 dpu=1 wrangler=4)'; fault sleepd-reads-dark && lit='off (gop=0 dpu=0 wrangler=4)'
    printf 'AutoDeepSleepOnDisplayOff=on\ngrace_seconds=15\nretry_seconds=30\ndisplay_power=%s\non_battery=yes\nexternal_usb=no\nblocking_activity=%s\n' "$lit" "$held" ;;
vdec-probe)
    for a; do case $a in *.mp4) clip=$a ;; esac; done
    [ -s "$clip" ] || { echo "VDEC FAIL no-video-track -"; exit 1; }
    n=48 size=3840x2160 cc=hvc1
    case $clip in */high1080*) n=60 size=1920x1080 cc=avc1 ;; */main8*) n=60 size=1920x1080 ;; */avc*) cc=avc1 ;; esac
    hw=1 wall=0.43 good=$n
    fault video-software && hw=0
    fault video-slow && case $size in 3840*) wall=1.90 ;; esac
    fault video-errors && good=$((n - 2))
    echo "VDEC $clip codec $cc $size alt-key 1 hw $hw submitted $n frames $good errors $((n - good)) dropped 0 submit-errors 0 first-error 0 first-submit-error 0 stalls 0 wall $wall s fps 111.6 first-frame 90 ms"
    read -r direct copied leaked < "$MOCK/video"
    if fault video-copies; then copied=$((copied + n)); else direct=$((direct + n)); fi
    fault video-leaks && leaked=$((leaked + 1))
    echo "$direct $copied $leaked" > "$MOCK/video"
    echo "mode 2 wide 1 sessions 4 direct $direct copied $copied no-destination 0 installs $((direct / 6)) reuses $direct refused-layout 0 refused-memory 0 sync-us $((direct * 40)) sync-max-us 90 install-max-us 310 restored 0 leaked $leaked tlb-failures 0 last-refusal none" \
        > "$MOCK/sysctl/machdep.piano_video_direct_state" ;;
piano-power-settings) if fault controls-inconsistent; then echo consistent=no; exit 1; else echo consistent=yes; fi ;;
*) echo "$name: not simulated"; exit 127 ;;
esac
'''
STANDINS = ('stat sleep launchctl sudo sysctl pgrep ps open ioreg dmesg defaults notifyutil codesign security sqlite3 caffeinate '
            'system_profiler networksetup ifconfig route ping').split()

FAULTS = {}   # name -> what it does to the simulated tablet's folder before the run (the others are read by the stand-ins)


def fault(name):
    def add(change):
        FAULTS[name] = change
        return change
    return add


for _name in ('touch-mode-stuck', 'trackpad-absent', 'rotation-ignored', 'rotation-inverted', 'rotation-silent',
              'rotation-refuses-restore', 'preview-crash', 'photos-will-not-open', 'osk-no-split', 'osk-restarts', 'unsigned-PianoUnlock.bundle', 'unsigned-PianoMonitor.app',
              'wifi-loss', 'wifi-stall', 'wifi-restart', 'sleepd-ignores-assertions', 'sleepd-reads-dark', 'video-software', 'video-slow',
              'video-errors', 'slow', 'video-copies', 'video-leaks', 'controls-inconsistent'):
    FAULTS[_name] = lambda pad: None


def remover(path):
    return lambda pad: (pad.root / path).unlink()


def writer(path, text):
    return lambda pad: pad.write(path, text)


CHECK = '#!/bin/bash\ncase $1 in\n  --check) %s ;;\n  *) echo restored > "$MOCK/rights/system.login.console" ;;\nesac\n'
UNLOCK_CHECK = runner.CONTRACT['UNLOCK_CHECK'].lstrip('/')
FAULTS.update({
    'sleepd-absent': remover('mock/proc/piano-sleepd'),
    'sleepd-job-down': writer('mock/launchctl/com.unixnu.piano-sleepd', 'state = waiting\n'),
    'rate-mismatch': writer('mock/displays', 'UI Looks like: 1600 x 1068 @ 60.00Hz\n'),
    'rate-unread': writer('mock/displays', '\n'),
    'wifi-off': writer('mock/ifconfig', '\tstatus: inactive\n'),
    'no-core-count': writer('mock/ioreg/AGXAccelerator', '  "MetalPluginName" = "NativeAdrenoMetal"\n'),
    'unlock-daemon-down': remover('mock/proc/piano-unlockd'),
    'unlock-check-absent': remover(UNLOCK_CHECK),
    'unlock-check-unknown': writer(UNLOCK_CHECK, '# --check) is unsupported\n' + CHECK.replace('--check)', '--verify)') % 'exit 0'),
    'unlock-check-fails': writer(UNLOCK_CHECK, CHECK % 'exit 1'),
    'unlock-check-writes': writer(UNLOCK_CHECK, CHECK % 'echo changed > "$MOCK/rights/system.login.console"'),
    'osk-down': remover('mock/proc/PianoTouchKeyboard'),
    'helper-untrusted': writer('mock/tcc', '0\n'),
    'helper-missing': writer('Library/Input Methods/PianoTouchKeyboard.app/Contents/MacOS/PianoTouchKeyboard', 'PianoTouchAssist\n'),
    'touch-mode-absent': remover('mock/sysctl/machdep.piano_touch_mode'),
    'rotation-absent': remover('mock/sysctl/machdep.piano_input_rotation'),
    'monitor-down': writer('mock/ps', '  501 /sbin/launchd\n'),
    'monitor-at-login': writer('mock/ps', '  501 /Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor\n'
                                          '   92 /Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor\n'),
    'onboarding-at-login': writer('Library/LaunchAgents/com.unixnu.piano-onboarding.plist', 'PianoMonitor LoginWindow\n'),
    'monitor-old': writer('Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor', '/run/com.unixnu.piano-unlock.sock\n'),
    'unlock-socket-elsewhere': writer('private/var/run/piano-unlock.sock', ''),
    'popup': writer('mock/proc/UserNotificationCenter', f'{PID_BASE + 77}\n'),
    'cpu-lost': writer('mock/sysctl/hw.activecpu', '7\n'),
    'panic': writer('Library/Logs/DiagnosticReports/panic-full-2026-12-30-130000.0002.ips', ''),
    'gpu-recovery': writer('mock/sysctl/machdep.piano_gpu_recovery', 'recoveries 1 replay_recoveries 0\n'),
    'gpu-fault': writer('mock/dmesg', 'PianoA830: up\nPianoA830: SMMU fault: fsr 0x2\n'),
})


@fault('silent')
def _silent(pad):
    pad.silent = True


@fault('p5-cut-off')
def _cut(pad):
    pad.cut = 'P5'


class MockPad:
    """The same two calls as runner.SshPad."""
    def __init__(self, faults=()):
        self.top = tempfile.TemporaryDirectory(prefix='w403-mock-')
        self.root = Path(self.top.name).resolve()
        self.silent, self.cut, self.children, self.guard = False, None, set(), threading.Lock()
        self._furnish()
        for name in faults:
            FAULTS[name](self)
            self.write(f'mock/fault/{name}', '')

    def write(self, path, text, mode=0o644):
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(text)
        file.chmod(mode)

    def _furnish(self):
        c = {k: v.lstrip('/') for k, v in runner.CONTRACT.items()}
        self.write('mock/standin', STANDIN, 0o755)
        (self.root / 'tools').mkdir()
        for name in STANDINS:
            (self.root / 'tools' / name).symlink_to(self.root / 'mock/standin')
        for name in TEXT_TOOLS:
            (self.root / 'tools' / name).symlink_to(shutil.which(name))
        (self.root / 'mock/real-sleep').symlink_to(shutil.which('sleep'))
        for path in ('bin/kill', c['SLEEPD'], c['VDEC'], c['POWER_SETTINGS']):
            (self.root / path).parent.mkdir(parents=True, exist_ok=True)
            (self.root / path).symlink_to(self.root / 'mock/standin')
        self.write(c['UNLOCK_BUNDLE'] + '/Contents/Info.plist', '')
        self.write(c['UNLOCK_CHECK'], CHECK % 'exit 0')
        self.write(c['OSK_APP'] + '/Contents/MacOS/PianoTouchKeyboard', '\0PianoTouchAssist\0PianoHandleCaptureView\0PianoPullPillStatusView\0')
        self.write(c['MONITOR_APP'] + '/Contents/MacOS/PianoMonitor',
                   '\0PianoLiquidGlassControlCenter\0PianoOnboarding\0/private/var/run/com.unixnu.piano-unlock.sock\0')
        self.write('private/var/run/com.unixnu.piano-unlock.sock', '')
        self.write('Library/Logs/DiagnosticReports/bluetoothd-2026-12-29-080000.ips', '')
        for n, name in enumerate(('piano-sleepd', 'piano-unlockd', 'PianoTouchKeyboard', 'WindowServer', 'Finder'), 1):
            self.write(f'mock/proc/{name}', f'{PID_BASE + n}\n')
        for job in (c['SLEEPD_JOB'], c['UNLOCK_JOB']):
            self.write(f'mock/launchctl/{job}', '\tstate = running\n\tlast exit code = (never exited)\n')
        files = {
            'console': '501\n', 'video': '0 0 0\n', 'tcc': '1\n', 'ps': '  501 /Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor\n',
            'displays': '          UI Looks like: 1600 x 1068 @ 120.00Hz\n', 'ifconfig': '\tstatus: active\n',
            'dmesg': 'PianoA830: up\n', 'defaults/com.unixnu.piano-panel-rate/PreferredRefreshRate': '120\n',
            'ioreg/AGXAccelerator': '    "gpu-core-count" = 6\n',
            'ioreg/PianoWifi': '    "piano-wifi-restarts" = "1 restart(s): 1 at a wake"\n',
            'rights/system.login.console': 'loginwindow:login PianoUnlock:pin\n', 'rights/system.login.screensaver': 'use-login-window-ui\n',
            'sysctl/kern.boottime': '{ sec = 1767060000, usec = 0 } Tue Dec 30 10:00:00 2025\n',
            'sysctl/kern.bootsessionuuid': '00000000-0000-0000-0000-000000000001\n', 'sysctl/hw.activecpu': '8\n', 'sysctl/hw.ncpu': '8\n',
            'sysctl/machdep.piano_gpu_recovery': 'recoveries 0 replay_recoveries 0 jobs_replayed 0\n',
            'sysctl/machdep.piano_touch_mode': '0\n', 'sysctl/machdep.piano_input_rotation': '0\n',
            'sysctl/machdep.piano_touch_native': 'published=1 driver=IOHIDEventDriver reports=12 errors=0 unbalanced=0\n',
            'sysctl/machdep.piano_wifi_ps': '1\n',
            'sysctl/machdep.piano_wifi_tx_stats': 'en0_queued=9 en0_full=0 en0_down=0 en0_size=0 queue_depth=0 submitted=1000 completed=999 '
                                                  'invalid=0 acked=990\n',
            'sysctl/machdep.piano_video_direct_state': 'mode 2 wide 1 sessions 0 direct 0 copied 0 no-destination 0 installs 0 reuses 0 '
                                                       'refused-layout 0 refused-memory 0 sync-us 0 install-max-us 0 leaked 0 '
                                                       'tlb-failures 0 last-refusal none\n',
        }
        for name, text in files.items():
            self.write(f'mock/{name}', text)
        (self.root / 'mock/fault').mkdir()

    def step(self, name, timeout):
        if self.silent:
            return 255, ''
        script = runner.script_for(name, max(3, int(timeout) - 4), str(self.root), str(self.root / 'tools'), {'MOCK': str(self.root / 'mock')})
        child = subprocess.Popen(['/bin/bash', '-c', 'export MOCK\n' + script], env={}, cwd=self.root, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
        with self.guard:
            self.children.add(child)
        try:
            out, _ = child.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(child.pid, signal.SIGKILL)
            out, _ = child.communicate()
            return None, out.decode('utf-8', 'replace')
        finally:
            with self.guard:
                self.children.discard(child)
        text = out.decode('utf-8', 'replace')
        return (None, text[:text.index('@@alive_Photos')]) if name == self.cut else (child.returncode, text)

    def put_clips(self, timeout):
        with tarfile.open(fileobj=io.BytesIO(runner.clips_tar())) as tar:
            for member in tar.getmembers():
                target = self.root / runner.CONTRACT['CLIPS'].lstrip('/') / member.name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(tar.extractfile(member).read())
        return True

    def close(self):
        with self.guard:
            for child in self.children:
                os.killpg(child.pid, signal.SIGKILL)
        self.top.cleanup()
