# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/setup_server.py.
# Changed: the network and the progress are network.py and progress.py; the sizes of the layouts name Shared too.
"""The main process of the installer on the tablet. It starts the touch interface, drives it with one JSON
message a line (the interface holds every text; this side sends identifiers and numbers), joins Wi-Fi (network.Network)
and runs the transaction chosen (tablet.TabletInstaller). The log is kept in memory and copied to
EFI/UniXNU/Installer/install.log once the ESP can be written."""
import contextlib
import io
import json
from pathlib import Path
import re
import subprocess
import sys
import threading
import time
import traceback
import urllib.request

from board import REPO
import account_recipe
import feedback
from network import Network, parse_version
from progress import NOMINAL_BYTES, STATUS, STEPS, Progress, nominal_rate
import tablet
import tablet_log
from layout import GIB, LAYOUT_SYSTEMS, LAYOUTS, LEAST_GIB, SHARED_NAME, log_line, note, plan, shares, unrecognised

sys.path.insert(0, str(REPO / 'tooling/userland/account-setup'))
import account_seed  # noqa: E402
import memory_check  # noqa: E402 - beside apple_aea, where transfer.py has put the path

RELEASE = tablet.RELEASE
UI = '/bin/piano-installer-ui'
# Init restarts the tablet after a while without a mark: each user action and progress update makes one.
MARK = '/bin/installer-mark'
# installer-server leaves this once a computer has run a command in this session.
HOST = '/run/installer-host'
HOST_CACHE = '/run/piano/cache'
HOST_CACHE_DONE = '/run/piano/host-cache-done'
# installer-server writes the uptime here as a computer's command starts and as it ends. The longest one of an import hashes a file of
# 128 MiB, about a second: after this many seconds without a mark the computer's program has ended or the cable is out.
HOST_ACTIVE = '/run/installer-active'
HOST_IMPORT_SECONDS = 30
REBOOT_SECONDS = 10
MAX_ERROR_DETAIL = 420
ERROR_STEPS = {step for steps in STEPS.values() for step in steps}
# What the kernel says about the storage and memory: the lines worth a place in a failure's log. An aborted UFS command also dumps its
# descriptors in hex and lists the events that never happened, several screens of them.
KERNEL_LINES = 60
KERNEL = re.compile(r'(?i)\b(?:sd[a-z]*\d*|scsi|ufs\w*|blk_\w+|I/O error|critical \w+ error|read-only block-device|EXT4-fs|FAT-fs|apfs|erofs|'
                    r'hfsplus|loop\d+|device-mapper|dm-\d+|out of memory|oom[\w-]*|killed process|page allocation failure|blocked for more than|'
                    r'usb \d[\d.-]*|xhci[\w-]*|exfat[\w-]*|ntfs3|rcu|SError|Internal error|Kernel panic|soft lockup)\b')
KERNEL_NOISE = re.compile(r'command line:|No record of|\b[0-9a-f]{8}: [0-9a-f]{2}')
# While a transaction runs, the log on the ESP ends with a block that starts with RUNNING, written again at every step, at every new line
# under it and every RECORD_SECONDS. One that ends, in any way, writes the log without it: the block found at a start is the last sign of
# life of a run that the tablet did not survive (a panic, the watchdog, the power button).
RUNNING = 'RUNNING, not ended:'
RECORD_SECONDS = 5
OTHER_NETWORK = 'The download stopped for another network'
MEMORY = re.compile(r'(MemFree|MemAvailable|Dirty|Writeback|Slab|Shmem):')
CONSOLE_LINES = 150   # of the dead run's kernel console: a panic and its trace are its end
LAST_LOG = 512 << 10   # of the dead run's log
SERIAL_RE = re.compile(r'(?i)(serial(?:no)?[=:\s]+)[0-9a-f]{8,}\b')


def redact_log_tail(text, max_lines=20, max_chars=1600):
    lines = [line.rstrip() for line in (text or '').splitlines() if line.strip()]
    tail = '\n'.join(lines[-max_lines:])
    tail = SERIAL_RE.sub(r'\1<redacted>', tail)
    if len(tail) > max_chars:
        tail = '…' + tail[-(max_chars - 1):]
    return tail


def stopped_by(step, error):
    """The line of the log that names the check which stopped a step and what it saw: a Refusal says both, of another error it is the
    innermost function of the installer."""
    if getattr(error, 'check', None):
        return log_line('stop', error.check, dict(step=step, **error.seen))
    frame = innermost(error)
    return log_line('stop', frame.name if frame else '-', dict(step=step, error=type(error).__name__))


def innermost(error):
    frames = [frame for frame in traceback.extract_tb(error.__traceback__) if '/tooling/' in frame.filename]
    return frames[-1] if frames else None


def short_reason(step, error, uptime):
    """For the photo of the error page: the step, the check or the kind of error with its number, the place in the source and the time
    since the start, as the log has them. Never the message, which the page shows above it."""
    numbers = (getattr(of, name, None) for of in (error, getattr(error, 'reason', None)) for name in ('errno', 'returncode', 'code'))
    kind = getattr(error, 'check', None) or ' '.join((type(error).__name__, *[str(n) for n in numbers if isinstance(n, int)][:1]))
    frame = innermost(error)
    return ' · '.join((step, kind, *([f'{Path(frame.filename).name}:{frame.lineno}'] if frame else []),
                       *([f'up {uptime // 60}:{uptime % 60:02d}'] if uptime is not None else [])))


def kernel_lines(text):
    lines = [line for line in text.splitlines() if KERNEL.search(line) and not KERNEL_NOISE.search(line)]
    return lines[-KERNEL_LINES:]


def storage_line(path):
    """The storage part and how the kernel drives it, for the log: only what a model has in common, no serial number or other identity.
    PATH maps a name of the tablet to a file."""
    def read(place):
        try:
            return '_'.join(place.read_text().split()) or '-'
        except OSError:
            return '-'
    block = path('/sys/class/block') / path(tablet.CFG['disk']).resolve().name
    unit = (block / 'device').resolve()
    host = unit.parents[2]
    seen = {name: read(unit / name) for name in ('vendor', 'model', 'rev')}
    seen |= dict(spec=read(host / 'device_descriptor/specification_version'), device_queue=read(host / 'device_descriptor/queue_depth'),
                 queue=read(unit / 'queue_depth'), hw_queues=len(list(block.glob('mq/[0-9]*'))),
                 mcq=read(path('/sys/module/ufshcd_core/parameters/use_mcq_mode')))
    seen |= {name: read(host / 'power_info' / name) for name in ('gear', 'lane', 'rate')}
    seen |= dict(auto_hibern8=read(host / 'auto_hibern8'),
                 provisioning=next(map(read, unit.glob('scsi_disk/*/provisioning_mode')), '-'))
    seen |= {name: read(block / 'queue' / name) for name in ('discard_max_bytes', 'discard_granularity')}
    return log_line('note', 'storage', seen)


def stopped_run(text, state):
    """(step, status) at which the run of the log TEXT died, or None when it ended. A version before RUNNING copied its log at each step:
    there STATE, which an installation leaves until it is finished, and no error after the last step say the same."""
    if RUNNING in text:
        words = dict(word.split('=', 1) for word in text.rsplit(RUNNING, 1)[1].splitlines()[0].split() if '=' in word)
        step, status = words.get('step'), words.get('status')
    else:
        steps = list(re.finditer(r'^\d\d:\d\d:\d\d STEP (\S+)$', text, re.M))
        if not state or not steps or re.search(rf'^\d\d:\d\d:\d\d (ERROR |{OTHER_NETWORK})', text[steps[-1].end():], re.M):
            return None
        step, status = steps[-1][1], None
    return (step if step in ERROR_STEPS else 'check'), (status if status in STATUS else None)


class Log(io.TextIOBase):
    """Everything the transactions print, kept in memory."""

    def __init__(self):
        self.lines = []
        self.lock = threading.Lock()

    def write(self, text):
        with self.lock:
            self.lines.append(text)
        return len(text)

    def text(self):
        with self.lock:
            return ''.join(self.lines)


class Server(tablet.Events, Network):
    def __init__(self, send, installer=tablet.TabletInstaller, net=None, release=None, reboot=None,
                 installer_options=None, mark=None, latest_release=None, ended=None):
        self.send_line = send
        self.make = installer
        self.options = installer_options or {}
        self.net = net or self.net
        self.release = release or {}
        self.reboot_command = reboot or (lambda action: subprocess.run(
            ['sh', '-c', 'sync; ' + ('reboot-bootloader' if action == 'reboot-bootloader' else f'{action} -f')]))
        self.latest_release = latest_release or self.latest_release
        self.log = Log()
        self.lock = threading.Lock()
        self.turn = threading.Lock()   # one action, or one release check's result, at a time
        self.history = []
        self.problem = None   # the error screen shown, which the history does not keep
        self.mode = self.layout = None
        self.sizes = {}   # GiB by system, of the layout chosen
        self.change = None   # what an update does to macOS (TabletInstaller.new_macos)
        self.keep_shared = None
        self.shared_policy = None
        self.region = 'zh_CN'
        self.account = {}
        self.lang = 'zh'
        self.worker = None
        self.network_change = threading.Event()
        self.progress = None
        self.last_sent = 0.0
        self.esp_ready = False
        self.probe = None
        self.stopping = False
        self.installer = None
        self.log_turn = threading.Lock()   # one writer of the log on the ESP at a time
        self.over = threading.Event()   # no transaction runs
        self.over.set()
        self.recorded = set()   # the status lines this transaction has written the log for
        self.count = ''
        self.stopped_shown = False
        self.waiting = None   # the page of a run that died, whose log is sent once a network is there
        self.mark = mark or (lambda: subprocess.run([MARK]))
        self.ended, self.left = ended, ''   # the code this program ended with a moment ago (init starts it again), and its log up to then
        if ended is not None:
            with contextlib.suppress(OSError):
                self.left = self.kept().read_text(errors='replace')
            self.log.write(f'==== The installer ended with code {ended}, this was its log ====\n' +
                           self.left[-LAST_LOG:].replace(RUNNING, 'LAST SIGN OF LIFE:') + '\n==== It has started again ====\n')
        with contextlib.redirect_stdout(self.log):
            self.slower = memory_check.ended(ended)   # None: nothing says that the memory is at fault

    # Messages.

    def other_version(self, screen):
        """What an update adds to the line at the bottom of its pages. The installer's own version the interface reads from the image."""
        installed = ((getattr(self, 'esp', None) or {}).get('version') or {}).get('version')
        if screen == 'welcome':   # nothing is chosen there
            return {}
        if self.mode == 'update' and installed and installed != self.release.get('version'):
            return dict(version_from=installed)
        return dict(version_to=self.target_release['version']) if self.mode == 'update-installer' and self.target_release else {}

    def send(self, message, remember=True):
        if message['screen'] == 'wifi':   # from the history too: once a run has begun, nothing leads back to the choices before it
            message['can_back'] = self.worker is None
        with self.lock:
            self.send_line(json.dumps(message | self.other_version(message['screen']), separators=(',', ':')))
        self.problem = message if message['screen'] == 'error' else None
        if remember and message['screen'] not in ('progress', 'error'):
            if not self.history or self.history[-1]['screen'] != message['screen']:
                self.history.append(message)
            else:
                self.history[-1] = message
        if message['screen'] != 'progress':   # record() keeps those
            with contextlib.suppress(Exception):
                self.keep(self.log_file(False))

    def kept(self):
        shell = self.options.get('shell')
        return shell.path(tablet_log.LOG) if shell else Path(tablet_log.LOG)

    def keep(self, text):
        """The log as it is now, for installer-log: a computer may ask at any page."""
        place = self.kept()
        staged = place.with_name(place.name + '.tmp')
        staged.write_bytes(text)
        staged.replace(place)

    def current(self):
        return self.history[-1] if self.history else None

    def resend(self):
        if self.current():
            self.send(self.current())

    def uptime(self):
        shell = self.options.get('shell')
        try:
            return int(float((shell.path('/proc/uptime') if shell else Path('/proc/uptime')).read_text().split()[0]))
        except (OSError, ValueError, IndexError):
            return None

    def report(self, text):
        self.log.write(time.strftime('%H:%M:%S ') + text + '\n')

    def host_present(self):
        shell = self.options.get('shell')
        return (shell.path(HOST) if shell else Path(HOST)).exists()

    def host_cache_present(self):
        shell = self.options.get('shell')
        root = shell.path(HOST_CACHE) if shell else Path(HOST_CACHE)
        if not root.is_dir():
            return False
        if (root / 'CACHE-READY').is_file() or (root / 'PREBUILT-SHA256SUMS').is_file():
            return True
        try:
            return any(p.is_file() for p in root.iterdir())
        except OSError:
            return False

    def yield_to_host(self):
        """Leave a running local transaction and its completion screen in control of their own restart."""
        if not self.host_present() or (self.worker and self.worker.is_alive()) or (self.current() or {}).get('screen') == 'done':
            return False
        self.checking = None
        self.send(dict(screen='host_busy'), remember=False)
        return True

    def finish_host_handoff(self):
        """Return from host_busy to welcome once the host launcher finishes importing ./cache/ over USB."""
        if self.host_present() or (self.worker and self.worker.is_alive()) or (self.current() or {}).get('screen') == 'done':
            return False
        if self.probe is None:   # the computer was here before the interface: nothing has been read of the tablet yet
            self.start()
        else:
            self.send(self.welcome())
        return True

    def host_import_abandoned(self):
        """The computer that imported ./cache/ is gone: in the middle of it, or it came back after its end (a second start of the launcher,
        another program that looked for its tablet) and left. A session without that folder may run one long command."""
        shell = self.options.get('shell')
        cache, active, uptime = (shell.path(p) if shell else Path(p) for p in (HOST_CACHE, HOST_ACTIVE, '/proc/uptime'))
        if not self.host_present() or not cache.is_dir():
            return False
        try:
            return float(uptime.read_text().split()[0]) - int(active.read_text()) >= HOST_IMPORT_SECONDS
        except (OSError, ValueError, IndexError):
            return False

    def watch_host(self):
        while not self.host_present():
            time.sleep(1)
        self.guarded(self.yield_to_host)

    def watch_host_handoff(self):
        shell = self.options.get('shell')
        done_marker = shell.path(HOST_CACHE_DONE) if shell else Path(HOST_CACHE_DONE)
        while not self.stopping:
            if self.host_import_abandoned():
                self.report('The computer is gone; the tablet goes on')
                (shell.path(HOST) if shell else Path(HOST)).unlink(missing_ok=True)
                done_marker.touch()
            if done_marker.exists() and not self.host_present():
                try:
                    done_marker.unlink(missing_ok=True)
                except OSError:
                    pass
                self.guarded(self.finish_host_handoff)
                threading.Thread(target=self.watch_host, daemon=True).start()
            time.sleep(0.5)

    # The tablet.

    def start(self):
        if self.yield_to_host():
            return
        with contextlib.redirect_stdout(self.log):
            try:
                if self.probe:
                    self.probe.cleanup()
                    self.probe = None
                self.probe = self.make('install', **self.options)
                if 'CHECK note storage ' not in self.log.text():
                    with contextlib.suppress(Exception):   # a note for a report never stands in the way of an installation
                        self.report(storage_line(self.probe.path))
                self.probe.connect()
                if getattr(self.probe, 'slots_line', '') and self.probe.slots_line not in self.log.text():
                    self.report(self.probe.slots_line)
                self.esp = self.probe.read_esp()
                self.esp_ready = bool(self.esp)
                self.stopped = self.esp.get('state') or {}
                self.region = self.stopped.get('region', self.region)
                stopped = self.take_stopped_run()
                if self.esp.get('auto_update') and self._resume_auto_update():
                    return
                if stopped:
                    self.show_stopped_run(*stopped)
                else:
                    self.send(self.welcome())
            except Exception as error:
                if getattr(self.probe, 'slots_line', '') and self.probe.slots_line not in self.log.text():
                    self.report(self.probe.slots_line)
                self.fail('check', error)

    # A run the tablet did not survive.

    def take_stopped_run(self):
        """(step, status) of the last run when the tablet, or this program alone, died in it. Its log, and the kernel's console of that start
        where the memory still has it, go in front of this session's: into every copy on the ESP from now on, and into a report."""
        if self.stopped_shown:
            return None
        text = self.left or self.probe.last_log()
        found = stopped_run(text, self.stopped)
        if not found:
            return None
        self.stopped_shown = True
        if self.left:
            self.report(self.kernel_report())   # the same kernel: who was killed for want of memory
            return found
        console = self.probe.last_console()
        kernel = '(gone: another system has started since)' if console is None else '\n'.join(
            [line for line in console.splitlines() if not KERNEL_NOISE.search(line)][-CONSOLE_LINES:])
        self.log.write('==== The last run, which stopped without an end ====\n' + text[-LAST_LOG:].replace(RUNNING, 'LAST SIGN OF LIFE:') +
                       f'\n==== Its kernel console ====\n{kernel}\n==== This session ====\n')
        self.report(log_line('note', 'stopped-run', dict(step=found[0], status=found[1] or '-', console=console is not None)))
        return found

    def show_stopped_run(self, step, status):
        """Said before the welcome screen, which 继续 leads to."""
        self.history = [self.welcome()]
        what_zh, what_en = (f'{STATUS[status][0]} · {STATUS[status][2]}', STATUS[status][3]) if status else ('', '')
        self.problem_detail = f'The last run stopped without an error: {step} / {status or "-"}'
        if self.slower is not None:
            self.problem_detail += f' (code {self.ended}, {memory_check.BROKEN[self.ended]}: most likely wrong data in memory)'
        why_zh, why_en = (('上次运行时平板突然重启或断电，没有留下错误信息。', 'The tablet restarted or lost power during the last run, without an error message.')
                          if self.ended is None else (f'安装器意外停止（代码 {self.ended}），已经重新启动。',
                                                      f'The installer stopped unexpectedly (code {self.ended}) and has started again.'))
        if self.slower is not None:
            why_zh += '多半是平板内存里的数据变错了。' + ('内存已降低一档速度。' if self.slower else
                                              '内存已经不能再降速；如果再次这样停止，请检修内存。')
            why_en += " Most likely this tablet's memory returned wrong data. " + (
                'The memory now runs one step slower.' if self.slower else
                'It cannot run any slower: if the installer stops like this again, have the memory repaired.')
        self.send(dict(screen='error', step=step, stopped=True, log=tablet.LOG, can_reboot_android=bool(self.can_reboot_android()),
                       detail=(why_zh + (f'最后在做：{what_zh}。' if status else '') + f'点「继续」可以接着安装。 / {why_en} ' +
                               (f'Last operation: {what_en}. ' if status else '') + "Tap 'Continue' to go on."),
                       log_tail=redact_log_tail(self.log.text()) or None, **self.stopped_feedback()))

    def stopped_feedback(self):
        """At a start there is mostly no network yet: 'offline' has the interface say so, and the button leads to the Wi-Fi screen first."""
        try:
            if not feedback.endpoint():
                return {}
        except Exception:
            return {}
        return dict(feedback='ready' if self.online() else 'offline')

    def send_waiting(self):
        """The user asked for the report of a dead run, and the network is there now."""
        page, self.waiting = self.waiting, None
        self.history = [self.welcome()]
        self.problem = dict(page, feedback='ready')
        self.start_feedback()

    def _resume_auto_update(self):
        """Consume one-shot EFI/UniXNU/Installer/work/auto-update.json and automatically continue the single-flow upgrade."""
        auto = self.probe.consume_auto_update()
        self.esp.pop('auto_update', None)
        if not isinstance(auto, dict):
            return False
        want_ver = auto.get('version')
        own_ver = self.release.get('version')
        if want_ver and own_ver and parse_version(str(want_ver)) != parse_version(str(own_ver)):
            self.report(f'Auto-update skipped: intent version {want_ver} != running {own_ver}')
            return False
        manifest_sha = auto.get('manifest_sha256')
        if manifest_sha:
            sums_file = self.probe.path('/opt/piano/prebuilt.sha256')
            if sums_file.is_file():
                try:
                    parse_sums = self.probe.assembly()['parse_sha256sums']
                    built_sha = parse_sums(sums_file.read_text()).get('prebuilt-manifest.json')
                    if built_sha and built_sha != manifest_sha:   # another build of the version that was asked for
                        self.report(log_line('note', 'auto-update-other-build', {}))
                except Exception as error:
                    self.report(f'Auto-update manifest check skipped: {error}')
        saved_wifi = auto.get('wifi')
        target_mode = auto.get('mode') or 'update'
        if target_mode == 'welcome':
            if saved_wifi:
                self.reconnect_saved_wifi(saved_wifi)
            return False
        if target_mode != 'update' or 'update' not in self.probe.modes(self.esp):
            if saved_wifi:
                self.reconnect_saved_wifi(saved_wifi)
            return False
        self.mode = 'update'
        self.change = self.probe.new_macos()
        self.layout = self.probe.installed_layout()
        self._refresh_shared_policy()
        if isinstance(auto.get('keep_shared'), bool):
            self.keep_shared = auto['keep_shared']
        if self.needs_network() and not self.online():
            if saved_wifi:
                self.reconnect_saved_wifi(saved_wifi)
        if self.needs_network() and not self.online():
            self.send(self.welcome())
            self.send(self.wifi(networks=self.scan()))
            return True
        self.history = [self.welcome(), self.confirm()]
        self.network_change.clear()
        self.worker = threading.Thread(target=self.run, daemon=True)
        self.worker.start()
        return True

    def welcome(self, saved=False):
        probe = self.probe
        battery, charging = probe.power()
        layout = self.present_layout()
        systems = list(LAYOUT_SYSTEMS[layout]) if layout else ['android'] + (
            ['linux'] if probe.existing == 'linux' else [])
        version = (self.esp.get('version') or {}).get('version') if layout else None
        modes = probe.modes(self.esp)
        meminfo = probe.path('/proc/meminfo')
        ram = int(meminfo.read_text().split()[1]) * 1024 if meminfo.is_file() else 0
        disk = probe.table.sectors * 4096
        device = dict(model=probe.model['name'].upper(), ram_gb=round(ram / 1e9 / 4) * 4,
                      disk_gb=min((128, 256, 512, 1024), key=lambda size: abs(size * 1e9 - disk)), battery=battery,
                      charging=charging, systems=systems)
        installed = dict(version=version, layout=layout, finished=not self.stopped) if layout else None
        if installed and not self.stopped:
            installed['start_menu'] = self.esp.get('timeout') != 0   # without a countdown a restart goes straight to the default system
            installed['boot'] = probe.boot_choices(self.esp, systems)
            if saved and installed['boot']:
                installed['boot']['saved'] = True
        msg = dict(screen='welcome', device=device, version=self.release.get('version'),
                   macos=self.release.get('macos'),
                   installed=installed, modes=modes,
                   change=probe.macos_change(self.esp['version']) if 'update' in modes and self.esp.get('version') and
                   self.esp['version'].get('macos') != self.release.get('macos') else None,
                   update_check=None, can_reboot_android=bool(installed and self.can_reboot_android()))
        if self.host_cache_present():
            msg['host_cached'] = True
        return msg

    def present_layout(self):
        """The layout the tablet has, also when the menu does not say it yet."""
        installed = self.probe.installed_layout()
        return installed and (self.stopped.get('layout') or installed)

    def planned(self, layout, sizes):
        return plan(self.probe.table, layout, {system: gib for system, gib in sizes.items() if system != 'macos'})

    def sizes_with(self, layout):
        """The GiB of each part with LAYOUT: chosen, the ones they have now, or the default."""
        if layout == self.layout and self.sizes:
            return self.sizes
        if layout == self.present_layout():
            now = shares(self.probe.table, layout)
            if now.keys() == shares(self.planned(layout, {}), layout).keys() and \
                    all(gib >= LEAST_GIB[system] for system, gib in now.items()):
                return now
        return shares(self.planned(layout, {}), layout)

    def layouts(self):
        """The layouts to choose from; each part is a system, its GiB and the least it can be given, None where the
        partitions stay as they are."""
        probe = self.probe
        if self.mode == 'reinstall-macos':
            name = probe.installed_layout()
            options = [dict(id=name, parts=[[system, gib, None] for system, gib in shares(probe.table, name).items()])]
        else:
            has_android = probe.has_usable_android_boot(self.esp)
            allowed = LAYOUTS if has_android else tuple(n for n in LAYOUTS if 'android' not in LAYOUT_SYSTEMS[n])
            options, refused = [], None
            for name in allowed:   # one that does not fit this disk is not offered; the others are
                try:
                    given = shares(self.planned(name, self.sizes_with(name)), name)
                except ValueError as error:
                    refused = error
                    note('layout-left-out', layout=name, error=str(error)[-200:])
                    continue
                options.append(dict(id=name, parts=[[system, gib, LEAST_GIB[system]] for system, gib in given.items()]))
            if not options:
                raise refused
        names = [option['id'] for option in options]
        selected = next(name for name in (self.layout, self.stopped.get('layout'), names[0]) if name in names)
        return dict(screen='layouts', disk_gb=probe.table.sectors * 4096 // GIB, options=options, selected=selected,
                    region=self.region, regions=list(account_recipe.REGIONS))

    def _refresh_shared_policy(self):
        self.shared_policy = None
        self.keep_shared = None
        if self.mode not in ('update', 'reinstall-macos') or self.probe is None or self.probe.table.has(SHARED_NAME) is not True:
            return
        inspector = getattr(self.probe, 'inspect_shared_policy', None)
        if callable(inspector):
            res = inspector(self.mode)
            if isinstance(res, dict) and 'default_keep' in res:
                self.shared_policy = res
                self.keep_shared = bool(res['default_keep'])
                return
        self.keep_shared = True

    def confirm(self):
        probe = self.probe
        installed = probe.installed_layout()
        had = set(LAYOUT_SYSTEMS[installed]) if installed else {'android'} | (
            {'linux'} if probe.existing == 'linux' else set())
        layout = self.layout or installed
        has_shared = probe.table.has(SHARED_NAME)
        if self.mode in ('update', 'reinstall-macos') and has_shared and self.keep_shared is None:
            self._refresh_shared_policy()
        merging_shared = bool(self.mode in ('update', 'reinstall-macos') and has_shared and self.keep_shared is False and
                              self.shared_policy and self.shared_policy.get('can_merge'))
        shared_keep = ['shared_data'] if (has_shared and not merging_shared) else []
        shared_erase = ['shared_data'] if (has_shared and merging_shared) else []
        keep, erase = [], []
        if self.mode == 'install':
            erase = ['android_data'] + [f'{s}_data' for s in ('windows', 'linux', 'macos') if s in had] + (['shared_data'] if has_shared else [])
            if unrecognised(probe.table):
                erase.append('other_partitions')
            keep = ['android_system'] if 'android' in LAYOUT_SYSTEMS[layout] else []
            table = self.planned(layout, self.sizes)
        elif self.mode == 'reinstall-macos':
            erase = ['macos_data'] + shared_erase
            keep = [k for s, k in (('android', 'android_data'), ('android', 'android_system'),
                                   ('windows', 'windows_data'), ('linux', 'linux_data'))
                    if s in had] + shared_keep
            table = self.shared_policy['plan']['table'] if merging_shared else probe.table
        elif self.mode in ('update', 'update-installer'):
            erase = shared_erase if self.mode == 'update' else []
            keep = [k for s, k in (('android', 'android_data'), ('android', 'android_system'),
                                   ('windows', 'windows_data'), ('linux', 'linux_data'),
                                   ('macos', 'macos_data')) if s in had] + (shared_keep if self.mode == 'update' else (['shared_data'] if has_shared else []))
            table = (self.shared_policy['plan']['table'] if merging_shared else probe.table) if self.mode == 'update' else None
        else:
            erase, keep, layout, table = ['all'], ['android_system'], None, None
        sizes = [] if table is None else [[system, gib] for system, gib in reversed(shares(table, layout).items())]
        progress = self.new_progress()
        seconds = sum(progress.total[n] / nominal_rate(n) for n in progress.steps)
        msg = dict(screen='confirm', mode=self.mode, erase=erase, keep=keep, sizes=sizes, minutes=max(1, round(seconds / 60)),
                   reserved=self.reserved(layout), change=self.shown_change(),
                   target_version=self.target_release['version'] if self.target_release else None)
        if self.mode in ('update', 'reinstall-macos') and has_shared and self.shared_policy:
            msg['shared_choice'] = dict(
                keep=bool(self.keep_shared),
                can_merge=bool(self.shared_policy.get('can_merge')),
                gib=int(self.shared_policy.get('gib', 0)),
                merge_into=self.shared_policy.get('merge_into'),
            )
        return msg

    def shown_change(self):
        return self.change and {key: self.change[key] for key in ('from', 'to', 'gib')}

    def reserved(self, layout):
        """The systems whose partitions an installation creates empty, for their own projects to install."""
        return [s for s in ('windows', 'linux') if self.mode == 'install' and s in LAYOUT_SYSTEMS[layout]]

    def new_progress(self):
        totals = dict(download=self.download_bytes())
        if self.mode == 'update' and not self.change:
            totals['assemble'] = NOMINAL_BYTES['boot']   # the boot set alone, no system disk
        if self.mode == 'restore-android':
            totals['boot'] = 200 << 20
        mode = 'new-macos' if self.change else self.mode
        return Progress(STEPS[mode], totals, mode)

    def show_progress(self):
        battery, charging = self.probe.power()
        self.send(dict(self.progress.message(), mode=self.mode, battery=battery, charging=charging))

    # Events from the transaction (tablet.Events).

    def step(self, name):
        self.report('STEP ' + name)
        self.progress.activate(name)
        self.mark()
        self.flush_log(in_transaction=True)
        self.show_progress()

    def transferred(self, name, done, total):
        if name == 'download' and self.network_change.is_set():
            return False
        self.progress.update(name, done, total)
        self.refresh()

    def status(self, key, done=0, total=None, unit=None):
        changed = key != self.progress.status_key
        self.progress.status(key, done, total, unit)
        self.count = f' done={done} total={total}' if done or total else ''
        self.refresh(changed or (total is not None and done == total))
        if key not in self.recorded:   # before what it names begins: that may be what the tablet does not survive
            self.recorded.add(key)
            self.record()

    def testing_memory(self, test):
        """memory_check's TEST under its own line on the page; then the line of before, unless the work has gone on to another."""
        progress = self.progress
        before = progress.status_key, progress.stage, progress.detail
        self.status('memory')
        try:
            test()
        finally:
            if progress.status_key == 'memory':
                progress.status_key, progress.stage, progress.detail = before
                self.refresh(True)
            self.record()   # with the gear it settled at, before anything else goes wrong

    def refresh(self, force=False):
        now = time.monotonic()
        if force or now - self.last_sent >= 0.25:
            self.last_sent = now
            self.mark()
            self.show_progress()

    def masks(self):
        """(value, mask) of what this session was given and what the tablet is known by: feedback.sanitize's KNOWN."""
        wifi, account = self.last_wifi or {}, self.account or {}
        known = [(account.get('user'), '<user>'), (account.get('password'), '<REDACTED>'), (wifi.get('psk'), '<REDACTED>'),
                 (wifi.get('ssid'), '<SSID>'), (wifi.get('proxy'), '<IP>'),
                 *((network.get('ssid'), '<SSID>') for screen in list(self.history) for network in screen.get('networks') or [])]
        serial = getattr(getattr(self.probe, 'args', None), 'serial', None)  # may have come from the ESP
        if isinstance(serial, str):
            known.append((serial, '<SERIAL>'))
        return known

    def log_file(self, running):
        """The log as the ESP gets it, with what a dead tablet cannot be asked any more at its end while a transaction runs."""
        text = self.log.text()
        if running:
            progress = self.progress
            text += (f'{time.strftime("%H:%M:%S")} {RUNNING} step={progress.current} status={progress.status_key}{self.count} mode={self.mode} '
                     f'version={self.release.get("version")}\n')
            meminfo = self.probe.path('/proc/meminfo')
            if meminfo.is_file():
                text += '; '.join(' '.join(line.split()) for line in meminfo.read_text().splitlines() if MEMORY.match(line)) + '\n'
            battery, charging = self.probe.power()
            text += f'battery={battery} charging={charging}\n' + self.kernel_report() + '\n'
        return feedback.sanitize(text, self.masks()).encode()

    def record(self):
        """The log on the ESP as it is now, while a transaction runs. It never stops one: what cannot be written now waits for the next time."""
        if not self.log_turn.acquire(blocking=False):
            return
        try:
            if not self.over.is_set() and self.installer is not None:
                text = self.log_file(True)
                with contextlib.suppress(OSError):
                    self.keep(text)
                self.installer.record(text)
        except Exception:
            pass
        finally:
            self.log_turn.release()

    def keep_record(self, over):
        seen = None
        while not over.wait(RECORD_SECONDS):
            self.record()
            with contextlib.suppress(OSError):   # a loop device may just go
                if (work := self.work()) != seen:   # a long check says nothing meanwhile, and init must not take it for a run that hangs
                    seen = work
                    self.mark()

    def work(self):
        """What the loop devices have read and written: all of an assembly goes through them, the log does not."""
        counts = [stat.read_text().split() for stat in self.probe.path('/sys/block').glob('loop*/stat')]
        return [(count[2], count[6]) for count in counts]

    def flush_log(self, in_transaction=False):
        """Copy the log to the ESP once it holds the installer's directory."""
        installer = self.installer
        # Logging must never authorize the first write (before power checks or while replacing the partition table).
        if installer is None or not installer.esp_checked:
            return
        state = getattr(installer, 'state', None) or {}
        if not (state.get('esp') or self.esp_ready):
            return
        try:
            with self.log_turn, installer.esp(write=True) as root:
                if (root / tablet.DIR).is_dir():
                    for rel, data in installer.records(self.log_file(in_transaction and not self.over.is_set())).items():
                        installer.put(root, rel, data)
                    self.esp_ready = True
        except Exception as error:
            self.report(f'Log not copied to the ESP: {error}')
        finally:
            # A final log copy can run after TabletInstaller.run has restored the disk to read-only.
            if not in_transaction:
                installer.esp_checked = False
                installer.channel.run('blockdev --setro ' + tablet.CFG['disk'])

    # The transaction.

    def run(self):
        try:
            if self.host_present():
                self.send(dict(screen='host_busy'), remember=False)
                return
            self.progress = self.new_progress()
            self.show_progress()
            self.report(self.touch_report())
            with contextlib.redirect_stdout(self.log):
                options = dict(self.options, events=self)
                options['layout'] = self.layout
                options['sizes'] = self.sizes
                options['region'] = self.region
                if self.keep_shared is not None and self.mode in ('update', 'reinstall-macos'):
                    options['keep_shared'] = self.keep_shared
                if self.account:
                    options['account'] = self.account
                if self.target_release:
                    options['target_release'] = self.target_release
                    if self.mode == 'update-installer':
                        next_mode = 'update' if (self.probe and 'update' in self.probe.modes(self.esp)) else 'welcome'
                        handoff = dict(mode=next_mode, version=self.target_release['version'], source='update-installer')
                        if self.last_wifi:
                            handoff['wifi'] = self.last_wifi
                        options['auto_continue'] = handoff
                self.installer = self.make(self.mode, **options)
                self.over, self.recorded = threading.Event(), set()
                memory_check.begin(self.testing_memory, lambda: self.status('repair'), self.esp.get('ddr_gear', ''))
                threading.Thread(target=self.keep_record, args=(self.over,), daemon=True).start()
                try:
                    self.installer.run()
                finally:
                    self.over.set()
            self.flush_log()
        except InterruptedError as error:
            if not self.network_change.is_set():
                self.fail(self.active_step(), error)
                return
            self.report(OTHER_NETWORK)
            with contextlib.suppress(Exception):
                self.flush_log()   # an end like any other
            # The installer has released its mounts and restored read-only access. Require a new confirmation.
            self.installer.esp_checked = False
            self.progress = None
            self.history.pop()
            if self.mode == 'update':
                self.esp = self.probe.read_esp()
            self.send(self.wifi(networks=self.scan()))
            return
        except Exception as error:
            self.fail(self.active_step(), error)
            return
        self.progress.finish()
        self.show_progress()
        if self.mode == 'restore-android' and self.installer.android == 'b':
            note = 'slot-b'
        else:
            note = self.installer.boot_note or ('memory' if memory_check.doubtful else None)
        # The interface sends reboot when its countdown ends or the button is pressed; no countdown over a note to read.
        reboot_delay = 0 if note else (3 if self.mode == 'update-installer' else REBOOT_SECONDS)
        self.send(dict(screen='done', mode=self.mode, reboot_in=reboot_delay,
                       reserved=self.reserved(self.installer.args.layout), note=note))

    def active_step(self):
        if self.progress is None:
            return 'check'
        active = [n for n in self.progress.steps if self.progress.state[n] == 'active']
        return active[-1] if active else self.progress.steps[0]

    def can_reboot_android(self):
        return self.probe is not None and self.probe.can_reboot_android()

    def kernel_report(self):
        """The kernel's last lines about the storage and memory, for the log on the ESP and a report: an I/O error alone does not say
        which command failed, or how. The seconds since the start date them."""
        try:
            up, _, text = self.probe.channel.run('cut -d " " -f 1 /proc/uptime; dmesg', timeout=20, quiet=True).partition('\n')
            return f'KERNEL storage and memory, up {up} s\n' + '\n'.join(kernel_lines(text) or ['(no lines)'])
        except Exception as fault:
            return f'KERNEL not read: {fault}'

    def touch_report(self):
        """The touch screen's lines: somebody who got here with the keys may not say that it does not work."""
        try:
            return tablet_log.touch(self.probe.path, self.probe.channel.run('dmesg', timeout=20, quiet=True))
        except Exception as fault:
            return f'TOUCH not read: {fault}'

    def fail(self, step, error):
        self.report(self.touch_report())
        self.report(self.kernel_report())   # before the error, which stays the end of the log the screen shows
        self.report('ERROR ' + ''.join(traceback.format_exception(error)))
        self.report(stopped_by(step, error))
        try:
            self.flush_log()
        except Exception as cleanup:
            self.report(f'Could not restore read-only access: {cleanup}')
            error = cleanup
        self.problem_detail = str(error) or type(error).__name__
        detail = ' '.join(self.problem_detail.split())[:MAX_ERROR_DETAIL] or type(error).__name__
        tail = redact_log_tail(self.log.text())
        self.send(dict(screen='error', step=step, detail=detail, reason=short_reason(step, error, self.uptime()), log=tablet.LOG if self.esp_ready else None,
                       can_reboot_android=bool(self.can_reboot_android()), log_tail=tail or None,
                       **({'feedback': 'ready'} if self.can_send_feedback() else {})))

    # The one thing this program sends to us: this log, when the user presses 提交反馈 on the error screen.

    def can_send_feedback(self):
        try:
            return bool(feedback.endpoint()) and self.online()
        except Exception as error:
            self.report(f'Feedback: {error}')
            return False

    def start_feedback(self):
        # Freeze the inputs under turn. Back, retry and a different network can all follow immediately.
        problem = dict(self.problem, feedback='sending')
        known = self.masks()
        device = next((m['device'] for m in self.history if m['screen'] == 'welcome'), {})
        meta = dict(source='installer', category='install', failed_step=problem['step'], crash_headlines=[self.problem_detail], note='',
                    piano_version=self.release.get('version') or '', macos_build=self.release.get('macos') or '',
                    ram_tier=f"{device['ram_gb']}GB" if device else '', storage_tier=f"{device['disk_gb']}GB" if device else '')
        args = (problem, self.log.text(), meta, known, self.probe, urllib.request.getproxies())
        self.send(problem)
        self.sender = threading.Thread(target=self.send_feedback, args=args, daemon=True)
        self.sender.start()

    def send_feedback(self, problem, log, meta, known, probe, proxies):
        sent = False
        try:
            text = log   # a serial number may occur once with its key and once bare
            with contextlib.suppress(AttributeError, OSError, TypeError):
                text += '\n' + probe.path('/proc/cmdline').read_text()
            known.extend((serial, '<SERIAL>') for serial in set(re.findall(r'serialno=([^\s"\']+)', text)))
            sent = feedback.send(feedback.endpoint(), *feedback.bundle(log, meta, known), proxies=proxies)
        except Exception as error:
            self.report(f'Feedback was not sent: {error}')
        with self.turn:
            if self.problem is problem:   # the user may have gone on
                self.send(dict(problem, feedback='sent' if sent else 'failed'))

    # Actions from the interface.

    def handle(self, action):
        self.guarded(self.dispatch, action)

    def guarded(self, act, *args):
        # A fault in any action ends on the error screen, not a frozen one with the interface gone.
        with self.turn:
            try:
                act(*args)
            except Exception as error:
                self.fail(self.active_step(), error)

    def dispatch(self, action):
        self.mark()
        kind = action.get('action')
        self.report('ACTION ' + kind)
        if self.worker and self.worker.is_alive() and kind != 'lang':
            if kind == 'change_network' and self.active_step() == 'download':
                self.network_change.set()
            return
        screen = (self.current() or {}).get('screen')
        if kind == 'lang':
            # The interface switches by itself; the language goes into the log only.
            self.lang = action.get('value', self.lang)
            return
        if self.yield_to_host():
            return
        self.checking = None   # any other action leaves the welcome screen, or asks anew
        if kind not in ('wifi_scan', 'wifi_connect'):
            self.waiting = None
        if kind == 'default_system' and screen == 'welcome':
            boot = (self.current()['installed'] or {}).get('boot')
            target = action.get('value')
            if boot and target in boot['systems'] and target != boot['default']:
                self.history.clear()   # Retry must re-read the menu even if unmount failed after the rename.
                with contextlib.redirect_stdout(self.log):
                    self.probe.set_default_system(target)
                    self.esp = self.probe.read_esp()
                if self.esp.get('default') != target:
                    raise RuntimeError('Could not verify the default system on the ESP')
                self.send(self.welcome(saved=True))
        elif kind == 'check_update' and screen == 'welcome':
            self.mode = 'check-update'
            self.change = self.target_release = None
            if self.online():
                self.check_for_update()
            else:
                self.send(self.wifi(networks=self.scan()))
        elif kind == 'change_network' and screen == 'welcome':
            # The release check found no way to GitHub, or the user wants another network before it: the Wi-Fi screen,
            # then back here; the check runs again on its own once a network is chosen.
            self.mode = 'check-update'
            self.send(self.wifi(networks=self.scan()))
        elif kind == 'mode' and screen == 'welcome':
            self.mode = action['value']
            self.change = self.target_release = None
            self.account = {}
            self.layout, self.sizes = None, {}
            self._refresh_shared_policy()
            if self.mode in ('install', 'reinstall-macos'):
                self.send(self.layouts())
            elif self.mode == 'update':
                self.change = self.probe.new_macos()
                self.layout = self.probe.installed_layout()
                self.send(self.wifi(networks=self.scan()) if self.needs_network() and not self.online() else self.confirm())
            else:
                self.send(self.confirm())
        elif kind == 'layout' and screen == 'layouts':
            self.layout, self.sizes = action['id'], action.get('sizes') or {}
            self.region = action.get('region', self.region)
            self.history[-1] = self.layouts()   # what Back shows
            self.send(dict(screen='account', error=None))
        elif kind in ('account', 'default_account') and screen == 'account':
            self.account = {}
            if kind == 'account':
                user, password = action['user'], action['password']
                fault = account_seed.account_fault(user, password) or (password != action['confirm'] and 'password')
                if fault:
                    self.send(dict(screen='account', error=fault))
                    return
                self.account = dict(user=user, password=password)
            # Back from the next screen shows the fields, not a fault that has been corrected.
            self.history[-1] = dict(screen='account', error=None)
            self.send(self.wifi(networks=self.scan()) if self.needs_network() and not self.online() else self.confirm())
        elif kind == 'wifi_scan' and screen == 'wifi':
            self.send(self.wifi(networks=self.scan()))
        elif kind == 'wifi_connect' and screen == 'wifi':
            self.connect(action['ssid'], action.get('psk', ''), action.get('proxy', ''))
        elif kind == 'toggle_shared' and screen == 'confirm':
            if self.shared_policy and self.shared_policy.get('can_merge'):
                self.keep_shared = not bool(self.keep_shared)
                self.send(self.confirm())
        elif kind == 'confirm' and screen == 'confirm':
            if isinstance(action.get('keep_shared'), bool):
                self.keep_shared = action['keep_shared']
            self.network_change.clear()
            self.worker = threading.Thread(target=self.run, daemon=True)
            self.worker.start()
        elif kind == 'feedback':
            if self.problem and self.problem.get('feedback') in ('ready', 'failed'):
                self.start_feedback()
            elif self.problem and self.problem.get('feedback') == 'offline':
                page = self.problem
                self.send(self.wifi(networks=self.scan()))
                self.waiting = page
        elif kind in ('back', 'retry'):
            self.back()
        elif kind == 'reboot_android' and not self.stopping:
            with contextlib.redirect_stdout(self.log):
                self.probe.reboot_to_android()
            self.stopping = True
            self.reboot_command('reboot')
        elif kind in ('reboot', 'poweroff') and not self.stopping:
            # The countdown and the button may both send it: the first one counts.
            self.stopping = True
            set_active = kind == 'reboot' and self.current() and self.current().get('note') in ('slot-b', 'inactive')
            self.reboot_command('reboot-bootloader' if set_active else kind)

    def back(self):
        """From an error, the screen before it; elsewhere, the screen before this one."""
        if not self.history:
            self.start()
            return
        if self.history and self.history[-1]['screen'] in ('confirm',) and self.progress is not None:
            self.progress = None
            if self.mode == 'update':
                self.change = self.probe.new_macos()   # none is left once the new system was committed
                self.esp = self.probe.read_esp()
            if self.needs_network() and not self.online():
                self.history.pop()   # the confirmation, which follows the Wi-Fi screen
                self.send(self.wifi(networks=self.scan()))
            else:
                self.send(self.confirm())
            return
        if len(self.history) > 1:
            self.history.pop()
        self.resend()

    def cache_check(self, name, **options):
        """assembly.offline_ready or missing_bytes for this tablet and mode; None when it cannot be told."""
        if self.probe is None:
            return None
        try:
            module = self.probe.assembly()
        except Exception:
            return None
        checker = module.get(name) if isinstance(module, dict) else getattr(module, name, None)
        if not callable(checker):
            return None
        esp = getattr(self, 'esp', None) or {}
        sums = self.probe.path('/opt/piano/prebuilt.sha256')
        try:
            return checker(
                self.mode,
                esp_has_env=bool(esp.get('environment')),
                adopted_system=bool(esp.get('adopted')),
                change=bool(self.change),
                sums=sums,
                **options,
            )
        except Exception as error:
            self.report(f'Offline cache probe skipped: {error}')
            return None

    def offline_ready(self):
        return self.cache_check('offline_ready') is True

    def needs_network(self):
        if self.mode == 'restore-android':
            return False
        return not self.offline_ready()


def main(ended=None):
    release = json.loads(RELEASE.read_text()) if RELEASE.is_file() else {}
    ui = subprocess.Popen([UI], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)

    def send(line):
        ui.stdin.write(line + '\n')
        ui.stdin.flush()

    server = Server(send, release=release, ended=ended)
    server.start()
    threading.Thread(target=server.watch_host, daemon=True).start()
    threading.Thread(target=server.watch_host_handoff, daemon=True).start()
    for line in ui.stdout:
        try:
            action = json.loads(line)
        except json.JSONDecodeError:
            server.report('Unreadable message from the interface')
            continue
        server.handle(action)
    sys.exit(ui.wait())


if __name__ == '__main__':
    main()
