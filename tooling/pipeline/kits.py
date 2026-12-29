# SPDX-License-Identifier: GPL-2.0-or-later
"""One pad's install kit: the trunk's kernel collection and userland over what the pad runs now, through the release tools
(tooling/release: stage, compose, derive). The kit's rollback set is the installed kit, whole."""
import importlib
import json
import os
import re
import shutil
import sys
import tomllib
from pathlib import Path

from pipelib import HERE, Red, clone_file, commit_of, git, run_logged, say, sha256, write_json

STEP = 92       # the release tools' last fixed recipe; a version is a commit now, not a step
KIT = f's36p{STEP}'
MANIFEST = 'configs/userland.toml'


def read(path):
    return json.loads(Path(path).read_text())


def identity_path(tree, unit):
    """The pad's Mac identity file path (docs/identity.md section 10), absolute."""
    path = Path(unit['identity'])
    return path if path.is_absolute() else tree / path


def wifi_source(site, unit, common, tree):
    """The unit's Wi-Fi address file when one is configured for the site or exists as repo private/wifi-address."""
    for value in (unit.get('wifi_address_file'), unit.get('wifi_address'),
                  common.get('wifi_address_file'), common.get('wifi_address'), os.environ.get('PIANO_WIFI_ADDRESS_FILE')):
        if value:
            path = Path(value)
            return path if path.is_absolute() else tree / path
    for folder in (getattr(site, 'repo', None), tree):
        if folder is not None and (Path(folder) / 'private/wifi-address').is_file():
            return Path(folder) / 'private/wifi-address'
    return None


def ensure_unit_identity(site, tree, pad, unit, common, env, logs):
    """Create the pad's mac-identity.toml once (mode 0600) when the site names one that does not exist yet; align its ROM to
    the unit's Wi-Fi address when a Wi-Fi source is configured, else it gets a fresh locally administered unicast ROM."""
    path = identity_path(tree, unit)
    if path.is_file():
        return path
    wifi = wifi_source(site, unit, common, tree)
    command = ['python3', '-B', 'tooling/identity/gen-unit-identity.py']
    if wifi is not None:
        command += ['--align-rom-to-wifi', '--wifi-address-file', str(wifi)]
    command.append(str(path))
    run_logged(command, logs / 'identity.log', tree, env, f'{pad} unit identity')
    if not path.is_file():
        raise Red(f'{pad}: gen-unit-identity.py wrote no {path.name}')
    return path


def ledger(site, pad):
    """{image, sha256} of the EFI volume the pad runs (written by the installer at the end of an install)."""
    return read(site.ledgers / site.pad(pad)['id'] / 'installed.json')


def kit_esp(kit, pad):
    pins = read(kit / f'inst-{KIT}/pins.json')
    return {'image': f"esp-{KIT}-{pad}-{pins['tag']}.img", 'sha256': pins['pads'][pad]['new']}


def installed_kit(site, pad):
    """The kit the pad runs: the ledger's image names it. Kits are looked for where `install` recorded one, in the ready builds and at
    the site file's pads.PAD.kit."""
    runs = ledger(site, pad)
    record = site.work / 'installed' / f'{pad}.json'
    places = [Path(read(record)['kit'])] if record.is_file() else []
    places += [m.parent / f'tree/out/step36p{STEP}-{pad}' for m in site.ready.glob('*/manifest.json')]
    places += [Path(site.pad(pad)['kit'])] if 'kit' in site.pad(pad) else []
    for kit in places:
        if (kit / 'SHA256SUMS').is_file() and pad in read(kit / f'inst-{KIT}/pins.json')['pads']:
            if kit_esp(kit, pad) == {k: runs[k] for k in ('image', 'sha256')}:
                return kit
    raise Red(f"{pad} runs {runs['image']}, and no known kit made it: name its kit as pads.{pad}.kit in {site.path}")


def unit_options(tree, installed):
    """The stager's options that make the kit's units those of the tree, and what they mean: {'rebuilt', 'added', 'dropped', 'old'}.

    A unit whose sources changed since its carried files were built is taken out and staged again from this tree; so is one whose
    file list changed. A unit the manifest gained or lost follows it. A unit without a recipe (a signed bundle an earlier release
    brought) is carried; when its sources changed it is `old` and stays named until somebody gives it a recipe."""
    sys.path[:0] = [str(tree / 'tooling/release'), str(tree / 'tooling/userland')]
    stager = importlib.import_module('stage-step36p16')
    manifest = read(installed / 'manifest.json')
    freeze, since = manifest['source_head'], manifest.get('units_built_at', {})
    now = {u['name']: u for u in stager.stage.load_manifest(tree / MANIFEST)['units'] if not u['planned']}
    before = {u['name'] for u in tomllib.loads(git(tree, 'show', f'{freeze}:{MANIFEST}')).get('unit', [])}
    rows, _ = stager.stage.read_staging(installed / f'ul-{KIT}/live/staging')
    carried = {}
    for row in rows:
        if row[0] not in stager.STAGER_UNITS:
            carried.setdefault(row[0], set()).add(row[8])
    sources = stager.unit_sources(tree / MANIFEST)
    did = {'rebuilt': [], 'added': [], 'dropped': [], 'old': {}}
    options, head = [], commit_of(tree, 'HEAD')
    built = {}
    for unit, dests in sorted(carried.items()):
        at = built[unit] = since.get(unit, freeze)
        changed = stager.changed_paths(at, sources.get(unit, []))
        if unit in now:
            if changed or {f['dest'] for f in now[unit]['files']} != dests:
                options += ['--drop-unit', unit, '--add-unit', unit]
                did['rebuilt'].append(unit)
                built[unit] = head
        elif unit in before or unit == stager.stage.RETIRED_BT:     # retired: no layer carries it (docs/userland.md)
            options += ['--drop-unit', unit]
            did['dropped'].append(unit)
            del built[unit]
        elif changed:
            options += ['--accept-stale', f'{unit}=no recipe in {MANIFEST}: carried as built at {at[:9]}']
            did['old'][unit] = changed
    for unit in sorted(set(now) - set(carried) - set(stager.STAGER_UNITS)):
        if now[unit]['on']:
            options += ['--add-unit', unit]
            did['added'].append(unit)
            built[unit] = head
    return options, did, built


def recognizeme_options(common):
    """[--recognizeme-dir, DIR] when the site's [kit] names a local RecognizeMe-piano build whose path exists; nothing
    otherwise, so a site without the add-on stages exactly what it staged before."""
    directory = common.get('recognizeme_dir')
    return ['--recognizeme-dir', directory] if directory and Path(directory).exists() else []


def seal(kit, manifest):
    write_json(kit / 'manifest.json', manifest)
    files = sorted(p for p in kit.rglob('*') if p.is_file() and not p.is_symlink() and p != kit / 'SHA256SUMS'
                   and '__pycache__' not in p.parts)
    (kit / 'SHA256SUMS').write_text(''.join(f'{sha256(p)}  {p.relative_to(kit).as_posix()}\n' for p in files))


def make_kit(site, ready, pad, logs):
    """Build ready/tree/out/step36p92-PAD. The kit runs its installer from the tree above it, so the tree stays with it."""
    tree, collection, bundle = ready / 'tree', ready / 'collection', ready / 'userland'
    unit, common = site.pad(pad), site.section('kit')
    installed = installed_kit(site, pad)
    kit = tree / f'out/step36p{STEP}-{pad}'
    logs = logs / pad
    (kit / 'tmp').mkdir(parents=True)
    env = site.build_env(tree, {'GIT_NO_LAZY_FETCH': '1',
                                'PIANO_UNIT_CACHE': str(site.cache / 'userland-units')})
    if common.get('menu_icons'):
        env['PIANO_PRIVATE_BOOTMENU_ICONS'] = common['menu_icons']
    head = commit_of(tree, 'HEAD')
    options, units, built = unit_options(tree, installed)
    say(f"{pad}: over {installed.parents[2].name if installed.is_relative_to(site.ready) else installed.name}: "
        + ', '.join(f"{len(v)} {k}" for k, v in units.items()))
    run_logged(['python3', '-B', 'tooling/release/stage-step36p16.py', '--step', STEP, '--installed-kit', installed,
                '--fastrpc-stage', common['fastrpc_stage'], '--userland-tip', head, *recognizeme_options(common), *options,
                common['base_kit'], bundle, bundle / 'piano-direct-metal', kit], logs / 'stage.log', tree, env, f'{pad} userland')
    run_logged(['python3', '-B', 'tooling/release/check-kit-trunk-userland.py', kit, '--tip', head, '--repo', tree, '--source-head', head,
                '--strict'], logs / 'userland-check.log', tree, env, f'{pad} userland check')
    identity = ensure_unit_identity(site, tree, pad, unit, common, env, logs)
    shutil.copytree(installed / f'camera-{KIT}', kit / f'camera-{KIT}', symlinks=True)
    logo = unit.get('boot_logo', tree / 'tooling/installer/boot-logo.pblg')
    stage_sums = sha256(installed / f'ul-{KIT}/live/staging/SHA256SUMS')
    run_logged(['python3', '-B', 'tooling/release/compose-step36p16.py', '--step', STEP, '--installed-kit', installed,
                '--installed-stage-sum', stage_sums, '--audited-kc-dir', collection, '--firmware-dir', collection / 'firmware',
                '--mthp-mode', 1, '--cpuidle', 0, '--pads', pad, '--unit-identity', f'{pad}={identity}',
                '--selector-v2', f"{pad}={unit['selector']}", '--selector-key', f"{pad}={unit['selector_key']}",
                '--boot-logo', f'{pad}={logo}', '--firmware-volume', common['firmware_volume'],
                common['base_kit'], kit, site.ledgers, common['avbtool'], unit['android_boot']],
               logs / 'compose.log', tree, env, f'{pad} EFI volume')
    run_logged(['python3', '-B', 'tooling/release/derive-step36p16-installers.py', '--step', STEP, common['base_kit'], kit,
                unit['base_wrappers']], logs / 'derive.log', tree, env, f'{pad} installers')
    installer = kit / f'inst-{KIT}/install-{KIT}.sh'
    text, count = re.subn(r'(?m)^ANDROID=.*$', lambda _: f"ANDROID={unit['android_boot']}", installer.read_text())
    if count != 1:
        raise Red(f'{pad} installers: {installer.name} names {count} ANDROID images')
    installer.write_text(text)
    for tool in (HERE / 'kit-gate.py', tree / 'tooling/k27/check-gpu-abi-match.py', tree / 'tooling/k27/plugin-name.py',
                 tree / 'tooling/release/verify-abi-plugin-pre-esp.py'):
        clone_file(tool, kit / 'scripts' / tool.name)
    run_logged(['python3', '-I', kit / 'scripts/kit-gate.py', kit], logs / 'gate.log', tree, env, f'{pad} kernel and userland pair')
    shutil.rmtree(kit / 'tmp')
    shutil.copytree(logs, kit / 'logs', dirs_exist_ok=True)
    pins, old = read(kit / f'inst-{KIT}/pins.json'), read(installed / f'inst-{KIT}/pins.json')
    record = {'pad': pad, 'source_head': head, 'userland_tip': head, 'units': units, 'units_built_at': built,
              'kernel': pins['kernel'], 'kc_sha256': pins['kc_sha256'], 'stage_sums_sha256': pins['stage_sums_sha256'],
              'esp': kit_esp(kit, pad),
              'installed_predecessor': {'kit': str(installed), 'esp': kit_esp(installed, pad), 'stage_sums_sha256': stage_sums,
                                        'kernel': old['kernel']},
              'new_kernel': pins['kernel']['sha256'] != old['kernel']['sha256'],
              'firmware_volume_sha256': pins.get('fd_sha256')}
    seal(kit, record)
    run_logged(['python3', '-I', kit / 'scripts/kit-gate.py', kit, '--sealed'], logs / 'gate-sealed.log', tree, env, f'{pad} seal')
    return {**{k: record[k] for k in ('kernel', 'kc_sha256', 'stage_sums_sha256', 'esp', 'installed_predecessor', 'new_kernel', 'units',
                                      'firmware_volume_sha256')},
            'path': str(kit.relative_to(ready)), 'sums_sha256': sha256(kit / 'SHA256SUMS')}
