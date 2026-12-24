#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare a checksum-bound login-item migration from a copy of the installed staging tree."""
import argparse
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import stage


def released_monitor(monitor_files, by_dest):
    """Reuse the sealed app when the release already carries the expected resources."""
    if not all(f['dest'] in by_dest and by_dest[f['dest']][0][1] == 'file' for f in monitor_files):
        return {}
    data = {f['dest']: by_dest[f['dest']][1] for f in monitor_files}
    if any(data[f['dest']] != (stage.D / f['sources'][0]).read_bytes()
           for f in monitor_files if f['build'] == 'copy'):
        return {}
    with tempfile.TemporaryDirectory(prefix='piano-monitor-seal-') as scratch:
        paths = {f['dest'].removeprefix('/Applications/'): (data[f['dest']], int(f['mode'], 8)) for f in monitor_files}
        stage.sync_tree(Path(scratch), paths)
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', Path(scratch) / 'PianoMonitor.app'],
                       check=True, timeout=30)
    return data


def prepare(source, output, trust):
    plan = stage.load_manifest(stage.D / 'configs/userland.toml')
    rows, files = stage.read_staging(source)
    by_dest = {row[8]: (row, files[row[7]]) for row in rows}
    all_files = [f for unit in plan['units'] for f in unit['files']]
    monitor_files = [f for f in all_files if f['unit'] == 'piano-monitor-app' or stage.BUNDLED_AGENT.fullmatch(f['dest'])]
    expected = {f['dest'] for f in monitor_files}
    # The historical login-item migration can reuse a sealed predecessor
    # which already includes agents absent from the current Monitor layout.
    # Verify all of its sealed members together before carrying them.
    older_agents = [
        dict(unit=row[0], dest=dest, name=Path(dest).name, kind='file',
             mode=row[3], owner=f'{row[4]}:{row[5]}', build='carry', trust=False)
        for dest, (row, _) in by_dest.items()
        if stage.BUNDLED_AGENT.fullmatch(dest) and dest not in expected
    ]
    sealed = released_monitor(monitor_files + older_agents, by_dest)
    if sealed:
        monitor_files.extend(older_agents)
        all_files.extend(older_agents)
    # The first-login worker and the pre-login rotation are startup jobs of the plan itself (App-cryptex view plists of the
    # piano-first-login and piano-rotated units, docs/startup-jobs.md): nothing of theirs goes under /Library any more.
    loose = {f['dest']: '/Library/LaunchAgents/' + f['name'] for f in monitor_files if stage.BUNDLED_AGENT.fullmatch(f['dest'])}
    loose[stage.MONITOR] = '/Library/LaunchAgents/com.unixnu.piano-monitor.plist'
    companions = stage.DESKTOP_UNITS - {'piano-first-login', 'piano-monitor-app'} | {'piano-power-settings'}
    rebuild = {f['unit'] for f in all_files if f['unit'] in companions and f['dest'] not in by_dest}
    legacy = set(loose.values())
    if not (legacy <= by_dest.keys() or all(f['dest'] in by_dest for f in monitor_files)):
        raise SystemExit('expected the legacy Piano login layer or a complete Piano Monitor app')
    # A loose /Library job of a label the plan runs from the App-cryptex view, or of the Core Image apply agent (no job any more),
    # is not carried: nothing Piano stays under /Library but the USB recovery shell's job (docs/startup-jobs.md).
    view_labels = {Path(f['dest']).stem for f in all_files if stage.view_job(f['dest'])} | {'com.unixnu.piano-coreimage-compat'}
    legacy |= {dest for dest in by_dest if re.fullmatch(r'/Library/Launch(?:Agents|Daemons)/com\.unixnu\.piano-[\w.-]+\.plist', dest)
               and Path(dest).stem in view_labels}

    # Typed rows carry the profile. A generic pad-install app row says only
    # that the file is present, including the default-off Core Image agent.
    flags = {unit['name']: unit['on'] for unit in plan['units']}
    embedded_on = {}
    for f in monitor_files:
        dest = f['dest']
        if dest not in loose:
            continue
        current = by_dest.get(dest)
        old = by_dest.get(loose[dest])
        if current and current[0][0] != 'pad-install':
            embedded_on[dest] = current[0][2] == '1'
        elif old:
            embedded_on[dest] = old[0][2] == '1' and not plistlib.loads(old[1]).get('Disabled', False)
        elif current:
            embedded_on[dest] = current[0][2] == '1' and Path(dest).stem != 'com.unixnu.piano-coreimage-compat'
    selected = {}
    for f in all_files:
        dest, unit = f['dest'], f['unit']
        if f not in monitor_files and unit not in rebuild and unit != 'piano-first-login' and not dest.endswith('-loginwindow.plist'):
            continue
        data = sealed[dest] if dest in sealed else stage.build_file(f, output.parent / 'build').read_bytes()
        info = dict(f, on=embedded_on.get(dest, flags.get(unit, True)))
        if f['kind'] in ('agent', 'daemon'):
            job = plistlib.loads(data)
            info['label'] = job['Label']
            if not info['on']:
                job['Disabled'] = True
                data = plistlib.dumps(job)
        selected[dest] = (dict(info, sha256=stage.sha(data)), data)
    built = []
    executables = {dest: data for dest, (row, data) in by_dest.items() if row[1] == 'file' and int(row[3], 8) & 0o111}
    scripts = {dest: data.partition(b'\n')[0] for dest, data in executables.items() if data.startswith(b'#!')}
    for dest, (row, data) in by_dest.items():
        if dest in selected or dest in legacy:
            continue
        unit, kind, on, mode, user, group, _, staged, _, label = row
        if kind in ('daemon', 'file') and re.fullmatch(r'/Library/LaunchDaemons/com\.unixnu\.[\w.-]+\.plist', dest):
            job = plistlib.loads(data)
            argv = job.get('ProgramArguments', [])
            wrapped = ('Program' not in job and argv[:3] == ['/bin/sh', '-c', 'exec "$0" "$@"']
                       and len(argv) > 3 and argv[3] in executables)
            # Unwrap only the exact trampoline emitted by the previous stager.
            if wrapped:
                job['ProgramArguments'] = argv[3:]
            if wrapped or stage.name_script(job, scripts):
                data = plistlib.dumps(job)
                if kind == 'file' and (mode, user, group, job.get('Label')) == ('0644', 'root', 'wheel', Path(dest).stem):
                    # Legacy overlays wrote launchd plists as ordinary files.
                    # Mark the converted job so a live install reloads it.
                    kind, label = 'daemon', job['Label']
                    on = '0' if job.get('Disabled', False) else on
        built.append((dict(unit=unit, kind=kind, on=on == '1', mode=mode, owner=f'{user}:{group}', staged=staged,
                           dest=dest, name=Path(dest).name, label=label, sha256=stage.sha(data)), data))
    built.extend(selected.values())
    hashes = stage.seal_desktop(plan, built)
    cdhashes = {h for archs in hashes.values() for h in archs.values()}
    cdhashes.update(stage.macho_cdhash(data) for f, data in selected.values()
                    if f['trust'] and data[:4] == stage.MACHO)
    packed, added = stage.add_trust(trust.read_bytes(), cdhashes, rekey_release=True)
    stage.check_desktop_trust(hashes, packed)
    tree = stage.staging_tree(plan, built)
    output.mkdir(parents=True, exist_ok=True)
    stage.sync_tree(output / 'staging', tree)
    archive = stage.deterministic_tar(tree, 'userland')
    (output / 'userland-update.tar').write_bytes(archive)
    # Preserve the original manifest (including its legacy staged-path aliases) and
    # all payload bytes on revert. kext12's installer lacks the narrow alias check.
    sums = (source / 'SHA256SUMS').read_bytes()
    prior = files['install.sh']
    validator = re.compile(rb'^valid_rows\(\) \{\n.*?^\}', re.M | re.S)
    rollback = prior
    if any(not r[7].startswith(f'files/{r[0]}/') for r in rows):
        fixed = validator.search(stage.INSTALLER.read_bytes())
        rollback, count = validator.subn(lambda _: fixed.group(), prior, count=1)
        if count != 1:
            raise SystemExit('unknown installer validation for historical pad-install jobs')
    rollback_sums = sums.replace((stage.sha(prior) + '  install.sh\n').encode(),
                                 (stage.sha(rollback) + '  install.sh\n').encode())
    (output / 'rollback.install.sh').write_bytes(rollback)
    (output / 'rollback.SHA256SUMS').write_bytes(rollback_sums)
    (output / 'migration.sha256').write_text('\n'.join([
        stage.sha((source / 'SHA256SUMS').read_bytes()), stage.sha(tree['SHA256SUMS'][0]), stage.sha(archive), stage.sha(rollback_sums)]) + '\n')
    for name in ('live-apply-item.sh', 'live-revert-item.sh', 'migrate.sh'):
        shutil.copy2(HERE / name, output / name)
    (output / 'kernel.macho.trustcache').write_bytes(packed)
    print(f'{stage.MONITOR} CDHash={next(iter(hashes[stage.MONITOR].values()))}')
    print(f'release trust cache: {len(added)} added, {int.from_bytes(packed[:4], "little")} modules')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('installed_stage', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--installed-trust', type=Path, required=True)
    args = parser.parse_args()
    prepare(args.installed_stage.resolve(), args.output.resolve(), args.installed_trust)
