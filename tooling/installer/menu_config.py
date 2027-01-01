# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, boot/menu/config.py.
# Changed: this repository's entries and paths (tooling/k273/build-k273-esp.py config_text), the macOS entry of a payload folder with
# its kernel arguments. The installation environment's entry is environment.py's.
"""Generate and update EFI/UniXNU/unixnu.toml. An installed menu is changed entry by entry: what is not the installer's stays as it is."""
import re
import tomllib
from pathlib import PurePosixPath

SCHEMA_VERSION = 1
MULTI_TIMEOUT = 3            # seconds to reach a volume key before the default starts, with more than one system
MENU = 'EFI/UniXNU/unixnu.toml'
PAYLOADS = 'EFI/UniXNU/Payloads'
KERNEL, SEED = 'kernel.macho', 'scratch-data.img'
MACOS, ROLLBACK = 'macos', 'macos-rollback'
DDR_GEARS = 'piano-ddr-skip', 'piano-ddr-max'
ACTIONS = (('reset', 'Restart', 'reset'), ('shutdown', 'Power off', 'shutdown'))
_ID = re.compile(r'''^\s*id\s*=\s*["']([^"']+)["']''', re.M)


def quote(value, field):
    if not isinstance(value, str) or any(not 0x20 <= ord(c) < 0x7f for c in value):
        raise ValueError(f'{field} must be printable ASCII')
    return '"' + value.replace('\\', '\\\\').replace('"', '\\"') + '"'


def entry_text(entry):
    return '[[entry]]\n' + ''.join(f'{key} = {quote(value, key)}\n' for key, value in entry.items())


def generate(systems):
    """The menu of a new ESP for SYSTEMS (layout.LAYOUT_SYSTEMS), before macOS and the installer have a folder on it. Ubuntu's own
    installation adds its entry: until then its partition is empty."""
    entries = [dict(id='android', title='HyperOS', type='action', action='android')] if 'android' in systems else []
    entries += [dict(id=name, title=title, type='action', action=action) for name, title, action in ACTIONS]
    return (f'# Written by the installer on the tablet (tooling/installer).\nversion = {SCHEMA_VERSION}\n[boot]\n'
            f'timeout = {MULTI_TIMEOUT if len(systems) > 1 else 0}\ndefault = "{MACOS}"\n[kits]\nautoload = false\n' +
            ''.join(map(entry_text, entries)))


def blocks(text):
    """[head, one block per [[entry]] ...], which joined are TEXT."""
    return re.split(r'(?m)^(?=\[\[entry\]\][ \t]*(?:#.*)?$)', text)


def parse(text):
    """{id: entry} of a menu the boot manager reads."""
    data = tomllib.loads(text)
    if data.get('version') != SCHEMA_VERSION:
        raise ValueError(f'Unsupported unixnu.toml version {data.get("version")!r}')
    return {entry['id']: entry for entry in data.get('entry', [])}


def set_entry(text, entry, first=False):
    """TEXT with ENTRY in the place of the one with its id, or added: at the start of the entries when FIRST, at the end otherwise."""
    head, *rest = blocks(text)
    at = next((i for i, block in enumerate(rest) if (found := _ID.search(block)) and found[1] == entry['id']), None)
    if at is None:
        if rest and not rest[-1].endswith('\n'):
            rest[-1] += '\n'
        if not rest and not head.endswith('\n'):
            head += '\n'
        rest.insert(0 if first else len(rest), entry_text(entry))
    else:
        rest[at] = entry_text(entry)
    updated = head + ''.join(rest)
    kept = lambda t: {name: e for name, e in parse(t).items() if name != entry['id']}  # noqa: E731
    if parse(updated)[entry['id']] != entry or kept(updated) != kept(text):
        raise ValueError(f'Could not change the {entry["id"]} entry in unixnu.toml')
    return updated


def drop_entry(text, name):
    head, *rest = blocks(text)
    return head + ''.join(block for block in rest if not ((found := _ID.search(block)) and found[1] == name))


def folder(entry):
    """The folder on the ESP the files of ENTRY are in, None for one without files. A path is relative to EFI/UniXNU or absolute."""
    path = entry and entry.get('path')
    if not path:
        return None
    parent = PurePosixPath(path.replace('\\', '/')).parent
    return str(parent).lstrip('/') if parent.is_absolute() else f'EFI/UniXNU/{parent}'


def macos_folder(text):
    return folder(parse(text).get(MACOS))


def adopt(text):
    """TEXT with the macOS a computer installed (tooling/persist/build-esp.py names its entry after the version) as the entry the
    installer updates. Unchanged when there is one already, or no macOS: Android's tools and diagnostics start XNU too."""
    entries = parse(text)
    default = tomllib.loads(text).get('boot', {}).get('default')
    if MACOS in entries or not str(default).startswith(MACOS + '-') or default == ROLLBACK or \
            entries.get(default, {}).get('type') != 'xnu' or not folder(entries[default]):
        return text
    renamed = set_entry(drop_entry(text, default), {**entries[default], 'id': MACOS}, first=True)
    return set_default_system(renamed, MACOS)


def relative(directory):
    return str(PurePosixPath(directory).relative_to('EFI/UniXNU'))


def set_macos(text, directory, args):
    """The menu starting macOS from DIRECTORY with ARGS. There is one macOS and no earlier version to go back to: an entry another tool
    left for one goes. The way back is to Android (tablet.py restore_android). The Tools entry of a menu written before W-527 goes too:
    the start menu has no such page any more."""
    text = drop_entry(text, ROLLBACK)
    if parse(text).get('tools', {}).get('action') == 'tools':
        text = drop_entry(text, 'tools')
    return set_entry(text, dict(id=MACOS, title='macOS', type='xnu', path=f'{relative(directory)}/{KERNEL}',
                                initrd=f'{relative(directory)}/{SEED}', args=args), first=True)


def carry_args(shipped, live, new):
    """NEW, a release's kernel arguments, with what the user changed of SHIPPED, the installed release's: a word added or given
    another value in LIVE stays, one removed stays out."""
    name = lambda word: word.split('=', 1)[0]  # noqa: E731
    was, now = ({name(w): w for w in line.split()} for line in (shipped, live))
    changed = {key: word for key, word in now.items() if was.get(key) != word}
    words = [changed.pop(name(w), w) for w in new.split() if name(w) in now or name(w) not in was]
    return ' '.join(words + list(changed.values()))


def ddr_gears(line, live, skip, most):
    """LINE, macOS's arguments, with the gears of the DDR it must not use (package/include/PianoDdrGears.h): SKIP the one that Android leaves
    out on this tablet, MOST the highest that its memory test allows, in MHz, 0: none. What an earlier run found stays: LIVE is the line
    of before. Without any of it LINE is as it was."""
    had = dict(word.split('=', 1) for word in live.split() if '=' in word)
    earlier = [int(had.get(name, '')) if had.get(name, '').isdecimal() else 0 for name in DDR_GEARS]
    found = skip or earlier[0], min(filter(None, (most, earlier[1])), default=0)
    return ' '.join([word for word in line.split() if word.split('=', 1)[0] not in DDR_GEARS] +
                    [f'{name}={mhz}' for name, mhz in zip(DDR_GEARS, found) if mhz])


def set_default_system(text, system):
    """Change just [boot].default, retaining comments, line endings and every entry."""
    if system not in parse(text):
        raise ValueError('No such entry in unixnu.toml')
    sections = re.split(r'(?m)^(?=[ \t]*\[)', text)
    for index, section in enumerate(sections):
        if re.match(r'[ \t]*\[[ \t]*boot[ \t]*\]', section):
            sections[index] = re.sub(r"""(?m)^([ \t]*default[ \t]*=[ \t]*)(?:"[^"]*"|'[^']*')""",
                                     lambda match: match[1] + quote(system, 'default'), section, count=1)
            break
    updated = ''.join(sections)
    expected = tomllib.loads(text)
    expected.setdefault('boot', {})['default'] = system
    if tomllib.loads(updated) != expected:
        raise ValueError('Could not change the default system in unixnu.toml')
    return updated
