#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the shipped live scripts on an isolated root using a released or fixture legacy layer."""
import argparse
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import stage

spec = importlib.util.spec_from_file_location('fixtures', HERE.parent / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)


def legacy_layer(output):
    """A fixture legacy layer in the released overlay's layout: the sealed PianoMonitor.app as generic pad-install rows
    typed file, the typed passd helper, and a loose /Library/LaunchAgents agent for each on bundled agent and the Monitor."""
    plan = stage.load_manifest(stage.D / 'configs/userland.toml')
    files = [f for unit in plan['units'] for f in unit['files']]
    monitor = stage.D / 'tooling/native/piano-monitor-app'
    subprocess.run(['bash', monitor / 'build-app.sh', output], check=True, capture_output=True)
    app = output / 'PianoMonitor.app'
    agents = sorted((monitor / 'LaunchAgents').glob('*.plist'))
    for agent in agents:
        shutil.copyfile(agent, app / 'Contents/Library/LaunchAgents' / agent.name)
    subprocess.run(['codesign', '--force', '--sign', '-', '-r-', app],
                   input='designated => identifier "com.unixnu.piano-monitor"\n',
                   text=True, check=True, capture_output=True)
    rows = []

    def add(unit, kind, label, mode, dest, data):
        # The overlay form of a job row (valid_rows' alias): files/pad-install followed by the destination.
        staged = 'files/pad-install' + dest if unit == 'pad-install' and kind != 'file' else f'files/{unit}/{Path(dest).name}'
        rows.append((dict(unit=unit, kind=kind, label=label, mode=mode, owner='root:wheel', on=True, dest=dest,
                          name=Path(dest).name, staged=staged, sha256=stage.sha(data)), data))

    for p in sorted(app.rglob('*')):
        if p.is_file():
            add('pad-install', 'file', '-', '0755' if p.name == 'PianoMonitor' else '0644',
                '/Applications/PianoMonitor.app/' + p.relative_to(app).as_posix(), p.read_bytes())
    for agent in agents:
        if agent.stem == 'com.unixnu.piano-coreimage-compat':
            continue
        unit = agent.stem.removeprefix('com.unixnu.')
        add('piano-osk' if unit == 'piano-osk-watch' else unit, 'agent', agent.stem, '0644',
            '/Library/LaunchAgents/' + agent.name, agent.read_bytes())
    helper = next(f for f in files if f['dest'] == '/usr/local/libexec/piano-passd-policy')
    add(helper['unit'], 'file', '-', helper['mode'], helper['dest'], (stage.D / helper['sources'][0]).read_bytes())
    add('pad-install', 'agent', 'com.unixnu.piano-monitor', '0644', '/Library/LaunchAgents/com.unixnu.piano-monitor.plist',
        plistlib.dumps({'Label': 'com.unixnu.piano-monitor', 'LimitLoadToSessionType': 'Aqua', 'RunAtLoad': True,
                        'ProgramArguments': ['PianoMonitor', '--run-agent', '/usr/local/libexec/piano-login-front']}))
    stage.sync_tree(output, stage.staging_tree({}, rows))


def exercise(source, update, temp):
    rig = fixtures.Rig(temp, '/bin/sh')
    root = rig.root
    # launchctl never leaves this directory. Record the effective uid/domain and
    # simulate SM registration without starting the real GUI or contacting BTM.
    shim = fixtures.LAUNCHCTL.replace('  print)', '''  asuser) shift; uid=$1; shift
    [ "$1 $2 $3 $4" = "sudo -H -u #$uid" ] || exit 70
    shift 4
    case "$1" in
        /usr/bin/pkill) rm -f "$L/running"; exit 0 ;;
        /usr/bin/pgrep) test -f "$L/running"; exit $? ;;
    esac
    if [ "$1" = /usr/bin/open ]; then
        [ "$2" = -g ] && [ "$3" = "$PIANO_USERLAND_ROOT/Applications/PianoMonitor.app" ] || exit 70
        echo open >> "$L/opens"
        [ ! -f "$L/open-failed" ] && touch "$L/running"; exit $?
    fi
    [ "$1" = "$PIANO_USERLAND_ROOT/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor" ] || exit 70
    shift
    [ "$1" != --verify-login-items ] || exit 0
    echo "$*" >> "$L/registration"
    [ ! -f "$L/fail" ] || exit 71
    if [ "$1" = --configure-login-items ]; then echo main-enabled; fi
    exit 0 ;;
  disable) grep -qxF "$2" "$L/disabled" || echo "$2" >> "$L/disabled"; exit 0 ;;
  print-disabled) while IFS= read -r x; do case $x in "$2"/*) printf '"%s" => disabled\\n' "${x#"$2"/}";; esac; done < "$L/disabled"; exit 0 ;;
  print)''')
    fixtures.write(temp / 'bin/launchctl', shim, 0o755)
    stage_dir = root('/private/var/piano/userland')
    shutil.copytree(source, stage_dir)
    rows, files = stage.read_staging(source)
    state = root('/private/var/db/piano-userland')
    state.mkdir(parents=True)
    (state / 'receipt.tsv').write_bytes(files['manifest.tsv'])
    loose = set()
    for _, kind, _, mode, _, _, _, staged, dest, label in rows:
        path = root(dest)
        if kind == 'link':
            path.parent.mkdir(parents=True, exist_ok=True)
            path.symlink_to(files[staged].decode())
        else:
            fixtures.write(path, files[staged], int(mode, 8))
        if dest.startswith('/Library/LaunchAgents/'):
            loose.add(dest)
    # Include a prior overlay's file-typed active legacy job in the saved receipt.
    receipt = state / 'receipt.tsv'
    receipt.write_text(''.join(line for line in receipt.read_text().replace('piano-osk\tagent\t', 'piano-osk\tfile\t').splitlines(True)
                               if '\t/Library/LaunchAgents/com.unixnu.piano-monitor.plist\t' not in line))
    # An originally adopted loose job must stay in its rollback backup during the migration.
    saved = '/Library/LaunchAgents/com.unixnu.piano-camera-default.plist'
    fixtures.write(state / ('prev' + saved), root(saved).read_bytes())
    fixtures.write(state / ('prev-sha256' + saved), 'file ' + stage.sha(root(saved).read_bytes()) + '\n')
    launch = temp / 'launchd'
    (launch / 'loaded').write_text('gui/0\n' + ''.join('gui/501/' + Path(d).stem + '\n' for d in sorted(loose))
                                  + 'gui/0/com.unixnu.piano-osk-watch\ngui/0/com.unixnu.piano-rotated\n')
    worker = root('/usr/local/libexec/piano-first-login')
    calls = launch / 'registration'

    def run(command, success=True):
        proc = subprocess.run(command, env=rig.env, text=True, capture_output=True, timeout=180)
        if (proc.returncode == 0) != success:
            raise AssertionError(f'{command}: {proc.returncode}\n{proc.stdout}\n{proc.stderr}')
        return proc.stdout

    def apply(): return run(['sh', update / 'live-apply-item.sh'])
    def revert(): return run(['sh', update / 'live-revert-item.sh'])

    # Compare shipped launch behavior with the actual pre-migration bytes.
    forward_rows, forward_files = stage.read_staging(update / 'staging')
    forward = {row[8]: forward_files[row[7]] for row in forward_rows}
    old_files = {row[8]: files[row[7]] for row in rows}
    assert not loose & forward.keys()
    for row in rows:
        name = Path(row[8]).name
        if row[8] not in loose or name == 'com.unixnu.piano-monitor.plist':
            continue
        old = plistlib.loads(files[row[7]])
        argv = old['ProgramArguments']
        if argv[:3] == ['/bin/sh', '-c', 'exec "$0" "$@"']:
            argv = argv[3:]
        elif argv[0] in ('/bin/bash', '/bin/sh'):
            argv = argv[1:]
        new = plistlib.loads(forward[stage.AGENT_DIR + name])
        assert new['BundleProgram'] == 'Contents/MacOS/PianoMonitor'
        # The carried app is already the release's Aqua implementation. One
        # older loose OSK job uses the native watcher instead of its script.
        prior_bundle = old_files.get(stage.AGENT_DIR + name)
        if prior_bundle is not None:
            assert forward[stage.AGENT_DIR + name] == prior_bundle
        else:
            assert new['ProgramArguments'] == ['PianoMonitor', '--run-agent', *argv]
        assert new['LimitLoadToSessionType'] == 'Aqua'
        assert new['Label'] == old['Label']
        if prior_bundle is None:
            for key in ('RunAtLoad', 'KeepAlive', 'ProcessType', 'ThrottleInterval'):
                assert new.get(key) == old.get(key), (name, key)
        if 'LoginWindow' in old['LimitLoadToSessionType']:
            prelogin = plistlib.loads(forward[row[8].replace('.plist', '-loginwindow.plist')])
            assert prelogin['LimitLoadToSessionType'] == 'LoginWindow'
            assert prelogin['AssociatedBundleIdentifiers'] == ['com.unixnu.piano-monitor']
            assert prelogin['ProgramArguments'] == new['ProgramArguments'][2:]
            for key in ('RunAtLoad', 'KeepAlive', 'ProcessType', 'ThrottleInterval'):
                assert prelogin.get(key) == new.get(key)
    apply()
    assert not any(root(d).exists() for d in loose) and not calls.exists()
    assert (state / 'login-items/pending/501').exists()
    assert not any(name.endswith(('/com.unixnu.piano-osk-watch', '/com.unixnu.piano-rotated')) for name in rig.loaded())
    assert {'gui/0/com.unixnu.piano-osk-watch-loginwindow', 'gui/0/com.unixnu.piano-rotated-loginwindow'} <= rig.loaded()
    with (launch / 'loaded').open('a') as f:
        f.write('gui/501\n')
    items = state / 'login-items'
    manifest = stage_dir / 'manifest.tsv'
    (launch / 'fail').touch()
    # A failed registration parks its request and the job exits 0: the queue no
    # longer keeps launchd retrying every ThrottleInterval.
    run([worker])
    assert not (items / 'pending/501').exists() and not (items / 'done/501').exists()
    assert (items / 'failed/501').read_text().splitlines()[0].startswith('failed ') and \
        (items / 'failed/501').read_text().splitlines()[0].endswith('exit 71')
    attempts = calls.read_bytes()
    run([worker])
    assert calls.read_bytes() == attempts
    # The installer keeps reading the parked request as pending.
    parked = subprocess.run([worker, '--check', manifest], env=rig.env, text=True, capture_output=True, timeout=180)
    assert parked.returncode == 1 and parked.stderr == 'piano-first-login: registration pending for uid 501\n'
    (launch / 'fail').unlink()
    # The next install or boot queues one new request; a failed first open is parked the same way.
    run([worker, '--queue', manifest])
    assert (items / 'pending/501').exists() and not (items / 'failed/501').exists()
    (launch / 'open-failed').touch()
    run([worker])
    assert not (items / 'done/501').exists() and not (items / 'pending/501').exists()
    (launch / 'open-failed').unlink()
    run([worker, '--queue', manifest])
    run([worker])
    desired = set(calls.read_text().splitlines()[-1].split()[1:])
    assert desired == {'main'} | {
        Path(r[8]).name for r in forward_rows if r[2] == '1' and stage.BUNDLED_AGENT.fullmatch(r[8])}
    assert (state / 'login-items/done/501').exists() and not (state / 'login-items/pending/501').exists()
    before = calls.read_bytes()
    for _ in range(2):
        run(['sh', stage_dir / 'install.sh', '--boot'])
        run([worker])
    apply()
    assert calls.read_bytes() == before and (launch / 'opens').read_text().splitlines() == ['open', 'open']
    # A damaged bundle seal blocks the live installer check and new enrollment.
    target = root(stage.AGENT_DIR + 'com.unixnu.piano-passd-policy.plist')
    original = target.read_bytes()
    target.write_bytes(original + b'\n')
    run(['sh', stage_dir / 'install.sh', '--check'], False)
    target.write_bytes(original)
    revert()
    assert all(root(d).is_file() for d in loose)
    assert not worker.exists() and calls.read_text().splitlines()[-1] == '--revert-login-items'
    assert (stage_dir / 'manifest.tsv').read_bytes() == files['manifest.tsv']
    for row in rows:
        if row[1] != 'link':
            assert root(row[8]).read_bytes() == files[row[7]], row[8]
    reverted_calls = calls.read_bytes()
    revert()
    assert calls.read_bytes() == reverted_calls
    print(f'PASS {len(rows)} baseline rows, {len(loose)} retired plists, {len(desired)} requested services, '
          'two simulated logins, failed-registration parking, seal rejection and repeatable apply/revert')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('before', type=Path, nargs='?')
    parser.add_argument('prepared', type=Path, nargs='?')
    parser.add_argument('--fixture', action='store_true', help='build a fixture legacy layer and its prepared tree instead')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        if args.fixture:
            from prepare import prepare
            args.before, args.prepared = Path(tmp) / 'legacy', Path(tmp) / 'prepared'
            legacy_layer(args.before)
            trust = Path(tmp) / 'installed.trustcache'
            trust.write_bytes(bytes(4))
            prepare(args.before, args.prepared, trust)
        exercise(args.before.resolve(), args.prepared.resolve(), Path(tmp))
