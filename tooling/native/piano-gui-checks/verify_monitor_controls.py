#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""W-440: operate every control of Piano Monitor on an installed tablet and read back what it changed.

CONTROLS has one entry for each control of the app. An entry names the control by its accessibility identifier, the place where
it is shown, the action, and what must come of it: a system value, a window, or another control. Afterwards the state before is
put back through the same controls; what a row changed and left so is put back at the end, and the row END names it.
tests/test_monitor_controls.py reads the controls from the app's sources and fails when one has no entry here.

PASS    the action changed what it must, and the state before is back
FAIL    the control is not there, does nothing, does something else, or its change could not be taken back
VOID    not measured: the tablet does not offer it now (greyed out), or the state before cannot be put back
SKIP    not operated, with the reason: it restarts the tablet, sends a report, or is shown only in another state
"""
import argparse
import base64
from contextlib import ExitStack
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import plistlib
import queue
import re
import secrets
import subprocess
import sys
import threading
import time

from verify_w403_batch import LOCK_ROOT, LockError, pad_lock

HERE = Path(__file__).resolve().parent
WAIT_S = 6            # a control's effect is there after this time
SLOW = {'feedback.previewBack': 60, 'feedback.done': 60}   # the report's log is read first: 5 s on a quiet tablet, longer right after 100 other controls
UPDATE_WAIT_S = 45    # GitHub, then the mirrors
SERVICE_WAIT_S = 70   # piano-unlockd changes the login rights
ANSWERS = {'touch_mode': 'machdep.piano_touch_mode', 'panel_hz': 'machdep.piano_dpu_idle_state selected_hz', 'torch_ma': 'ioreg PianoTorch piano-torch-ma',
           'keep_awake': "pmset -g assertions 'PianoMonitor Keep Awake'", 'monitor_pid': 'pgrep PianoMonitor', 'smooth': 'com.apple.universalaccess reduceTransparency',
           'reports': '~/Desktop/piano-feedback-*.tar.gz', 'clip': 'the clipboard', 'front': 'the frontmost app'}
DEFAULTS = {'system.LidCloseOnBattery': 'sleep', 'system.PowerKeyShortPress': 'displayOff', 'system.AutomaticBrightness': 'on', 'system.ChargeLimit': 'off',
            'system.AutoDeepSleepOnDisplayOff': 'on', 'system.DynamicIsland': 'off', 'osk.LayoutMode': 'docked', 'oskWhen.byHand': False, 'rotated.Locked': False, 'smooth': '0',
            'pref.BarNetDualStacked': False, 'pref.closedPollIntervalSeconds': 5.0, 'pref.TorchLevel': 100, 'piano.preferNativeAquaLockScreen': False}
DOMAINS = {'com.unixnu.piano': 'piano', 'com.unixnu.piano-monitor': 'pref', 'com.unixnu.piano.TouchKeyboard': 'osk', 'com.unixnu.piano-osk': 'oskWhen',
           'com.unixnu.piano-panel-rate': 'rate', 'com.unixnu.piano-rotated': 'rotated', 'system': 'system'}


# ---------------------------------------------------------------------------------------------------------------- the controls
@dataclass(frozen=True)
class Control:
    id: str
    place: str
    do: str                 # the method of Run that operates it
    value: str = ''         # what it changes, as Run.get names it
    want: object = None     # what the value must be, or what must appear
    back: str = ''          # how to leave what it opened
    why: str = ''           # SKIP: why it is not operated; otherwise when it is not shown


def toggle(id, place, value):    # a press changes the value, another one brings it back
    return Control(id, place, 'toggle', value)
def choose(id, place, value, want, why=''):   # one of several: the value becomes this; the one chosen before brings it back
    return Control(id, place, 'choose', value, want, why=why)
def opens(id, place, what, back, why=''):
    return Control(id, place, 'opens', '', what, back, why)
def leaves(id, place, what='', why=''):   # it closes WHAT
    return Control(id, place, 'leaves', '', what or id, '', why)
def front(id, place, app='', why=''):     # another app comes to the front
    return Control(id, place, 'front', 'front', app, why=why)
def copies(id, place, kind):
    return Control(id, place, 'copies', 'clip', kind)
def updates(id, place):
    return Control(id, place, 'updates', 'pref.LastUpdateCheck')
def types(id, place):
    return Control(id, place, 'types', 'value:' + id)
def skip(id, why):
    return Control(id, '', 'skip', why=why)


RESTARTS = 'it restarts the tablet; the dialog it stands in is opened and cancelled'
RATE = 'this rate is not offered at the present size'
UNSET = 'shown only while no PIN and no pattern is set'
HAS_LOCK = 'shown only with a PIN or a pattern set'
LOCK = 'a PIN is stored only with --set-lock, on a tablet without one'
MONITOR_FLAGS = {'cust.bar.cpu': 'ShowCPU', 'cust.bar.clock': 'showCPU', 'cust.bar.gpu': 'showGPU', 'cust.bar.skin': 'showTemp', 'cust.bar.memory': 'ShowMemory',
                 'cust.bar.network': 'ShowBarNetwork', 'cust.bar.power': 'showPower', 'cust.bar.powerBattery': 'ShowPowerOnBattery'}
SWITCHES = {'auto-rotate': 'rotated.Locked', 'keep-awake': 'keep_awake', 'reverse-mouse': 'pref.ReverseMouseScroll', 'reverse-trackpad': 'pref.ReverseTrackpadScroll'}
OSK = {0: 'docked', 1: 'split', 2: 'floating'}
RATES = (60, 90, 120, 144)
CATEGORIES = ('wifi', 'bluetooth', 'input', 'display', 'audio', 'power', 'crash', 'other')

# The settings window's pages: the row that says which one is shown
PAGES = {'display': 'tile.smoothFirst', 'touch': 'settings.touch.direct', 'lock': 'touchlock.setPin', 'energy': 'telemetry.copy', 'cover': 'panel.lid.sleep',
         'bar': 'cust.launchAtLogin', 'boot': 'panel.boot.fastboot', 'update': 'panel.update', 'help': 'panel.report'}

# place: (the place it opens from, the control that opens it, what is there once it is open)
PLACES = {
    'bar': (None, None, 'bar.monitor'),
    'panel': ('bar', 'bar.monitor', 'panel.settings'),
    'panel.keyboard': ('panel', 'tile.keyboard', 'osk.0'),
    'panel.rate': ('panel', 'tile.rate', 'rate.60'),
    'panel.lit': ('panel', 'tile.torch', 'tile.torchLevels'),
    'settings': ('panel', 'panel.settings', 'settings.close'),
    **{'touchlock' if page == 'lock' else f'settings.{page}': ('settings', f'settings.tab.{page}', row) for page, row in PAGES.items()},
    'settings.pen': ('settings.touch', 'settings.pen.pair', 'settings.pen.cancel'),
    'settings.lit': ('panel.lit', 'tile.torchLevels', 'torch.100'),
    'boot': ('settings.boot', 'panel.boot.fastboot', 'boot.cancel'),
    'upgrade': ('settings.update', 'panel.upgrade', 'upgrade.cancel'),
    'changelog': ('settings.update', 'menu.showChangelog', 'changelog.window'),
    'changelog.asked': ('upgrade', 'upgrade.news', 'changelog.upgrade'),
    'feedback': ('settings.help', 'panel.report', 'feedback.window'),
    'feedback.chosen': ('feedback', 'feedback.category.other', 'enabled:feedback.preview'),
    'feedback.recording': ('feedback', 'feedback.record', 'feedback.recordStop'),
    'feedback.recorded': ('feedback.recording', 'feedback.recordStop', 'feedback.recordDrop'),
    'feedback.preview': ('feedback.chosen', 'feedback.preview', 'feedback.previewBack'),
    'feedback.saved': ('feedback.chosen', 'feedback.save', 'feedback.done'),
    'guide': ('settings.help', 'panel.guide', 'guide.begin'),
    'guide.unlock': ('guide', 'guide.begin', 'guide.unlock'),
    'guide.unlock.pin': ('guide.unlock', 'guide.usePin', 'guide.usePattern'),
    'guide.touch': ('guide.unlock', 'guide.step.touch', 'guide.touchMode.0'),
    'guide.keyboard': ('guide.touch', 'guide.step.keyboard', 'guide.osk.0'),
    'guide.display': ('guide.touch', 'guide.step.displayPower', 'guide.chargeLimit'),
    'guide.end': ('guide.touch', 'guide.step.bootOta', 'guide.start'),
    'touchlock.pin': ('touchlock', 'touchlock.setPin', 'touchlock.key1'),
    'touchlock.pattern': ('touchlock', 'touchlock.setPattern', 'touchlock.grid'),
    **{f'bar.{name}': ('settings.bar', f'cust.place.bar.{name}', f'bar.control.{name}') for name in SWITCHES},
}

CONTROLS = [
    # The menu bar and the panel
    opens('bar.monitor', 'bar', 'panel.settings', 'bar.monitor'),
    opens('panel.status', 'panel', 'telemetry.copy', 'settings.close'),
    toggle('tile.touchMode', 'panel', 'touch_mode'),
    toggle('tile.autoRotate', 'panel', 'rotated.Locked'),
    opens('tile.keyboard', 'panel', 'osk.0', 'panel.back'),
    opens('tile.rate', 'panel', 'rate.60', 'panel.back'),
    toggle('tile.keepAwake', 'panel', 'keep_awake'),
    toggle('tile.torch', 'panel', 'torch_ma'),
    opens('tile.torchLevels', 'panel.lit', 'torch.100', 'settings.close'),
    opens('panel.settings', 'panel', 'settings.close', 'settings.close'),
    opens('panel.feedback', 'panel', 'feedback.window', 'close:feedback.window'),
    *[choose(f'osk.{n}', 'panel.keyboard', 'osk.LayoutMode', mode) for n, mode in OSK.items()],
    choose('osk.when.byHand', 'panel.keyboard', 'oskWhen.byHand', True),
    choose('osk.when.auto', 'panel.keyboard', 'oskWhen.byHand', False),
    *[choose(f'rate.{hz}', 'panel.rate', 'panel_hz', str(hz), RATE) for hz in RATES],
    leaves('panel.back', 'panel.keyboard'),

    # The settings window: every page is opened from another one
    leaves('settings.close', 'settings', 'settings.window'),
    *[opens(f'settings.tab.{page}', 'settings.touch' if page == 'bar' else 'settings.bar', row, 'settings.tab.touch' if page == 'bar' else 'settings.tab.bar')
      for page, row in PAGES.items()],
    opens('settings.author', 'settings.bar', 'community.copyNumber', 'settings.tab.bar'),

    # Touch and keyboard
    choose('settings.touch.direct', 'settings.touch', 'touch_mode', '0'),
    choose('settings.touch.trackpad', 'settings.touch', 'touch_mode', '1'),
    *[choose(f'settings.osk.{n}', 'settings.touch', 'osk.LayoutMode', mode) for n, mode in OSK.items()],
    choose('settings.osk.when.byHand', 'settings.touch', 'oskWhen.byHand', True),
    choose('settings.osk.when.auto', 'settings.touch', 'oskWhen.byHand', False),
    toggle('settings.reverseMouse', 'settings.touch', SWITCHES['reverse-mouse']),
    toggle('settings.reverseTrackpad', 'settings.touch', SWITCHES['reverse-trackpad']),
    front('settings.allowScroll', 'settings.touch', 'com.apple.systempreferences', 'shown only while macOS has not allowed a scroll direction that is switched on'),
    opens('settings.pen.pair', 'settings.touch', 'settings.pen.cancel', 'settings.pen.cancel', 'a pen is connected'),
    leaves('settings.pen.cancel', 'settings.pen', 'settings.pen.cancel', 'a pen is connected'),
    *[skip(f'settings.pen.{button}.{action}', 'shown only once a pen was paired; panel_ui_tests.swift presses them') for button in ('upper', 'third') for action in range(4)],

    # Display and flashlight
    toggle('tile.autoBrightness', 'settings.display', 'system.AutomaticBrightness'),
    front('panel.lockSettings', 'settings.display', 'com.apple.systempreferences'),
    *[choose(f'settings.rate.{hz}', 'settings.display', 'panel_hz', str(hz), RATE) for hz in RATES],
    toggle('tile.autoRotate.row', 'settings.display', 'rotated.Locked'),
    toggle('tile.smoothFirst', 'settings.display', 'smooth'),
    toggle('settings.island', 'settings.display', 'system.DynamicIsland'),   # the boot menu, twice; this boot stays as it is
    *[choose(f'torch.{ma}', 'settings.lit', 'torch_ma', str(ma)) for ma in (100, 200, 400)],

    # Battery and speed
    toggle('tile.chargeLimit', 'settings.energy', 'system.ChargeLimit'),
    toggle('tile.deepSleep', 'settings.energy', 'system.AutoDeepSleepOnDisplayOff'),
    copies('telemetry.copy', 'settings.energy', 'diagnostics'),

    # Cover and power key
    choose('panel.lid.sleep', 'settings.cover', 'system.LidCloseOnBattery', 'sleep'),
    choose('panel.lid.displayOff', 'settings.cover', 'system.LidCloseOnBattery', 'displayOff'),
    choose('panel.key.displayOff', 'settings.cover', 'system.PowerKeyShortPress', 'displayOff'),
    choose('panel.key.sleep', 'settings.cover', 'system.PowerKeyShortPress', 'sleep'),

    # The next start: every dialog is opened and cancelled
    opens('panel.boot.android', 'settings.boot', 'boot.cancel', 'boot.cancel', 'HyperOS is not installed'),
    opens('panel.boot.ubuntu', 'settings.boot', 'boot.cancel', 'boot.cancel', 'Ubuntu is not installed'),
    opens('panel.boot.macos', 'settings.boot', 'boot.cancel', 'boot.cancel'),
    opens('panel.boot.fastboot', 'settings.boot', 'boot.cancel', 'boot.cancel'),
    opens('panel.upgrade', 'settings.update', 'upgrade.cancel', 'upgrade.cancel'),
    leaves('boot.cancel', 'boot'),
    leaves('upgrade.cancel', 'upgrade'),
    toggle('upgrade.keepShared', 'upgrade', 'value:upgrade.keepShared'),
    opens('upgrade.news', 'upgrade', 'changelog.window', 'close:changelog.window'),
    opens('changelog.upgrade', 'changelog.asked', 'upgrade.cancel', 'upgrade.cancel'),   # back to the question
    skip('boot.once', RESTARTS),
    skip('boot.default', RESTARTS),
    skip('upgrade.start', RESTARTS),
    skip('panel.boot.cancelPending', 'shown only while another system is chosen for the next start; choosing one restarts the tablet'),
    skip('stageFailed.restart', RESTARTS),
    skip('stageFailed.cancel', 'shown only when the download of an upgrade failed'),
    skip('message.ok', 'shown only when an action was refused'),

    # Updates; help and about
    updates('panel.update', 'settings.update'),
    opens('menu.showChangelog', 'settings.update', 'changelog.window', 'close:changelog.window'),
    leaves('changelog.close', 'changelog', 'changelog.window'),
    front('changelog.releases', 'changelog'),
    opens('panel.report', 'settings.help', 'feedback.window', 'close:feedback.window'),
    opens('panel.guide', 'settings.help', 'guide.window', 'close:guide.window'),
    copies('community.copyNumber', 'settings.help', 'number'),
    copies('packs.metal', 'settings.update', 'metal'),
    copies('packs.inference', 'settings.update', 'inference'),
    front('about.project', 'settings.help'),
    front('about.notices', 'settings.help'),

    # The menu bar
    *[toggle(id, 'settings.bar', 'pref.' + key) for id, key in MONITOR_FLAGS.items()],
    choose('cust.netStyle.single', 'settings.bar', 'pref.BarNetDualStacked', False),
    choose('cust.netStyle.dual', 'settings.bar', 'pref.BarNetDualStacked', True),
    *[choose(f'cust.refresh.{n}', 'settings.bar', 'pref.closedPollIntervalSeconds', float(n)) for n in (1, 2, 5, 10)],
    *[toggle(f'cust.place.bar.{name}', 'settings.bar', f'pref.BarControl.{name}') for name in SWITCHES],
    *[toggle(f'bar.control.{name}', f'bar.{name}', value) for name, value in SWITCHES.items()],
    toggle('cust.launchAtLogin', 'settings.bar', 'value:cust.launchAtLogin'),   # the row shows what SMAppService answers after the change
    Control('cust.reset', 'settings.bar', 'resets', 'pref.ShowMemory'),

    # Report a problem: nothing is sent
    *[Control(f'feedback.category.{name}', 'feedback', 'selects', f'selected:feedback.category.{name}') for name in CATEGORIES],
    types('feedback.note', 'feedback'),
    types('feedback.contact', 'feedback'),
    opens('feedback.record', 'feedback', 'feedback.recordStop', 'feedback.recordStop feedback.recordDrop'),
    leaves('feedback.recordStop', 'feedback.recording'),
    leaves('feedback.recordDrop', 'feedback.recorded'),
    opens('feedback.preview', 'feedback.chosen', 'feedback.previewBack', 'feedback.previewBack'),
    leaves('feedback.previewBack', 'feedback.preview'),
    Control('feedback.save', 'feedback.chosen', 'saves', 'reports'),
    front('feedback.show', 'feedback.saved', 'com.apple.finder'),
    leaves('feedback.back', 'feedback.saved'),
    leaves('feedback.done', 'feedback.saved', 'feedback.window'),
    skip('feedback.send', 'it uploads a report'),

    # The welcome guide
    Control('guide.hello', 'guide', 'taps', 'window:guide.window'),
    opens('guide.begin', 'guide', 'guide.unlock', 'guide.back'),
    Control('guide.touchPad', 'guide.touch', 'taps', 'window:guide.window'),
    choose('guide.touchMode.0', 'guide.touch', 'touch_mode', '0'),
    choose('guide.touchMode.1', 'guide.touch', 'touch_mode', '1'),
    leaves('guide.back', 'guide.touch', 'guide.touchMode.0'),
    leaves('guide.next', 'guide.touch', 'guide.touchMode.0'),
    leaves('guide.step.hello', 'guide.touch', 'guide.touchMode.0'),
    opens('guide.step.touch', 'guide.keyboard', 'guide.touchMode.0', 'guide.step.keyboard'),
    opens('guide.step.keyboard', 'guide.touch', 'guide.osk.0', 'guide.step.touch'),
    opens('guide.step.displayPower', 'guide.touch', 'guide.chargeLimit', 'guide.step.touch'),
    opens('guide.step.unlock', 'guide.touch', 'guide.unlock', 'guide.step.touch'),
    opens('guide.step.bootOta', 'guide.touch', 'guide.start', 'guide.step.touch'),
    *[choose(f'guide.osk.{n}', 'guide.keyboard', 'osk.LayoutMode', mode) for n, mode in OSK.items()],
    types('guide.sample', 'guide.keyboard'),
    *[choose(f'guide.rate.{hz}', 'guide.display', 'panel_hz', str(hz), RATE) for hz in RATES],
    toggle('guide.chargeLimit', 'guide.display', 'system.ChargeLimit'),
    toggle('guide.deepSleep', 'guide.display', 'system.AutoDeepSleepOnDisplayOff'),
    toggle('guide.autoRotate', 'guide.display', 'rotated.Locked'),
    # Nothing is drawn or typed to its end here: on a tablet that logs in by itself that would set the lock.
    opens('guide.usePin', 'guide.unlock', 'guide.usePattern', 'guide.usePattern', UNSET),
    leaves('guide.usePattern', 'guide.unlock.pin', 'guide.usePattern', UNSET),
    leaves('guide.later', 'guide.unlock', 'guide.unlock', UNSET),
    opens('guide.lockSettings', 'guide.unlock', 'touchlock.setPin', 'close:settings.window', HAS_LOCK),
    skip('guide.retry', 'shown only while piano-unlockd does not run'),
    skip('guide.changePassword', 'shown only right after the guide set the lock of an account with the default password'),
    leaves('guide.start', 'guide.end', 'guide.window'),

    # The touch lock
    choose('touchlock.screen.tablet', 'touchlock', 'piano.preferNativeAquaLockScreen', False),
    choose('touchlock.screen.macos', 'touchlock', 'piano.preferNativeAquaLockScreen', True),
    opens('touchlock.setPin', 'touchlock', 'touchlock.key1', 'touchlock.cancel'),
    opens('touchlock.setPattern', 'touchlock', 'touchlock.grid', 'touchlock.cancel'),
    *[Control(f'touchlock.key{n}', 'touchlock.pin', 'digit', 'label:touchlock.digits') for n in range(10)],
    Control('touchlock.delete', 'touchlock.pin', 'digit', 'label:touchlock.digits'),
    Control('touchlock.next', 'touchlock.pin', 'pin_page', want='touchlock.next'),
    Control('touchlock.grid', 'touchlock.pattern', 'draws', want='touchlock.password'),
    types('touchlock.password', 'touchlock.password'),
    leaves('touchlock.cancel', 'touchlock.pin', 'touchlock.key1'),
    Control('touchlock.confirm', 'touchlock.password', 'sets_lock', 'lock.pinEnabled', True, why=LOCK),
    Control('touchlock.back', 'touchlock', 'lock_page', want='touchlock.setPin', why=LOCK),
    Control('touchlock.off', 'touchlock', 'lock_page', 'lock.authdbEnabled', False, why=LOCK),
    Control('touchlock.on', 'touchlock', 'lock_page', 'lock.authdbEnabled', True, why=LOCK),
    *[Control(f'touchlock.first.{mode}', 'touchlock', 'lock_page', 'lock.defaultMode', mode, why=LOCK) for mode in ('pattern', 'pin')],
    Control('touchlock.offAutoLogin', 'touchlock', 'lock_page', 'lock.autoLoginEnabled', True, why=LOCK),
    skip('touchlock.clearTries', 'shown only while the lock screen refuses more tries'),
    skip('touchlock.retry', 'shown only while piano-unlockd does not run'),
    skip('face.record', 'recording needs a person in front of the camera'),
    skip('face.start', 'it records the face of whoever sits there; needs a person in front of the camera'),
    skip('face.password', 'shown only after face.record'),
    skip('face.cancel', 'shown only after face.record'),
    skip('face.stop', 'shown only while a face is recorded'),
    skip('face.delete', 'shown only with a recorded face, which the check could not put back'),
    skip('face.deleteConfirm', 'it deletes the recorded face, which the check could not put back'),

    # Last: the app ends and is opened again
    Control('menu.quitApp', 'settings.bar', 'quits', 'monitor_pid'),
]
PLACES['touchlock.password'] = ('touchlock.pin', None, 'touchlock.password')   # Run.password_page types its way there
ENTRY = {control.id: control for control in CONTROLS}
DIALOGS = ('boot.cancel', 'upgrade.cancel', 'stageFailed.cancel', 'message.ok')
# Pressed, or closed, when they stand in the way of the place to go to.
UNWIND = DIALOGS + ('touchlock.cancel', 'touchlock.back', 'feedback.previewBack', 'feedback.back', 'guide.step.hello', 'panel.back')
WINDOWS = {'settings.window': 'settings', 'feedback.window': 'feedback', 'guide.window': 'guide', 'changelog.window': 'changelog'}
NO_ANSWER = ('No Answer · Try Again', '没有回应 · 重试')   # PianoUpdateAnswer.failed's button title
PATTERN = ('0.17,0.17', '0.83,0.17', '0.83,0.83', '0.17,0.83')   # 1-2-3-6-9-8-7 over the grid


# --------------------------------------------------------------------------------------------------------------------- one run
class Fail(Exception):
    pass


class Void(Exception):
    pass


class Skip(Exception):
    pass


class Run:
    def __init__(self, pad, password=None, clock=time.monotonic, sleep=time.sleep):
        self.pad, self.password, self.clock, self.sleep = pad, password, clock, sleep
        self.nodes, self.windows, self.read = {}, [], {}
        self.lock_rows = None
        self.owed, self.opened = {}, set()   # what a row has not brought back yet: a control's state, an app it opened

    # What is there now
    def look(self):
        seen = self.pad.tree()
        self.nodes, self.windows = seen['nodes'], seen['windows']

    def get(self, name):
        kind, _, id = name.partition(':')
        if kind == 'window':
            self.look()
            return id in self.windows
        if id:
            self.look()
            if id not in self.nodes:
                return None
            return bool(self.nodes[id].get('selected')) if kind == 'selected' else self.nodes[id].get(kind)
        self.read = self.pad.values()
        return self.known(name)

    def known(self, name):
        if name == 'pref.LastUpdateCheck':
            return max((v for k, v in self.read.items() if k.startswith(name)), default=None)
        value = self.read.get(name)
        return DEFAULTS.get(name) if value in (None, '') else value

    def present(self, what):
        kind, _, id = what.partition(':')
        if kind == 'enabled':
            return bool(self.nodes.get(id, {}).get('enabled'))
        return what in self.nodes or what in self.windows

    def dark(self, name):
        """The driver's last reason, when NAME is the light and it went out, or stayed out, without being asked to."""
        if name != 'torch_ma' or self.get(name) != '0':
            return ''
        why = re.search(r'\((?!asked\))(.+)\)$|^unavailable: (.+)', self.read.get('torch_state') or '')
        return f'the light is off; the driver\'s last reason: {why[1] or why[2]}' if why else ''

    def until(self, probe, seconds=WAIT_S):
        end = self.clock() + seconds
        while True:
            answer = probe()
            if answer or self.clock() >= end:
                return answer
            self.sleep(0.2)

    def becomes(self, name, test, seconds=WAIT_S):
        """Wait for a value; give (whether it came, the last one read)."""
        last = [None]

        def probe():
            last[0] = self.get(name)
            return test(last[0])
        return bool(self.until(probe, seconds)), last[0]

    def appears(self, what, gone=False, seconds=WAIT_S):
        def probe():
            self.look()
            return self.present(what) != gone
        return self.until(probe, seconds)

    # What is done
    def press(self, id):
        answer = self.pad.press(id)
        if answer == 'monitor-control-disabled':
            raise Void(f'{id} is greyed out')
        if answer == 'monitor-control-missing':
            raise Fail(f'{id} is not on the screen')
        if answer:
            raise Fail(f'{id} cannot be pressed: {answer}')

    def leave(self, back):
        for step in back.split():
            if step.startswith('close:'):
                self.pad.close(step[6:])
            else:
                self.look()
                if self.present(step):
                    self.press(step)
                    self.appears(step, gone=True, seconds=2)

    def goto(self, place):
        chain = [place]
        while PLACES[chain[0]][0]:
            chain.insert(0, PLACES[chain[0]][0])
        for _ in range(16):
            self.look()
            there = [p for p in chain if self.present(PLACES[p][2])]
            if place in there:
                return
            markers = {PLACES[p][2] for p in chain}
            area = there[-1].split('.')[0] if there else ''
            blocker = next((id for id in UNWIND if self.present(id) and id not in markers and id.split('.')[0] != area), None)
            if blocker:
                self.press(blocker)
                self.appears(blocker, gone=True, seconds=2)
                continue
            other = next((w for w, home in WINDOWS.items() if w in self.windows and home not in {p.split('.')[0] for p in chain}), None)
            if other:
                self.pad.close(other)
                self.appears(other, gone=True, seconds=2)
                continue
            if not there:   # a page that slides in shows its buttons only at the end
                if not self.until(lambda: self.look() or any(self.present(PLACES[p][2]) for p in chain)):
                    raise Void('Piano Monitor is not in the menu bar')
                continue
            step = chain[chain.index(there[-1]) + 1]
            opener, marker = PLACES[step][1:]
            if opener is None:
                self.password_page()
            else:
                self.press(opener)
            if not self.appears(marker, seconds=SLOW.get(marker, WAIT_S)):
                if self.present('message.ok'):
                    self.press('message.ok')
                    raise Void(f'{opener} was refused with a message')
                raise Fail(self.dark(ENTRY[opener].value if opener else '') or f'{opener} does not open {marker}')
        raise Fail(f'{place} cannot be reached')

    # One method for each kind of action. Each returns what it saw; what it changed is as before.
    def toggle(self, c):
        before = self.get(c.value)
        self.press(c.id)
        changed, now = self.becomes(c.value, lambda v: v != before)
        if not changed:
            raise Fail(self.dark(c.value) or f'{c.value} stays {before}')
        if ':' in c.value:
            self.owed[c] = before
        self.goto(c.place)
        self.press(c.id)
        self.must_be_back(c, before)
        self.owed.pop(c, None)
        return f'{c.value} {before} → {now} → {before}'

    def choose(self, c):
        if c.value == 'torch_ma' and self.get(c.value) == '0':   # its page can be open without the light
            if self.dark(c.value):
                raise Fail(self.dark(c.value))
            self.goto('panel.lit')
            self.goto(c.place)
        rest = {o.want: o.id for o in CONTROLS if o.do == 'choose' and (o.place, o.value) == (c.place, c.value) and (o is c or self.present(o.id))}
        before, wants = self.get(c.value), [c.want]
        if before == c.want:   # chosen already: another first, so that the press has something to change
            wants.insert(0, next(w for w in rest if w != before))
        for want in wants:
            self.goto(c.place)
            self.press(rest[want])
            came, now = self.becomes(c.value, lambda v: v == want)
            if not came:
                raise Fail(self.dark(c.value) or f'{rest[want]}: {c.value} is {now}, not {want}')
        if before not in rest:
            raise Void(f'{c.value} was {before}, which no control here brings back')
        if before != wants[-1]:
            self.goto(c.place)
            self.press(rest[before])
        self.must_be_back(c, before)
        return f'{c.value} became {", ".join(str(w) for w in wants)}; {before} again'

    def must_be_back(self, c, before):
        back, now = self.becomes(c.value, lambda v: v == before)
        if not back:
            raise Fail(self.dark(c.value) or f'{c.value} was {before} and is left at {now}')

    def opens(self, c):
        what = c.want
        if self.present(what) and c.id != 'bar.monitor':
            raise Void(f'{what} is open already')
        self.press(c.id)
        if not self.appears(what, seconds=SLOW.get(what, WAIT_S)):
            raise Fail(f'{what} does not appear')
        self.leave(c.back)
        if not self.appears(what, gone=True):
            raise Fail(f'{what} does not go away')
        return f'{what} opened and closed'

    def leaves(self, c):
        self.press(c.id)
        if not self.appears(c.want, gone=True):
            raise Fail(f'{c.want} is still there')
        return f'{c.want} is gone'

    def front(self, c):
        self.get('front')
        before, running = self.read.get('front'), self.read.get('apps', '').split()
        self.press(c.id)
        came, now = self.becomes('front', lambda v: v == c.want if c.want else v not in (before, 'com.unixnu.piano-monitor', None, ''), 15)
        app = now if came else c.want   # one that comes too late is closed as well
        if app and app not in running:
            self.opened.add(app)
            self.close_app(app)
        if not came:
            if before == now != 'com.unixnu.piano-monitor' and c.want in ('', before):
                raise Void(f'{now} was in front already')
            raise Fail(f'{now or "an app without a name"} is in front, not {c.want or "a browser"}')
        return f'{now} came to the front'

    def close_app(self, app):
        def gone():
            self.get('front')
            return app not in self.read.get('apps', '').split()
        if not gone():
            self.pad.quit(app)
            if not self.until(gone):
                return False
        self.opened.discard(app)
        return True

    def copies(self, c):
        self.get('clip')
        total = self.read.get('clip_sum')
        if not self.pad.clip_save():
            raise Void('the clipboard holds something other than text')
        try:
            self.press(c.id)
            came, now = self.becomes('clip', lambda v: v == c.want)
        finally:
            self.pad.clip_restore()
        self.get('clip')
        if not came:
            raise Fail(f'the clipboard holds {now}, not {c.want}')
        if self.read.get('clip_sum') != total:
            raise Fail('the clipboard is not as before')
        return f'{c.want} on the clipboard; the text before is back'

    def updates(self, c):
        self.look()
        label = self.get('label:panel.update')
        before = self.get(c.value)
        self.press(c.id)
        seen = []

        def probe():
            self.look()
            for id, back in (('upgrade.cancel', 'upgrade.cancel'), ('changelog.window', 'close:changelog.window')):
                if self.present(id):
                    self.leave(back)
                    return 'leads to the new version'
            if 'panel.update' not in self.nodes:
                self.goto('settings.update')
            now = self.nodes['panel.update'].get('label')
            seen.append(now)
            if self.get(c.value) != before:
                return f'GitHub answered; the button says "{now}"'
            if now in NO_ANSWER and any(s != label for s in seen):
                return f'no answer from GitHub, and the button says so: "{now}"'
            return None
        answer = self.until(probe, UPDATE_WAIT_S)
        if not answer:
            raise Fail(f'no check was made; the button says "{seen[-1] if seen else label}"')
        return answer

    def types(self, c):
        before = self.get(c.value)
        if before:
            raise Void('the field is not empty')
        for text in ('piano', ''):
            if self.pad.type(c.id, text) or not self.becomes(c.value, lambda v: (v or 0) == len(text))[0]:
                raise Fail(f'the field does not take {len(text)} characters')
        return 'took 5 characters and gave them back'

    def taps(self, c):   # an animation: nothing on the system changes
        if self.pad.pointer(c.id, '0.5,0.5'):
            raise Fail('no place to tap')
        if not self.get(c.value):
            raise Fail('the window is gone')
        return 'tapped with the pointer; the guide stays'

    def selects(self, c):
        self.press(c.id)
        if not self.becomes(c.value, bool)[0]:
            raise Fail('not selected')
        return 'selected'

    def resets(self, c):
        self.get(c.value)
        before = {k: v for k, v in self.read.items() if k.startswith('pref.')}
        if before.get(c.value) is None:   # something to reset
            self.press('cust.bar.memory')
            self.becomes(c.value, lambda v: v is not None)
        self.press(c.id)
        came, now = self.becomes(c.value, lambda v: v is None)
        for name in [o.value for o in CONTROLS if o.place == 'settings.bar' and o.value.startswith('pref.')]:
            self.restore(name, before.get(name, DEFAULTS.get(name)))
        if not came:
            raise Fail(f'{c.value} is still {now}')
        return 'the choices are the defaults; those before are back'

    def saves(self, c):
        before = self.get(c.value)
        self.press(c.id)
        came, now = self.becomes(c.value, lambda v: v != before, 60)
        self.appears('feedback.back')
        shown = self.present('feedback.show')
        self.leave('feedback.back')
        self.pad.drop_reports()
        if not came:
            raise (Void if shown else Fail)(f'{now} new reports on the desktop')
        return 'one report on the desktop, removed again'

    def digit(self, c):
        def count(n):   # the dots' label says "1 digits entered"
            return self.becomes(c.value, lambda v: str(n) in re.findall(r'\d+', v or ''))[0]
        self.press('touchlock.key1' if c.id == 'touchlock.delete' else c.id)
        if not count(1):
            raise Fail('no digit was entered')
        self.press('touchlock.delete')
        if not count(0):
            raise Fail('the digit is not deleted')
        return 'one digit entered and deleted'

    def enter_pin(self):
        for n in (1, 3, 7, 9):
            self.press(f'touchlock.key{n}')

    def pin_page(self, c):
        self.enter_pin()
        self.press(c.id)
        gone = self.appears(c.want, gone=True)
        self.leave('touchlock.cancel')
        if not gone:
            raise Fail('it does not ask for the PIN again')
        return 'asks for the PIN again'

    def password_page(self):
        self.enter_pin()
        self.press('touchlock.next')
        self.appears('touchlock.next', gone=True)
        self.enter_pin()

    def draws(self, c):
        for _ in range(2):
            if self.pad.pointer(c.id, *PATTERN):
                raise Fail('the pattern cannot be drawn')
            self.sleep(0.6)
        came = self.appears(c.want)
        self.leave('touchlock.cancel')
        if not came:
            raise Fail('two equal patterns do not lead to the password')
        return 'the same pattern drawn twice leads to the password'

    def quits(self, c):
        self.get(c.value)
        self.press(c.id)
        came, now = self.becomes(c.value, lambda v: not v)
        if came:
            self.pad.relaunch()
        if not came or not self.becomes(c.value, bool, 20)[0] or not self.appears('bar.monitor', seconds=20):
            raise Fail('the app does not end' if not came else 'the app does not come back')
        return 'the app ended and was opened again'

    # The touch lock with a real PIN: one pass, a row for each control it uses
    def lock_row(self, c):
        if self.lock_rows is None:
            self.lock_rows = self.lock_pass()
        answer = self.lock_rows.get(c.id) or Fail('not reached: an earlier step of the touch lock failed')
        if isinstance(answer, Exception):
            raise answer
        return answer

    sets_lock = lock_page = lock_row

    def confirm(self, name, want):
        """Type the password where it is asked for, and wait for the service."""
        self.look()
        if self.present('touchlock.password'):
            if self.pad.type('touchlock.password', self.password):
                raise Fail('the password cannot be typed')
            self.press('touchlock.confirm')
        came, now = self.becomes(name, lambda v: v == want, SERVICE_WAIT_S)
        if not came:
            raise Fail(f'{name} is {now}, not {want}')
        if not self.appears('touchlock.back'):
            raise Fail('the window does not say how it ended')

    def end_with_auto_login(self):
        self.press('touchlock.offAutoLogin')
        self.appears('touchlock.password')
        self.confirm('lock.autoLoginEnabled', True)

    def lock_pass(self):
        rows = {}
        used = [c.id for c in CONTROLS if c.why == LOCK]
        self.get('lock.pinEnabled')
        before = {k: v for k, v in self.read.items() if k in ('lock.pinEnabled', 'lock.patternEnabled', 'lock.authdbEnabled', 'lock.autoLoginEnabled')}
        if not self.password or self.read.get('lock.vaultPresent') or self.read.get('lock.vaultCorrupt'):
            return {id: Skip(LOCK) for id in used}
        auto = before.get('lock.autoLoginEnabled')
        now = used[0]
        try:
            self.goto('touchlock.password')
            self.confirm('lock.pinEnabled', True)
            rows[now] = 'the PIN is stored and the touch lock is on'
            now = 'touchlock.back'
            self.press(now)
            if not self.appears('touchlock.setPin'):
                raise Fail('the start page does not come back')
            rows[now] = 'the start page is back'
            for now, on in (('touchlock.off', False), ('touchlock.on', True)):
                self.press(now)
                self.appears('touchlock.setPin', gone=True, seconds=2)
                self.confirm('lock.authdbEnabled', on)
                rows[now] = f'the login rule shows the touch lock: {on}'
                self.leave('touchlock.back')
            now = 'touchlock.first.pattern'
            self.goto('touchlock.pattern')
            for _ in range(2):
                self.pad.pointer('touchlock.grid', *PATTERN)
                self.sleep(0.6)
            self.confirm('lock.patternEnabled', True)
            self.leave('touchlock.back')
            for mode in ('pin', 'pattern'):   # a new pattern is shown first
                now = f'touchlock.first.{mode}'
                self.press(now)
                if not self.becomes('lock.defaultMode', lambda v: v == mode)[0]:
                    raise Fail(f'lock.defaultMode is not {mode}')
                rows[now] = f'lock.defaultMode became {mode}'
            now = 'touchlock.offAutoLogin'
            if auto:
                self.end_with_auto_login()
                rows[now] = 'the touch lock is off and the automatic login is back'
            else:
                rows[now] = Skip('shown only when the touch lock ended an automatic login')
        except (Fail, Void) as error:
            rows[now] = error
        finally:
            if auto and not self.get('lock.autoLoginEnabled'):   # a step failed: the tablet must not stay at its login screen
                try:
                    self.goto('touchlock')
                    self.end_with_auto_login()
                except (Fail, Void):
                    pass
            forgot = self.pad.forget_lock()
            self.get('lock.pinEnabled')
            left = [k for k, v in before.items() if self.read.get(k) != v]
            if not forgot or left:
                rows[used[0]] = Fail('the touch lock is not as before: ' + (', '.join(left) or 'the PIN could not be removed'))
        return rows

    # The run
    def restore(self, name, wanted):
        """Bring a value back through a control that sets it."""
        for c in CONTROLS:
            if c.value != name or c.do not in ('toggle', 'choose') or c.place.startswith('bar.') or self.get(name) == wanted:
                continue
            if c.do == 'choose' and c.want != wanted:
                continue
            self.goto(c.place)
            last = self.known(name)
            self.press(c.id)
            if self.becomes(name, lambda v: v != last)[1] == wanted:
                return True
        return self.get(name) == wanted

    def put_back(self, before, stored):
        """What the rows changed and left so. A choice of the app that its controls do not bring back is written into its preferences
        while it does not run: it keeps them in memory. Give (what is back, what is not)."""
        def astray():
            self.get('front')
            return [name for name, value in before.items() if self.known(name) != value]

        def through_the_controls():
            for name in astray():
                try:
                    self.restore(name, before[name])
                except (Fail, Void):
                    pass
        back, left = [], []
        for c, value in self.owed.items():
            try:
                self.goto(c.place)
                if self.get(c.value) == value:
                    continue
                self.press(c.id)
                (back if self.becomes(c.value, lambda v: v == value)[0] else left).append(c.id)
            except (Fail, Void):
                left.append(c.id)
        changed = astray()
        through_the_controls()
        choices = [name for name in astray() if name.startswith('pref.')]
        if choices and self.pad.quit('com.unixnu.piano-monitor') and self.becomes('monitor_pid', lambda v: not v)[0]:
            for name in choices:
                self.pad.set_pref(name.removeprefix('pref.'), stored.get(name))
        if not self.get('monitor_pid'):
            self.pad.relaunch()
            self.appears('bar.monitor', seconds=20)
            through_the_controls()   # what ended with the app: the display kept on
        for app in sorted(self.opened):
            (back if self.close_app(app) else left).append(app)
        wrong = astray()
        return back + [name for name in changed if name not in wrong], left + wrong

    def row(self, c):
        if c.do == 'skip':
            return 'SKIP', c.why
        try:
            if c.why == LOCK:
                return 'PASS', self.lock_row(c)
            if c.why == UNSET and (self.get('lock.pinEnabled') or self.get('lock.patternEnabled')):
                return 'SKIP', c.why   # its page cannot be reached either
            self.goto(c.place)
            if c.why and not self.present(c.id):
                return 'SKIP', c.why
            return 'PASS', getattr(self, c.do)(c)
        except Fail as error:
            return 'FAIL', str(error)
        except Void as error:
            return 'VOID', str(error)
        except Skip as error:
            return 'SKIP', str(error)

    def all(self, only=(), told=lambda row: None):
        self.get('front')
        shared = sorted({c.value for c in CONTROLS if c.value and ':' not in c.value and c.do in ('toggle', 'choose')})
        before, stored = {name: self.known(name) for name in [*shared, 'pref.TorchLevel']}, self.read
        rows = []
        for c in CONTROLS:
            if only and c.id not in only:
                continue
            began = self.clock()
            status, detail = self.row(c)
            rows.append({'control': c.id, 'action': c.do, 'changes': c.value or str(c.want or ''), 'status': status, 'detail': detail,
                         'seconds': round(self.clock() - began, 1)})
            told(rows[-1])
        self.pad.drop_reports()
        back, left = self.put_back(before, stored)
        try:
            self.goto('bar')
        except (Fail, Void):
            pass
        rows.append({'control': 'END', 'action': '', 'changes': '', 'status': 'FAIL' if left else 'PASS', 'seconds': 0,
                     'detail': ('not as before: ' + ', '.join(left) if left else f'{len(before)} system values are as before')
                               + ('; put back at the end: ' + ', '.join(back) if back else '')})
        told(rows[-1])
        return rows


# ------------------------------------------------------------------------------------------------------------------ the tablet
class PadError(Exception):
    pass


def parse_values(text):
    """session.sh's monitor_values: a value a line; preference files and piano-unlock-ctl's status are taken apart."""
    read = {}
    for line in text.splitlines():
        name, _, value = line.partition(' ')
        kind, _, source = name.partition(':')
        if source:
            try:
                raw = base64.b64decode(value)
                fields = json.loads(raw) if kind == 'json' else plistlib.loads(raw)
            except (ValueError, plistlib.InvalidFileException):
                continue
            prefix = 'lock' if kind == 'json' else DOMAINS[source]
            read.update({f'{prefix}.{k}': v for k, v in fields.items()})
        elif name:
            read[name] = value.strip()
    read['smooth'] = read.get('smooth') or '0'
    return read


class SshPad:
    """One ssh connection for the whole run: session.sh monitor answers a request a line."""
    REPLY_S = 45

    def __init__(self, pad, pssh, secret, helper):
        self.ssh = [pssh, pad, '-o', 'ConnectTimeout=8', '-o', 'ServerAliveInterval=4', '-o', 'ServerAliveCountMax=3']
        self.secret = Path(secret).read_bytes().rstrip(b'\n') + b'\n'
        token = secrets.token_hex(16)
        self.upload, self.remote = f'/private/var/tmp/piano-gui.{token}', f'/private/var/run/piano-gui.{token}'
        self.child, self.lines = None, queue.Queue()
        files = {'gui': Path(helper).read_bytes(), 'session.sh': (HERE / 'session.sh').read_bytes()}
        who = self._ssh('sysctl -n kern.bootsessionuuid; stat -f %u /dev/console; id -u').split()
        if len(who) != 3 or who[1] != who[2]:
            raise PadError('the ssh account must be the user at the screen')
        self.session = f'{self.remote}/session.sh %s {who[0]} {who[1]}'
        try:
            self._ssh(f'mkdir -m 700 {self.upload}')
            for name, data in files.items():
                self._ssh(f'cat > {self.upload}/{name}', data)
            sums = ' && '.join(f'test "$(shasum -a 256 < {self.remote}/{name})" = "{hashlib.sha256(data).hexdigest()}  -"' for name, data in files.items())
            self._root(f'mkdir -m 755 {self.remote} && install -o root -g wheel -m 0755 {self.upload}/gui {self.remote}/gui && '
                       f'install -o root -g wheel -m 0700 {self.upload}/session.sh {self.remote}/session.sh && {sums}')
            self._root(self.session % 'seed')
            self.child = subprocess.Popen([*self.ssh, 'sudo -S -p "" ' + self.session % 'monitor'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                          stderr=subprocess.DEVNULL, start_new_session=True)
            self.child.stdin.write(self.secret)
            self.child.stdin.flush()
            threading.Thread(target=self._pump, daemon=True).start()
        except BaseException:
            self.end()
            raise

    def _ssh(self, command, data=b'', seconds=60):
        try:
            done = subprocess.run([*self.ssh, command], input=data, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=seconds)
        except subprocess.TimeoutExpired:
            raise PadError('the tablet does not answer') from None
        if done.returncode:
            raise PadError(f'a setup step ended with {done.returncode}')
        return done.stdout.decode('utf-8', 'replace')

    def _root(self, command):
        return self._ssh("sudo -S -p '' /bin/bash -c '" + command.replace("'", "'\\''") + "'", self.secret)

    def _pump(self):
        for line in self.child.stdout:
            self.lines.put(line.decode('utf-8', 'replace'))
        self.lines.put(None)

    def ask(self, request, seconds=REPLY_S):
        try:
            self.child.stdin.write((request + '\n').encode())
            self.child.stdin.flush()
            text = ''
            end = time.monotonic() + seconds
            while True:
                line = self.lines.get(timeout=max(0.01, end - time.monotonic()))
                if line is None:
                    raise PadError('the connection ended')
                if line.startswith('MONITOR_DONE '):
                    return text, int(line.split()[1])
                text += line
        except (OSError, queue.Empty):
            raise PadError('the tablet does not answer') from None

    def _gui(self, request):
        text, _ = self.ask(request)
        line = next((s for s in text.splitlines() if s.startswith('GUI ')), None)
        return json.loads(line[4:]) if line else {'error': 'no answer from the helper'}

    @staticmethod
    def _wrong(answer):
        return answer.get('error') or (f'AX error {answer["status"]}' if answer.get('status') else None)

    def tree(self):
        answer = self._gui('tree')
        return answer if 'nodes' in answer else {'nodes': {}, 'windows': []}

    def values(self):
        return parse_values(self.ask('values')[0])

    def press(self, id):
        return self._wrong(self._gui(f'press {id}'))

    def close(self, window):
        return self._wrong(self._gui(f'close {window}'))

    def end(self):
        if self.child:
            self.child.stdin.close()
            try:
                self.child.wait(15)
            except subprocess.TimeoutExpired:
                self.child.kill()
                self.child.wait()
            self.child.stdout.close()
        try:
            self._root(f'if [ -x {self.remote}/session.sh ]; then {self.session % "cleanup"}; fi; rm -f {self.upload}/gui {self.upload}/session.sh; rmdir {self.upload}')
        except PadError as error:
            print(f'NOTE cleanup on the tablet is unconfirmed: {error}', file=sys.stderr)

    def type(self, id, text):
        return self._wrong(self._gui(f'type {id} {base64.b64encode(text.encode()).decode()}'))

    def pointer(self, id, *points):
        return self._wrong(self._gui(f'pointer {id} {" ".join(points)}'))

    def clip_save(self):
        return self.ask('clip-save')[1] == 0

    def clip_restore(self):
        return self.ask('clip-restore')[1] == 0

    def quit(self, bundle):
        return self.ask(f'quit {bundle}')[1] == 0

    def set_pref(self, key, value):
        kind = {bool: '-bool', int: '-int', float: '-float'}.get(type(value))
        return self.ask(f'pref {key} absent' if value is None else f'pref {key} {kind} {str(value).lower()}')[1] == 0

    def relaunch(self):
        return self.ask('relaunch')[1] == 0

    def drop_reports(self):
        return self.ask('drop-reports')[1] == 0

    def forget_lock(self):
        return self.ask('forget-lock', SERVICE_WAIT_S)[1] == 0


def main(argv=None):
    p = argparse.ArgumentParser(description='W-440: operate every control of Piano Monitor and read back what it changed')
    where = p.add_mutually_exclusive_group(required=True)
    where.add_argument('--list', action='store_true', help='print the controls, their actions and what each changes')
    where.add_argument('--pad', choices=('pad1', 'pad2'), help='the installed system of this tablet')
    p.add_argument('--gui', type=Path, default=Path('out/piano-gui-checks/gui'), help='the helper that build.sh makes')
    p.add_argument('--only', action='append', default=[], metavar='CONTROL', help='only this control (repeat for more)')
    p.add_argument('--set-lock', action='store_true', help="also store a PIN and a pattern, with PIPE_SECRET as the Mac password, and remove them")
    p.add_argument('--assume-locked', action='store_true', help='reuse the caller-held lock without releasing it')
    p.add_argument('--lock-owner', help='reuse the caller-held lock after checking its owner text')
    p.add_argument('--out', type=Path, help='save result.json in this new folder')
    a = p.parse_args(argv)
    unknown = set(a.only) - set(ENTRY)
    if unknown:
        p.error(f'unknown control {", ".join(sorted(unknown))}')
    if a.list:
        for c in CONTROLS:
            changes = ANSWERS.get(c.value, c.value) or str(c.want or '')
            print(f'{c.id:36} {c.place:20} {c.do:10} {changes}{" — " + c.why if c.why else ""}')
        return 0
    if os.environ.get('PIANO_TEST_NO_REAL_DEVICE') == '1':
        p.error('host-only mode is active (PIANO_TEST_NO_REAL_DEVICE)')
    secret = os.environ.get('PIPE_SECRET')
    if not secret or not Path(secret).is_file():
        p.error('PIPE_SECRET must name the file with the sudo password')
    if not a.gui.is_file():
        p.error(f'{a.gui} is missing: build it with build.sh')
    began = time.monotonic()
    with ExitStack() as stack:
        try:
            stack.enter_context(pad_lock(LOCK_ROOT / f'{a.pad}.lock', a.assume_locked, a.lock_owner))
        except (LockError, OSError) as error:
            p.error(str(error))
        if a.out:
            a.out.mkdir(parents=True)
        rows = []

        def told(row):
            rows.append(row)
            print(f'{row["status"]} {row["control"]}: {row["detail"]}', flush=True)
        try:
            pad = SshPad(a.pad, os.environ.get('PIPE_PSSH', '/tmp/pssh.sh'), secret, a.gui)
            stack.callback(pad.end)
            Run(pad, pad.secret.decode().rstrip('\n') if a.set_lock else None).all(a.only, told)
        except PadError as error:
            told({'control': 'END', 'action': '', 'changes': '', 'status': 'VOID', 'detail': str(error), 'seconds': 0})
    count = {s: sum(row['status'] == s for row in rows) for s in ('PASS', 'FAIL', 'VOID', 'SKIP')}
    verdict = 'FAIL' if count['FAIL'] else 'VOID' if count['VOID'] else 'PASS'
    seconds = time.monotonic() - began
    print(f'W440 {verdict} on {a.pad}: ' + ', '.join(f'{n} {s}' for s, n in count.items()) + f' in {seconds:.0f} s')
    if a.out:
        (a.out / 'result.json').write_text(json.dumps({'verdict': verdict, 'seconds': round(seconds, 1), 'rows': rows}, indent=1, ensure_ascii=False) + '\n')
    return {'PASS': 0, 'FAIL': 1, 'VOID': 3}[verdict]


if __name__ == '__main__':
    sys.exit(main())
