# SPDX-License-Identifier: GPL-2.0-or-later
"""verify_monitor_controls.py: its table against the controls in the app's sources, and its runner against a simulated app.
No tablet, no tablet lock and no window of this machine is touched."""
import base64
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
APP = TOOLS.parent / 'piano-monitor-app'
sys.path.insert(0, str(TOOLS))
import verify_monitor_controls as check


# ---------------------------------------------------------------------------------------------------- the controls in the sources
# A SwiftUI view that takes input, and a tap or drag put on another view.
SWIFT_CONTROL = re.compile(r'(?<![\w.])(?:Button|Toggle|Picker|TextField|TextEditor|SecureField|Slider|Stepper|Menu|Link|DatePicker|ColorPicker|'
                           r'PianoPatternGridView|PianoTile|PianoSwitchRow|PianoChoiceRow|PianoLinkRow|PianoPill)\s*(?=[({])|\.(?:onTapGesture|onLongPressGesture|gesture|simultaneousGesture|'
                           r'highPriorityGesture|onDrag)\s*(?=[({])')
# The app's own rows and buttons take their name as the first argument.
SWIFT_ID = re.compile(r'\(\s*id: ("[^"]*"|\w+)')
# identifier prefix: the enum whose raw values end it
SWIFT_NAMES = {'osk.': 'PianoOskLayoutMode', 'rate.': 'PianoRefreshPreset', 'settings.osk.': 'PianoOskLayoutMode', 'settings.rate.': 'PianoRefreshPreset',
               'settings.tab.': 'PianoSettingsSection', 'guide.osk.': 'PianoOskLayoutMode', 'guide.rate.': 'PianoRefreshPreset',
               'guide.touchMode.': 'PianoTouchMode', 'guide.step.': 'PianoOnboardingStep', 'feedback.category.': 'PianoFeedbackCategory'}


def closing(text, i):
    """The index after the bracket that closes the one at I. Strings, with what is interpolated in them, and comments are passed over."""
    depth = 0
    while i < len(text):
        c = text[i]
        if c == '"':
            i = string_end(text, i)
            continue
        if text.startswith('//', i):
            i = text.index('\n', i)
        elif c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
            if not depth:
                return i + 1
        i += 1
    raise ValueError('a bracket is not closed')


def string_end(text, i):
    if text.startswith('"""', i):
        return text.index('"""', i + 3) + 3
    i += 1
    while text[i] != '"':
        if text.startswith('\\(', i):
            i = closing(text, i + 1)
        else:
            i += 2 if text[i] == '\\' else 1
    return i + 1


def spaces(text, i):
    return re.compile(r'(?:\s|//[^\n]*\n)*').match(text, i).end()


def modifiers(text, i):
    """The (name, arguments) of the .modifier(...) chain after the view or modifier whose brackets start at I. A line follows it."""
    found = []
    while True:
        while text[i] in '({':
            i = closing(text, i)
            i = spaces(text, i)
            label = re.compile(r'\w+:\s*(?={)').match(text, i)
            i = label.end() if label else i
        i = spaces(text, i)
        name = re.compile(r'\.(\w+)\s*').match(text, i)
        if not name:
            return found
        i = name.end()
        end = closing(text, i) if text[i] in '({' else i
        found.append((name[1], text[i:end]))
        if text[i] not in '({':
            i = spaces(text, i)


def swift_controls(text):
    """(line, identifier source or None) of every control, comments left out."""
    text = re.sub(r'^\s*//[^\n]*', '', text, flags=re.M)
    for m in SWIFT_CONTROL.finditer(text):
        if re.findall(r'^struct \w+: (\w+)', text[:m.start()], re.M)[-1:] == ['ToggleStyle']:
            continue   # how a Toggle looks: the Toggle has the name
        own = SWIFT_ID.match(text, m.end())
        names = [own[1]] if own else [a[1:-1] for n, a in modifiers(text, m.end()) if n == 'accessibilityIdentifier']
        yield text.count('\n', 0, m.start()) + 1, names[0] if names else None, m.start(), text


def enum_values(name):
    for path in APP.glob('*/*.swift'):
        body = re.search(rf'enum {name}\b[^{{]*{{(.*?)\n\s*(?:public |static |var |init|func )', path.read_text(), re.S)
        if body:
            values = []
            for line in re.findall(r'^\s*case (.+)$', body[1], re.M):
                for case in line.split('//')[0].split(','):
                    word, _, raw = case.partition('=')
                    values.append(raw.strip().strip('"') or word.strip())
            return values
    raise AssertionError(f'enum {name} is not in the sources')


def expand_swift(source, at, text, where):
    if source.startswith('"') and '\\(' not in source:
        return [source.strip('"')]
    if re.fullmatch(r'\w+', source):   # the parameter of a helper: every call gives a literal
        name, view = [m for m in re.finditer(r'func (\w+)\(|struct (\w+)', text[:at])][-1].groups()
        if view:   # one of the views of SWIFT_ID: where it is used, its name is read
            assert re.search(rf'struct {view}: View {{\s*let {source}: String\n', text), f'{where}: {source} is not the first argument of {view}'
            return []
        calls = [text[m.end() - 1:closing(text, m.end() - 1)] for m in re.finditer(rf'(?<!func )(?<!\.)\b{name}\(', text)]
        unnamed = re.search(rf'func {name}\(_ {source}:', text)
        given = [re.search(r'^\("([^"]+)"' if unnamed else rf'\b{source}: "([^"]+)"', c) for c in calls]
        assert calls and all(given), f'{where}: a call of {name} gives no literal {source}'
        return [g[1] for g in given]
    view_row = re.fullmatch(r'"\\\((\w+)\)([\w.]+)"', source)
    if view_row:   # a row of a view that several pages have: the page gives the first part of the name
        view = re.findall(r'struct (\w+)', text[:at])[-1]
        given = [name for p in sorted(APP.glob('*/*.swift')) for name in re.findall(rf'\b{view}\({view_row[1]}: "([^"]+)"', p.read_text())]
        assert given, f'{where}: nobody uses {view}'
        return [name + view_row[2] for name in given]
    if ' ? ' in source:
        return re.findall(r'"([^"]+)"', source)
    prefix = source.strip('"').split('\\(')[0]
    if prefix == 'touchlock.key':
        return [f'touchlock.key{n}' for n in range(10)]
    if prefix == 'cust.refresh.':
        return [prefix + n for n in re.search(r'ForEach\(\[([\d, ]+)\][^\n]*\n[^\n]*\n\s*PianoChoiceRow\(id: "cust\.refresh', text)[1].split(', ')]
    if prefix == 'cust.place.bar.':
        return [prefix + name for name in switch_names()]
    if prefix == 'settings.pen.':   # buttons(BUTTON, "name", ...), with a row for each action
        actions = re.search(r'typedef enum \{([^}]*), kPenActionCount \} PenAction;', (TOOLS.parent / 'piano-pen/PenButtons.h').read_text())[1].split(',')
        return [f'{prefix}{name}.{i}' for name in re.findall(r'\bbuttons\(\w+, "(\w+)"', text) for i in range(len(actions))]
    if prefix == 'panel.boot.':
        return [prefix + name for name in boot_names()]
    assert prefix in SWIFT_NAMES, f'{where}: say in SWIFT_NAMES what {source} becomes'
    return [prefix + value for value in enum_values(SWIFT_NAMES[prefix])]


def boot_names():
    """The systems a tablet can start: each has a row when it is installed."""
    profile = (APP / 'Panel/status-profile.json5').read_text()
    return re.findall(r'\bid: "([^"]+)"', re.search(r'targets: \[(.*?)\n    \]', profile, re.S)[1])


def switch_names():
    profile = re.search(r'controls: \[(.*?)\n  \]', (APP / 'Panel/status-profile.json5').read_text(), re.S)[1]
    built = re.findall(r'self\.identifier = (.*);', (APP / 'Panel/Controls.m').read_text())
    return re.findall(r'\bid: "([^"]+)"', profile) + re.findall(r'@"([^"]+)"', ' '.join(built))


def expand_objc(source, text, where):
    if source.startswith('@"'):
        return [source[2:-1]]
    if source.startswith('[@"bar.control." '):
        return [f'bar.control.{name}' for name in switch_names()]
    raise AssertionError(f'{where}: say here what {source} becomes')


def objc_controls(path):
    text = path.read_text()
    lines = text.split('\n')
    for i, line in enumerate(lines):
        where = f'{path.name}:{i + 1}'
        if line.lstrip().startswith(('//', '-', '@property', '#define')):
            continue
        if not re.search(r'\baction:(?:@selector|action\b)|\.action = @selector|checkboxWithTitle:', line):
            continue
        name = next((m for s in lines[i:i + 9] if (m := re.search(r'\.accessibilityIdentifier = (.*);', s))), None)
        yield where, expand_objc(name[1], text, where) if name else None
    alerts, named = text.count('[[NSAlert alloc] init]'), re.findall(r'nameDialog\(\w+, @"(\w+)", (.*)\);', text)
    if alerts != len(named):
        yield f'{path.name}: {alerts} dialogs, {len(named)} of them named', None
    for dialog, buttons in named:
        yield f'{path.name}: dialog {dialog}', [f'{dialog}.{b}' for b in dict.fromkeys(re.findall(r'@"(\w+)"', buttons))]


def controls_in_the_sources():
    found, nameless = {}, []
    for path in sorted(p for p in APP.glob('**/*.swift') if 'tests' not in p.parts):
        for line, source, at, text in swift_controls(path.read_text()):
            where = f'{path.name}:{line}'
            if source is None:
                nameless.append(where)
            else:
                found.update(dict.fromkeys(expand_swift(source, at, text, where), where))
    for path in sorted((APP / 'Panel').glob('*.m')):
        for where, names in objc_controls(path):
            if names is None:
                nameless.append(where)
            else:
                found.update(dict.fromkeys(names, where))
    # The password goes into AppKit's own field, made by a representable.
    # The digits are the lock screen's pad, which names its keys itself.
    assert 'PianoPinDigitPad(' in (APP / 'TouchLock/PianoTouchLockView.swift').read_text()
    assert '.accessibilityIdentifier("touchlock.key\\(digit)")' in (APP.parent / 'piano-unlock/Plugin/PianoPinPadView.swift').read_text()
    found.update({f'touchlock.key{n}': 'PianoPinPadView.swift' for n in range(10)})
    for name, path in (('touchlock.password', 'TouchLock/PianoTouchLockView.swift'), ('face.password', 'FaceUnlock/PianoFaceView.swift')):
        assert f'box.field.setAccessibilityIdentifier("{name}")' in (APP / path).read_text()
        found[name] = path
    return found, nameless


PAGES = ('guide.unlock',)   # a page that is known by its own name, whatever it shows


class Table(unittest.TestCase):
    def test_every_control_of_the_app_has_an_entry(self):
        found, nameless = controls_in_the_sources()
        self.assertEqual(nameless, [], 'controls without an accessibility identifier')
        self.assertGreater(len(found), 150)
        self.assertEqual({k: v for k, v in found.items() if k not in check.ENTRY}, {}, 'controls without an entry in verify_monitor_controls.CONTROLS')
        self.assertEqual(set(check.ENTRY) - set(found), set(), 'entries whose control is no longer in the sources')
        self.assertEqual(len(check.ENTRY), len(check.CONTROLS), 'two entries for one control')

    def test_a_new_control_is_noticed(self):
        nameless = [s for _, s, *_ in swift_controls('Button(action: { a("\\(b(")"))") }) { Text("x") }.disabled(x == .y)\nToggle(isOn: $on) { }\n}')]
        self.assertEqual(nameless, [None, None])
        named = [s for _, s, *_ in swift_controls('Button { go() } label: { Text("}") } // {\n  .buttonStyle(.plain)\n  .accessibilityIdentifier("new.one")\n  .padding()\n}')]
        self.assertEqual(named, ['"new.one"'])
        rows = 'struct Page {\n  func flag(_ id: String) { PianoSwitchRow(id: id, title: "x") { } }\n  var body { flag("a.one"); flag("a.two"); PianoPill(id: "a.three", title: "y") { } }\n}'
        self.assertEqual([expand_swift(s, at, text, '') for _, s, at, text in swift_controls(rows)], [['a.one', 'a.two'], ['a.three']])
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'View.m'
            source.write_text('    x.action = @selector(go:);\n' + '\n' * 9 + '    b.action = @selector(go:);\n    b.accessibilityIdentifier = @"a.b";\n')
            self.assertEqual([names for _, names in objc_controls(source)], [None, ['a.b']])

    def test_every_entry_says_what_must_happen(self):
        for c in check.CONTROLS:
            with self.subTest(control=c.id):
                if c.do == 'skip':
                    self.assertTrue(c.why)
                    continue
                self.assertTrue(callable(getattr(check.Run, c.do)))
                self.assertIn(c.place, check.PLACES)
                self.assertTrue(c.value or c.want, 'neither a value nor a window')
                for step in c.back.split():
                    self.assertTrue(step.startswith('close:') or step in check.ENTRY, step)
        for place, (parent, opener, marker) in check.PLACES.items():
            self.assertTrue(parent is None or parent in check.PLACES, place)
            self.assertTrue(opener is None or opener in check.ENTRY, place)
            self.assertTrue(marker.removeprefix('enabled:') in check.ENTRY or marker in check.WINDOWS or marker in PAGES, place)
        for page in PAGES:
            self.assertIn(f'.accessibilityIdentifier("{page}")', (APP / 'Onboarding/PianoOnboardingViews.swift').read_text())

    def test_the_values_are_those_of_the_app(self):
        prefs = (APP / 'Panel/Prefs.m').read_text()
        flags = dict(re.findall(r'\[(\w+)\] = { @"(\w+)"', prefs))
        rows = re.findall(r'flag\("(cust\.\w+\.\w+)", \.(\w+),', (APP / 'Panel/PianoSettingsPages.swift').read_text())
        self.assertEqual(check.MONITOR_FLAGS, {label: flags[flag] for label, flag in rows})
        self.assertEqual(set(check.SWITCHES), set(switch_names()))
        keys = re.search(r'ps_key_names\[PS_NKEYS\] = {(.*?)}', (TOOLS.parent / 'piano-power-settings/PowerSettingsModel.h').read_text(), re.S)[1]
        used = {c.value.partition('.')[2] for c in check.CONTROLS if c.value.startswith('system.')}
        self.assertEqual(used, set(re.findall(r'"(\w+)"', keys)))
        core = (APP / 'Panel/PianoControlCenterCore.swift').read_text()
        for title in check.NO_ANSWER:
            self.assertIn(f'"{title}"', core)
        for window in check.WINDOWS:
            self.assertTrue(any(f'"{window}"' in p.read_text() for p in APP.glob('*/*.*') if p.suffix in ('.m', '.swift')), window)


# ------------------------------------------------------------------------------------------------------------- the runner, simulated
class FakePad:
    """The app as its table describes it. FAULTS: 'dead:ID' does nothing, 'gone:ID' is not shown, 'grey:ID' is greyed out, 'once:ID' works
    only the first time; 'hot' refuses the light, 'warm' puts it out after 3 presses, 'slow' leaves an app without its name for 5 s, 'stays' keeps opened apps open."""
    TABS = {f'settings.tab.{page}': 'touchlock' if page == 'lock' else f'settings.{page}' for page in check.PAGES}

    def __init__(self, *faults, **values):
        self.faults = set(faults)
        self.now = 0.0
        self.popover = self.dialog = self.recorded = None
        self.pairing = False
        self.quit_app = self.chosen = False
        self.open, self.page = {}, 'settings.display'   # window: page; the settings window's last one
        self.typed, self.pin, self.drawn, self.clip, self.lock_log = {}, '', 0, ('other', 'sum-of-other'), []
        self.saved = self.clip
        self.pressed, self.lit_for, self.named_at, self.written, self.closed = set(), 0, 0.0, [], []
        self.v = {'touch_mode': '0', 'panel_hz': '120', 'torch_ma': '0', 'torch_state': 'off', 'keep_awake': '0', 'smooth': '0', 'monitor_pid': '71', 'reports': '0',
                  'front': 'com.unixnu.piano-monitor', 'apps': 'com.apple.finder com.unixnu.piano-monitor', 'system.ChargeLimit': 'on',
                  'osk.LayoutMode': 'split', 'pref.LastUpdateCheck.a/b': 100.0, 'lock.vaultPresent': False, 'lock.vaultCorrupt': False,
                  'lock.pinEnabled': False, 'lock.patternEnabled': False, 'lock.authdbEnabled': False, 'lock.autoLoginEnabled': True,
                  'lock.defaultMode': 'pin', 'pref.showGPU': False, **values}
        self.boxes = {'cust.launchAtLogin': 1, 'upgrade.keepShared': 1}

    def clock(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds

    def places(self):
        if self.v['torch_ma'] != '0' and ('hot' in self.faults or 'warm' in self.faults and self.lit_for >= 3):
            self.v.update(torch_ma='0', torch_state='off (battery temperature)')
        if self.quit_app:
            return []
        if self.dialog:
            return ['bar', self.dialog]
        found = ['bar'] + [f'bar.{n}' for n in check.SWITCHES if self.v.get(f'pref.BarControl.{n}')]
        if self.popover:
            found.append(self.popover)
            if self.popover == 'panel' and self.v['torch_ma'] != '0':
                found.append('panel.lit')
        if 'settings' in self.open:
            found += ['settings'] + (['settings.lit'] if self.open['settings'] == 'settings.display' else [])
        return found + list(self.open.values())

    def shown(self):
        places = self.places()
        found = {c.id for c in check.CONTROLS if c.place in places and c.do != 'skip'}
        if self.dialog == 'boot':
            found = {'boot.cancel'}
        page = self.open.get('settings')
        found = {i for i in found if not i.startswith('settings.tab.')} | (set(self.TABS) if page else set())
        if self.popover in ('panel.keyboard', 'panel.rate'):
            found.add('panel.back')
        if page in ('touchlock.pin', 'touchlock.pattern', 'touchlock.again', 'touchlock.password'):
            found.add('touchlock.cancel')
        if page == 'touchlock.again':
            found |= {f'touchlock.key{n}' for n in range(10)} | {'touchlock.delete'}
        if page == 'touchlock.done':
            found |= {'touchlock.back'}
        if page == 'touchlock.password':
            found |= {'touchlock.password', 'touchlock.confirm'}
        on = self.v['lock.authdbEnabled']
        for id, there in {'touchlock.off': on, 'touchlock.offAutoLogin': on, 'touchlock.on': self.v['lock.vaultPresent'] and not on,
                          **dict.fromkeys(('touchlock.first.pin', 'touchlock.first.pattern'), self.v['lock.pinEnabled'] and self.v['lock.patternEnabled'])}.items():
            if not (page == 'touchlock' and there):
                found.discard(id)
        if page != 'touchlock.done':
            found.discard('touchlock.back')
        if 'settings.pen.pair' in found and self.pairing:   # one button: it pairs, and cancels while it runs
            found = found - {'settings.pen.pair'} | {'settings.pen.cancel'}
        page = self.open.get('feedback')
        if page:
            if page in ('feedback.preview', 'feedback.saved'):
                found -= {i for i in found if i.startswith('feedback.') and check.ENTRY[i].place != page}
            else:
                found |= {c.id for c in check.CONTROLS if c.place in ('feedback', 'feedback.chosen') and c.do != 'skip'}
                found -= {'feedback.record', 'feedback.recordStop', 'feedback.recordDrop'}
                found.add({None: 'feedback.record', 'on': 'feedback.recordStop', 'done': 'feedback.recordDrop'}[self.recorded])
        page = self.open.get('guide')
        if page and page != 'guide':
            found |= {c.id for c in check.CONTROLS if c.id.startswith('guide.step.')} | {'guide.back', 'guide.next'}
            if page.startswith('guide.unlock'):   # with a lock set there is nothing to draw and nothing to put off
                found.add('guide.unlock')
                if self.v['lock.pinEnabled'] or self.v['lock.patternEnabled']:
                    found -= {'guide.usePin', 'guide.usePattern', 'guide.later'}
                else:
                    found -= {'guide.lockSettings', 'guide.next'}
        return {i for i in found if f'gone:{i}' not in self.faults}

    def tree(self):
        nodes = {}
        for id in self.shown():
            node = nodes[id] = {'enabled': f'grey:{id}' not in self.faults, 'label': id}
            if id in ('feedback.preview', 'feedback.save'):
                node['enabled'] = self.chosen and self.recorded != 'on'
            if id in self.boxes:
                node['value'] = self.boxes[id]
            if id not in PAGES and check.ENTRY[id].do == 'types':
                node['value'] = len(self.typed.get(id, ''))
            if id == self.chosen:
                node['selected'] = True
        if 'touchlock.key1' in nodes:
            nodes['touchlock.digits'] = {'label': f'{len(self.pin)} digits entered'}
        if 'panel.update' in nodes:
            nodes['panel.update']['label'] = getattr(self, 'update_label', 'Check for Updates')
        return {'nodes': nodes, 'windows': [f'{w}.window' for w in self.open]}

    def values(self):
        self.places()
        return {**self.v, 'clip': self.clip[0], 'clip_sum': self.clip[1], **({'front': ''} if self.now < self.named_at else {})}

    def close(self, name):
        self.open.pop(name.removesuffix('.window'), None)

    def window(self, name, page):
        self.popover = None
        self.open[name] = page

    def settings(self, page):
        self.pin, self.drawn, self.page = '', 0, page
        self.window('settings', page)

    def set(self, c):
        old = self.v.get(c.value, check.DEFAULTS.get(c.value))
        if c.value == 'torch_ma':
            if c.do == 'choose':   # the level to switch on with; a light that is on follows
                self.v['pref.TorchLevel'] = int(c.want)
            new = '0' if (old == '0') == (c.do == 'choose') else str(self.v.get('pref.TorchLevel', 100))
            if old == '0' != new:
                self.lit_for = 0
            self.v['torch_state'] = 'off (asked)' if new == '0' else f'on {new} mA'
        elif c.do == 'choose':
            new = c.want
        elif c.value.startswith('pref.'):   # Prefs.m keeps no default
            usual = c.id in check.MONITOR_FLAGS
            new = not (usual if old is None else old)
            if new == usual:
                new = None
        else:
            new = {'0': '1', '1': '0', 'on': 'off', 'off': 'on', True: False, False: True}[old]
        if new is None:
            self.v.pop(c.value, None)
        else:
            self.v[c.value] = new

    def press(self, id):
        if id not in self.shown():
            return 'monitor-control-missing'
        if not self.tree()['nodes'][id]['enabled']:
            return 'monitor-control-disabled'
        if f'dead:{id}' in self.faults or f'once:{id}' in self.faults and id in self.pressed:
            return None
        self.pressed.add(id)
        self.lit_for += 1
        c = check.ENTRY[id]
        dialog = {'panel.upgrade': 'upgrade'}.get(id, 'boot' if id.startswith('panel.boot.') else None)
        steps = {'touch': 'guide.touch', 'keyboard': 'guide.keyboard', 'displayPower': 'guide.display', 'unlock': 'guide.unlock', 'bootOta': 'guide.end', 'hello': 'guide'}
        if c.value.startswith('value:') and id in self.boxes:
            self.boxes[id] ^= 1
        elif c.do in ('toggle', 'choose') and ':' not in c.value:
            self.set(c)
            if self.popover:   # a choice goes back to the tiles
                self.popover = 'panel'
        elif id.startswith('touchlock.first.'):
            self.v['lock.defaultMode'] = c.want
        elif id == 'bar.monitor':
            self.popover = None if self.popover else 'panel'
        elif dialog:
            self.dialog = dialog
        elif id in ('tile.keyboard', 'tile.rate', 'panel.back'):
            self.popover = {'tile.keyboard': 'panel.keyboard', 'tile.rate': 'panel.rate'}.get(id, 'panel')
        elif id in self.TABS:
            self.settings(self.TABS[id])
        elif id in ('panel.settings', 'panel.status', 'tile.torchLevels', 'settings.author', 'guide.lockSettings'):
            self.settings({'panel.settings': self.page, 'panel.status': 'settings.energy', 'tile.torchLevels': 'settings.display', 'settings.author': 'settings.help',
                           'guide.lockSettings': 'touchlock'}[id])
        elif id == 'settings.close':
            del self.open['settings']
        elif id == 'panel.guide':
            self.window('guide', 'guide')
        elif id in ('panel.report', 'panel.feedback'):
            self.window('feedback', 'feedback')
        elif id == 'menu.showChangelog':
            self.window('changelog', 'changelog')
        elif id == 'upgrade.news':
            self.dialog = None
            self.window('changelog', 'changelog.asked')
        elif id == 'changelog.upgrade':
            del self.open['changelog']
            self.dialog = 'upgrade'
        elif id == 'changelog.close':
            del self.open['changelog']
        elif id == 'menu.quitApp':
            self.quit_app, self.v['monitor_pid'], self.popover, self.open = True, '', None, {}
        elif c.do == 'updates':
            if 'offline' in self.faults:
                self.update_label = check.NO_ANSWER[0]
            else:
                self.v['pref.LastUpdateCheck.a/b'] += 1
                self.update_label = 'Up to Date: v1'
        elif id == 'cust.reset':
            self.v = {k: v for k, v in self.v.items() if not k.startswith('pref.') or 'Update' in k}
        elif id in ('boot.cancel', 'upgrade.cancel'):
            self.dialog = None
        elif id.startswith('settings.pen.'):
            self.pairing = id == 'settings.pen.pair'
        elif c.do == 'copies':
            self.clip = (c.want, 'sum-of-' + c.want)
        elif c.do == 'front':
            self.v['front'] = c.want or 'com.apple.Safari'
            self.v['apps'] += ' ' + self.v['front']
            self.named_at = self.now + 5 if 'slow' in self.faults else 0.0
        elif c.do == 'selects':
            self.chosen = id
        elif id.startswith('feedback.'):
            if id == 'feedback.record':
                self.recorded = 'on'
            elif id == 'feedback.recordStop':
                self.recorded = 'done'
            elif id == 'feedback.recordDrop':
                self.recorded = None
            elif id == 'feedback.preview':
                self.open['feedback'] = 'feedback.preview'
            elif id == 'feedback.save':
                self.open['feedback'], self.v['reports'] = 'feedback.saved', str(int(self.v['reports']) + 1)
            elif id == 'feedback.done':
                del self.open['feedback']
            else:
                self.open['feedback'] = 'feedback'
        elif id in ('guide.usePin', 'guide.usePattern'):
            self.open['guide'] = {'guide.usePin': 'guide.unlock.pin', 'guide.usePattern': 'guide.unlock'}[id]
        elif id in ('guide.begin', 'guide.back', 'guide.next', 'guide.later') or id.startswith('guide.step.'):
            page = {'guide.begin': 'guide.unlock', 'guide.back': 'guide.unlock' if self.open['guide'] == 'guide.touch' else 'guide',
                    'guide.next': 'guide.keyboard', 'guide.later': 'guide.touch'}.get(id)
            self.open['guide'] = page or steps[id.split('.')[2]]
        elif id == 'guide.start':
            del self.open['guide']
        elif id.startswith('touchlock.'):
            self.lock(id)
        return None

    def lock(self, id):
        page = self.open['settings']
        if id in ('touchlock.setPin', 'touchlock.setPattern'):
            self.pin, self.drawn = '', 0
            self.open['settings'] = {'touchlock.setPin': 'touchlock.pin', 'touchlock.setPattern': 'touchlock.pattern'}[id]
        elif id in ('touchlock.cancel', 'touchlock.back'):
            self.pin, self.drawn, self.open['settings'] = '', 0, 'touchlock'
        elif id.startswith('touchlock.key'):
            self.pin += id[-1]
            if page == 'touchlock.again' and len(self.pin) == 4:
                self.wants, self.open['settings'] = 'lock.pinEnabled', 'touchlock.password'
        elif id == 'touchlock.delete':
            self.pin = self.pin[:-1]
        elif id == 'touchlock.next':
            self.pin, self.open['settings'] = '', 'touchlock.again'
        elif id == 'touchlock.offAutoLogin':
            self.wants, self.open['settings'] = 'lock.autoLoginEnabled', 'touchlock.password'
        elif id in ('touchlock.off', 'touchlock.on'):
            self.v['lock.authdbEnabled'], self.open['settings'] = id == 'touchlock.on', 'touchlock.done'
        elif id == 'touchlock.confirm' and self.typed.pop('touchlock.password', '') == 'the password':
            self.v[self.wants], self.open['settings'] = True, 'touchlock.done'
            if self.wants == 'lock.patternEnabled':
                self.v['lock.defaultMode'] = 'pattern'
            on = self.wants != 'lock.autoLoginEnabled'
            self.v.update({'lock.vaultPresent': True, 'lock.authdbEnabled': on, 'lock.autoLoginEnabled': not on})

    def type(self, id, text):
        if id not in self.shown():
            return 'monitor-control-missing'
        self.typed[id] = text

    def pointer(self, id, *points):
        if id not in self.shown():
            return 'monitor-control-missing'
        if id == 'touchlock.grid':
            self.drawn += 1
            if self.drawn == 2:
                self.wants, self.open['settings'] = 'lock.patternEnabled', 'touchlock.password'

    def clip_save(self):
        self.saved = self.clip
        return 'picture' not in self.faults

    def clip_restore(self):
        self.clip = self.saved
        return True

    def quit(self, bundle):
        self.closed.append(bundle)
        if bundle == 'com.unixnu.piano-monitor':
            self.quit_app, self.v['monitor_pid'], self.v['keep_awake'], self.popover, self.open = True, '', '0', None, {}
        elif 'stays' not in self.faults:
            self.v['front'] = 'com.unixnu.piano-monitor'
            self.v['apps'] = ' '.join(a for a in self.v['apps'].split() if a != bundle)
        return True

    def set_pref(self, key, value):
        assert self.quit_app, 'the app keeps its choices in memory'
        self.written.append(key)
        if value is None:
            self.v.pop('pref.' + key, None)
        else:
            self.v['pref.' + key] = value
        return True

    def relaunch(self):
        self.quit_app, self.v['monitor_pid'] = False, '72'
        return True

    def drop_reports(self):
        self.v['reports'] = '0'
        return True

    def forget_lock(self):
        self.lock_log.append('forget')
        self.v.update({'lock.vaultPresent': False, 'lock.pinEnabled': False, 'lock.patternEnabled': False, 'lock.authdbEnabled': False})
        return True


def operate(*faults, password=None, only=(), **values):
    pad = FakePad(*faults, **values)
    rows = check.Run(pad, password, pad.clock, pad.sleep).all(only)
    return {r['control']: (r['status'], r['detail']) for r in rows}, pad


class Runner(unittest.TestCase):
    def wrong(self, rows, *allowed):
        return {k: v for k, v in rows.items() if v[0] not in ('PASS', 'SKIP', *allowed)}

    def test_every_control_is_operated_and_everything_is_as_before(self):
        before = FakePad().v
        rows, pad = operate()
        self.assertEqual(self.wrong(rows), {})
        self.assertEqual(set(rows), set(check.ENTRY) | {'END'})
        moved = {'monitor_pid', 'torch_state', 'front', 'apps', 'pref.LastUpdateCheck.a/b'}
        now = {k: v for k, v in pad.v.items() if k not in moved and v not in (None, False, check.DEFAULTS.get(k))}
        self.assertEqual(now, {k: v for k, v in before.items() if k not in moved and v not in (None, False, check.DEFAULTS.get(k))})
        self.assertEqual(pad.clip[0], 'other')
        self.assertEqual({k for k, v in rows.items() if v[0] == 'SKIP'}, {c.id for c in check.CONTROLS if c.do == 'skip' or c.why in (check.LOCK, check.HAS_LOCK)})

    maxDiff = None

    def test_the_touch_lock_is_set_and_removed(self):
        rows, pad = operate(password='the password')
        self.assertEqual(self.wrong(rows), {})
        self.assertEqual({c.id: rows[c.id][0] for c in check.CONTROLS if c.why == check.LOCK and rows[c.id][0] != 'PASS'}, {})
        self.assertEqual(pad.lock_log, ['forget'])
        self.assertTrue(pad.v['lock.autoLoginEnabled'])

    def test_a_failed_touch_lock_leaves_the_automatic_login(self):
        rows, pad = operate('dead:touchlock.first.pattern', password='the password', only=['touchlock.first.pattern'])
        self.assertEqual((rows['touchlock.first.pattern'][0], pad.lock_log), ('FAIL', ['forget']))
        self.assertTrue(pad.v['lock.autoLoginEnabled'])

    def test_a_stored_pin_is_never_replaced(self):
        rows, pad = operate(password='the password', only=['touchlock.confirm'], **{'lock.vaultPresent': True, 'lock.pinEnabled': True})
        self.assertEqual((rows['touchlock.confirm'][0], pad.lock_log), ('SKIP', []))

    def test_the_guide_with_a_lock_set_has_nothing_to_draw(self):
        ids = ['guide.begin', 'guide.usePin', 'guide.usePattern', 'guide.later', 'guide.lockSettings']
        rows, _ = operate(only=ids, **{'lock.vaultPresent': True, 'lock.patternEnabled': True})
        self.assertEqual([rows[i][0] for i in ids], ['PASS', 'SKIP', 'SKIP', 'SKIP', 'PASS'])

    def test_a_dead_control_fails(self):
        for c in check.CONTROLS:
            if c.do in ('skip', 'types', 'taps', 'draws') or c.why == check.LOCK:
                continue
            with self.subTest(control=c.id):
                lock = {'lock.vaultPresent': True, 'lock.patternEnabled': True} if c.why == check.HAS_LOCK else {}
                self.assertEqual(operate(f'dead:{c.id}', only=[c.id], **lock)[0][c.id][0], 'FAIL')

    def test_a_control_that_is_not_there_fails(self):
        for id in ('tile.torch', 'panel.boot.macos', 'touchlock.grid', 'settings.tab.boot', 'guide.osk.1'):
            with self.subTest(control=id):
                self.assertEqual(operate(f'gone:{id}', only=[id])[0][id][0], 'FAIL')
        self.assertEqual(operate('gone:panel.boot.ubuntu', only=['panel.boot.ubuntu'])[0]['panel.boot.ubuntu'][0], 'SKIP')

    def test_what_cannot_be_measured_is_void(self):
        self.assertEqual(operate('grey:tile.chargeLimit', only=['tile.chargeLimit'])[0]['tile.chargeLimit'][0], 'VOID')
        self.assertEqual(operate('picture', only=['packs.metal'])[0]['packs.metal'][0], 'VOID')
        self.assertEqual(operate(only=['rate.60'], panel_hz='75')[0]['rate.60'][0], 'VOID')

    def test_a_light_that_went_out_says_why(self):
        for fault, only in (('hot', ['torch.100']), ('hot', ['tile.torch']), ('warm', ['tile.torchLevels', 'torch.200', 'torch.400'])):
            with self.subTest(fault=fault, only=only):
                rows, pad = operate(fault, only=only)
                self.assertEqual((rows[only[-1]], rows['END'][0]), (('FAIL', "the light is off; the driver's last reason: battery temperature"), 'PASS'))
                self.assertEqual((pad.v['torch_ma'], pad.v.get('pref.TorchLevel', 100)), ('0', 100))
        # Its page is open from the row before, and the light was never on: it is switched on first.
        rows, _ = operate(only=['tile.smoothFirst', 'torch.100'])
        self.assertEqual(self.wrong(rows), {})

    def test_an_app_that_starts_slowly_is_waited_for(self):
        for id in ('panel.lockSettings', 'changelog.releases'):
            with self.subTest(control=id):
                rows, pad = operate('slow', only=[id])
                self.assertEqual((rows[id][0], len(pad.closed)), ('PASS', 1))

    def test_what_a_row_left_changed_is_put_back(self):
        # Its own control does not bring it back: written into the preferences while the app is closed. What ended with the app is back too.
        for before in (None, True):
            with self.subTest(before=before):
                rows, pad = operate('once:settings.reverseMouse', 'gone:bar.control.reverse-mouse', only=['settings.reverseMouse'], keep_awake='1',
                                    **({} if before is None else {'pref.ReverseMouseScroll': before}))
                self.assertEqual(rows['settings.reverseMouse'][0], 'FAIL')
                self.assertEqual(rows['END'][0], 'PASS')
                self.assertIn('put back at the end: pref.ReverseMouseScroll', rows['END'][1])
                self.assertEqual((pad.v.get('pref.ReverseMouseScroll'), pad.v['keep_awake'], pad.written, pad.quit_app), (before, '1', ['ReverseMouseScroll'], False))
        # A value of the system that no control brings back is named.
        rows, _ = operate('once:tile.touchMode', 'gone:settings.touch.direct', 'gone:guide.touchMode.0', only=['tile.touchMode'])
        self.assertEqual(rows['END'], ('FAIL', 'not as before: touch_mode'))
        # An app that does not close.
        rows, _ = operate('stays', only=['panel.lockSettings'])
        self.assertEqual(rows['END'], ('FAIL', 'not as before: com.apple.systempreferences'))
        # Nothing to say.
        self.assertNotIn('put back', operate(only=['tile.touchMode'])[0]['END'][1])

    def test_no_answer_from_the_network_must_be_said(self):
        self.assertIn('no answer', operate('offline', only=['panel.update'])[0]['panel.update'][1])


class Transport(unittest.TestCase):
    def test_values(self):
        plist = base64.b64encode(plistlib.dumps({'ChargeLimit': 'on'})).decode()
        status = base64.b64encode(json.dumps({'pinEnabled': True}).encode()).decode()
        read = check.parse_values(f'touch_mode 1\ntorch_ma \nplist:system {plist}\nplist:com.unixnu.piano \njson:lock {status}\nfront com.apple.finder\n')
        self.assertEqual(read, {'touch_mode': '1', 'torch_ma': '', 'system.ChargeLimit': 'on', 'lock.pinEnabled': True, 'front': 'com.apple.finder', 'smooth': '0'})

    @unittest.skipUnless(sys.platform == 'darwin', 'session.sh uses the BSD tools of macOS')
    def test_requests(self):
        """session.sh's request loop with stand-ins for the tablet's tools."""
        source = (TOOLS / 'session.sh').read_text()
        body = source[source.index('vault=/private'):source.index('\ncase $op in\n    seed|')]
        with tempfile.TemporaryDirectory() as folder:
            tools = Path(folder) / 'tools'
            tools.mkdir()
            # lsappinfo as macOS 27.2 prints it, asked for the bundle identifier or the process
            app = ('case "$*" in front) echo "ASN:0x0-0xf00f:" ;; list) ;; *) echo "[ NULL ]  ASN:0x0-0xf00f: (in front) "\n'
                   'case "$*" in *pid*) echo "    bundleID=[ NULL ] "; echo "    pid = 4711 !cgsConnection !signalled type=[ NULL ] " ;;\n'
                   '*) echo "    bundleID=\\"com.apple.finder\\""; echo "    bundle path=[ NULL ] " ;; esac ;; esac')
            for name, text in {'defaults': 'case $1 in write|delete) echo "defaults $*" ;; *) echo 1 ;; esac', 'lsappinfo': app, 'pbpaste': 'printf words'}.items():
                (tools / name).write_text(f'#!/bin/bash\n{text}\n')
                (tools / name).chmod(0o755)
            stubs = ('set -euo pipefail\nuid=501 dir=$1\nasuser() { printf "gui"; printf " <%s>" "$@"; printf "\\n"; if [[ $1 == monitor-type ]]; then cat; fi; }\n'
                     'launchctl() { shift 7; "$@"; }\ndscl() { echo "NFSHomeDirectory: $dir/home"; }\nid() { echo user; }\nsysctl() { echo "a=1 selected_hz=120 b=2"; }\n'
                     'ioreg() { printf \'%s\\n\' \'  | "piano-torch-ma" = 0\' \'  | "piano-torch-state" = "off (battery temperature)"\'; }\nkill() { echo "kill $*"; }\npmset() { echo none; }\npgrep() { echo 71; }\n')
            requests = ('tree\npress a.b#2\nclose About Piano Monitor\npointer grid 0.1,0.2 0.3,0.4\ntype f cGlhbm8gMQ==\nnonsense\nvalues\n'
                        'quit com.apple.finder\npref BarControl.keep-awake -bool true\npref TorchLevel absent\n')
            done = subprocess.run(['/bin/bash', '-c', stubs + body + '\nmonitor_requests', 'bash', folder], input=requests, capture_output=True, text=True,
                                  env={'PATH': f'{tools}:/usr/bin:/bin:/usr/sbin:/sbin', 'HOME': folder}, timeout=30)
        self.assertEqual((done.returncode, done.stderr), (0, ''))
        answers = re.split(r'\nMONITOR_DONE (\d+)\n', done.stdout)
        self.assertEqual([a.strip() for a in answers[:-1:2]][:6], ['gui <monitor-tree>', 'gui <monitor-press> <a.b#2>', 'gui <monitor-close> <About Piano Monitor>',
                                                                   'gui <monitor-pointer> <grid> <0.1,0.2> <0.3,0.4>', 'gui <monitor-type> <f>\npiano 1', ''])
        self.assertEqual(answers[1:-1:2], ['0', '0', '0', '0', '0', '2', '0', '0', '0', '0'])
        self.assertEqual([a.strip() for a in answers[14:-1:2]], ['kill 4711', 'defaults write com.unixnu.piano-monitor BarControl.keep-awake -bool true',
                                                                 'defaults delete com.unixnu.piano-monitor TorchLevel'])
        read = check.parse_values(answers[12])
        self.assertEqual({k: read[k] for k in ('panel_hz', 'torch_ma', 'torch_state', 'keep_awake', 'monitor_pid', 'reports', 'smooth', 'front', 'clip')},
                         {'panel_hz': '120', 'torch_ma': '0', 'torch_state': 'off (battery temperature)', 'keep_awake': '0', 'monitor_pid': '71', 'reports': '0', 'smooth': '1',
                          'front': 'com.apple.finder', 'clip': 'other'})

    def test_one_connection(self):
        with tempfile.TemporaryDirectory() as folder:
            ssh, secret, helper = (Path(folder) / n for n in ('ssh', 'secret', 'gui'))
            ssh.write_text('#!/bin/bash\nfor command; do :; done\necho "$command" >> "$0.log"\ncase $command in\n'
                           'sysctl*) printf "B\\n501\\n501\\n" ;;\n'
                           '*" monitor "*) read -r password; while read -r verb rest; do case $verb in\n'
                           'tree) echo \'GUI {"nodes":{"a":{}},"windows":[]}\' ;; press) echo \'GUI {"error":"monitor-control-missing"}\' ;;\n'
                           'values) echo "touch_mode 1" ;; esac; printf "\\nMONITOR_DONE 0\\n"; done ;;\n*) cat > /dev/null ;; esac\n')
            ssh.chmod(0o755)
            secret.write_text('the password\n')
            helper.write_text('x')
            pad = check.SshPad('pad1', str(ssh), secret, helper)
            try:
                self.assertEqual((pad.tree()['nodes'], pad.press('b'), pad.values()['touch_mode'], pad.clip_save()), ({'a': {}}, 'monitor-control-missing', '1', True))
                asked = []
                pad.ask = lambda request: asked.append(request) or ('', 0)
                self.assertTrue(pad.set_pref('a', None) and pad.set_pref('b', False) and pad.set_pref('c', 200) and pad.set_pref('d', 5.0))
                self.assertEqual(asked, ['pref a absent', 'pref b -bool false', 'pref c -int 200', 'pref d -float 5.0'])
            finally:
                pad.end()
            sent = Path(f'{ssh}.log').read_text()
            self.assertIn('cleanup', sent)
            self.assertNotIn('the password', sent)

    def test_host_only_mode_reaches_no_tablet(self):
        done = subprocess.run([sys.executable, '-B', str(TOOLS / 'verify_monitor_controls.py'), '--pad', 'pad1'], capture_output=True, text=True,
                              env={**os.environ, 'PIANO_TEST_NO_REAL_DEVICE': '1'})
        self.assertEqual(done.returncode, 2)
        self.assertIn('host-only mode', done.stderr)


if __name__ == '__main__':
    unittest.main()
