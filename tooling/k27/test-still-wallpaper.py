#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of still-wallpaper.py, still-wallpaper.sh, and piano-wallpaper-sync.m on a temporary fake root;
no Apple files, no host settings modifications, and no tablet access."""
import importlib.util
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
GENERATOR = HERE / 'still-wallpaper.py'
SCRIPT = HERE / 'still-wallpaper.sh'
SYNC_SRC = HERE / 'piano-wallpaper-sync.m'
ACCOUNT_SEED = REPO / 'tooling/userland/account-setup/account_seed.py'
ROOT_ID = 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000'
AGENT_ID = 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C'
GUID = 'abcdefab-cdef-4abc-8def-abcdefabcdef'
STOCK_URL = 'file:///System/Library/Wallpapers/.default/DefaultAerial.jpg'
LEGACY_V100_URL = 'file:///System/Library/CoreServices/DefaultDesktop.heic'
AERIAL_UUID = '4207734D-74FE-4F92-B5E1-6EC8DEE24A15'


def run(*args, **kwargs):
    return subprocess.run(args, check=True, capture_output=True, text=True, **kwargs)


def check(choice, expected_url=STOCK_URL):
    configuration = plistlib.loads(choice['Configuration'])
    assert configuration == {'type': 'imageFile', 'url': {'relative': expected_url}}, configuration
    assert choice['Files'] == [{'relative': expected_url}], choice['Files']
    assert choice['Provider'] == 'com.apple.wallpaper.choice.image', choice['Provider']


def build_sync(tmp: Path, src=SYNC_SRC):
    sync_bin = tmp / src.stem
    run('xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc',
        '-framework', 'AppKit', '-framework', 'Foundation', '-framework', 'CoreFoundation',
        str(src), '-o', str(sync_bin))

    return sync_bin


def test_sync_helper(tmp: Path, sync_bin: Path):
    stock_file = tmp / 'DefaultAerial.jpg'
    stock_file.write_bytes(b'synthetic-golden-gate-still')
    stock_url = stock_file.as_uri()

    # 1. Pre-existing v1.0.0 DefaultDesktop.heic store + cached 605 MB Golden Gate .mov + uninitialized display UUID:
    #    first v1.1.0 Aqua login migrates Desktop + Idle + SystemDefault + Displays[panel], sets StoreIndexMigrationVersion=10,
    #    unlinks .mov, restarts WallpaperAgent/WallpaperAerialsExtension by exact PID, and stamps .piano-static-v110.
    home = tmp / 'sync-home-1'
    wp_dir = home / 'Library/Application Support/com.apple.wallpaper'
    store_path = wp_dir / 'Store/Index.plist'
    videos_dir = wp_dir / 'aerials/videos'
    container_videos = home / 'Library/Containers/com.apple.wallpaper.agent/Data/Library/Application Support/com.apple.wallpaper/aerials/videos'
    store_path.parent.mkdir(parents=True)
    videos_dir.mkdir(parents=True)
    container_videos.mkdir(parents=True)
    mov1 = videos_dir / f'{AERIAL_UUID}.mov'
    mov2 = container_videos / f'{AERIAL_UUID}.mov'
    mov1.write_bytes(b'605MB aerial video 1')
    mov2.write_bytes(b'605MB aerial video 2')

    v100_choice = {
        'Configuration': plistlib.dumps({'type': 'imageFile', 'url': {'relative': LEGACY_V100_URL}}, fmt=plistlib.FMT_BINARY),
        'Files': [{'relative': LEGACY_V100_URL}],
        'Provider': 'com.apple.wallpaper.choice.image',
    }
    v100_linked = {'Linked': {'Content': {'Choices': [v100_choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'}},
                   'Type': 'linked'}
    store_path.write_bytes(plistlib.dumps({
        'AllSpacesAndDisplays': v100_linked,
        'Displays': {},
        'Spaces': {},
        'SystemDefault': v100_linked,
    }, fmt=plistlib.FMT_BINARY))

    log_path = tmp / 'sync.log'
    sync_env = {
        **os.environ,
        'PIANO_WALLPAPER_SYNC_TEST_HOME': str(home),
        'PIANO_WALLPAPER_STOCK': str(stock_file),
        'PIANO_WALLPAPER_SYNC_LOG': str(log_path),
        'PIANO_WALLPAPER_SYNC_FAKE_DISPLAY': '11111111-2222-3333-4444-555555555555',
    }
    res = run(str(sync_bin), '--apply', env=sync_env)
    assert 'migrated static choice (removed_mov=2' in res.stdout, res.stdout
    assert not mov1.exists() and not mov2.exists()
    assert (wp_dir / '.piano-static-v110').is_file()
    log_text = log_path.read_text()
    assert f'nsworkspace-set:{stock_url}' in log_text and 'restart-exact-pid:' in log_text, log_text

    for prefs_path in (
        home / 'Library/Preferences/com.apple.wallpaper.plist',
        home / 'Library/Containers/com.apple.wallpaper.agent/Data/Library/Preferences/com.apple.wallpaper.plist',
    ):
        prefs = plistlib.loads(prefs_path.read_bytes())
        assert prefs['StoreIndexMigrationVersion'] == 10 and prefs['SonomaFirstRunMigrationPerformed'] is True, prefs

    migrated = plistlib.loads(store_path.read_bytes())
    for key in ('AllSpacesAndDisplays', 'Idle', 'SystemDefault'):
        assert migrated[key]['Type'] == 'linked'
        check(migrated[key]['Linked']['Content']['Choices'][0], stock_url)
    check(migrated['Displays']['11111111-2222-3333-4444-555555555555']['Linked']['Content']['Choices'][0], stock_url)

    chk = run(str(sync_bin), '--check', env=sync_env)
    assert 'stamped=1 static_pinned=1' in chk.stdout, chk.stdout

    still = ['aerials: election ignore sysctl 0', 'restart-exact-pid: WallpaperAerialsExtension']
    assert log_text.splitlines()[-3:] == ['screensaver: idleTime 0 unless set', *still], log_text

    # 2. Second login when already clean: no rewrites, the agent is not restarted; only the unwanted extension is.
    log_path.unlink(missing_ok=True)
    before_bytes = store_path.read_bytes()
    res2 = run(str(sync_bin), '--apply', env=sync_env)
    assert 'static wallpaper verified' in res2.stdout, res2.stdout
    assert store_path.read_bytes() == before_bytes
    assert log_path.read_text().splitlines() == ['screensaver: idleTime 0 unless set', *still]

    # 3. Display wake/hotplug drift while user is still on our stock static wallpaper: healed automatically.
    drifted = plistlib.loads(store_path.read_bytes())
    drifted['Displays']['99999999-AAAA-BBBB-CCCC-DDDDDDDDDDDD'] = {
        'Linked': {'Content': {'Choices': [{'Configuration': b'', 'Files': [], 'Provider': 'default'}],
                               'EncodedOptionValues': '$null', 'Shuffle': '$null'}},
        'Type': 'linked',
    }
    store_path.write_bytes(plistlib.dumps(drifted, fmt=plistlib.FMT_BINARY))
    res3 = run(str(sync_bin), '--apply', env=sync_env)
    assert 'healed drifted scope' in res3.stdout, res3.stdout
    healed = plistlib.loads(store_path.read_bytes())
    check(healed['Displays']['99999999-AAAA-BBBB-CCCC-DDDDDDDDDDDD']['Linked']['Content']['Choices'][0], stock_url)

    # 4. After stamp exists, a user who manually picks an Aerial (or custom image) in System Settings keeps it untouched!
    manual_aerial = {
        'Linked': {'Content': {'Choices': [{'Configuration': b'user-aerial', 'Files': [],
                                            'Provider': 'com.apple.wallpaper.choice.aerials'}],
                               'EncodedOptionValues': '$null', 'Shuffle': '$null'}},
        'Type': 'linked',
    }
    manual_bytes = plistlib.dumps({
        'AllSpacesAndDisplays': manual_aerial,
        'Displays': {},
        'Spaces': {},
        'SystemDefault': manual_aerial,
    }, fmt=plistlib.FMT_BINARY)
    store_path.write_bytes(manual_bytes)
    mov1.write_bytes(b'user intentionally downloaded aerial')
    res4 = run(str(sync_bin), '--apply', env=sync_env)
    assert 'user choice active; untouched' in res4.stdout, res4.stdout
    assert store_path.read_bytes() == manual_bytes
    assert mov1.read_bytes() == b'user intentionally downloaded aerial'
    assert log_path.read_text().splitlines()[-1] == 'aerials: election use sysctl 1'

    # The extension follows every shape of the choice; an unreadable store changes nothing.
    def content(provider):
        return {'Content': {'Choices': [{'Configuration': b'', 'Files': [], 'Provider': provider}],
                            'EncodedOptionValues': '$null', 'Shuffle': '$null'}}

    def individual(desktop, idle):
        return {'Desktop': content(desktop), 'Idle': content(idle), 'Type': 'individual'}

    def one(provider):
        return {'Linked': content(provider), 'Type': 'linked'}

    image, aerials = 'com.apple.wallpaper.choice.image', 'com.apple.wallpaper.choice.aerials'
    for scopes, enabled in (
            ({'AllSpacesAndDisplays': one(image), 'SystemDefault': one('default')}, False),
            ({'AllSpacesAndDisplays': one(image), 'Idle': one(aerials)}, True),
            ({'AllSpacesAndDisplays': individual(image, 'default')}, False),
            ({'AllSpacesAndDisplays': individual(image, aerials)}, True),             # an aerial screen saver was chosen
            ({'AllSpacesAndDisplays': individual(aerials, image)}, True),
            ({'AllSpacesAndDisplays': one('default')}, True),
            ({'AllSpacesAndDisplays': one(image), 'Displays': {'d': one(aerials)}}, True),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': {'s': {'Default': one(aerials), 'Displays': {}}}}, True),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': {'s': {'Displays': {'d': one(aerials)}}}}, True),
            ({'AllSpacesAndDisplays': one('com.apple.wallpaper.choice.dynamic')}, True),
            ({'AllSpacesAndDisplays': one('future.provider')}, True),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': [{'Displays': [one(aerials)]}]}, True),
            ({'AllSpacesAndDisplays': one(image), 'History': one(aerials)}, False),
            ({'AllSpacesAndDisplays': one(image), 'Idle': {'Content': {'Choices': {'Provider': aerials}}}}, True),
            ({'AllSpacesAndDisplays': {'Linked': {'Content': {'Choices': []}}}}, True),
            ({'AllSpacesAndDisplays': one(image), 'Idle': content('default')}, False),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': {'s': {'Default': content(aerials)}}}, True),
            ({'AllSpacesAndDisplays': one(image), 'Displays': {'d': {'Linked': {'Choices': [
                {'Provider': image}, {'Provider': 'com.apple.WallpaperAerialsExtension', 'extra': True}]}}}}, True),
            ({}, True)):
        store_path.write_bytes(plistlib.dumps(scopes, fmt=plistlib.FMT_BINARY))
        for switch, expected in (('on', True), ('off', enabled)):
            log_path.unlink()
            run(str(sync_bin), '--aerials', switch, env=sync_env)
            lines = log_path.read_text().splitlines()
            assert lines == (['aerials: election use sysctl 1'] if expected else still), (scopes, switch, lines)
    assert not (wp_dir / '.piano-aerials-on').exists()
    assert subprocess.run([str(sync_bin), '--aerials'], env=sync_env, capture_output=True).returncode == 2

    # --apply and session startup must not "heal" a real override before deciding which plugin to enable.
    for override in ({'Displays': {'d': manual_aerial}},
                     {'Spaces': {'s': {'Displays': {'d': manual_aerial}}}},
                     {'Idle': manual_aerial},
                     {'AllSpacesAndDisplays': individual(image, aerials)}):
        for stamped in (True, False):
            if not stamped:
                (wp_dir / '.piano-static-v110').unlink()
            data = plistlib.dumps({**migrated, **override}, fmt=plistlib.FMT_BINARY)
            store_path.write_bytes(data)
            log_path.write_text('')
            run(str(sync_bin), '--apply', env=sync_env)
            assert store_path.read_bytes() == data and mov1.exists()
            assert log_path.read_text().splitlines() == ['screensaver: idleTime 0 unless set',
                                                       'aerials: election use sysctl 1']

    # A session follows the store: each change of the choice is applied once, whichever way the file is replaced.
    def replace_store(scopes):
        fresh = store_path.with_name('Index.new')
        fresh.write_bytes(plistlib.dumps(scopes, fmt=plistlib.FMT_BINARY))
        fresh.rename(store_path)

    def wait_for(expected):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and log_path.read_text().splitlines()[1:] != expected:
            time.sleep(0.05)
        assert log_path.read_text().splitlines()[1:] == expected, log_path.read_text()

    log_path.write_text('')
    image_store = {'AllSpacesAndDisplays': one('com.apple.wallpaper.choice.photos')}   # a user's still choice: the store stays
    replace_store(image_store)
    session = subprocess.Popen([str(sync_bin), '--session'], env=sync_env, stdout=subprocess.DEVNULL)
    try:
        wait_for(still)
        replace_store({'AllSpacesAndDisplays': one(aerials)})
        wait_for([*still, 'aerials: election use sysctl 1'])
        replace_store(image_store)
        wait_for([*still, 'aerials: election use sysctl 1', *still])
        replace_store({**image_store, 'Displays': {}})   # another write, the same answer
        time.sleep(1.6)
        wait_for([*still, 'aerials: election use sysctl 1', *still])
        # Write the file itself without renaming it, then replace the entire Store directory.
        store_path.write_bytes(manual_bytes)
        expected = [*still, 'aerials: election use sysctl 1', *still, 'aerials: election use sysctl 1']
        wait_for(expected)
        store_path.parent.rename(wp_dir / 'Store.old')
        store_path.parent.mkdir()
        replace_store(image_store)
        wait_for([*expected, *still])
        store_path.write_bytes(manual_bytes)
        wait_for([*expected, *still, 'aerials: election use sysctl 1'])
        assert session.poll() is None
    finally:
        session.terminate()
        session.wait()

    # Exercise Settings launch, activation, sleep, background and session switching with local notifications.
    replace_store(image_store)
    mock = build_sync(tmp, HERE / 'wallpaper-workspace-host.m')
    run(str(mock), str(wp_dir), timeout=15)
    enabled = 'aerials: election use sysctl 1'
    assert (wp_dir / 'events').read_text().splitlines() == [*still, enabled, *still, enabled, *still, *still]

    # 5. Even before stamp exists, a pure custom user static photo is preserved and stamped.
    home2 = tmp / 'sync-home-custom'
    store2 = home2 / 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'
    store2.parent.mkdir(parents=True)
    custom_choice = {
        'Configuration': b'custom',
        'Files': [{'relative': 'file:///Library/Desktop%20Pictures/UserPhoto.jpg'}],
        'Provider': 'com.apple.wallpaper.choice.image',
    }
    custom_linked = {'Linked': {'Content': {'Choices': [custom_choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'}},
                     'Type': 'linked'}
    custom_bytes = plistlib.dumps({
        'AllSpacesAndDisplays': custom_linked,
        'Displays': {},
        'Spaces': {},
        'SystemDefault': custom_linked,
    }, fmt=plistlib.FMT_BINARY)
    store2.write_bytes(custom_bytes)
    res5 = run(str(sync_bin), '--apply', env={
        **os.environ,
        'PIANO_WALLPAPER_SYNC_TEST_HOME': str(home2),
        'PIANO_WALLPAPER_STOCK': str(stock_file),
    })
    assert 'kept custom user choice' in res5.stdout, res5.stdout
    assert store2.read_bytes() == custom_bytes
    assert (home2 / 'Library/Application Support/com.apple.wallpaper/.piano-static-v110').is_file()


def main():
    # Static hygiene checks: POSIX sh/dash syntax and no forbidden process/delete commands.
    run('/bin/sh', '-n', str(SCRIPT))
    if shutil.which('dash'):
        run('dash', '-n', str(SCRIPT))
    for path in (SCRIPT, SYNC_SRC):
        source_lines = [line for line in path.read_text().splitlines()
                        if not line.lstrip().startswith(('#', '//'))]
        code_body = '\n'.join(source_lines)
        for forbidden in ('killall', 'pkill', 'osascript', 'rm -rf'):
            assert forbidden not in code_body, f'{forbidden} found in {path}'

    with tempfile.TemporaryDirectory(prefix='still-wallpaper-test-') as temporary:
        tmp = Path(temporary)
        sync_bin = build_sync(tmp)
        stage = tmp / 'stage'
        made = run(sys.executable, str(GENERATOR), str(stage))
        assert made.stdout.count('--file ') == 3
        png = (stage / 'still.png').read_bytes()
        assert png[:8] == b'\x89PNG\r\n\x1a\n'
        assert struct.unpack('>II', png[16:24]) == (3200, 2136)
        metadata = plistlib.loads((stage / 'Metadata.plist').read_bytes())
        check(metadata['Content']['Choices'][0])
        assert metadata['Content']['UseAsDesktopWallpaperAndScreenSaverWallpaper'] is True
        assert metadata['ImageFormatVersion'] == 1 and metadata['IsSystemDefault'] is False
        index = plistlib.loads((stage / 'Index.plist').read_bytes())
        check(index['AllSpacesAndDisplays']['Linked']['Content']['Choices'][0])
        check(index['Idle']['Linked']['Content']['Choices'][0])
        check(index['SystemDefault']['Linked']['Content']['Choices'][0])
        assert "'Provider': 'default'" not in repr(index) and "'Provider': 'default'" not in repr(metadata)
        assert not any('UniXNU Still' in str(value) for value in (metadata, index))

        # Verify account_seed.still_wallpaper_assets() matches still-wallpaper.py byte for byte.
        spec = importlib.util.spec_from_file_location('account_seed', ACCOUNT_SEED)
        account_seed = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(account_seed)
        seed_png, seed_meta, seed_idx = account_seed.still_wallpaper_assets()
        assert seed_png == png
        assert seed_meta == (stage / 'Metadata.plist').read_bytes()
        assert seed_idx == (stage / 'Index.plist').read_bytes()

        fake_bin = tmp / 'bin'
        fake_bin.mkdir()
        sips_log = tmp / 'sips-args'
        sips = fake_bin / 'sips'
        sips.write_text('''#!/bin/sh
printf '%s\\n' "$@" >> "$SIPS_LOG"
[ "${FAKE_SIPS_FAIL:-}" != 1 ] || exit 1
output=
while [ "$#" -gt 0 ]; do
  if [ "$1" = --out ]; then output=$2; shift 2; else input=$1; shift; fi
done
[ -z "$output" ] || cp "$input" "$output"
''')
        sips.chmod(0o755)
        sysctl_log = tmp / 'sysctl-args'
        sysctl = fake_bin / 'sysctl'
        sysctl.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$SYSCTL_LOG"\n')
        sysctl.chmod(0o755)
        system = tmp / 'system wallpaper'
        system_store = system / 'Store/Index.plist'
        stock = tmp / 'stock DefaultAerial.jpg'
        stock.write_bytes(b'synthetic stock picture')
        database = tmp / 'Wallpapers'
        v100_stamp = tmp / 'piano-userland/still-wallpaper-v100-static'
        v100_stamp.parent.mkdir(parents=True)
        v100_stamp.write_bytes(b'')   # old v1.0.0 stamp present on pad1 before upgrade
        stamp = tmp / 'piano-userland/still-wallpaper-v110-static'
        users = tmp / 'dslocal-users'
        users.mkdir()
        home = tmp / 'home'
        (home / 'Library').mkdir(parents=True)
        record = {
            'uid': ['501'], 'gid': ['20'], 'generateduid': [GUID], 'home': [str(home)],
        }
        (users / 'owner.plist').write_bytes(plistlib.dumps(record, fmt=plistlib.FMT_BINARY))
        for name, guid in (('empty', ''), ('invalid', 'missing-uuid')):
            (users / f'{name}.plist').write_bytes(plistlib.dumps({**record, 'generateduid': [guid]}))
        env = {
            **os.environ,
            'PATH': f'{fake_bin}:{os.environ["PATH"]}',
            'SIPS_LOG': str(sips_log),
            'PIANO_WALLPAPER_DB': str(database),
            'PIANO_WALLPAPER_STOCK': str(stock),
            'PIANO_WALLPAPER_DSLOCAL': str(users),
            'PIANO_WALLPAPER_STAMP': str(stamp),
            'PIANO_WALLPAPER_NOCHOWN': '1',
            'PIANO_WALLPAPER_SYSTEM': str(system),
            'SYSCTL_LOG': str(sysctl_log),
            'PIANO_WALLPAPER_SYNC': str(sync_bin),
        }
        account = database / GUID.upper()
        store = home / 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'
        wp_prefs = home / 'Library/Preferences/com.apple.wallpaper.plist'
        aerial_dir = home / 'Library/Application Support/com.apple.wallpaper/aerials/videos'

        def boot():
            sips_log.write_text('')
            sysctl_log.write_text('')
            return run('/bin/sh', str(SCRIPT), str(stage), env=env).stdout

        out = boot()
        assert 'uid 501: login picture written, store written' in out
        assert stamp.is_file()
        assert sysctl_log.read_text() == 'machdep.piano_video_aerials=0\n'
        assert system_store.read_bytes() == (stage / 'Index.plist').read_bytes()
        system_store.write_bytes(b'somebody else\'s')
        assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        assert not (database / 'Wallpaper.png').exists()
        assert not (database / 'MISSING-UUID').exists()
        assert (account / 'Metadata.plist').read_bytes() == (stage / 'Metadata.plist').read_bytes()
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()
        assert plistlib.loads(wp_prefs.read_bytes()) == {
            'SonomaFirstRunMigrationPerformed': True,
            'StoreIndexMigrationVersion': 10,
        }
        for identifier in (ROOT_ID, AGENT_ID):
            assert (database / identifier / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        args = sips_log.read_text().splitlines()
        assert args[:6] == ['-s', 'format', 'png', '--resampleHeight', '2136', str(stock)]
        assert args[6] == '--out' and args[7].startswith(str(database))
        assert args[8:11] == ['-c', '2136', '3200'] and args[11] == args[7]

        out = boot()
        assert 'uid 501: login picture replaced ours, store replaced ours' in out
        assert system_store.read_bytes() == b'somebody else\'s'
        (account / 'Metadata.plist').write_bytes(b'binary plist with our old UniXNU Still choice')
        (account / 'Wallpaper.png').write_bytes(b'old ochre export')
        store.parent.mkdir(parents=True, exist_ok=True)
        store.write_bytes(b'binary plist with our old UniXNU Still choice')
        out = boot()
        assert 'uid 501: login picture replaced ours, store replaced ours' in out
        assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()

        user_metadata = plistlib.dumps({'Choice': 'the user selected another picture'}, fmt=plistlib.FMT_BINARY)
        user_index = plistlib.dumps({'User': 'a different wallpaper store'}, fmt=plistlib.FMT_BINARY)
        (account / 'Metadata.plist').write_bytes(user_metadata)
        (account / 'Wallpaper.png').write_bytes(b'the user picture')
        store.write_bytes(user_index)
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out
        assert (account / 'Metadata.plist').read_bytes() == user_metadata
        assert (account / 'Wallpaper.png').read_bytes() == b'the user picture'
        assert store.read_bytes() == user_index

        (account / 'Metadata.plist').unlink()
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out
        assert (account / 'Wallpaper.png').read_bytes() == b'the user picture'

        (account / 'Metadata.plist').write_bytes(b'our UniXNU Still choice')
        store.write_bytes(b'our UniXNU Still choice')
        stock.unlink()
        out = boot()
        assert 'stock picture' in out and 'missing; using the one-colour fallback' in out
        assert (account / 'Wallpaper.png').read_bytes() == png
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()

        stock.write_bytes(b'synthetic stock picture')
        (account / 'Metadata.plist').write_bytes(b'our UniXNU Still choice')
        env['FAKE_SIPS_FAIL'] = '1'
        out = boot()
        assert 'stock picture conversion failed; using the one-colour fallback' in out
        assert (account / 'Wallpaper.png').read_bytes() == png
        assert not list(database.glob('.piano-still-wallpaper.*.png'))
        del env['FAKE_SIPS_FAIL']

        # One-time v1.1.0 migration (when still-wallpaper-v110-static is absent, even if v100 stamp exists):
        # Only old seeds migrate. Explicit aerials survive even the first boot.
        aerial_choice = {'Configuration': plistlib.dumps({'assetID': AERIAL_UUID}, fmt=plistlib.FMT_BINARY),
                         'Files': [], 'Provider': 'com.apple.wallpaper.choice.aerials'}
        ext_aerial_choice = {'Configuration': b'ext', 'Files': [], 'Provider': 'com.apple.wallpaper.extension.aerials'}
        legacy_ext_choice = {'Configuration': b'ext', 'Files': [], 'Provider': 'com.apple.WallpaperAerialsExtension'}
        default_choice = {'Configuration': b'', 'Files': [], 'Provider': 'default'}
        sequoia_choice = {'Configuration': b'', 'Files': [], 'Provider': 'com.apple.wallpaper.choice.sequoia'}
        v100_choice = {'Configuration': plistlib.dumps({'type': 'imageFile', 'url': {'relative': LEGACY_V100_URL}},
                                                       fmt=plistlib.FMT_BINARY),
                       'Files': [{'relative': LEGACY_V100_URL}], 'Provider': 'com.apple.wallpaper.choice.image'}
        image_choice = {'Configuration': b'user image', 'Files': [{'relative': 'file:///Library/Desktop%20Pictures/my-default.jpg'}],
                        'Provider': 'com.apple.wallpaper.choice.image'}

        def linked(choice):
            return {'Linked': {'Content': {'Choices': [choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'}}, 'Type': 'linked'}

        v100_metadata = plistlib.dumps({'Content': {'Choices': [v100_choice], 'OptionValues': '$null', 'Shuffle': '$null',
                                                    'UseAsDesktopWallpaperAndScreenSaverWallpaper': False}}, fmt=plistlib.FMT_BINARY)
        v100_index = plistlib.dumps({'AllSpacesAndDisplays': linked(v100_choice), 'Displays': {}, 'Spaces': {},
                                     'SystemDefault': linked(v100_choice)}, fmt=plistlib.FMT_BINARY)
        aerial_metadata = plistlib.dumps({'Content': {'Choices': [aerial_choice], 'Shuffle': '$null'}, 'IsSystemDefault': False},
                                         fmt=plistlib.FMT_BINARY)
        ext_aerial_metadata = plistlib.dumps({'Content': {'Choices': [legacy_ext_choice], 'Shuffle': '$null'}}, fmt=plistlib.FMT_XML)
        default_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                        'SystemDefault': linked(default_choice)}, fmt=plistlib.FMT_BINARY)
        sequoia_index = plistlib.dumps({'AllSpacesAndDisplays': linked(sequoia_choice), 'Displays': {}, 'Spaces': {},
                                        'SystemDefault': linked(sequoia_choice)}, fmt=plistlib.FMT_BINARY)
        aerial_index = plistlib.dumps({'AllSpacesAndDisplays': linked(aerial_choice), 'Displays': {}, 'Spaces': {},
                                       'SystemDefault': linked(aerial_choice)}, fmt=plistlib.FMT_BINARY)
        ext_idle_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {},
                                         'Idle': linked(ext_aerial_choice), 'Spaces': {},
                                         'SystemDefault': linked(image_choice)}, fmt=plistlib.FMT_BINARY)
        image_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                      'SystemDefault': linked(aerial_choice)}, fmt=plistlib.FMT_BINARY)
        aerial_xml_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice),
                                           'Displays': {'display-1': linked(aerial_choice)}, 'Spaces': {}})
        pure_user_image_metadata = plistlib.dumps({'Content': {'Choices': [image_choice], 'Shuffle': '$null'}}, fmt=plistlib.FMT_BINARY)
        pure_user_image_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                                'SystemDefault': linked(image_choice)}, fmt=plistlib.FMT_BINARY)

        for old_meta, old_idx in ((v100_metadata, v100_index),
                                  (plistlib.dumps({'Content': {'Choices': [default_choice]}}),
                                   plistlib.dumps({'AllSpacesAndDisplays': linked(default_choice)}))):
            stamp.unlink(missing_ok=True)
            wp_prefs.write_bytes(plistlib.dumps({'CustomKey': 'kept', 'StoreIndexMigrationVersion': 4}, fmt=plistlib.FMT_BINARY))
            aerial_dir.mkdir(parents=True, exist_ok=True)
            cached_mov = aerial_dir / f'{AERIAL_UUID}.mov'
            cached_mov.write_bytes(b'605MB cached golden gate mov')
            (account / 'Metadata.plist').write_bytes(old_meta)
            (account / 'Wallpaper.png').write_bytes(b'aerial export')
            store.write_bytes(old_idx)
            out = boot()
            assert 'uid 501: login picture replaced ours, store replaced ours' in out, out
            assert stamp.is_file()
            assert not cached_mov.exists()
            assert (account / 'Metadata.plist').read_bytes() == (stage / 'Metadata.plist').read_bytes()
            assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
            assert store.read_bytes() == (stage / 'Index.plist').read_bytes()
            assert plistlib.loads(wp_prefs.read_bytes()) == {
                'CustomKey': 'kept',
                'SonomaFirstRunMigrationPerformed': True,
                'StoreIndexMigrationVersion': 10,
            }

        # Even before the stamp exists, a user's custom static image (including 'default' in the file URL) is kept, and stamps.
        stamp.unlink(missing_ok=True)
        (account / 'Metadata.plist').write_bytes(pure_user_image_metadata)
        (account / 'Wallpaper.png').write_bytes(b'custom static picture')
        store.write_bytes(pure_user_image_index)
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out, out
        assert stamp.is_file()
        assert store.read_bytes() == pure_user_image_index

        assert sysctl_log.read_text() == 'machdep.piano_video_aerials=0\n'

        # Even without the migration stamp, an explicit choice survives, including cached videos.
        (account / 'Metadata.plist').write_bytes(aerial_metadata)
        (account / 'Wallpaper.png').write_bytes(b'aerial export')
        user_mov = aerial_dir / f'{AERIAL_UUID}.mov'
        user_mov.write_bytes(b'user-selected aerial video')
        for idx in (aerial_index, aerial_xml_index, image_index, ext_idle_index, sequoia_index, default_index):
            stamp.unlink(missing_ok=True)
            meta = ext_aerial_metadata if idx == aerial_xml_index else aerial_metadata
            (account / 'Metadata.plist').write_bytes(meta)
            store.write_bytes(idx)
            for _ in range(2):
                out = boot()
                assert "uid 501: login picture kept the user's, store kept the user's" in out, out
                assert (account / 'Metadata.plist').read_bytes() == meta and store.read_bytes() == idx
                assert (account / 'Wallpaper.png').read_bytes() == b'aerial export'
                expected = int(idx not in (image_index, default_index))  # SystemDefault alone is inactive
                assert sysctl_log.read_text() == f'machdep.piano_video_aerials={expected}\n'
                assert user_mov.read_bytes() == b'user-selected aerial video'

        # A stale cache label or default fallback cannot turn an Aerial into an old seed.
        mixed = plistlib.dumps({'AllSpacesAndDisplays': linked(aerial_choice), 'History': 'UniXNU Still'})
        store.write_bytes(mixed)
        boot()
        assert store.read_bytes() == mixed and sysctl_log.read_text() == 'machdep.piano_video_aerials=1\n'
        store.write_bytes(b'incomplete')
        boot()
        assert sysctl_log.read_text() == 'machdep.piano_video_aerials=1\n'
        store.write_bytes(pure_user_image_index)
        (store.parent.parent / '.piano-aerials-on').touch()
        boot()
        assert sysctl_log.read_text() == 'machdep.piano_video_aerials=1\n'

        shutil.rmtree(home / 'Library')
        out = boot()
        assert "uid 501: login picture kept the user's, store unavailable" in out
        assert sysctl_log.read_text() == 'machdep.piano_video_aerials=1\n', out

        # Exercise the in-session Aqua sync helper (piano-wallpaper-sync.m).
        test_sync_helper(tmp, sync_bin)

    print('PASS: generated DefaultAerial.jpg static choice (AllSpacesAndDisplays + Idle + SystemDefault); '
          'StoreIndexMigrationVersion=10; v1.1.0 migration from v1.0.0 DefaultDesktop.heic/default + .mov cleanup; '
          'piano-wallpaper-sync Aqua helper; subsequent manual Aerial kept; fallbacks & cleanup')


if __name__ == '__main__':
    main()
