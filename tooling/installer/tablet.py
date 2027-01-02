# SPDX-License-Identifier: BSD-2-Clause-Patent AND GPL-2.0-only
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/tablet.py (BSD-2-Clause-Patent) and
# the steps it takes from tools/installer/main.py, the installer on a computer (GPL-2.0-only; from onepluspad-2pro-mainline
# 0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf, tools/install.py).
# Changed: one class, since this repository's installer on a computer is another program (tooling/persist); the installer environment on the
# ESP is environment.py; the ESP has a payload folder for each version instead of BOOT.BIN and BOOT.PREV.BIN; the volumes, their
# commit and its recovery are tooling/persist/volumes; macOS's own updater installs this repository's programs from Shared.
"""The four transactions of the installer that runs on the tablet: install, reinstall macOS (Android and Linux kept), update to this version
(the data kept, and macOS too when it is this version's) and restore Android.

- The backup (GPT, A-slot boot, init_boot and vendor_boot) and the resume state live in EFI/UniXNU/Installer/ on the ESP; nothing is
  written before the GPT changes, so the state starts there.
- Nothing is trial-booted: boot_a is written once, last, sealed with the AVB boot version of the boot_a ABL accepts now; a reset before
  then starts what boot_a held, and the installer, started again, carries on from the state on the ESP.
- The system disk is assembled in place in the macOS partition, or for an update to another macOS beside the installed one, in blocks
  its container has free.
"""
import argparse
from contextlib import contextmanager
from dataclasses import asdict, replace
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import shlex
import shutil
import struct
import tarfile
import sys
import tempfile
import threading
import time
import tomllib

import account_recipe
import adopted
import board
import boot_slot
import device_tree
import environment
from environment import DIR, Environment
import fingerprint
import identity
from layout import ALIGN, CFG, ESP_NAME, GIB, LAYOUT_SYSTEMS, LINUX_NAME, MACOS_NAME, MIB, NVRAM_NAME, SECTOR, SHARED_NAME, \
    TYPES, WINDOWS_NAME, Partition, Refusal, Table, commands, mkfs_esp, need, note, parse, plan, plan_merge_shared, pool, shares, show, \
    stock, unknown_parts, validate, with_nvram
from local import LocalFastboot, LocalSerial, kernel_name, read_uevent
import macos_release
import memory_check
import menu_config
from network import parse_version
import off_charge
import mipps_keys
import panel_numbers
import sensors
import slots
import speaker_tuning
import stock_firmware

REPO = board.REPO
TRIPLET = ('boot_a', 'init_boot_a', 'vendor_boot_a')
BACKUP, SAVED = environment.KEEP
STATE = DIR + '/state.json'
LOG = DIR + '/install.log'
GEAR = DIR + '/ddr-gear.txt'   # memory_check.settled in MHz, until an installation is finished: the next run begins with it
RECORD_MOUNT = '/run/record-esp'   # the ESP for record(), while the transaction does not have it mounted
MENU = menu_config.MENU
MENU_KEYBOARD = 'EFI/UniXNU/firmware/PianoKeyboard/MCU_Upgrade.bin'   # where the start menu looks (firmware/bootmenu/pogo_uefi_platform.h)
SCAN = 'EFI/UniXNU/scan'
ESP_UPDATES = 'EFI/UniXNU/Update'   # on hidden ESP: primary userland update handoff (v1.2.0+)
ESP_CACHE = 'EFI/UniXNU/Cache'      # on hidden ESP: the release staged before the reboot, deleted after apply but for uefi/
UPDATES = 'piano-update'            # legacy Shared bridge for v1.0.0 / v1.1.0 -> v1.2.0 direct upgrades
ESP_MOUNT, SHARED_MOUNT, LINUX_MOUNT = '/run/setup-esp', '/run/setup-shared', '/run/setup-linux'
LINUX_SWITCH_ARCHIVE = 'var/lib/piano/switch/android'
UPDATE_DOWNLOADS = '/run/piano/update-downloads'
WRITTEN = frozenset({*TYPES, 'metadata'})   # the partitions of the disk with super that are erased, formatted or flashed, by name
TABLE_BEFORE = '/run/piano/table-before.gpt'   # sgdisk's copy, to put back the table when the kernel does not take the new one
HOOK_TOOL = Path(__file__).resolve().with_name('boot-hook.py')
ASSEMBLY = Path(__file__).resolve().with_name('assembly.py')
INSTALLER_MARK = b'piano.installer=1'   # on the installation environment's kernel command line
# Whatever an earlier installation left in RAM-only work that a resumed one still needs, kept beside the state.
SAVED_FILES = ('identity.toml', 'sensors/piano-sensors.pack', 'kept/unixnu.toml')
MIN_BATTERY = 30
MODES = ('update', 'reinstall-macos', 'install', 'restore-android', 'update-installer')
RELEASE = Path('/opt/piano/release.json')
PAGE = 4096
STOCK_SHARED_MAX_BYTES = 8 * GIB
MAX_SHARED_MIGRATE_BYTES = 256 * MIB
SHARED_MIGRATED_TAR = 'shared-migrated.tar'
SYSTEM_SHARED_ENTRIES = frozenset({
    'piano-update', 'piano-rc-stage', 'piano-cache', '.Spotlight-V100', '.fseventsd', '.Trashes',
    '.TemporaryItems', '.DocumentRevisions-V100', '.PKInstallSandboxManager-SystemSoftware',
    '.HFS+ Private Directory Data\r', '.journal', '.journal_info_block', '.DS_Store', '.kind',
})

# setup_server.fail() shows up to 420 characters on the error screen.
# Every system update of Android goes to the slot that is not running (update_engine, GetTargetSlot): from B, any of them moves it to A.
# ON_B: slot A was made active by hand, so the error screen has no button that starts slot B.
ON_B = (
    '澎湃 OS 在 B 槽，活动槽却是 A（未写入任何数据）。保留双系统：在电脑运行 fastboot --set-active=b && fastboot reboot，'
    '在「系统更新」装一次官方更新就会换到 A 槽；没有更新才本地刷完整包。更新后在桌面等 5 分钟再安装。或只装 macOS。 / '
    'Android is in slot B, but A is active (nothing written). To keep it, on a computer: '
    'fastboot --set-active=b && fastboot reboot. Any update in Updater moves it to slot A; '
    'if none is offered, use the full ROM. Wait 5 min on the desktop, install again. Or choose macOS only.'
)
# {zh} and {en} are one of WAYS_BACK: the messages below name the button only when the error screen shows it.
UPDATING = (
    'HyperOS 系统更新尚未合并完（部分仍在 userdata，未写入任何数据）：请{zh}，'
    '进入澎湃桌面解锁亮屏等待 3–5 分钟（让后台更新合并落盘，可在「设置 → 我的设备 → 澎湃 OS」确认无待处理更新）'
    '后再重新进入安装器。 / '
    'Android has not finished a system update on userdata (nothing written): {en}, '
    'unlock and keep the screen awake for 3-5 min until merging finishes, then try again.'
)
UPDATING_SNAPSHOTTED_TO_A = (
    'HyperOS 更新已写入待启动快照，尚未首次进入 A 槽完成合并（未写入任何数据）：请{zh}，'
    '进入澎湃桌面解锁亮屏等待 3–5 分钟（可在「设置 → 我的设备 → 澎湃 OS」确认无待处理更新）后再重新进入安装器。 / '
    'Android has not finished a system update targeting slot A (nothing written): {en}, '
    'unlock and keep the screen awake for 3-5 min so slot A finishes merging, then try again.'
)
UPDATING_WITHOUT_ANDROID = (
    '澎湃 OS 有未合并完的系统更新，但平板当前的布局不含 Android，userdata 上的更新数据已不在，无法继续合并（本次未写入任何数据）：'
    '请返回选择不含 Android 的布局；要装双系统，请先线刷澎湃 OS 官方完整包（勿选 lock）并进入一次桌面。 / '
    'An Android update never finished, and the installed layout has no Android to finish it (nothing written): '
    'choose a layout without Android, or flash the stock full ROM (never lock) and start it once before a dual boot.'
)
ACTIVE_B_SNAPSHOTTED_FROM_A = (
    '澎湃 OS 后台下载了待重启更新并将活动槽位切到了 B（未写入任何数据）：请进 fastboot 运行 '
    'fastboot --set-active=a && fastboot reboot 回到 A 槽（自动取消未启动的 B 槽快照）后再试；'
    '或先完成更新并在系统更新本地刷入完整包移回 A 槽。 / '
    'Only active slot A is supported (pending HyperOS OTA switched active slot to B; nothing written): '
    'run fastboot --set-active=a && fastboot reboot to return to A (dropping the B snapshot), '
    'or finish updating and flash full ROM to A.'
)
ACTIVE_B_ANDROID_A = (
    '当前活动槽位为 B，但澎湃 OS 位于 A 槽（未写入任何数据）：请进 fastboot 运行 '
    'fastboot --set-active=a 切回 A 槽后再启动安装器。 / '
    'Only active slot A is supported (HyperOS is in slot A; nothing written): '
    'run fastboot --set-active=a in fastboot, then boot the installer again.'
)
# No --set-active here: the merge is rewriting super, which both slots share.
ACTIVE_B_UPDATING = (
    '当前活动槽位为 B，且澎湃 OS 系统更新尚未合并完（未写入任何数据）：合并完成前请勿切换活动槽位；请{zh}，'
    '解锁亮屏等待 3–5 分钟至更新完成，再在「系统更新」本地刷入完整包移至 A 槽后重试。 / '
    'Only active slot A is supported, and an Android update is still merging (nothing written): '
    'do not switch slots yet; {en}, keep it unlocked for 3-5 min until the update finishes, '
    'then install the full ROM locally in Updater to move to slot A.'
)
ACTIVE_B_UNKNOWN = (
    '活动槽为 B，无法确认澎湃 OS 在哪个槽（未写入任何数据）。保留双系统：{zh}；能进入就在「系统更新」装一次官方更新，会换到 A 槽，'
    '没有更新才本地刷完整包。更新后在桌面等 5 分钟再安装。只装 macOS：安装脚本加 --fix-slot-a。 / '
    'Slot B is active; HyperOS slot unknown (nothing written): {en}; any update in Updater moves it to slot A; '
    'if none is offered, use the full ROM. Wait 5 min on the desktop, install again. '
    'macOS only: install script with --fix-slot-a.'
)
ACTIVE_B = (
    '活动槽为 B，澎湃 OS 位于 B 槽（未写入任何数据）。保留双系统：{zh}，在「系统更新」装一次官方更新，会换到 A 槽，'
    '没有更新才本地刷完整包。更新后在桌面等 5 分钟再安装。只装 macOS：安装脚本加 --fix-slot-a。 / '
    'HyperOS is in slot B (nothing written). To keep it: {en}; any update in Updater moves it to slot A; '
    'if none is offered, use the full ROM. Wait 5 min on the desktop, install again. '
    'macOS only: install script with --fix-slot-a.'
)
# How to start the Android of the active slot from the error screen, by what is there; {slot} is that slot.
WAYS_BACK = {
    'button': ('直接点击下方「重启到澎湃 OS」', 'tap "Reboot to Android"'),
    'power': ('点击「关机」后按电源键开机', 'tap "Power off", turn the tablet on again'),
    'boot': ('用 fastboot 刷回同版本原厂 boot_{slot} 后重启', 'flash the stock boot_{slot} image and reboot'),
}
UPDATING_AFTER_ERASE = (
    '上次中断的旧版安装已清空 userdata，当时未合并完的澎湃 OS 更新无法继续：请先尝试重启进入澎湃 OS；'
    '若无法进入，请返回选择「仅安装 macOS」，或线刷澎湃 OS 官方完整包（勿选 lock）后再装双系统。 / '
    'Earlier interrupted install erased userdata during an unmerged Android OTA: '
    'try booting Android; if it cannot start, choose macOS-only or flash stock full ROM (never lock).'
)
UNFINISHED = (
    'Android has not finished a system update, and this erases the part of it on userdata: '
    'Android will not start again until its full package has been flashed'
)
NOT_THE_ENVIRONMENT = (
    '当前系统不是本项目的安装环境（未写入任何数据）：请用发布包里的 install.cmd / install.sh 重新启动安装器。 / '
    'This is not the installation environment (nothing was written): start the installer again with install.cmd or install.sh '
    'of the release'
)
WRONG_TABLET = (
    '这台设备不是小米平板 8 Pro（piano）（未写入任何数据）：本安装器只支持这一款，请重启退出。 / '
    'This is not a Xiaomi Pad 8 Pro (piano) (nothing was written): the installer supports no other tablet; restart to leave'
)
GPT_CHANGED = ('分区表在检查之后变了（安装程序还没有改分区表）：请关机后重新启动安装程序再试 / '
               'The partition table changed after the check (the installer has not written it yet): power off, start the installer again '
               'and retry')
GPT_WRITTEN_WRONG = ('写入的分区表读回后与计划不一致，安装已停止：请不要拔线，直接重新运行安装程序；仍然出现时，用官方完整线刷包恢复澎湃 OS（切勿选择 lock） / '
                     'The partition table that was written reads back differently, and the installation stopped: start the installer again; '
                     'if this comes back, flash the official full HyperOS package (never "lock")')
NO_BACKUP = ('EFI 分区里没有原始安卓的备份（未写入任何数据）：请刷官方完整包恢复澎湃 OS（切勿选择 lock） / The ESP holds no backup of the original '
             'Android (nothing was written): flash the official full HyperOS package (never "lock")')
NOT_FROM_BACKUP = ('{0}（未写入任何数据）：请刷官方完整包恢复澎湃 OS（切勿选择 lock） / {1} (nothing was written): flash the official full HyperOS '
                   'package (never "lock")')
NO_IDENTITY = ('EFI 分区里没有可读的本机标识，更新和重装都要靠它保留你的钥匙串（未写入任何数据）：请先在 macOS 里备份文件，再选择“安装”（会清空 macOS） / '
               'The EFI volume holds no readable identity of this tablet, which an update and a reinstallation keep (nothing was written). '
               'Back up your files in macOS, then choose install, which erases macOS')
STORAGE_IN_USE = (
    '平板存储仍被上一次操作占用（本次未写入任何数据）：请关机后重新启动安装器再试。 / '
    'The storage is still in use by an earlier step (nothing was written this time): power off, start the installer again and retry'
)
DISK_HELD = (
    '平板存储正被占用，系统内核无法换用新的分区表，安装已在清除数据之前停止（分区表和你的数据都没有改动）：请关机后重新启动安装器再试。 / '
    'The storage is in use, so the kernel cannot take the new partition table, and the installation stopped before erasing anything '
    '(the partition table and your data are unchanged): power off, start the installer again and retry'
)
NO_ANDROID_KERNEL = (
    '未在平板（boot_a / boot_b / ESP）检测到任何澎湃 OS 启动内核（未写入任何数据）：'
    '请返回并关闭 Android 选项以直接安装纯 macOS（或多系统），或先刷回澎湃 OS 原厂 boot.img 再装双系统。 / '
    'No Android kernel found on boot_a/boot_b/ESP: choose a layout without Android (macos), '
    'or restore the stock boot image first'
)


def digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fields(path):
    """The object a JSON file on the ESP holds, {} when there is none or it is not one."""
    try:
        value = json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return {}
    return value if isinstance(value, dict) else {}


def attribute(path):
    """A sysfs attribute's text, '' where it cannot be read: qcom_battmgr's reads fail with EAGAIN while the ADSP is
    down, which Python's buffered reader turns into a TypeError."""
    try:
        fd = os.open(path, os.O_RDONLY)
        try:
            return os.read(fd, 4096).decode().strip()
        finally:
            os.close(fd)
    except OSError:
        return ''


class Events:
    """What the setup server shows; the transactions call it as they go."""

    def report(self, text):
        print(text, flush=True)

    def step(self, name):
        pass

    def transferred(self, name, done, total):
        pass

    def status(self, key, done=0, total=None, unit=None):
        pass


class TabletInstaller(Environment):
    boot_note = None   # boot_slot.request()'s
    replaces_backup = False   # whether backup() found an Android newer than the ESP's backup
    active_slot = 'a'
    android = 'a'
    wanted = '-'
    vab = 'none'
    slot_whole = ''
    slots_line = ''

    def __init__(self, mode, layout=None, region=None, shell=None, fastboot=None, work=None, events=None,
                 assembly=None, account=None, target_release=None, sizes=None, auto_continue=None, keep_shared=None):
        """SIZES: the GiB of the systems and Shared an installation makes, where they are not the default."""
        need(mode in MODES, f'Unknown mode {mode}')
        self.channel = shell or LocalSerial()
        self.events = events or Events()
        self.fb = fastboot or LocalFastboot(self.channel, CFG['disk'], self.events.status)
        self.mode, self.region, self.account = mode, region, account or {}
        self.target_release = target_release
        self.auto_continue = auto_continue
        self.keep_shared = keep_shared
        self._legacy_esp_shared_bridge = self.shared_needed = False
        self.assembly_module = assembly
        self.outputs = {}
        self.state = {}
        self.resumed = False
        self.esp_stays = False
        self.esp_checked = False
        self.finished = False
        # record() writes from another thread. ESP_TURN is held while the ESP is mounted, unmounted and written by it.
        self.esp_turn = threading.RLock()
        self.esp_root, self.esp_mounts = None, 0   # where a transaction has it mounted for writing; its mounts of any kind
        self.record_alone = False   # whether record() may mount it itself: only where nothing else wants the ESP or the partition table
        serial = self.fb.variable('serialno')
        self._own_work = work is None
        if work is None:
            run_dir = self.channel.path('/run')
            run_dir.mkdir(parents=True, exist_ok=True)
            self.work = Path(tempfile.mkdtemp(prefix='piano-installer-', dir=run_dir))
        else:
            self.work = Path(work)
        try:
            self.args = argparse.Namespace(serial=serial, layout=layout, sizes=dict(sizes or {}), android_backup=None)
            self.work.mkdir(parents=True, exist_ok=True)
            self.download_dir = self.work / 'downloads'
        except Exception:
            if self._own_work:
                shutil.rmtree(self.work, ignore_errors=True)
            raise

    def cleanup(self):
        if self._own_work:
            shutil.rmtree(self.work, ignore_errors=True)

    # What the tablet holds now.

    def connect(self):
        current_slot = self.fb.variable('current-slot')
        raw = self.channel.run('installer-device inspect')
        words = self.path('/proc/cmdline').read_text().split()
        need(INSTALLER_MARK.decode() in words, NOT_THE_ENVIRONMENT, 'environment')
        model = re.search(r'^MODEL=(.*)$', raw, re.M)
        need(model and board.COMPATIBLE in model[1].split(), WRONG_TABLET, 'tablet-model', compatible=model and model[1].strip())
        raw = self.release_mounts(raw)
        slots_line_match = re.search(r'^SLOTS (.*)$', raw, re.M)
        slot_fields = dict(item.split('=', 1) for item in slots_line_match[1].split() if '=' in item) if slots_line_match else {}
        if not {'active', 'android', 'vendor_boot_a'} <= slot_fields.keys():   # an older environment, or a check that ended early
            note('slots-line', fields='+'.join(sorted(slot_fields)))
        self.slots_line = 'SLOTS ' + slots_line_match[1].strip() if slots_line_match else f'SLOTS active={current_slot} android=unknown'
        slot_fields = {'active': current_slot, 'android': 'unknown', 'vendor_boot_a': '-', **slot_fields}
        active = slot_fields['active']
        self.active_slot = active if active != board.SLOT else current_slot
        self.android = slot_fields['android']
        self.wanted = slot_fields['vendor_boot_a']
        self.vab = slot_fields.get('vab', 'none')
        self.slot_whole = slot_fields.get('whole', '')
        self.raw = raw
        self.model = board.MODEL
        if current_slot != board.SLOT or active != board.SLOT:
            try:
                self.table = parse(raw)
                self.existing = validate(self.table)
            except ValueError:
                self.table = None
                self.existing = None
            self.events.report(self.slots_line)
            raise Refusal(self._active_slot_b_message(), 'active-slot-b', **self._slots_seen())
        self.table = parse(raw)
        self.existing = validate(self.table)
        unknown_parts(self.table)
        if self.kernel_differs(self.table):   # by partition numbers and names, the writes would go to the places of an earlier table
            stock_firmware.release(self.channel)
            left = self.kernel_differs(self.table, stock_firmware.TRIES)
            need(not left, STORAGE_IN_USE, 'kernel-table', partitions='+'.join(left))
        print(f'Model: {self.model["product"]}\nDisk: {self.table.sectors} sectors')
        show(self.table)
        self.events.report(self.slots_line)

    def release_mounts(self, raw):
        """RAW, `installer-device inspect`'s report, once nothing of the storage is mounted. A step that failed or ran into its time limit, or
        an installer that was killed (init), can leave mounts of its own: those are taken away. persist is on another disk and was mounted
        read-only: it may stay."""
        def mounted(raw):
            return re.findall(r'^/dev/(?:sd|loop|disk/)\S* (\S+)', raw.partition('\nMOUNTS\n')[2], re.M)
        if left := [point for point in mounted(raw) if point.startswith(('/run/', '/tmp/'))]:
            for point in reversed(left):
                try:
                    self.channel.run(f'umount {shlex.quote(point)}')
                except RuntimeError:
                    pass
            note('stale-mounts', points='+'.join(left))
            raw = self.channel.run('installer-device inspect')
        left = [point for point in mounted(raw) if point != '/run/persist']
        need(not left, STORAGE_IN_USE, 'storage-mounted', points='+'.join(left))
        return raw

    def path(self, name):
        return self.channel.path(name)

    def assembly(self):
        return self.assembly_module or runpy.run_path(str(ASSEMBLY))

    def power(self):
        """(battery percent or None, charging)."""
        battery, charging = None, False
        root = self.path('/sys/class/power_supply')
        for supply in sorted(root.iterdir()) if root.is_dir() else ():
            if attribute(supply / 'scope') == 'Device':   # a pen's or a keyboard's
                continue
            if attribute(supply / 'type') == 'Battery':
                capacity = attribute(supply / 'capacity')
                battery = int(capacity) if capacity else battery
                charging = charging or attribute(supply / 'status') in ('Charging', 'Full')
            elif attribute(supply / 'online') == '1':
                charging = True
        return battery, charging

    def check_power(self):
        battery, charging = self.power()
        need(battery is None or battery >= MIN_BATTERY or charging,
             f'电量 {battery}% 且未在充电（本次未写入任何数据）：请接上充电器后重试（不接充电器时至少需要 {MIN_BATTERY}%）。 / '
             f'Battery at {battery}% and not charging (nothing was written this time): connect a charger and try again '
             f'(at least {MIN_BATTERY}% without one)', 'battery', percent=battery)

    def device(self, name, table=None):
        return CFG['disk'] + str((table or self.table).part(name).number)

    def has_esp(self, table=None):
        tbl = table or getattr(self, 'table', None)
        return bool(tbl and tbl.has(ESP_NAME))

    @contextmanager
    def mounted(self, device, point, kind, options):
        self.channel.run(f'mkdir -p {point}; mount -t {kind} {options} {device} {point}')
        try:
            yield self.path(point)
        finally:
            self.channel.run(f'sync; umount {point}')

    def open_esp(self, device):
        """Repair the FAT once, before the first writable mount. A power cut can leave damage that only shows up during a write."""
        self.channel.run('blockdev --setrw ' + CFG['disk'])
        if self.esp_checked:
            return
        # The kernel must see the planned ESP here. An exclusive open excludes mounted filesystems during repair.
        need(self.path(self.fb.device(ESP_NAME)).samefile(self.path(device)),
             'EFI 分区与内核看到的不一致：请关机后重新启动安装程序再试 / The kernel sees the ESP on another partition: power off, start the '
             'installer again and retry', 'esp-device')
        claim = os.open(self.path(device), os.O_RDONLY | os.O_EXCL)
        try:
            # fsck.fat returns 1 when it corrected errors.
            print(self.channel.run(f'fsck.fat -a {device} || [ $? -eq 1 ]'), flush=True)
        finally:
            os.close(claim)
        self.esp_checked = True

    def need_writable(self, root):
        if os.statvfs(root).f_flag & os.ST_RDONLY:
            raise RuntimeError('EFI 分区变成只读，写不进去：请关机后重新启动安装程序再试 / ESP is read-only: power off, start the installer '
                               'again and retry. The kernel logged: ' +
                               self.channel.run("dmesg | grep -E 'FAT-fs|I/O error' | tail -n 3 || true"))

    @contextmanager
    def esp(self, write=False, table=None):
        """BusyBox can silently fall back to read-only with -o rw. Require -w and keep directory changes synchronous."""
        device = self.device(ESP_NAME, table)
        if write:
            self.open_esp(device)
        with self.shown(self.mounted(device, ESP_MOUNT, 'vfat', '-w -o dirsync' if write else '-o ro'), write) as root:
            if write:
                self.need_writable(root)
            try:
                yield root
            finally:
                if write:
                    self.need_writable(root)   # include the kernel's reason if FAT turned read-only during use

    @contextmanager
    def shown(self, mount, write):
        """MOUNT of the ESP, made and undone while record() is not at it."""
        with self.esp_turn:
            root, outer = mount.__enter__(), self.esp_root
            self.esp_root, self.esp_mounts = root if write else None, self.esp_mounts + 1
        try:
            yield root
        finally:
            with self.esp_turn:
                self.esp_root, self.esp_mounts = outer, self.esp_mounts - 1
                mount.__exit__(*sys.exc_info())

    def record(self, data):
        """Put DATA in the log on the ESP while a transaction runs, from any thread. Returns False where the ESP cannot take it now."""
        with self.esp_turn:
            if self.esp_root is not None:
                return self.write_record(self.esp_root, data)
            if self.esp_mounts or not self.record_alone or not self.esp_checked:
                return False
            self.channel.run(f'mkdir -p {RECORD_MOUNT} && mount -t vfat -w -o dirsync {self.device(ESP_NAME)} {RECORD_MOUNT}', quiet=True)
            try:
                return self.write_record(self.path(RECORD_MOUNT), data)
            finally:
                self.channel.run('umount ' + RECORD_MOUNT, quiet=True)   # no sync: it would wait for gigabytes of the system disk

    def records(self, data):
        """{path on the ESP: content} of what a run that is not finished leaves there: DATA, its log, and the gear its memory test settled at."""
        gear = {GEAR: f'{memory_check.settled}\n'.encode()} if memory_check.settled and not self.finished else {}
        return {LOG: data, **gear}

    def write_record(self, root, data):
        if not (root / DIR).is_dir():
            return False
        for rel, content in self.records(data).items():
            target = root / rel
            staged = target.with_name(target.name + '.NEW')
            with staged.open('wb') as out:
                out.write(content)
                out.flush()
                os.fsync(out.fileno())
            staged.replace(target)
        return True

    def last_log(self):
        """The log the last run left on the ESP, '' where there is none."""
        if not self.has_esp():
            return ''
        try:
            with self.esp() as root:
                return (root / LOG).read_text(errors='replace') if (root / LOG).is_file() else ''
        except (OSError, RuntimeError):
            return ''

    def last_console(self):
        """The kernel's console of the start before this one, as pstore kept it, or None when that was not this environment: HyperOS uses
        the same memory, so a start of it in between leaves its own there."""
        for path in sorted(self.path('/sys/fs/pstore').glob('console-ramoops*')):
            try:
                text = path.read_text(errors='replace')
            except OSError:
                continue
            if 'piano.installer=1' in text:
                return text
        return None

    def shared(self, table=None):
        """Shared, writable: a volume macOS did not put away cleanly mounts read-only until it is checked."""
        self.channel.run('blockdev --setrw ' + CFG['disk'])
        device = self.device(SHARED_NAME, table)
        self.channel.run(f'fsck.hfsplus -p {device} || :')
        return self.mounted(device, SHARED_MOUNT, 'hfsplus', '-o rw,umask=022')

    @contextmanager
    def shared_ro(self, table=None):
        """Read-only Shared mount without touching disk write flags or sync counts."""
        device = self.device(SHARED_NAME, table)
        mounted_kind = None
        for kind in ('hfsplus', 'exfat', 'vfat'):
            try:
                self.channel.run(f'mkdir -p {SHARED_MOUNT}; mount -t {kind} -o ro {device} {SHARED_MOUNT}')
                mounted_kind = kind
                break
            except Exception:
                continue
        if mounted_kind is None:
            raise RuntimeError(f'Could not mount {device} read-only')
        try:
            yield self.path(SHARED_MOUNT)
        finally:
            self.channel.run(f'umount {SHARED_MOUNT}')

    @staticmethod
    def _collect_shared_user_files(sroot):
        """Return [(rel_posix, path, size)] of non-system user files inside mounted Shared root SROOT."""
        found = []
        try:
            top_entries = sorted(sroot.iterdir(), key=lambda p: p.name)
        except OSError:
            return found
        for entry in top_entries:
            if entry.name in SYSTEM_SHARED_ENTRIES or entry.name.startswith('._'):
                continue
            if entry.is_symlink() or entry.is_file():
                st = entry.lstat()
                found.append((entry.name, entry, st.st_size))
            elif entry.is_dir():
                for sub in sorted(entry.rglob('*')):
                    if sub.name == '.DS_Store' or sub.name.startswith('._'):
                        continue
                    if sub.is_symlink() or sub.is_file():
                        st = sub.lstat()
                        found.append((sub.relative_to(sroot).as_posix(), sub, st.st_size))
        return found

    def inspect_shared_policy(self, mode=None, table=None):
        """Inspect existing shared_data and determine whether it can be merged and whether keep_shared defaults True/False:
        - Empty stock <= 8 GiB shared_data on a mergeable layout defaults to keep_shared=False (reclaim & merge).
        - Custom > 8 GiB shared_data (e.g. 165/275 GB), any user files, or custom/unmergeable layouts default to keep_shared=True."""
        tbl = table or self.table
        eff_mode = mode or self.mode
        if not tbl.has(SHARED_NAME):
            return dict(present=False, can_merge=False, default_keep=False, merge_into=None, gib=0,
                        mount_ok=False, has_user_files=False, user_bytes=0, reason='shared_data is absent', plan=None)
        shared_part = tbl.part(SHARED_NAME)
        gib = shared_part.size // GIB
        merge_plan = plan_merge_shared(tbl)
        can_merge = bool(merge_plan['can_merge'])
        reason = merge_plan['reason']
        if can_merge and eff_mode == 'update' and merge_plan['merge_into'] == MACOS_NAME:
            store_rec = None
            if self.has_esp(tbl):
                try:
                    with self.esp(table=tbl) as root:
                        store_rec = fields(root / SCAN / 'disk.json').get('store')
                except Exception:
                    store_rec = None
            if not isinstance(store_rec, dict) or not store_rec.get('pages') or not store_rec.get('bound_lba'):
                can_merge = False
                reason = 'installed macOS has no expandable store record on ESP; keep Shared or reinstall macOS'
            else:
                sd = self.assembly()['system_disk']
                old_pages = int(store_rec['pages'])
                new_pages = old_pages + int(merge_plan['delta_blocks'])
                d_bitmap = sd.bitmap_blocks(new_pages) - sd.bitmap_blocks(old_pages)
                new_bound = int(store_rec['bound_lba']) - d_bitmap
                if new_bound < merge_plan['old_prev'].first + 1024:
                    can_merge = False
                    reason = 'macos_data front slack is too small to shift the store bitmap safely'
        mount_ok = False
        user_files = []
        try:
            with self.shared_ro(tbl) as sroot:
                mount_ok = True
                user_files = self._collect_shared_user_files(sroot)
        except Exception:
            mount_ok = False
        user_bytes = sum(sz for _, _, sz in user_files)
        has_user_files = len(user_files) > 0
        is_stock_small = shared_part.size <= STOCK_SHARED_MAX_BYTES
        default_keep = not (can_merge and is_stock_small and mount_ok and not has_user_files)
        return dict(
            present=True,
            can_merge=can_merge,
            default_keep=default_keep,
            merge_into=merge_plan['merge_into'] if can_merge else None,
            gib=gib,
            mount_ok=mount_ok,
            has_user_files=has_user_files,
            user_bytes=user_bytes,
            reason=reason,
            plan=merge_plan if can_merge else None,
        )

    def _prepare_shared_transition(self):
        """Resolve keep_shared for update / reinstall-macos: archive <= 256 MiB user files if explicit merge was requested,
        or leave shared_data 100% untouched when kept."""
        if not self.table.has(SHARED_NAME):
            return with_nvram(self.table), None
        policy = self.inspect_shared_policy(self.mode, self.table)
        want_keep = policy['default_keep'] if self.keep_shared is None else bool(self.keep_shared)
        if want_keep:
            return with_nvram(self.table), None
        keep = '未写入任何数据，请返回并选择保留 Shared', 'nothing was written, go back and choose Keep Shared'
        need(policy['can_merge'], f'Shared 分区无法安全合并（{keep[0]}） / ' +
             (policy['reason'] or 'shared_data cannot be merged safely on this partition layout') + f' ({keep[1]})', 'shared-merge')
        need(policy['mount_ok'], f'Shared 分区打不开，无法确认里面有没有你的文件（{keep[0]}） / shared_data could not be mounted read-only to '
             f'check for user files ({keep[1]})', 'shared-mount')
        need(policy['user_bytes'] <= MAX_SHARED_MIGRATE_BYTES,
             f'Shared 里有 {policy["user_bytes"] >> 20} MiB 你的文件，超过可自动搬移的 {MAX_SHARED_MIGRATE_BYTES >> 20} MiB（{keep[0]}，或先移走文件） / '
             f'Shared holds {policy["user_bytes"] >> 20} MiB of user files (> {MAX_SHARED_MIGRATE_BYTES >> 20} MiB safe migration '
             f'limit) ({keep[1]}, or move those files first)', 'shared-files', mib=policy['user_bytes'] >> 20)
        migrated_tar = self.work / SHARED_MIGRATED_TAR
        migrated_tar.unlink(missing_ok=True)
        if policy['has_user_files']:
            with self.shared_ro(self.table) as sroot:
                items = self._collect_shared_user_files(sroot)
                with tarfile.open(migrated_tar, 'w') as tar:
                    for rel, path, _ in items:
                        tar.add(path, arcname=rel, recursive=False)
        return policy['plan']['table'], policy['plan']

    def expand_macos_store_after_merge(self, merge_info):
        """Expand PersistOverlay store header, bitmap, inner 512B GPT and ESP disk.json in place after merging shared_data
        into macos_data, keeping physical page 0 at the exact same UFS LBA (zero APFS blocks moved)."""
        if not merge_info or merge_info.get('merge_into') != MACOS_NAME:
            return
        assembly = self.assembly()
        sd = assembly['system_disk']
        with self.esp() as root:
            disk_path = root / SCAN / 'disk.json'
            if not disk_path.is_file():
                return
            record = json.loads(disk_path.read_text())
        store_rec = record['store']
        old_pages = int(store_rec['pages'])
        old_bound = int(store_rec['bound_lba'])
        delta_blocks = int(merge_info['delta_blocks'])
        new_pages = old_pages + delta_blocks
        b_old = sd.bitmap_blocks(old_pages)
        b_new = sd.bitmap_blocks(new_pages)
        d_bitmap = b_new - b_old
        new_bound = old_bound - d_bitmap
        new_part = self.table.part(MACOS_NAME)
        need(new_bound >= new_part.first + 1024, 'Expanded macOS store overlaps front guard')
        old_win = assembly['store_window'](old_bound, old_pages, merge_info['old_prev'])
        new_win = assembly['store_window'](new_bound, new_pages, new_part)
        # Physical LBA of page 0 must remain 100% invariant so zero APFS data pages move!
        need(old_bound + 1 + b_old == new_bound + 1 + b_new, 'PersistOverlay page 0 LBA shifted unexpectedly')

        self.channel.run('blockdev --setrw ' + CFG['disk'])
        dev_path = self.path(self.device(MACOS_NAME))
        with dev_path.open('r+b', buffering=0) as handle:
            fd = handle.fileno()
            end_bytes = os.lseek(fd, 0, os.SEEK_END)
            if end_bytes >= old_win.offset + PAGE and os.pread(fd, 8, old_win.offset) == b'SHNGDATA':
                live_store = sd.Store(lambda blocks: old_win.read(fd, blocks), old_pages)
                need(live_store.bound_lba == old_bound, 'PersistOverlay store bound_lba mismatch')
                new_bitmap = bytearray(b_new * PAGE)
                new_bitmap[:len(live_store.bitmap)] = live_store.bitmap

                # Clear old inner backup GPT pages at tail of old logical disk (outside old main APFS container).
                old_tail_start = old_pages * PAGE - 64 * 512
                for page in sd.gpt_pages(old_pages * PAGE, old_tail_start):
                    if 0 <= page < old_pages:
                        new_bitmap[page >> 3] &= ~(1 << (page & 7))
                        new_win.write(fd, 1 + b_new + page, bytes(PAGE))

                # Update inner primary GPT pages (0..4) preserving any non-GPT sectors in page 4.
                primary_pages = {}
                for offset, chunk in sd.gpt(new_pages * PAGE):
                    if offset < 64 * 512:
                        for at in range(offset, offset + len(chunk), 512):
                            pno = at // PAGE
                            if pno not in primary_pages:
                                existing = new_win.read(fd, [1 + b_new + pno])[1 + b_new + pno] if live_store.has(pno) else bytes(PAGE)
                                primary_pages[pno] = bytearray(existing)
                            primary_pages[pno][at % PAGE:at % PAGE + 512] = chunk[at - offset:at - offset + 512]
                for pno, pbytes in sorted(primary_pages.items()):
                    new_win.write(fd, 1 + b_new + pno, bytes(pbytes))
                    new_bitmap[pno >> 3] |= 1 << (pno & 7)

                # Write new inner backup GPT pages at the expanded logical end.
                new_tail_start = new_pages * PAGE - 64 * 512
                for pno, pbytes in sorted(sd.gpt_pages(new_pages * PAGE, new_tail_start).items()):
                    new_win.write(fd, 1 + b_new + pno, bytes(pbytes))
                    new_bitmap[pno >> 3] |= 1 << (pno & 7)
                os.fsync(fd)

                # Crash-safe header transition: clear new block 0, write expanded bitmap, fsync, then write new header.
                present = sum(b.bit_count() for b in new_bitmap)
                new_win.write(fd, 0, bytes(PAGE))
                os.fsync(fd)
                new_win.write(fd, 1, bytes(new_bitmap))
                os.fsync(fd)
                new_win.write(fd, 0, sd.store_header(new_pages, present, bound_lba=new_bound))
                os.fsync(fd)

        _, main = sd.geometry(new_pages * PAGE)
        record['store'] = vars(new_win)
        if isinstance(record.get('main'), dict):
            record['main'] = dict(record['main'], offset=main[0], size=main[1])
        with self.esp(write=True) as root:
            self.put(root, SCAN + '/disk.json', (json.dumps(record, indent=2) + '\n').encode())

    def resize_linux_after_merge(self, merge_info):
        """Grow ext4 linux_rootfs online/offline when shared_data was merged into linux_rootfs."""
        if not merge_info or merge_info.get('merge_into') != LINUX_NAME:
            return
        dev = self.device(LINUX_NAME)
        fs_type = self.channel.run(f'blkid -o value -s TYPE {dev}').strip()
        if fs_type == 'ext4':
            self.channel.run('blockdev --setrw ' + CFG['disk'])
            try:   # 1: errors found and corrected. Linux works at its old size too, and resize2fs can be run in it later
                self.channel.run(f'e2fsck -pf {dev} || [ $? -eq 1 ]')
                self.channel.run(f'resize2fs {dev}')
            except RuntimeError as error:
                note('linux-not-grown', error=str(error)[-200:])

    def read_esp(self):
        """The installer's state and backup record, the installed VERSION and whether the ESP has this tablet's identity: {} without an
        ESP or one that does not mount."""
        if not self.has_esp():
            return {}
        try:
            with self.esp() as root:
                found = {}
                for key, rel in (('state', STATE), ('backup', BACKUP + '/backup.json'),
                                 ('auto_update', environment.AUTO_UPDATE)):
                    if (root / rel).is_file():
                        found[key] = fields(root / rel) or None
                if (root / GEAR).is_file():
                    found['ddr_gear'] = (root / GEAR).read_text(errors='replace')[:40]
                try:
                    menu = menu_config.adopt((root / MENU).read_text())
                    found['menu'] = menu_config.parse(menu)
                    boot = tomllib.loads(menu).get('boot', {})
                    found['default'], found['timeout'] = boot.get('default'), boot.get('timeout')
                    folder = menu_config.folder(found['menu'].get(menu_config.MACOS))
                except (OSError, ValueError):
                    folder = None   # none, or one edited into something the boot menu does not read either
                if folder and (root / folder / 'VERSION').is_file():
                    found['version'] = fields(root / folder / 'VERSION') or None
                found['adopted'] = self.adopts(root, folder)
                found['identity'] = self.installed_identity(root, folder) is not None
                # An older environment without build metadata can still read the installed menu and identity.
                try:
                    _, directory = self.own_env()
                except (OSError, ValueError, KeyError, TypeError):
                    found['environment'] = False
                else:
                    found['environment'] = all((root / directory / name).is_file() for name in environment.ENV)
                if found.get('backup'):   # images without a readable record have no hashes to be checked against
                    android = root / BACKUP / 'android'
                    found['android'] = all((android / (name + '.img')).is_file() for name in TRIPLET)
                return found
        except RuntimeError:
            return {}

    @staticmethod
    def adopts(root, folder):
        """Whether a computer installed the macOS that starts from FOLDER: the ESP has its boot files, and no record of its volumes."""
        return bool(folder) and not (root / SCAN / 'disk.json').is_file() and \
            all((root / folder / name).is_file() for name in (menu_config.KERNEL + '.adt', menu_config.KERNEL + '.trustcache', menu_config.SEED))

    def boot_choices(self, esp, systems):
        # The menu checks boot files too: a Linux partition alone can still be empty.
        # firmware/bootmenu/guard/stage0_handoff.h: STAGE0_OS_* bits in a big-endian FDT cell.
        bits = {'android': 1 << 1, 'macos': 1 << 2, 'linux': 1 << 3}
        try:
            raw = self.path('/proc/device-tree/chosen/piano,installed-os').read_bytes()
        except OSError:
            return None
        if len(raw) != 4:
            return None
        mask = int.from_bytes(raw, 'big')
        choices = [s for s in esp.get('menu', ()) if s in systems and mask & bits.get(s, 0)]
        if len(choices) > 1:
            # BootHandoff.h: boot_filter_installed_indices selects the first remaining entry.
            return dict(systems=choices, default=esp['default'] if esp.get('default') in choices else choices[0])

    @contextmanager
    def maintenance_esp(self):
        """A menu action can write outside run(), which normally restores read-only access."""
        self.check_power()
        try:
            with self.esp(write=True) as root:
                yield root
        finally:
            self.esp_checked = False
            self.channel.run('blockdev --setro ' + CFG['disk'])

    def set_default_system(self, system):
        with self.maintenance_esp() as root:
            menu = root / MENU
            updated = menu_config.set_default_system(menu_config.adopt(menu.read_bytes().decode()), system)
            # put() verifies its destination. Keep the live menu until that check passes.
            candidate = MENU + '.tmp'
            self.put(root, candidate, updated.encode())
            (root / candidate).replace(menu)

    def consume_auto_update(self):
        """Read and immediately delete EFI/UniXNU/Installer/work/auto-update.json so unattended continuation is strictly
        one-shot (never boot-looping on failure and leaving no handoff credentials on disk)."""
        if not self.has_esp():
            return None
        with self.maintenance_esp() as root:
            target = root / environment.AUTO_UPDATE
            if not target.is_file():
                return None
            record = fields(target) or None
            target.unlink(missing_ok=True)
            self.channel.run('sync')
            return record

    def can_reboot_android(self):
        """Whether a plain restart, with reboot_to_android() before it, starts Android: the condition of the error screen's button
        and of the messages that name it."""
        try:
            layout = self.installed_layout()
            if self.active_slot == 'b':
                return not self.vab.startswith('snapshotted:src_a') and self.android != 'a' and layout is None and \
                    self.slot_boot_has_android('b')
            if self.active_slot != 'a' or self.android == 'b':
                return False
            return self.slot_boot_has_android('a') if layout is None else 'android' in LAYOUT_SYSTEMS[layout]
        except Exception:
            return False

    def reboot_to_android(self):
        """Boot into Android once, without writing UFS partitions or requiring MIN_BATTERY."""
        layout = self.installed_layout()
        esp = self.read_esp()
        need(layout is None or 'android' in LAYOUT_SYSTEMS.get(layout, ()) or 'android' in esp.get('menu', ()),
             '平板上没有安装安卓 / Android is not installed on this tablet', 'no-android', layout=layout)
        if layout is not None:
            dev = self.path('/dev/disk/by-partlabel/boot_a')
            whole, hooked = self.inspect_boot(dev) if dev.exists() else (False, None)
            # Only a whole boot image without the selector starts Android by itself. One that cannot be validated (APatch,
            # KernelSU and Magisk repack it without a valid AVB footer) may still hold the selector, which needs the flag.
            if not whole or hooked is not None:
                self.channel.run('installer-device set-next-boot android')

    @staticmethod
    def installed_identity(root, folder):
        """The identity macOS has here, for identity.adopt(): the installer's file or, on a tablet this repository's other tools installed,
        the values in the device tree it starts with. None without a readable one."""
        try:
            path = root / identity.FILE
            if path.is_file():
                data = path.read_bytes()
                identity.parse(data)
                return data
            tree = root / (folder or '') / (menu_config.KERNEL + '.adt')
            return device_tree.installed_identity(tree.read_bytes()) if folder and tree.is_file() else None
        except ValueError:
            return None

    @staticmethod
    def inspect_boot(path):
        """(whole, hooked): whether the boot_a image at PATH is one, not what a power cut left of its replacement, and what
        inspect_hooked_boot finds in it."""
        try:
            return True, runpy.run_path(str(HOOK_TOOL))['inspect_hooked_boot'](Path(path).read_bytes())
        except (ValueError, struct.error):
            return False, None

    def live_boot(self):
        """boot_a as it is now."""
        live = self.work / 'live-boot_a.img'
        live.unlink(missing_ok=True)
        self.channel.download('/dev/disk/by-partlabel/boot_a', live)
        return live

    def installed_layout(self):
        """The layout installed now, from the GPT and the boot menu, or None when macOS is not installed. boot_a does not say it: it holds
        Android's kernel in every layout. The donor's holds none without Android, which its boot_a tells."""
        if self.existing not in ('macos', 'linux-macos', 'windows-macos', 'windows-linux-macos'):
            return None
        esp = self.read_esp()
        android = 'android' in (LAYOUT_SYSTEMS.get((esp.get('state') or {}).get('layout')) or esp.get('menu', ()))
        return ('android-' if android else '') + self.existing

    def modes(self, esp=None):
        esp = self.read_esp() if esp is None else esp
        installed = self.installed_layout()
        found = []
        if installed and (esp.get('version') or esp.get('adopted')) and esp.get('identity') and self.has_esp():
            found.append('update')
        if installed and esp.get('identity'):
            found.append('reinstall-macos')
        found.append('install')
        if esp.get('android') or (esp.get('backup') and self.android == 'b'):
            found.append('restore-android')
        state = esp.get('state')
        if state and state.get('mode') in MODES:
            # An installation that stopped part way: its own mode carries on from the ESP.
            found = [state['mode'], *(mode for mode in found if mode != state['mode'])]
        return found

    # Files on the ESP and on Shared.

    def put(self, root, rel, source):
        """Copy SOURCE, a file or its bytes, to REL on the mounted volume beside the target, and once the storage has it right rename it
        over the target. A target that already holds SOURCE stays: a file both versions read never changes under the one installed."""
        target = root / rel
        want = hashlib.sha256(source).hexdigest() if isinstance(source, bytes) else digest(source)
        if target.is_file() and digest(target) == want:
            return
        target.parent.mkdir(parents=True, exist_ok=True)
        staged = target.with_name(target.name + '.NEW')
        memory_check.copied(source, staged)
        staged.replace(target)

    def put_state(self, root):
        self.put(root, STATE, json.dumps(self.state, indent=2).encode() + b'\n')

    def save_state(self):
        if self.state.get('esp'):
            with self.esp(write=True) as root:
                self.put_state(root)

    def save_work(self, root):
        """Save this installation's RAM-only inputs on the ESP before publishing a new state; remove stale files from an
        earlier reinstall so a previous boot default never leaks into a later resume."""
        for rel in SAVED_FILES:
            source = self.work / rel
            if source.is_file():
                self.put(root, f'{SAVED}/{rel}', source)
            else:
                (root / SAVED / rel).unlink(missing_ok=True)

    def restore_work(self, root):
        """Restore RAM-only inputs saved on the ESP when continuing an interrupted installation."""
        if not self.resumed:
            return
        for rel in SAVED_FILES:
            saved = root / SAVED / rel
            here = self.work / rel
            if saved.is_file() and not here.is_file():
                here.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(saved, here)

    # The backup of the original Android.

    def boot_info(self):
        text = self.channel.run('installer-device boot-info')
        result = {}
        for name in TRIPLET:
            size = re.search(r'^' + name + r' (\d+)$', text, re.M)
            sha = re.search(r'^([a-f0-9]{64})\s+/dev/disk/by-partlabel/' + name + r'$', text, re.M)
            need(size and sha, f'无法读取 {name} 分区（未写入任何数据）：请关机后重新启动安装程序再试 / Missing full-partition identity for {name} '
                 '(nothing was written): power off, start the installer again and retry', 'boot-partition-read', name=name)
            result[name] = {'bytes': int(size[1]), 'sha256': sha[1]}
        return result

    @staticmethod
    def android_boot(path):
        """Whether the boot image at PATH has an Android Linux kernel (untouched, hooked, or Magisk/KernelSU-modified)."""
        hook = runpy.run_path(str(HOOK_TOOL))
        reader = hook.get('read_android_permissive') or hook['read_android']
        try:
            return hook['has_linux'](reader(Path(path).read_bytes())['kernel'])
        except (ValueError, struct.error):
            return False

    @staticmethod
    def original_boot(path):
        """Whether the boot_a image at PATH is an Android one that nothing of ours has changed. A stock GPT alone does not prove it."""
        whole, hooked = TabletInstaller.inspect_boot(path)
        return whole and hooked is None and INSTALLER_MARK not in Path(path).read_bytes()[:PAGE] and TabletInstaller.android_boot(path)

    def read_slot_b_triplet(self, target_dir, info=None, current=None):
        """Read-only inspection of Slot B boot partitions (never writes _b). Stages boot_b -> boot_a.img, and keeps
        Slot A's init_boot_a/vendor_boot_a when vendor_boot_a already matches vbmeta_a, else reads init_boot_b/vendor_boot_b."""
        if not self.path('/dev/disk/by-partlabel/boot_b').exists():
            return False
        target_dir.mkdir(parents=True, exist_ok=True)
        boot_dest = target_dir / 'boot_a.img'
        self.channel.download('/dev/disk/by-partlabel/boot_b', boot_dest)
        if info and boot_dest.stat().st_size != info['boot_a']['bytes']:
            return False
        keep_a_aux = bool(current and (current / 'vendor_boot_a.img').is_file() and
                          self.wanted != '-' and slots.goes_with(current / 'vendor_boot_a.img', self.wanted))
        for stem in ('init_boot', 'vendor_boot'):
            name_a, dev_b = f'{stem}_a', f'/dev/disk/by-partlabel/{stem}_b'
            dest = target_dir / f'{name_a}.img'
            if not keep_a_aux and self.path(dev_b).exists():
                self.channel.download(dev_b, dest)
                if info and dest.stat().st_size == info[name_a]['bytes']:
                    continue
            if current and (current / f'{name_a}.img').is_file():
                shutil.copyfile(current / f'{name_a}.img', dest)
            elif self.path(f'/dev/disk/by-partlabel/{name_a}').exists():
                self.channel.download(f'/dev/disk/by-partlabel/{name_a}', dest)
            else:
                return False
            if info and dest.stat().st_size != info[name_a]['bytes']:
                return False
        return True

    def read_linux_switch_triplet(self, target_dir, info=None):
        """Read-only inspection of Ubuntu's /var/lib/piano/switch/android/{boot_a,init_boot_a,vendor_boot_a}.img archive."""
        if not self.table.has(LINUX_NAME):
            return False
        try:
            with self.mounted(self.device(LINUX_NAME), LINUX_MOUNT, 'ext4', '-o ro,noload') as root:
                archive = root / LINUX_SWITCH_ARCHIVE
                if not all((archive / f'{name}.img').is_file() for name in TRIPLET):
                    return False
                if info and any((archive / f'{name}.img').stat().st_size != info[name]['bytes'] for name in TRIPLET):
                    return False
                target_dir.mkdir(parents=True, exist_ok=True)
                for name in TRIPLET:
                    shutil.copyfile(archive / f'{name}.img', target_dir / f'{name}.img')
                return True
        except RuntimeError:
            return False

    def slot_boot_has_android(self, slot='a'):
        """Whether boot_<slot> holds an Android Linux kernel that ABL can boot directly."""
        dev = self.path(f'/dev/disk/by-partlabel/boot_{slot}')
        return dev.exists() and bool(self.original_boot(dev) or self.android_boot(dev))

    def has_usable_android_boot(self, esp=None):
        """Whether any read-only source on this tablet (ESP backup, boot_a, boot_b or linux_rootfs switch archive) holds
        an Android Linux kernel."""
        esp = self.read_esp() if esp is None else esp
        if esp.get('android'):
            return True
        probe_dir = self.work / 'probe-boot'
        try:
            probe_dir.mkdir(parents=True, exist_ok=True)
            for part in ('boot_a', 'boot_b'):
                dev = f'/dev/disk/by-partlabel/{part}'
                if self.path(dev).exists():
                    dest = probe_dir / f'{part}.img'
                    self.channel.download(dev, dest)
                    if self.original_boot(dest) or self.android_boot(dest):
                        return True
            linux_dir = probe_dir / 'linux'
            if self.read_linux_switch_triplet(linux_dir) and (
                    self.original_boot(linux_dir / 'boot_a.img') or self.android_boot(linux_dir / 'boot_a.img')):
                return True
            return False
        finally:
            shutil.rmtree(probe_dir, ignore_errors=True)

    def backup(self, esp):
        """The tablet as it is, in work/backup, with 5-tier automatic Android boot recovery:
        1) ESP saved backup, 2) untouched boot_a, 3) untouched boot_b (read-only), 4) linux_rootfs switch archive (read-only),
        5a) rooted/modified Android boot_a or boot_b (hooks Android kernel without restore-android backup), or
        5b) standalone UEFI boot_a for non-Android layouts when no Android kernel exists anywhere on the tablet."""
        info, backup = self.boot_info(), self.work / 'backup'
        need(not backup.exists(), '本次启动已经做过一次备份：请重启平板再试 / This session has made a backup already; restart the '
             'tablet and try again', 'backup-exists')
        backup.mkdir(parents=True)
        self.channel.run('sgdisk --backup=/run/gpt.bin ' + CFG['disk'])
        self.channel.download('/run/gpt.bin', backup / 'gpt.bin')
        (backup / 'table.txt').write_text(self.raw)
        current, android = backup / 'current', backup / 'android'
        current.mkdir()
        android.mkdir()
        for name in TRIPLET:
            path = current / (name + '.img')
            self.channel.download('/dev/disk/by-partlabel/' + name, path)
            need(path.stat().st_size == info[name]['bytes'] and digest(path) == info[name]['sha256'],
                 f'{name} 两次读出的内容不一致（未写入任何数据）：请关机后重新启动安装程序再试 / Incomplete {name} backup; refusing writes '
                 '(nothing was written): power off, start the installer again and retry', 'backup-read', name=name)
        self.android_kernel_boot = None
        original = source = None
        slot_b_dir = self.work / 'slot-b-triplet'
        linux_dir = self.work / 'linux-triplet'
        has_slot_b = has_linux_archive = False
        # A boot_a nothing of ours is in was written by Android after the backup on the ESP: its full package, or its update. The Android on
        # the tablet goes with that one, and restore-android goes back to it.
        if self.original_boot(current / 'boot_a.img'):
            original, source = current, 'current'
            if esp.get('android'):
                self.replaces_backup = self.load_backup()[1].get('android') != {name: info[name] for name in TRIPLET}
        elif esp.get('android'):
            original, source = self.load_backup()[0] / 'android', 'esp'
        else:
            has_slot_b = self.read_slot_b_triplet(slot_b_dir, info, current)
            if has_slot_b and self.original_boot(slot_b_dir / 'boot_a.img'):
                original, source = slot_b_dir, 'slot_b'
            else:
                has_linux_archive = self.read_linux_switch_triplet(linux_dir, info)
                if has_linux_archive and self.original_boot(linux_dir / 'boot_a.img'):
                    original, source = linux_dir, 'linux_archive'
        if original:
            self.android_kernel_boot = original / 'boot_a.img'
        else:
            for candidate in (current / 'boot_a.img',
                              slot_b_dir / 'boot_a.img' if has_slot_b else None,
                              linux_dir / 'boot_a.img' if has_linux_archive else None):
                if candidate is not None and candidate.is_file() and self.android_boot(candidate):
                    self.android_kernel_boot = candidate
                    break
            if self.android_kernel_boot is not None:
                print('WARNING No untouched original Android boot is on this tablet; restore-android stays unavailable', flush=True)
            else:
                need('android' not in LAYOUT_SYSTEMS.get(self.args.layout or '', ()), NO_ANDROID_KERNEL, 'no-android-kernel')
                print('WARNING No Android boot kernel is on this tablet; writing standalone UEFI boot_a', flush=True)
        record = {}
        for name in TRIPLET if original else ():
            path = android / (name + '.img')
            need((original / path.name).stat().st_size == info[name]['bytes'], f'备份里的 {name} 大小不对（未写入任何数据）：请先刷官方完整包（切勿选择 lock），再重新安装 / '
                 f'The backup\'s {name} has another size (nothing was written): flash the official full package (never "lock"), then '
                 'install again', 'backup-size', name=name)
            shutil.copyfile(original / path.name, path)
            record[name] = {'bytes': path.stat().st_size, 'sha256': digest(path)}
        (backup / 'backup.json').write_text(json.dumps(dict(
            serial=self.args.serial, disk_guid=self.table.guid, table_sha256=digest(backup / 'table.txt'),
            gpt_sha256=digest(backup / 'gpt.bin'), current=info, android=record, android_source=source), indent=2) + '\n')
        return json.loads((backup / 'backup.json').read_text())

    def esp_backup(self, root):
        """Keep the first backup an installation made of the Android on this tablet: the one restore-android goes back to. A fresh ESP gets
        back the one it held."""
        first = self.work / 'esp-backup'
        if self.replaces_backup:
            note('android-newer-than-backup')
            (root / BACKUP / 'backup.json').unlink(missing_ok=True)   # until the new one is whole there is none
        elif fields(root / BACKUP / 'backup.json'):
            return
        source = first if first.is_dir() and not self.replaces_backup else self.work / 'backup'
        paths = sorted(p for p in source.rglob('*') if p.is_file())
        for path in sorted(paths, key=lambda p: p.name == 'backup.json'):   # the record last: with it, the backup is whole
            rel = path.relative_to(source).as_posix()
            if rel.startswith('current/') and (source / 'android' / path.name).is_file() and \
                    digest(path) == digest(source / 'android' / path.name):
                continue
            self.put(root, f'{BACKUP}/{rel}', path)

    def load_backup(self):
        """The ESP's backup, copied into work/esp-backup: (directory, record)."""
        target = self.work / 'esp-backup'
        shutil.rmtree(target, ignore_errors=True)
        with self.esp() as root:
            need((root / BACKUP / 'backup.json').is_file(), NO_BACKUP, 'no-backup')
            shutil.copytree(root / BACKUP, target)
        record = fields(target / 'backup.json')
        need(record, NOT_FROM_BACKUP.format('备份的记录已损坏', 'The record of the backup is damaged'), 'backup-record')
        return target, record

    @staticmethod
    def check_aux_boot(record):
        """Android starts with init_boot_a and vendor_boot_a, which no installation writes: rooting changes the first, and they stay as
        they are. write_boot() takes the kernel that goes with them."""
        changed = [name for name in ('init_boot_a', 'vendor_boot_a') if record['current'][name]['sha256'] != record['android'][name]['sha256']]
        if changed:
            note('boot-partitions-changed', names='+'.join(changed), backup=record['android_source'])

    def holds_android(self):
        """Whether userdata belongs to an Android that starts: stock layout, or an installed layout that kept Android."""
        installed = self.installed_layout()
        return installed is None or 'android' in LAYOUT_SYSTEMS.get(installed, ())

    def _interrupted_install_erased_userdata(self, esp=None):
        """Whether an earlier unfinished UniXNU install already partitioned GPT or erased userdata."""
        esp = self.read_esp() if esp is None else esp
        completed = (esp.get('state') or {}).get('completed') or ()
        if 'erase:userdata' in completed:
            return True
        return (self.existing in ('macos', 'linux-macos', 'windows-macos', 'windows-linux-macos') and
                not (esp.get('version') or esp.get('adopted')))

    def _slot_a_whole(self):
        return slots.whole(lambda name: self.path('/dev/disk/by-partlabel/' + name), 'a')

    def _with_way_back(self, message):
        """MESSAGE with the way to start the active slot's Android that the error screen really offers."""
        if self.can_reboot_android():
            way = 'button'
        else:
            way = 'power' if self.slot_boot_has_android(self.active_slot) else 'boot'
        zh, en = (text.format(slot=self.active_slot) for text in WAYS_BACK[way])
        return message.format(zh=zh, en=en)

    def _slots_seen(self):
        return dict(active=self.active_slot, android=self.android, vab=self.vab, whole=self.slot_whole)

    def _active_slot_b_message(self):
        if self.vab.startswith('snapshotted:src_a') and self.slot_whole.startswith('a:1'):   # else slot A may not start any more
            return ACTIVE_B_SNAPSHOTTED_FROM_A
        if self.android == 'updating' or self.vab.startswith('merging'):
            return self._with_way_back(ACTIVE_B_UPDATING)
        if self.android == 'a':
            return ACTIVE_B_ANDROID_A
        return self._with_way_back(ACTIVE_B if self.android == 'b' else ACTIVE_B_UNKNOWN)

    def _updating_message(self):
        if not self.holds_android():
            return UPDATING_WITHOUT_ANDROID
        return self._with_way_back(UPDATING_SNAPSHOTTED_TO_A if self.vab.startswith('snapshotted:src_b') else UPDATING)

    def check_slot(self, android, keep, esp=None):
        """Whether the Android of a layout that includes ANDROID starts afterwards from slot A without userdata (unless KEEP).
        Slot B's boot partitions are never written."""
        if self.slots_line:
            self.events.report(self.slots_line)
        if android and not keep:
            need(self.android != 'b', ON_B, 'android-in-slot-b', **self._slots_seen())
            if self.android == 'updating':
                if self._interrupted_install_erased_userdata(esp):
                    if self._slot_a_whole() is True:
                        print('misc holds a stale Virtual-A/B record after userdata was already formatted; '
                              'slot A in super is whole, proceeding', flush=True)
                        return
                    raise Refusal(UPDATING_AFTER_ERASE, 'android-updating-erased', **self._slots_seen())
                raise Refusal(self._updating_message(), 'android-updating', **self._slots_seen())
        if android and self.android == 'b':
            print('Android is in slot B: its entry in the boot menu does not start it', flush=True)
        elif android and self.android == 'unknown':
            print('Which slot Android is in could not be confirmed; slot A is assumed. If Android does not start afterwards, '
                  'flash its full package', flush=True)
        elif not android and self.android == 'updating' and self.holds_android():
            print(UNFINISHED, flush=True)

    def original_table(self, backup, record):
        """Check that BACKUP is whole and this tablet's. The table Android goes back to: the saved one or, when macOS was
        already on the disk as it was saved, the stock one. The protected entries stay as they are, as an Android update
        changes their types and flags."""
        need(record['serial'] == self.args.serial and record['disk_guid'] == self.table.guid,
             NOT_FROM_BACKUP.format('备份属于另一台平板或另一块存储', 'Backup belongs to a different tablet or disk'), 'backup-owner')
        need(digest(backup / 'table.txt') == record['table_sha256'],
             NOT_FROM_BACKUP.format('备份里的分区表已损坏', 'GPT backup differs from saved record'), 'backup-table')
        saved = parse((backup / 'table.txt').read_text())
        kind = validate(saved)
        kept = len(board.PROTECTED)
        place = lambda table: [(p.number, p.first, p.last, p.name, p.guid) for p in table.parts[:kept]]  # noqa: E731
        need(place(saved) == place(self.table),
             NOT_FROM_BACKUP.format('系统分区的位置与备份时不同', 'Protected partitions differ from backup'), 'backup-partitions')
        saved.parts[:kept] = self.table.parts[:kept]
        target = stock(saved) if kind.endswith('macos') else saved
        if target.last != self.table.last:
            parts = [replace(p, last=min(p.last, self.table.last)) if p.last > self.table.last else p for p in target.parts]
            target = replace(target, last=self.table.last, parts=parts)
        return target

    def restore_images(self, backup, record):
        """The directory of the boot images that go with the Android in slot A; None for one in slot B, which has its own."""
        if self.slots_line:
            self.events.report(self.slots_line)
        if self.android == 'updating':
            need(not self.holds_android() or self._interrupted_install_erased_userdata(), self._updating_message(),
                 'android-updating', **self._slots_seen())
            print(UNFINISHED, flush=True)
        if self.android == 'b':
            return None
        if not self.args.android_backup and self.original_boot(self.path('/dev/disk/by-partlabel/boot_a')):
            note('boot-is-androids-own')   # its full package put it there, with the boot partitions that go with it
            return None
        images = self.args.android_backup or backup / 'android'
        need(self.args.android_backup or record.get('android_source'),
             NOT_FROM_BACKUP.format('备份里没有原始安卓启动镜像', 'The backup holds no original Android boot'), 'backup-no-boot')
        for name in TRIPLET:
            path = images / (name + '.img')
            need(path.is_file() and path.stat().st_size == record['current'][name]['bytes'],
                 NOT_FROM_BACKUP.format(f'{path.name} 不是完整的分区镜像', f'{path.name} is not an image of the whole partition'),
                 'backup-image', name=name, bytes=path.stat().st_size if path.is_file() else 0)
            need(self.args.android_backup or digest(path) == record['android'][name]['sha256'],
                 NOT_FROM_BACKUP.format('备份的安卓启动镜像已损坏', 'Original Android triplet backup differs'), 'backup-image', name=name)
        vendor = images / 'vendor_boot_a.img'
        fits = self.wanted == '-' or slots.goes_with(vendor, self.wanted) or \
            digest(vendor) == digest(self.path('/dev/disk/by-partlabel/vendor_boot_a'))
        need(fits,
             NOT_FROM_BACKUP.format('备份之后安卓更新过，备份的启动镜像与现在的系统不匹配',
                                    'Android was updated after this backup was made, and the boot images in the backup do not fit the '
                                    'updated system'), 'backup-older-than-android')
        if self.wanted == '-':
            print('Verification is off, so whether these boot images fit the installed Android could not be checked. '
                  'If it does not start, flash its full package', flush=True)
        return images

    # What is this tablet's own.

    def sensor_pack(self):
        """This tablet's sensor pack, from its persist registry, its SoC identity and its Android's configuration. None, with a warning,
        when the pack cannot be built: macOS still installs and runs, without automatic brightness and rotation."""
        stage = self.work / 'sensors'
        try:
            text = self.channel.run('installer-device sensors', timeout=120)
            shutil.rmtree(stage, ignore_errors=True)
            stage.mkdir(parents=True)
            self.channel.download('/run/sensors/persist.tar', stage / 'persist.tar')
            with stock_firmware.stock(self.channel) as reader:
                return sensors.build(text, stage, reader)
        except Exception as error:   # whatever it is: no part of this is needed to install or to start
            shutil.rmtree(stage, ignore_errors=True)
            print(f'WARNING No sensor pack was built: {type(error).__name__}: ' + ' '.join(str(error).split()), flush=True)
            print('WARNING macOS works without it, but automatic brightness and automatic rotation stay off. The next update tries again',
                  flush=True)
            return None

    def identity_file(self):
        """The identity this installation writes to the ESP, kept in work beside the state."""
        path = self.work / 'identity.toml'
        if not path.is_file():
            path.write_bytes(identity.generate(wifi=self.factory_wifi()))
        return path

    def factory_wifi(self):
        """The Wi-Fi address this tablet left the factory with, which Android keeps in persist; None when it has none there."""
        try:
            address = self.channel.run('piano-net address', timeout=60, quiet=True).strip()
        except Exception as error:
            print(f'piano-net address: {type(error).__name__}', flush=True)
            address = ''
        if re.fullmatch(r'[0-9a-f]{12}', address):
            return address
        print('WARNING persist holds no Wi-Fi address of this tablet: it gets one made up', flush=True)
        return None

    def keep_installed_files(self):
        """Before an installation that keeps Android and Linux rewrites the ESP, keep the tablet's identity and the user's menu. An ESP
        without a readable identity is an installation stopped before it wrote the identity back: refused."""
        with self.esp() as root:
            menu = menu_config.adopt((root / MENU).read_bytes().decode()) if (root / MENU).is_file() else ''
            data = self.installed_identity(root, menu and menu_config.macos_folder(menu))
        need(data is not None, NO_IDENTITY, 'identity')
        self.adopt_identity(data, True)
        if menu:
            (self.work / 'kept').mkdir(exist_ok=True)
            (self.work / 'kept/unixnu.toml').write_bytes(menu.encode())

    def adopt_identity(self, data, new_data):
        """Keep the installed identity DATA; NEW_DATA: macOS gets a new Data volume with it."""
        address = None if data == self.exact(data) else self.factory_wifi()
        (self.work / 'identity.toml').write_bytes(identity.adopt(data, address, new_data))

    @staticmethod
    def exact(data):
        """DATA when it is an identity file as this version writes it."""
        try:
            return identity.load(data) and data
        except ValueError:
            return None

    # The boot files.

    def release(self, out, menu):
        """What the assembly makes the boot files for (assembly.Release)."""
        metadata = fields(RELEASE)
        return self.assembly()['Release'](
            identity=identity.load(self.identity_file().read_bytes()), hw_serial=self.args.serial, menu=menu, shell=self.channel,
            out=out, progress=self.transferred, status=self.events.status, source=metadata.get('assets'),
            # The environment on the ESP can be another build of this version, with archives of its own.
            **(dict(sums=self.release_sums) if self.release_sums else dict(archive_sizes=metadata.get('archive_sizes'))))

    def menu_for(self, text, shipped=''):
        """assembly.Release's MENU over TEXT, the menu there is. The user's changes of the macOS entry's arguments are carried: SHIPPED is
        what the version before had there. With the gears of the DDR this tablet must not use, where there are any."""
        def menu(folder, args):
            live = (menu_config.parse(text).get(menu_config.MACOS) or {}).get('args', '')
            line = menu_config.carry_args(shipped, live, args) if shipped else args
            line = menu_config.ddr_gears(line, live, *memory_check.left_out())

            def render(args):
                return environment.set_installer(menu_config.set_macos(text, folder, args), *self.environment).encode()
            return render, line
        return menu

    def out(self):
        path = self.work / 'assembled'
        shutil.rmtree(path, ignore_errors=True)
        path.mkdir()
        return path

    def downloads(self):
        self.download_dir.mkdir(parents=True, exist_ok=True)
        return self.download_dir

    def update_downloads(self):
        cache = self.path(UPDATE_DOWNLOADS)
        cache.mkdir(parents=True, exist_ok=True)
        return cache

    def window(self, table=None):
        part = (table or self.table).part(MACOS_NAME)
        return self.assembly()['store_window'](*pool(part), part)

    @staticmethod
    def drop_payloads(root, keep=()):
        """Remove the versions no entry of the menu starts, whole or not: what a stopped installation left, and the one before."""
        text = (root / MENU).read_text() if (root / MENU).is_file() else ''
        used = {menu_config.folder(entry) for entry in menu_config.parse(text).values()} if text else set()
        for path in sorted((root / menu_config.PAYLOADS).glob('v-*')):
            if path.is_dir() and path.relative_to(root).as_posix() not in {*used, *keep}:
                shutil.rmtree(path)

    @staticmethod
    def room(root, files):
        """Stop before anything is written when FILES do not fit on the volume at ROOT beside what it holds."""
        disk = os.statvfs(root)
        blocks = 8 + sum(-(-Path(path).stat().st_size // disk.f_frsize) for path in files)   # and their directories
        name, takes, free = root.name.removeprefix('setup-'), blocks * disk.f_frsize >> 20, disk.f_bavail * disk.f_frsize >> 20
        need(blocks <= disk.f_bavail, f'{name} 分区空间不足：新版本需要 {takes} MiB，只剩 {free} MiB；已安装的版本保持不变。请在 macOS 里删掉该分区上'
             f'自己放的文件再试 / This version\'s files take {takes} MiB on {name}, which has {free} MiB free; the installed version stays as it '
             'is. Delete files of your own there and try again', 'room', volume=name, takes=takes, free=free)

    def make_room(self, root, files):
        try:
            self.room(root, files)
        except ValueError:
            shutil.rmtree(root / ESP_CACHE, ignore_errors=True)   # copies of downloads: only a next update is slower without them
            shutil.rmtree(root / fingerprint.FOLDER, ignore_errors=True)   # macOS has its own copy, and it is read again below
            self.room(root, files)

    def put_files(self, root, files):
        """This version's files in their places, and once they are all on the disk the menu that names them, in one rename."""
        files = dict(files)
        menu = files.pop(MENU)
        self.drop_payloads(root)
        new = [path for rel, path in files.items() if not (root / rel).is_file()]
        self.make_room(root, new)
        self.events.status('esp', 0, len(files))
        for count, (rel, path) in enumerate(files.items(), 1):
            self.put(root, rel, path)
            self.events.status('esp', count, len(files))
        self.events.status('menu')
        self.channel.run('sync')
        self.put(root, MENU, menu)
        self.channel.run('sync')
        self.drop_payloads(root)
        self.put_menu_keyboard(root)
        self.put_fingerprint(root)

    def put_fingerprint(self, root):
        """The fingerprint sensor's files, from this tablet's Android, for macOS to take at its next start: last, and nothing that goes wrong
        with them stops an installation. Their list goes first and comes last, so that macOS never takes a mixture."""
        folder = root / fingerprint.FOLDER
        try:
            files = fingerprint.build(self.channel, self.work / 'fingerprint')
            sums = files.pop(fingerprint.SUMS, None)
            if sums is None or (folder / fingerprint.SUMS).is_file() and (folder / fingerprint.SUMS).read_bytes() == sums.read_bytes():
                return
            shutil.rmtree(folder, ignore_errors=True)
            self.room(root, [*files.values(), sums])
            for name, path in files.items():
                self.put(root, f'{fingerprint.FOLDER}/{name}', path)
            self.channel.run('sync')
            self.put(root, f'{fingerprint.FOLDER}/{fingerprint.SUMS}', sums)
        except (OSError, RuntimeError, ValueError) as error:
            note('fingerprint', taken='none', step='esp', error=type(error).__name__)
            shutil.rmtree(folder, ignore_errors=True)

    def put_menu_keyboard(self, root):
        """The keyboard cover's controller image, from this tablet's Android, where the start menu reads it. It comes last, when the version
        before has made room, and nothing that goes wrong with it stops an installation: the menu then has the volume keys and touch."""
        source, target = self.assembled.get('menu_keyboard'), root / MENU_KEYBOARD
        if source is None:
            return
        try:
            if not target.is_file() or digest(target) != digest(source):
                self.room(root, [source])
                self.put(root, MENU_KEYBOARD, source)
        except (OSError, RuntimeError, ValueError) as error:
            note('menu-keyboard', error=' '.join(str(error).split())[:200])
            try:
                target.with_name(target.name + '.NEW').unlink(missing_ok=True)
            except OSError:
                pass

    def _write_update_tree(self, root, rel_dir, whole):
        made = self.assembled
        version = made['version']
        place = root / rel_dir
        if whole:
            self.make_room(root, [made['userland'][name] for name in ('package', 'apply')])
            names = ('package', 'apply')
            self.events.status('userland', 0, len(names))
            for count, name in enumerate(names, 1):
                self.put(root, f'{rel_dir}/{version}/{Path(made["userland"][name]).name}', made['userland'][name])
                self.events.status('userland', count, len(names))
        place.mkdir(parents=True, exist_ok=True)
        state = dict(default=dict(version=version, subject='', stage=made['userland']['stage']), rollback=None,
                     result=dict(ok=True, text=''))
        self.put(root, rel_dir + '/state.json', json.dumps(state, indent=1).encode() + b'\n')
        for old in place.iterdir():   # the programs of the version before: there is no way back to it
            if old.is_dir() and old.name != version and (old / Path(made['userland']['apply']).name).is_file():
                shutil.rmtree(old)

    def write_programs(self, table, whole, esp_root=None):
        """Write userland update state & tarball to hidden ESP (EFI/UniXNU/Update), and mirror to legacy Shared only when
        shared_data exists on v1.0.0/v1.1.0 GPT tables (or to ESP/piano-update when shared_data was just merged on a <1.2.0
        update) so pre-1.2.0 piano-update boot bridges cleanly to v1.2.0."""
        self.events.status('shared')
        migrated = self.work / SHARED_MIGRATED_TAR
        if esp_root is not None:
            self._write_update_tree(esp_root, ESP_UPDATES, whole)
            if self._legacy_esp_shared_bridge:
                self._write_update_tree(esp_root, UPDATES, whole)
            if migrated.is_file():
                self.put(esp_root, f'{ESP_UPDATES}/{SHARED_MIGRATED_TAR}', migrated)
                migrated.unlink(missing_ok=True)
        else:
            with self.esp(write=True, table=table) as root:
                self._write_update_tree(root, ESP_UPDATES, whole)
                if self._legacy_esp_shared_bridge:
                    self._write_update_tree(root, UPDATES, whole)
                if migrated.is_file():
                    self.put(root, f'{ESP_UPDATES}/{SHARED_MIGRATED_TAR}', migrated)
                    migrated.unlink(missing_ok=True)
        if table.has(SHARED_NAME):
            try:
                with self.shared(table) as sroot:
                    self._write_update_tree(sroot, UPDATES, whole)
            except (OSError, RuntimeError, ValueError) as error:
                # Full, damaged or in another format. Only macOS before 1.2.0 takes its programs from there; later ones have the ESP's.
                if self.shared_needed:
                    raise
                note('shared-mirror', error=str(error)[-200:])

    # boot_a.

    def boot_inputs(self):
        """The selector and the UEFI this installation put on the ESP, for a resumed boot step."""
        for role in ('selector', 'uefi'):
            if role not in self.outputs:
                local = self.work / role
                with self.esp() as root:
                    shutil.copyfile(root / DIR / role, local)
                self.outputs[role] = local

    def avb_reference_files(self, live):
        """Read-only partition images from which AVB boot version and rollback index can be recovered."""
        refs = [live]
        for folder in (self.work / 'backup/android', self.work / 'saved-android', self.work / 'backup/current', self.work / 'slot-b-triplet'):
            for name in TRIPLET:
                candidate = folder / f'{name}.img'
                if candidate.is_file():
                    refs.append(candidate)
        for part in ('boot_b', 'init_boot_a', 'vendor_boot_a', 'init_boot_b', 'vendor_boot_b'):
            dev = self.path(f'/dev/disk/by-partlabel/{part}')
            if dev.exists():
                refs.append(dev)
        return refs

    def newer_android(self, live, whole, backup):
        """Whether the kernel of the Android on this tablet is the one in LIVE, the boot_a there is, and not the one in BACKUP: Android wrote
        a boot_a of its own since, or the vendor_boot_a beside it is another. An old kernel does not start a newer Android."""
        if not whole or not self.android_boot(live):
            return False
        vendor = backup.with_name('vendor_boot_a.img')
        return self.original_boot(live) or \
            vendor.is_file() and digest(vendor) != digest(self.path('/dev/disk/by-partlabel/vendor_boot_a'))

    def write_boot(self, keep):
        """boot_a, last: the hooked image sealed with the boot version of the boot_a ABL accepts now, or a standalone
        sealed UEFI image when no Android kernel exists on the tablet and the layout does not include Android."""
        self.events.status('boot')
        self.boot_inputs()
        live = self.live_boot()
        whole, hooked = self.inspect_boot(live)
        hook = runpy.run_path(str(HOOK_TOOL))
        if keep and hooked is not None and hook['is_hooked_with'](live.read_bytes(), self.outputs['selector'], self.outputs['uefi']):
            print('this release does not change boot_a; not written', flush=True)
            return
        is_standalone = hook.get('is_standalone_with')
        if keep and is_standalone and is_standalone(live.read_bytes(), self.outputs['uefi']):
            print('this release does not change standalone boot_a; not written', flush=True)
            return
        backup = self.work / 'backup/android/boot_a.img'
        if not backup.is_file():
            backup = self.work / 'saved-android/boot_a.img'
            with self.esp() as root:
                for name in ('boot_a.img', 'vendor_boot_a.img'):
                    if (root / BACKUP / 'android' / name).is_file():
                        backup.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(root / BACKUP / 'android' / name, backup.with_name(name))
        kernel_source = None
        permissive = False
        if self.newer_android(live, whole, backup):
            kernel_source = live
            if keep and self.original_boot(live) and not (self.work / 'backup').exists():   # an update has made no backup yet
                self.backup(self.read_esp())
                with self.esp(write=True) as root:
                    self.esp_backup(root)
        elif backup.is_file():
            kernel_source = backup
        elif getattr(self, 'android_kernel_boot', None) and Path(self.android_kernel_boot).is_file():
            kernel_source = Path(self.android_kernel_boot)
            permissive = not whole
        elif self.android_boot(live):
            kernel_source = live
            permissive = not whole
        else:
            slot_b = self.work / 'slot-b-boot_a.img'
            if self.path('/dev/disk/by-partlabel/boot_b').exists():
                self.channel.download('/dev/disk/by-partlabel/boot_b', slot_b)
                if self.android_boot(slot_b):
                    kernel_source = slot_b
                    permissive = not self.original_boot(slot_b)
            if kernel_source is None:
                linux_dir = self.work / 'linux-triplet'
                if self.read_linux_switch_triplet(linux_dir) and self.android_boot(linux_dir / 'boot_a.img'):
                    kernel_source = linux_dir / 'boot_a.img'
                    permissive = not self.original_boot(kernel_source)
        layout_name = self.args.layout or self.installed_layout() or ''
        refs = self.avb_reference_files(live)
        capacity = live.stat().st_size
        if kernel_source is not None:
            if permissive:
                target = hook['hook_boot_image'](kernel_source, self.outputs['selector'], self.outputs['uefi'],
                                                 self.work / 'boot-target.img', live if whole else None,
                                                 avb_sources=refs, capacity=capacity, permissive=True)
            else:
                target = hook['hook_boot_image'](kernel_source, self.outputs['selector'], self.outputs['uefi'],
                                                 self.work / 'boot-target.img', live if whole else None)
        else:
            need('android' not in LAYOUT_SYSTEMS.get(layout_name, ()),
                 '上次写 boot_a 时中断了，EFI 分区里也没有原始备份：请用 fastboot 刷回官方包里的 boot.img，再重新安装 / '
                 'Writing boot_a was cut short, and the EFI volume holds no backup of the original one: write the '
                 'stock boot image with fastboot and try again', 'boot-cut-short')
            target = hook['seal_standalone_boot'](self.outputs['uefi'], self.work / 'boot-target.img',
                                                  avb_sources=refs, capacity=capacity)
        need(Path(target).stat().st_size == capacity,
             f'新的启动镜像与 boot_a 分区大小不一致（boot_a 未改动）：请保存日志并反馈 / Hooked boot_a image ({Path(target).stat().st_size} B) differs '
             f'from boot_a ({capacity} B) (boot_a was not changed): save the log and report it', 'boot-size')
        self.fb.flash('boot_a', target)

    def next_start(self, target):
        """What the tablet starts after this: 'menu' once, or 'reset', which also ends a default chosen in the menu bar. A default of
        Android starts HyperOS every time, and nothing there can change it. A flag that is not written is logged, and stops nothing."""
        try:
            self.channel.run('installer-device set-next-boot ' + target, timeout=60)
        except Exception as error:
            note('boot-flag', target=target, error=str(error)[-200:])

    def keep_modules(self, root):
        """The UEFI modules this version was built from stay on the ESP, 7.6 MB under their SHA-256: the next version, by a computer or by the
        tablet's own update, needs no GitHub for them (W-469). Without room, or after a stop, only that download comes back."""
        modules = [path for path in sorted((self.work / 'assembled' / 'uefi-modules').glob('*')) if re.fullmatch('[0-9a-f]{64}', path.name)]
        kept = root / ESP_CACHE / 'uefi'
        size = lambda path: path.stat().st_size if path.is_file() else -1
        new = [path for path in modules if size(path) != size(kept / path.name)]
        disk = os.statvfs(root)
        if not new or 8 + sum(-(-size(path) // disk.f_frsize) for path in new) > disk.f_bavail:
            return
        try:
            kept.mkdir(parents=True, exist_ok=True)
            for path in new:
                shutil.copyfile(path, kept / path.name)   # a torn one fails its SHA-256 and is fetched again
        except OSError as error:
            note('keep-modules', error=str(error)[-200:])

    def finish(self, start):
        # Before the state goes: a stop in between resumes here. Whether or not this run wrote boot_a, its starts have been counted since
        # it was first written. Delete temporary pre-staged caches on ESP and legacy Shared immediately once finished.
        self.events.status('finish')
        self.next_start(start)
        self.boot_note = boot_slot.request(self.channel, self.device(ESP_NAME))
        with self.esp(write=True) as root:
            shutil.rmtree(root / SAVED, ignore_errors=True)
            # uefi/<sha256> stays: the next version's recipe names nearly the same modules (stage_system.py drops the others).
            for path in list((root / ESP_CACHE).glob('*')):
                if path.is_dir() and path.name != 'uefi':
                    shutil.rmtree(path, ignore_errors=True)
                elif not path.is_dir():
                    path.unlink(missing_ok=True)
            self.keep_modules(root)
            if (root / ESP_CACHE).is_dir() and not any((root / ESP_CACHE).iterdir()):
                (root / ESP_CACHE).rmdir()
            self.finished = True   # macOS's own arguments have the gear now
            (root / GEAR).unlink(missing_ok=True)
            (root / STATE).unlink(missing_ok=True)
        if self.table.has(SHARED_NAME):
            try:
                with self.shared() as sroot:
                    shutil.rmtree(sroot / 'piano-cache', ignore_errors=True)
            except Exception:
                pass
        elif self._legacy_esp_shared_bridge:
            self.channel.run('blockdev --setrw ' + CFG['disk'])
            self.channel.run(f'fatlabel {self.device(ESP_NAME)} Shared')

    # The transactions.

    def run_actions(self, actions, handlers):
        pending = [(step, op, name) for step, op, name in actions if op + ':' + name not in self.state['completed']]
        partitions = sum(step == 'partition' for step, _, _ in pending)
        for index, (step, operation, name) in enumerate(pending):
            key = operation + ':' + name
            self.events.step(step)
            if step == 'partition':
                self.events.status(operation, index, partitions, 'actions')
            handlers[operation](name)
            self.state['completed'].append(key)
            self.save_state()

    def start(self, esp):
        """The saved state of the same installation stopped part way, on the GPT it planned; None starts over."""
        state = esp.get('state')
        if not state or state.get('mode') != self.mode or state.get('serial') != self.args.serial or \
                self.args.layout not in (None, state['layout']):
            return None
        saved = state['table']
        table = Table(saved['sectors'], saved['last'], saved['guid'], [Partition(**p) for p in saved['parts']])
        if table != self.table:
            return None
        made = shares(table, state['layout'])
        if any(gib != made.get(system) for system, gib in self.args.sizes.items()):
            return None
        self.args.layout = state['layout']
        return state

    def install(self):
        keep = self.mode == 'reinstall-macos'
        self.events.step('check')
        self.events.status('power')
        self.check_power()
        self.events.status('layout')
        self.assembly()['preflight']()
        esp = self.read_esp()
        self.state = self.start(esp)
        resumed = self.resumed = self.state is not None
        returns = False
        if keep and not resumed:
            need(self.installed_layout() is not None and esp.get('identity'),
                 '没有找到可重装的 macOS（未写入任何数据）：请选择“安装” / macOS is not installed here; choose install (nothing was written)',
                 'no-macos', layout=self.installed_layout())
            self.args.layout = self.args.layout or self.installed_layout()
            need(self.args.layout == self.installed_layout(), '重装 macOS 会保留现有分区：请返回重新选择 / Reinstalling macOS keeps the '
                 'installed layout: go back and choose again', 'layout-changed')
        need(self.args.layout in LAYOUT_SYSTEMS, 'Choose a layout')
        need(self.region in account_recipe.REGIONS, 'Choose a region')
        if resumed:
            new, cmd = self.table, None
            # This may be another version's environment than the one that stopped.
            again = ['environment:' + ESP_NAME]
            if 'files:' + ESP_NAME not in self.state['completed'] or self.state['region'] != self.region or \
                    self.account or self.state.get('account'):
                # The ESP files the assembly made were in RAM when the tablet reset, or the system disk is for another region or
                # account: the state says only that an account was set, never its password, so setting one assembles again.
                again += ['assemble:' + MACOS_NAME, 'files:' + ESP_NAME]
                self.state.update(region=self.region, account=bool(self.account))
            self.state['completed'] = [key for key in self.state['completed'] if key not in again]
            self.save_state()
        else:
            self.check_slot('android' in LAYOUT_SYSTEMS[self.args.layout], keep, esp=esp)
            merge_info = None
            if keep:
                new, merge_info = self._prepare_shared_transition()
            else:
                new = plan(self.table, self.args.layout, self.args.sizes)
            cmd = commands(self.table, new)
            pool(new.part(MACOS_NAME))   # room for a system, before anything is written
            self.assembly()['check_firmware'](self.channel)
            if keep:
                self.keep_installed_files()
            self.sensor_pack()
            self.identity_file()
            self.events.status('backup')
            record = self.backup(esp)
            if 'android' in LAYOUT_SYSTEMS[self.args.layout] and record['android_source']:
                self.check_aux_boot(record)
            # An ESP with a backup stays as it is where the table leaves it in its place. Where it does not, the original boot_a goes back to
            # its partition before, but not where another init_boot_a or vendor_boot_a is beside it: it would be no way back alone.
            place = lambda table: [(p.first, p.last) for p in table.parts if p.name == ESP_NAME]
            self.esp_stays = bool(esp.get('android')) and place(self.table) == place(new)
            returns = bool(esp.get('android')) and not self.esp_stays and \
                [name for name in TRIPLET if record['android'][name]['sha256'] != record['current'][name]['sha256']] == ['boot_a']
            self.state = dict(mode=self.mode, serial=self.args.serial, layout=self.args.layout, region=self.region,
                              account=bool(self.account), table=asdict(new), completed=[], esp=False)
        actions = [('partition', 'table', 'gpt')] if cmd else []
        if not resumed and keep and merge_info and merge_info.get('merge_into') == LINUX_NAME:
            actions.append(('partition', 'grow_linux', LINUX_NAME))
        actions.append(('partition', 'format', ESP_NAME))
        if not keep:
            actions += [('partition', 'erase', 'userdata'), ('partition', 'erase', 'metadata')]
            if new.has(SHARED_NAME):
                actions.append(('partition', 'share', SHARED_NAME))
            # Reserved for Windows / Ubuntu and left empty: no earlier system at the same place shows in the boot menu.
            for system, part_name in (('windows', WINDOWS_NAME), ('linux', LINUX_NAME)):
                if system in LAYOUT_SYSTEMS[self.args.layout]:
                    actions.append(('partition', 'erase', part_name))
        if new.has(NVRAM_NAME):
            actions.append(('partition', 'flash', NVRAM_NAME))
        actions += [('download', 'environment', ESP_NAME), ('download', 'assemble', MACOS_NAME), ('boot', 'files', ESP_NAME),
                    ('boot', 'boot', 'boot_a')]
        original = self.table
        handlers = dict(
            table=lambda name: self.repartition(original, new, cmd, returns),
            grow_linux=lambda name: self.resize_linux_after_merge(merge_info if not resumed else None),
            format=lambda name: self.format_esp(new, keep),
            erase=self.fb.erase,
            share=lambda name: self.format_shared(new),
            flash=lambda name: self.flash_nvram(new),
            environment=lambda name: self.fetch_env(new),
            assemble=lambda name: self.assemble(new, keep),
            files=lambda name: self.write_esp_files(new),
            boot=lambda name: self.write_boot(keep),
        )
        self.table = new
        self.run_actions(actions, handlers)
        self.finish('reset')
        print('Installation written; boot_a written last and read back.', flush=True)

    def kernel_differs(self, table, rereads=0):
        """The numbers of the partitions the kernel has at another place than TABLE, or, where the installer writes, under another name:
        sgdisk reads the disk, while erase, format and flash go through the kernel's partitions. It keeps the old ones when the disk was in
        use as the table was written; up to REREADS times it is asked to read the table again."""
        disk = re.sub(r'[0-9]+$', '', self.fb.sysfs('super').name)

        def differing():
            kernel = {}
            for place in self.path('/sys/class/block').glob(disk + '*'):
                if re.fullmatch(disk + '[0-9]+', place.name):
                    uevent = read_uevent(place)
                    number, name = (re.search(f'^{key}=(.*)$', uevent, re.M) for key in ('PARTN', 'PARTNAME'))
                    kernel[int(number[1])] = ([int((place / key).read_text()) * 512 for key in ('start', 'size')], name[1] if name else '')
            wanted = {p.number: ([p.first * SECTOR, p.size], kernel_name(p.name)) for p in table.parts}

            def same(n):
                if n not in kernel or n not in wanted or kernel[n][0] != wanted[n][0]:
                    return False
                names = {kernel[n][1], wanted[n][1]}
                return len(names) == 1 or names.isdisjoint(WRITTEN)
            return [str(n) for n in sorted(kernel.keys() | wanted) if not same(n)]
        left = differing()
        for attempt in range(rereads):
            if not left:
                break
            time.sleep(stock_firmware.PAUSE if attempt else 0)
            try:
                self.channel.run('blockdev --rereadpt ' + CFG['disk'])
            except RuntimeError as error:
                note('table-reread', partitions='+'.join(left), error=str(error)[-200:])
            left = differing()
        return left

    def free_disk(self):
        """Stop, with nothing written, while something holds the disk: the kernel refuses to read a table again (EBUSY) as long as one of
        its partitions is mounted, mapped or open."""
        left = stock_firmware.release(self.channel)
        for attempt in range(stock_firmware.TRIES):
            time.sleep(stock_firmware.PAUSE if attempt else 0)
            try:
                self.channel.run('blockdev --rereadpt ' + CFG['disk'])
                return
            except RuntimeError as error:
                fault = str(error)
                if 'busy' not in fault.lower():   # what the kernel then has is compared after the write
                    break
        need('busy' not in fault.lower(), DISK_HELD, 'disk-held', mappings='+'.join(left), error=fault[-200:])
        note('table-reread', error=fault[-200:])

    def write_table(self, original, new, cmd):
        """Write the planned GPT over the one read at planning, and require the disk and the kernel's partitions to be the plan."""
        validate(new)
        self.free_disk()
        need(parse(self.channel.run('installer-device inspect')) == original, GPT_CHANGED, 'table-changed')
        self.channel.run(f'sgdisk --backup={TABLE_BEFORE} ' + CFG['disk'])
        self.channel.run('blockdev --setrw ' + CFG['disk'])
        self.channel.run(shlex.join(['installer-device', 'write-table', *cmd[1:-1]]))
        checked = self.channel.run('sgdisk --verify ' + CFG['disk'])
        need('No problems found' in checked, GPT_WRITTEN_WRONG, 'table-written', sgdisk=checked[-200:])
        actual = parse(self.channel.run('installer-device inspect'))
        need((actual.sectors, actual.guid, actual.parts) == (new.sectors, new.guid, new.parts), GPT_WRITTEN_WRONG, 'table-written',
             parts=len(actual.parts), planned=len(new.parts))
        if left := self.kernel_differs(new, stock_firmware.TRIES):
            try:
                self.channel.run(f'installer-device write-table --load-backup={TABLE_BEFORE}')
                back = parse(self.channel.run('installer-device inspect')) == original
            except (RuntimeError, ValueError) as error:
                note('table-put-back', error=str(error)[-200:])
                back = False
            need(False, DISK_HELD if back else GPT_WRITTEN_WRONG, 'kernel-table', partitions='+'.join(left), put_back=back)
        self.table = actual
        if self.state.get('table'):
            self.state['table']['last'] = actual.last

    def repartition(self, original, new, cmd, returns):
        """The GPT. With RETURNS, what it takes away holds the only original boot_a for certain: that goes back to its partition first, where
        the next start finds it if this one stops before the new ESP has it."""
        if returns:
            self.fb.flash('boot_a', self.work / 'backup/android/boot_a.img')
        self.write_table(original, new, cmd)

    @staticmethod
    def empty_esp(root):
        """Remove all but the backup of the original Android."""
        kept = PurePosixPath(BACKUP.casefold())   # FAT ignores case
        for path in sorted(root.rglob('*'), reverse=True):
            rel = PurePosixPath(path.relative_to(root).as_posix().casefold())
            if rel != kept and kept not in rel.parents and rel not in kept.parents:
                path.rmdir() if path.is_dir() else path.unlink()

    def format_esp(self, table, keep):
        """A fresh FAT32 ESP, or the installed one, with the backup, what a resumed installation needs and the state in
        EFI/UniXNU/Installer/."""
        if self.esp_stays and not keep and not self.resumed:
            with self.esp(write=True, table=table) as root:
                self.empty_esp(root)
        elif not keep and not self.resumed:
            self.channel.run('blockdev --setrw ' + CFG['disk'])
            self.channel.run(shlex.join(mkfs_esp(table.part(ESP_NAME).first, self.device(ESP_NAME, table))))
        with self.esp(write=True, table=table) as root:
            (root / DIR).mkdir(parents=True, exist_ok=True)
            if not self.resumed:   # what an installation given up kept is not this one's
                shutil.rmtree(root / SAVED, ignore_errors=True)
                self.save_work(root)
            self.esp_backup(root)
            self.state['esp'] = True
            self.put_state(root)

    def format_shared(self, table):
        """Shared as every system here reads it (tooling/persist/maint-session.py's recipe): HFS+, case-sensitive, not journaled."""
        self.fb.erase(SHARED_NAME)
        self.channel.run(f'mkfs.hfsplus -s -v Shared {self.device(SHARED_NAME, table)}')

    def flash_nvram(self, table):
        """The boot guard starts counting at nothing."""
        image = self.work / 'nvram-init.img'
        image.write_bytes(bytes(table.part(NVRAM_NAME).size))
        self.fb.flash(NVRAM_NAME, image)

    def assemble(self, table, keep):
        if self.resumed:
            with self.esp(table=table) as root:
                self.restore_work(root)
        kept, shipped = self.work / 'kept/unixnu.toml', ''
        text = kept.read_text() if kept.is_file() else menu_config.generate(LAYOUT_SYSTEMS[self.args.layout])
        if kept.is_file():
            with self.esp(table=table) as root:
                shipped = fields(root / (menu_config.macos_folder(text) or '-') / 'VERSION').get('args', '')
        recipe = self.work / 'recipe.toml'
        with self.esp(table=table) as root:   # the downloads look for that folder on the ESP by a mount of their own: never in their way
            self.record_alone = not (root / ESP_CACHE).is_dir()
        try:
            account_recipe.save_private(recipe, account_recipe.recipe(self.region, **self.account))
            self.channel.run('blockdev --setrw ' + CFG['disk'])
            self.assembled = self.assembly()['assemble'](
                device=self.device(MACOS_NAME, table), window=self.window(table), recipe=recipe, downloads=self.downloads(),
                release=self.release(self.out(), self.menu_for(text, shipped)))
        finally:
            recipe.unlink(missing_ok=True)
            with self.esp_turn:
                self.record_alone = False
        self.outputs.update(self.assembled['files'])

    def write_esp_files(self, table):
        """The ESP of this version. A reinstallation finds what else is on it, Ubuntu's kernels and the user's entries, as it was."""
        if table.has(SHARED_NAME):
            self.write_programs(table, False)
        with self.esp(write=True, table=table) as root:
            if not table.has(SHARED_NAME):
                self._write_update_tree(root, ESP_UPDATES, False)
                migrated = self.work / SHARED_MIGRATED_TAR
                if migrated.is_file():
                    self.put(root, f'{ESP_UPDATES}/{SHARED_MIGRATED_TAR}', migrated)
                    migrated.unlink(missing_ok=True)
            self.restore_work(root)
            for role in ('selector', 'uefi'):
                self.put(root, f'{DIR}/{role}', self.outputs[role])
            files = self.assembly()['esp_files'](self.assembled['esp'])
            self.put_files(root, {**self.device_files(), **files})

    def device_files(self):
        """This tablet's own ESP files: its identity, its sensor pack when one was built, its panel's numbers and its speakers' tuning
        where Android has them, and whether it may charge in HyperOS while switched off."""
        pack = self.work / 'sensors/piano-sensors.pack'
        numbers = panel_numbers.build(self.channel, self.work / 'panel-numbers')
        charge = off_charge.build(self.channel, self.work / 'off-charge')
        keys = mipps_keys.build(self.channel, self.work / 'mipps-keys.bin')   # the charge pump's auth, from this tablet's own HyperOS
        speakers = speaker_tuning.build(self.channel, self.work / 'spk-own.bin', self.args.serial)
        return {identity.FILE: self.identity_file(), off_charge.PATH: charge, **({sensors.PACK: pack} if pack.is_file() else {}),
                **numbers, **({mipps_keys.PATH: keys} if keys else {}),
                **({speaker_tuning.PATH: speakers} if speakers else {})}

    def installed_window(self):
        """The store of the installed system, as its record on the ESP has it: one the computer laid out can be smaller than the largest
        its partition holds."""
        with self.esp() as root:
            store = fields(root / SCAN / 'disk.json').get('store')
        return self.assembly()['store_window'](store['bound_lba'], store['pages'], self.table.part(MACOS_NAME)) if store else self.window()

    @contextmanager
    def installed_system(self, write=False):
        """(the file of the macOS partition, the system disk in it: tooling/persist/volumes system_disk.SystemUpdate)."""
        if write:
            self.channel.run('blockdev --setrw ' + CFG['disk'])
        window = self.installed_window()
        with self.path(self.device(MACOS_NAME)).open('r+b' if write else 'rb', buffering=0) as disk:
            yield disk, window.installed(disk.fileno())

    def macos_change(self, version):
        """What the interface shows of a change from VERSION's macOS."""
        assembly = self.assembly()
        return {'from': (version or {}).get('macos'), 'to': macos_release.release(),
                'gib': max(assembly['BESIDE'], assembly['SCRATCH']) // GIB}

    def finish_commit(self):
        """An update to another macOS that stopped as it was committed: the ESP's files take the names that go with the system on the
        disk (tooling/persist/volumes/installation.py resume)."""
        with self.esp() as root:
            staged = (root / SCAN / 'disk.json.NEW').is_file()
        if staged:
            # A probe on the maintenance screen also calls new_macos(), before there is an update transaction.
            mount = self.esp(write=True) if self.mode == 'update' else self.maintenance_esp()
            with self.installed_system() as (_, system), mount as root:
                self.assembly()['resume'](root, system)

    def new_macos(self):
        """What an update to this version does to macOS: None when it keeps the installed one, the same by what the ESP records of
        the installation and by the System volume on the disk itself; otherwise the change, dict('from', 'to', 'gib': the size
        of each of the two pieces it takes). Refused when there is no place for it."""
        self.finish_commit()
        with self.esp() as root:
            folder = menu_config.macos_folder(menu_config.adopt((root / MENU).read_text()))
            if self.adopts(root, folder):
                adopted.System.read(root, folder).require_pool_only()
                return None   # assembly.update() tells whether it is this version's macOS, before anything of it is written
            version = fields(root / (folder or '-') / 'VERSION')
            disk, inventory = (fields(root / SCAN / name) for name in ('disk.json', 'root-inventory.json'))
        assembly = self.assembly()
        with self.installed_system() as (_, system):
            if version.get('macos') == macos_release.release() and \
                    version.get('root_code_sha256') == macos_release.system_code(inventory.get('records', [])) and \
                    assembly['system_disk'].system_volumes(disk) == system.system(system.installed):
                return None
            change = self.macos_change(version)
            if not system.set_aside([assembly['BESIDE'], assembly['SCRATCH']]):
                free = sorted((blocks * PAGE for _, blocks in system.free_runs()), reverse=True) + [0, 0]
                total, first, second = (f'{size * 10 // GIB / 10} GiB' for size in (sum(free), *free[:2]))
                raise Refusal(
                    f'这个版本要更换 macOS，需要两块各 {change["gib"]} GiB 的连续空间；现在共剩 {total}，最大的两块是 {first} 和 {second}。请在 macOS 里'
                    f'删掉一些文件再更新，未写入任何数据 / This version changes macOS{" " + change["from"] if change["from"] else ""} to {change["to"]}, which takes two '
                    f'unbroken pieces of {change["gib"]} GiB of free space. This disk has {total} free, the largest pieces '
                    f'{first} and {second}: free some space in macOS. Nothing was written', 'macos-space', needs=change['gib'],
                    free=sum(free) // GIB)
        return change

    def update(self):
        self.events.step('check')
        self.events.status('power')
        self.check_power()
        self.events.status('layout')
        change = self.new_macos()
        self.assembly()['preflight']()
        self.args.layout = self.installed_layout()
        need(self.args.layout is not None, '没有找到已安装的 macOS（未写入任何数据）：请选择“安装” / macOS is not installed here '
             '(nothing was written): choose install', 'no-macos')
        self.check_slot('android' in LAYOUT_SYSTEMS[self.args.layout], keep=True)
        with self.esp() as root:
            folder = menu_config.macos_folder(menu_config.adopt((root / MENU).read_text()))
            data = self.installed_identity(root, folder)
            has_pack = (root / sensors.PACK).is_file()
            old_ver_str = (fields(root / (folder or '-') / 'VERSION') or {}).get('version', '')
        need(data is not None, NO_IDENTITY, 'identity')
        self.adopt_identity(data, False)
        if not has_pack:
            self.sensor_pack()
        self.assembly()['check_firmware'](self.channel)
        had_nvram = self.table.has(NVRAM_NAME)
        new, merge_info = self._prepare_shared_transition()
        parsed_old = parse_version(old_ver_str)
        self.shared_needed = parsed_old is None or parsed_old < (1, 2, 0, 0, 0)
        self._legacy_esp_shared_bridge = merge_info is not None and self.shared_needed
        # A tablet from before the boot guard gets its partition, behind the last one; optional shared_data merge runs here too.
        if cmd := commands(self.table, new):
            self.write_table(self.table, new, cmd)
            self.table = new
            if not had_nvram and new.has(NVRAM_NAME):
                self.flash_nvram(new)
            if merge_info:
                self.expand_macos_store_after_merge(merge_info)
                self.resize_linux_after_merge(merge_info)
        self.events.step('download')
        self.fetch_env(self.table)
        with self.esp() as root:
            text = menu_config.adopt((root / MENU).read_text())
            shipped = fields(root / folder / 'VERSION').get('args', '')
        assembly = self.assembly()
        release = self.release(self.out(), self.menu_for(text, shipped))
        self.state = dict(mode='update', serial=self.args.serial, layout=self.args.layout, esp=True)
        if change:
            window = self.installed_window()
            self.channel.run('blockdev --setrw ' + CFG['disk'])
            with self.esp(write=True) as root:
                self.drop_payloads(root)
                self.put_state(root)   # from the commit on, macOS and boot_a are of different versions until the end
                self.assembled = assembly['assemble_beside'](
                    device=self.device(MACOS_NAME), window=window, downloads=self.downloads(), release=release, esp=root,
                    installed=folder)
            self.events.step('boot')
        else:
            with self.esp() as root:
                self.assembled = assembly['update'](esp=root, installed=folder, downloads=self.update_downloads(), release=release)
            self.events.step('boot')
        self.outputs.update(self.assembled['files'])
        self.write_programs(self.table, True)
        with self.esp(write=True) as root:
            for role in ('selector', 'uefi'):
                self.put(root, f'{DIR}/{role}', self.outputs[role])
            self.put_state(root)
            files = assembly['esp_files'](self.assembled['esp'])
            self.put_files(root, {**self.device_files(), **files})
        self.write_boot(True)
        self.finish('menu')   # the first start is macOS, and the default the user chose stays
        shutil.rmtree(self.path(UPDATE_DOWNLOADS), ignore_errors=True)
        print(f'Updated to {self.assembled["version"]}.', flush=True)

    def restore_android(self):
        """The original Android triplet first (when Android is in slot A), while the ESP holding the backup is still there;
        then the original GPT and the erase of userdata and metadata."""
        self.events.step('check')
        self.events.status('power')
        self.check_power()
        self.events.status('layout')
        backup, record = self.load_backup()
        original = self.original_table(backup, record)
        images = self.restore_images(backup, record)
        if commands(self.table, original):
            self.free_disk()   # before the boot images too, not only before the table
        self.events.step('boot')
        if images:
            names = ('init_boot_a', 'vendor_boot_a', 'boot_a')
            for index, name in enumerate(names):
                self.events.status('restore', index, len(names))
                self.fb.flash(name, images / (name + '.img'))
        self.events.step('partition')
        change = commands(self.table, original)
        erase = ('userdata', 'metadata')
        count = len(erase) + bool(change)
        if change:
            self.events.status('table', 0, count, 'actions')
            self.write_table(self.table, original, change)
        for index, name in enumerate(erase, int(bool(change))):
            self.events.status('erase', index, count, 'actions')
            self.fb.erase(name)
        self.next_start('reset')
        if self.android == 'b':
            print('Original GPT restored. Android is in slot B: with the tablet in fastboot, run '
                  'fastboot --set-active=b && fastboot reboot', flush=True)
            return
        print('Original Android boot and GPT restored. Complete Android setup again.', flush=True)

    def run(self):
        try:
            self.connect()
            try:
                getattr(self, self.mode.replace('-', '_').replace('reinstall_macos', 'install'))()
                self.events.status('readonly')
            finally:
                # If cleanup fails, even a diagnostic log must not reopen the disk.
                try:
                    self.channel.run('blockdev --setro ' + CFG['disk'])
                except Exception:
                    self.esp_checked = False
                    raise
        finally:
            self.cleanup()
