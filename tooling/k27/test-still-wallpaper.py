#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of still-wallpaper.py, still-wallpaper.sh, and piano-wallpaper-sync.m on a temporary fake root;
no Apple files, no host settings modifications, and no tablet access."""
import base64
import datetime
import importlib.util
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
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
STOCK_URL = 'file:///Library/Desktop%20Pictures/Golden%20Gate.jpg'
HIDDEN_URL = 'file:///System/Library/Wallpapers/.default/DefaultAerial.jpg'   # the default up to 1.3.7
# The configuration macOS itself makes for that picture (WallpaperFoundation's gallery, 27.2.1). The gallery's items are compared with the
# current wallpaper by these bytes; without an equal one the preview in System Settings is a question mark.
GALLERY = base64.b64decode(
    'YnBsaXN0MDDSAQIDBFR0eXBlU3VybF8QFHN5c3RlbURlc2t0b3BQaWN0dXJl0QUGWHJlbGF0aXZlXxA0ZmlsZTovLy9MaWJyYXJ5L0Rlc2t0b3AlMjBQaWN0dXJl'
    'cy9Hb2xkZW4lMjBHYXRlLmpwZwgNEhYtMDkAAAAAAAABAQAAAAAAAAAHAAAAAAAAAAAAAAAAAAAAcA==')
LEGACY_V100_URL = 'file:///System/Library/CoreServices/DefaultDesktop.heic'
AERIAL_UUID = '4207734D-74FE-4F92-B5E1-6EC8DEE24A15'


def run(*args, **kwargs):
    return subprocess.run(args, check=True, capture_output=True, text=True, **kwargs)


def check(choice, expected_url=STOCK_URL):
    configuration = plistlib.loads(choice['Configuration'])
    # As macOS 27.3 writes a picture itself. It cannot read the type imageFile here and played the Aerial on every screen (pad1).
    assert configuration == {'type': 'systemDesktopPicture', 'url': {'relative': expected_url}}, configuration
    assert choice['Configuration'] == (GALLERY if expected_url == STOCK_URL else
                                       plistlib.dumps(configuration, fmt=plistlib.FMT_BINARY, sort_keys=True)), choice['Configuration']
    assert choice['Files'] == [], choice['Files']
    assert choice['Provider'] == 'com.apple.wallpaper.choice.image', choice['Provider']


def build_sync(tmp: Path, src=SYNC_SRC, name=None, *defines):
    sync_bin = tmp / (name or src.stem)
    run('xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc',
        '-framework', 'AppKit', '-framework', 'Foundation', '-framework', 'CoreFoundation',
        *defines, str(src), '-o', str(sync_bin))

    return sync_bin


def test_sync_helper(tmp: Path, sync_bin: Path):
    stock_file = tmp / 'DefaultAerial.jpg'
    stock_file.write_bytes(b'synthetic-golden-gate-still')
    stock_url = stock_file.as_uri()

    # 1. Pre-existing v1.0.0 DefaultDesktop.heic store + cached 605 MB Golden Gate .mov + uninitialized display UUID:
    #    first v1.1.0 Aqua login migrates AllSpacesAndDisplays + SystemDefault + Displays[panel], sets StoreIndexMigrationVersion=10,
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
    for key in ('AllSpacesAndDisplays', 'SystemDefault'):
        assert migrated[key]['Type'] == 'linked'
        check(migrated[key]['Linked']['Content']['Choices'][0], stock_url)
    check(migrated['Displays']['11111111-2222-3333-4444-555555555555']['Linked']['Content']['Choices'][0], stock_url)

    chk = run(str(sync_bin), '--check', env=sync_env)
    assert 'stamped=1 static_pinned=1' in chk.stdout, chk.stdout

    # The extension an earlier version ignored comes back once for each user, whatever is chosen.
    saver, returned = 'screensaver: idleTime 0 unless set', 'aerials: election use'
    assert log_text.splitlines()[-2:] == [saver, returned], log_text
    assert (wp_dir / '.piano-aerials-returned').is_file()

    # 2. Second login when already clean: no rewrite, no restart, no second election.
    log_path.unlink(missing_ok=True)
    before_bytes = store_path.read_bytes()
    res2 = run(str(sync_bin), '--apply', env=sync_env)
    assert not res2.stdout, res2.stdout
    assert store_path.read_bytes() == before_bytes
    assert log_path.read_text().splitlines() == [saver]

    # 3. Display wake/hotplug drift while user is still on our stock static wallpaper: healed automatically.
    drifted = plistlib.loads(store_path.read_bytes())
    drifted['Displays']['99999999-AAAA-BBBB-CCCC-DDDDDDDDDDDD'] = {
        'Linked': {'Content': {'Choices': [{'Configuration': b'', 'Files': [], 'Provider': 'default'}],
                               'EncodedOptionValues': '$null', 'Shuffle': '$null'}},
        'Type': 'linked',
    }
    store_path.write_bytes(plistlib.dumps(drifted, fmt=plistlib.FMT_BINARY))
    res3 = run(str(sync_bin), '--apply', env=sync_env)
    assert 'no wallpaper chosen' in res3.stdout, res3.stdout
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
    assert log_path.read_text().splitlines()[-1] == saver

    def content(provider):
        return {'Content': {'Choices': [{'Configuration': b'', 'Files': [], 'Provider': provider}],
                            'EncodedOptionValues': '$null', 'Shuffle': '$null'}}

    def individual(desktop, idle):
        return {'Desktop': content(desktop), 'Idle': content(idle), 'Type': 'individual'}

    def one(provider):
        return {'Linked': content(provider), 'Type': 'linked'}

    image, aerials = 'com.apple.wallpaper.choice.image', 'com.apple.wallpaper.choice.aerials'
    def is_still():
        return subprocess.run([str(sync_bin), '--is-still', str(store_path)]).returncode == 0

    # The boot script's query, over every shape of the choice.
    for scopes, still in (
            ({'AllSpacesAndDisplays': one(image), 'SystemDefault': one('default')}, True),
            ({'AllSpacesAndDisplays': one(image), 'Idle': one(aerials)}, False),
            ({'AllSpacesAndDisplays': individual(image, 'default')}, True),
            ({'AllSpacesAndDisplays': individual(image, aerials)}, False),             # an aerial screen saver was chosen
            ({'AllSpacesAndDisplays': individual(aerials, image)}, False),
            ({'AllSpacesAndDisplays': one('default')}, False),
            ({'AllSpacesAndDisplays': one(image), 'Displays': {'d': one(aerials)}}, False),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': {'s': {'Default': one(aerials), 'Displays': {}}}}, False),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': {'s': {'Displays': {'d': one(aerials)}}}}, False),
            ({'AllSpacesAndDisplays': one('com.apple.wallpaper.choice.dynamic')}, False),
            ({'AllSpacesAndDisplays': one('future.provider')}, False),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': [{'Displays': [one(aerials)]}]}, False),
            ({'AllSpacesAndDisplays': one(image), 'History': one(aerials)}, True),
            ({'AllSpacesAndDisplays': one(image), 'Idle': {'Content': {'Choices': {'Provider': aerials}}}}, False),
            ({'AllSpacesAndDisplays': {'Linked': {'Content': {'Choices': []}}}}, False),
            ({'AllSpacesAndDisplays': one(image), 'Idle': content('default')}, True),
            ({'AllSpacesAndDisplays': one(image), 'Spaces': {'s': {'Default': content(aerials)}}}, False),
            ({'AllSpacesAndDisplays': one(image), 'Displays': {'d': {'Linked': {'Choices': [
                {'Provider': image}, {'Provider': 'com.apple.WallpaperAerialsExtension', 'extra': True}]}}}}, False),
            ({}, False)):
        store_path.write_bytes(plistlib.dumps(scopes, fmt=plistlib.FMT_BINARY))
        assert is_still() == still, scopes
    assert subprocess.run([str(sync_bin), '--aerials', 'on'], env=sync_env, capture_output=True).returncode == 2

    # A tablet 1.3.0 left with the extension ignored, and its override marker: given back at the first login, then never again.
    (wp_dir / '.piano-aerials-returned').unlink()
    (wp_dir / '.piano-aerials-on').touch()
    for expected in ([saver, returned], [saver]):
        log_path.write_text('')
        run(str(sync_bin), '--apply', env=sync_env)
        assert log_path.read_text().splitlines() == expected
    assert not (wp_dir / '.piano-aerials-on').exists()

    # --apply must not "heal" a real override.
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
            assert log_path.read_text().splitlines() == [saver]

    # The wallpaper of the desktop is on the lock and idle screen too. Type desktop has no idle part (macOS then shows its default, the
    # Aerial); in Type individual a default idle part is nobody's choice. What the user chose stays byte for byte.
    def slot(provider, when=1):
        stamp = datetime.datetime(2026, 12, 30, 0, 0, when)
        return {**content(provider), 'LastSet': stamp, 'LastUse': stamp}

    def split(desktop, idle=None, when=1):
        if idle is None:
            return {'Desktop': slot(desktop, when), 'Type': 'desktop'}
        return {'Desktop': slot(desktop, when), 'Idle': slot(idle, when), 'Type': 'individual'}

    def joined(desktop, when=1):
        return {'Linked': slot(desktop, when), 'Type': 'linked'}

    photos, color = 'com.apple.wallpaper.choice.photos', 'com.apple.wallpaper.choice.color'
    restart = 'restart-exact-pid: WallpaperAgent WallpaperAerialsExtension'

    def store_of(everywhere=None, displays=None, spaces=None):
        scopes = {'Displays': displays or {}, 'Spaces': spaces or {}, 'SystemDefault': one('default')}
        return {**scopes, 'AllSpacesAndDisplays': everywhere} if everywhere else scopes

    for before, after in (
            (store_of(split(photos)), store_of(joined(photos))),
            (store_of(split(color, 'default')), store_of(joined(color))),
            (store_of(None, {'d': split(photos, 'default'), 'e': one(aerials)}), store_of(None, {'d': joined(photos), 'e': one(aerials)})),
            (store_of(None, None, {'s': {'Default': split(photos, 'default'), 'Displays': {'d': split(color, 'default')}}}),
             store_of(None, None, {'s': {'Default': joined(photos), 'Displays': {'d': joined(color)}}})),
            (store_of(split(photos), {'d': split(photos, 'default')}), store_of(joined(photos), {'d': joined(photos)})),
            (store_of(joined(photos)), None),                       # as macOS writes it back: no "Idle" at the top, nothing missing
            (store_of(split(photos, aerials)), None),               # an Aerial screen saver over a still desktop
            (store_of({**split(photos), 'Idle': {'Content': {'Choices': {'Provider': aerials}}}, 'Type': 'individual'}), None),   # the same as one dictionary
            (store_of({**split(photos), 'Idle': {'Content': {'Choices': 'unknown form'}}, 'Type': 'individual'}), None),
            (store_of(split(photos), {'d': split(photos, aerials)}), None),   # the same, chosen for one display
            (store_of(split(photos), None, {'s': {'Default': joined(aerials), 'Displays': {}}}), None),
            (store_of(split(aerials)), store_of(joined(aerials))),  # an Aerial chosen for the desktop is on every screen as well
            (store_of(split(aerials, 'default')), store_of(joined(aerials))),
            (store_of(split(aerials, photos)), None), (store_of(joined(aerials)), None),
            (store_of(joined('future.provider')), None)):
        data = plistlib.dumps(before, fmt=plistlib.FMT_BINARY)
        store_path.write_bytes(data)
        for _ in range(2):                                          # the second run finds nothing to do
            log_path.write_text('')
            run(str(sync_bin), '--apply', env=sync_env)
            assert log_path.read_text().splitlines() == ([saver, restart] if after and not _ else [saver]), before
            if after:
                assert plistlib.loads(store_path.read_bytes()) == after, before
            else:
                assert store_path.read_bytes() == data, before

    # A session does the same when the store changes, however the file is replaced.
    def replace_store(scopes):
        fresh = store_path.with_name('Index.new')
        fresh.write_bytes(plistlib.dumps(scopes, fmt=plistlib.FMT_BINARY))
        fresh.rename(store_path)

    def settle(expected, restarts):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and (plistlib.loads(store_path.read_bytes()) != expected or
                                               log_path.read_text().splitlines().count(restart) != restarts):
            time.sleep(0.05)
        time.sleep(0.6)                                             # nothing more follows
        assert plistlib.loads(store_path.read_bytes()) == expected, plistlib.loads(store_path.read_bytes())
        assert log_path.read_text().splitlines() == [saver] + [restart] * restarts, log_path.read_text()

    log_path.write_text('')
    replace_store(store_of(joined(aerials)))
    session_bin = build_sync(tmp, SYNC_SRC, 'sync-session', '-DREPAIR_AGAIN_SECONDS=3')   # 60 in the product
    session = subprocess.Popen([str(session_bin), '--session'], env=sync_env, stdout=subprocess.DEVNULL)
    try:
        settle(store_of(joined(aerials)), 0)
        replace_store(store_of(split(photos)))                      # a still picture: idle too
        settle(store_of(joined(photos)), 1)
        replace_store(store_of(split(photos)))                      # macOS puts the same choice back: no restart loop
        settle(store_of(split(photos)), 1)
        store_path.write_bytes(plistlib.dumps(store_of(split(photos, 'default', when=2)), fmt=plistlib.FMT_BINARY))   # chosen anew, in place
        settle(store_of(joined(photos, when=2)), 2)
        replace_store(store_of(joined(aerials)))                    # an Aerial stays
        settle(store_of(joined(aerials)), 2)
        store_path.parent.rename(wp_dir / 'Store.old')              # the whole directory replaced
        time.sleep(0.6)
        store_path.parent.mkdir()
        replace_store(store_of(split(color, when=3)))
        settle(store_of(joined(color, when=3)), 3)
        assert session.poll() is None
    finally:
        session.terminate()
        session.wait()

    # Under System Settings' open picker the repair waits: until another app is in front, Settings quits or the screen sleeps.
    replace_store(store_of(split(photos)))
    mock = build_sync(tmp, HERE / 'wallpaper-workspace-host.m')
    run(str(mock), str(home), timeout=15)
    assert (wp_dir / 'events').read_text().splitlines() == [restart, 'settings', 'chosen', 'finder', restart,
                                                            'settings', 'chosen', 'sleep', restart,
                                                            'settings', 'chosen', 'quit', restart]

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


def test_default_is_still(tmp: Path, sync_bin: Path, stage: Path):
    """The owner's decision of 2026-12-30: still by default on every screen, and a dynamic wallpaper the user picked stays. The boot
    script and the login helper run in the tablet's order; `agent` stands for what WallpaperAgent writes to the store."""
    stock = tmp / 'default-stock.jpg'
    stock.write_bytes(b'stock')
    users = tmp / 'default-users'
    users.mkdir()
    session_bin = build_sync(tmp, SYNC_SRC, 'sync-default', '-DREPAIR_AGAIN_SECONDS=3')
    aerials = 'com.apple.wallpaper.choice.aerials'
    restart = 'restart-exact-pid: WallpaperAgent WallpaperAerialsExtension'

    def slot(provider):
        when = datetime.datetime(2026, 12, 30)
        configuration = plistlib.dumps({'assetID': AERIAL_UUID}, fmt=plistlib.FMT_BINARY) if provider == aerials else b''
        return {'Content': {'Choices': [{'Configuration': configuration, 'Files': [], 'Provider': provider}],
                            'EncodedOptionValues': '$null', 'Shuffle': '$null'}, 'LastSet': when, 'LastUse': when}

    def linked(provider):
        return {'Linked': slot(provider), 'Type': 'linked'}

    class Tablet:
        def __init__(self, name):
            self.home = tmp / name
            (self.home / 'Library').mkdir(parents=True)
            self.wp = self.home / 'Library/Application Support/com.apple.wallpaper'
            self.store, self.log = self.wp / 'Store/Index.plist', self.home / 'log'
            self.receipt = self.home / 'receipt'
            (users / name).mkdir()
            (users / name / 'u.plist').write_bytes(plistlib.dumps(
                {'uid': ['501'], 'gid': ['20'], 'generateduid': [GUID], 'home': [str(self.home)]}))
            self.env = {**os.environ, 'PIANO_WALLPAPER_DB': str(self.home / 'db'), 'PIANO_WALLPAPER_STOCK': str(stock),
                        'PIANO_WALLPAPER_DSLOCAL': str(users / name), 'PIANO_WALLPAPER_STAMP': str(self.receipt),
                        'PIANO_WALLPAPER_NOCHOWN': '1', 'PIANO_WALLPAPER_SYNC': str(sync_bin),
                        'PIANO_WALLPAPER_SYNC_TEST_HOME': str(self.home), 'PIANO_WALLPAPER_SYNC_LOG': str(self.log)}

        def boot(self):
            run('/bin/sh', str(SCRIPT), str(stage), env=self.env)

        def login(self):
            self.log.write_text('')
            run(str(sync_bin), '--apply', env=self.env)

        def session(self):
            self.log.write_text('')
            return subprocess.Popen([str(session_bin), '--session'], env=self.env, stdout=subprocess.DEVNULL)

        def agent(self, scopes):
            self.store.parent.mkdir(parents=True, exist_ok=True)
            fresh = self.store.with_name('Index.new')
            fresh.write_bytes(plistlib.dumps(scopes, fmt=plistlib.FMT_BINARY))
            fresh.rename(self.store)

        def read(self):
            return plistlib.loads(self.store.read_bytes())

        def restarts(self):
            return self.log.read_text().splitlines().count(restart)

        def wait(self, restarts):
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and self.restarts() != restarts:
                time.sleep(0.05)
            time.sleep(0.6)                                         # nothing more follows
            assert self.restarts() == restarts, (restarts, self.log.read_text())

    def is_still(store):
        # Linked is one picture for desktop, lock and idle. Every scope, a Space in the shape macOS reads.
        scopes = [store['AllSpacesAndDisplays'], store['SystemDefault'], *store['Displays'].values()]
        for space in store['Spaces'].values():
            assert set(space) == {'Default', 'Displays'}, space
            scopes += [space['Default'], *space['Displays'].values()]
        for scope in scopes:
            assert scope['Type'] == 'linked', scope
            choice, = scope['Linked']['Content']['Choices']
            check(choice, STOCK_URL if STOCK_URL.encode() in choice['Configuration'] else stock.as_uri())
        return True

    # What macOS writes for an account that chose nothing (the first is a Mac's own store, 27.2.1).
    placeholder = {'AllSpacesAndDisplays': linked('default'), 'SystemDefault': linked('default'), 'Displays': {}, 'Spaces': {}}
    split = {'Desktop': slot('default'), 'Idle': slot('default'), 'Type': 'individual'}
    # What this helper wrote up to 1.3.0, for the same picture.
    unreadable = linked('com.apple.wallpaper.choice.image')
    unreadable['Linked']['Content']['Choices'][0].update(Files=[{'relative': HIDDEN_URL}], Configuration=plistlib.dumps(
        {'type': 'imageFile', 'url': {'relative': HIDDEN_URL}}, fmt=plistlib.FMT_BINARY))
    # And up to 1.3.7: on the screen, but no picture of the gallery.
    hidden = linked('com.apple.wallpaper.choice.image')
    hidden['Linked']['Content']['Choices'][0]['Configuration'] = plistlib.dumps(
        {'url': {'relative': HIDDEN_URL}, 'type': 'systemDesktopPicture'}, fmt=plistlib.FMT_BINARY, sort_keys=False)
    hidden_split = {'Desktop': hidden['Linked'], 'Idle': hidden['Linked'], 'Type': 'individual'}
    unchosen = [placeholder,
                {**placeholder, 'AllSpacesAndDisplays': unreadable, 'SystemDefault': unreadable},
                {**placeholder, 'AllSpacesAndDisplays': unreadable, 'Displays': {'d': unreadable}},
                {**placeholder, 'AllSpacesAndDisplays': hidden, 'SystemDefault': hidden, 'Displays': {'d': hidden}},
                {**placeholder, 'AllSpacesAndDisplays': hidden_split},
                {**placeholder, 'AllSpacesAndDisplays': split},
                {'SystemDefault': linked('default'), 'Displays': {}, 'Spaces': {}},
                {**placeholder, 'Displays': {'d': split}, 'Spaces': {'s': {'Default': split, 'Displays': {'d': linked('default')}}}}]

    # The Golden Gate sunset picked in System Settings is "default" as well; its option values tell it apart (pad1).
    picked = linked('default')
    picked['Linked']['Content']['EncodedOptionValues'] = plistlib.dumps({'values': {}}, fmt=plistlib.FMT_BINARY)
    picked_split = {'Desktop': picked['Linked'], 'Idle': slot('default'), 'Type': 'individual'}
    # The still picture as macOS splits it.
    ours = linked('com.apple.wallpaper.choice.image')
    ours['Linked']['Content']['Choices'][0]['Configuration'] = plistlib.dumps(
        {'type': 'systemDesktopPicture', 'url': {'relative': STOCK_URL}}, fmt=plistlib.FMT_BINARY)
    ours_split = {'Desktop': ours['Linked'], 'Idle': ours['Linked'], 'Type': 'individual'}
    for number, scopes in enumerate((
            {**placeholder, 'AllSpacesAndDisplays': picked, 'SystemDefault': picked},
            {**placeholder, 'AllSpacesAndDisplays': picked},
            {**placeholder, 'Displays': {'d': picked}},
            {**placeholder, 'AllSpacesAndDisplays': ours_split, 'SystemDefault': ours_split})):
        for receipts in (True,) if number == 3 else (True, False):   # without them our own picture is migrated once
            tablet = Tablet(f'kept-{number}-{receipts}')
            tablet.agent(scopes)
            if receipts:
                tablet.receipt.touch()
                (tablet.wp / '.piano-static-v110').touch()
            tablet.boot()
            tablet.login()
            assert tablet.read() == scopes and tablet.restarts() == 0, (number, receipts, tablet.read())
    tablet = Tablet('picked-desktop')                               # without an idle part: on every screen, like any other Aerial
    tablet.agent({**placeholder, 'AllSpacesAndDisplays': picked_split})
    tablet.login()
    assert tablet.read()['AllSpacesAndDisplays'] == picked, tablet.read()

    # 1. Never chosen. Fresh: still before the first login, and after it.
    tablet = Tablet('fresh')
    tablet.boot()
    assert is_still(tablet.read())
    tablet.login()
    assert is_still(tablet.read())
    # An account made while the system runs, before any boot script saw it.
    tablet = Tablet('new-account')
    tablet.login()
    assert is_still(tablet.read())
    # An update, with or without the receipts of an earlier version; the login alone does it too.
    for number, scopes in enumerate(unchosen):
        for receipts in (True, False):
            for step in ('boot', 'login'):
                tablet = Tablet(f'unchosen-{number}-{receipts}-{step}')
                tablet.agent(scopes)
                if receipts:
                    tablet.receipt.touch()
                    (tablet.wp / '.piano-static-v110').touch()
                getattr(tablet, step)()
                assert is_still(tablet.read()), (scopes, receipts, step)
    # A Space earlier versions overwrote with a bare picture is readable again.
    tablet = Tablet('bare-space')
    tablet.login()
    good = tablet.read()
    tablet.agent({**good, 'Spaces': {'s': good['AllSpacesAndDisplays']}})
    tablet.login()
    assert is_still(tablet.read()) and list(tablet.read()['Spaces']) == ['s']
    settled = tablet.store.read_bytes()
    tablet.login()
    assert tablet.store.read_bytes() == settled and tablet.restarts() == 0
    print('case 1 never chosen: still on desktop, lock and idle from the first login, fresh and after an update')

    # 2. Idle stripped later, in a running session.
    tablet = Tablet('stripped')
    tablet.boot()
    assert 'Idle' in tablet.read()
    session = tablet.session()
    try:
        tablet.wait(1)                                              # the first login's own restart
        stripped = {key: value for key, value in tablet.read().items() if key != 'Idle'}
        tablet.agent(stripped)                                      # as on pad1: only our own top-level key is gone
        tablet.wait(1)
        assert tablet.read() == stripped and is_still(stripped)
        desktop = stripped['AllSpacesAndDisplays']['Linked']
        count = 1
        for scope in ({'Desktop': desktop, 'Type': 'desktop'},      # the idle picture itself is gone, twice in the same shape
                      {'Desktop': desktop, 'Type': 'desktop'},
                      {'Desktop': desktop, 'Idle': slot('default'), 'Type': 'individual'},
                      linked('default')):                           # or everything
            time.sleep(3)
            tablet.agent({**stripped, 'AllSpacesAndDisplays': scope})
            count += 1
            tablet.wait(count)
            assert is_still(tablet.read()), scope
        tablet.agent({**stripped, 'AllSpacesAndDisplays': linked('default')})   # at once again: no restart loop
        tablet.wait(count)
        time.sleep(3)
        tablet.agent({**stripped, 'AllSpacesAndDisplays': linked('default'), 'Displays': {'d': split}})
        tablet.wait(count + 1)
        assert is_still(tablet.read()) and session.poll() is None
        print('case 2 Idle stripped later: healed by the running session, again minutes later, without a restart loop')

        # 3. Dynamic chosen in System Settings.
        chosen = {**stripped, 'AllSpacesAndDisplays': linked(aerials)}
        for scope in (linked(aerials), {'Desktop': slot(aerials), 'Type': 'desktop'},
                      {'Desktop': slot(aerials), 'Idle': slot('default'), 'Type': 'individual'}):
            time.sleep(3)
            before = tablet.restarts()
            tablet.agent({**stripped, 'AllSpacesAndDisplays': scope})
            tablet.wait(before + (scope != linked(aerials)))
            assert tablet.read() == chosen, scope                   # the Aerial on desktop, lock and idle
    finally:
        session.terminate()
        session.wait()
    for _ in range(2):                                              # restarts
        tablet.boot()
        tablet.login()
        assert tablet.read() == chosen and tablet.restarts() == 0
    print('case 3 dynamic chosen: on every screen, kept across restarts')

    # 4. Dynamic chosen, then updated: the receipts of earlier versions may be there or not, 1.3.0 had ignored the extension.
    movie = tablet.wp / 'aerials/videos/chosen.mov'
    movie.parent.mkdir(parents=True)
    movie.write_bytes(b'downloaded')
    bytes_before = tablet.store.read_bytes()
    receipts = (tablet.receipt, tablet.wp / '.piano-static-v110', tablet.wp / '.piano-aerials-returned')
    for kept in range(8):
        for bit, receipt in enumerate(receipts):
            receipt.touch() if kept >> bit & 1 else receipt.unlink(missing_ok=True)
        tablet.boot()
        tablet.login()
        assert tablet.store.read_bytes() == bytes_before and movie.exists() and tablet.restarts() == 0, kept
        assert ('aerials: election use' in tablet.log.read_text()) == (not kept & 4), kept
    print('case 4 dynamic chosen, then updated: store and video byte for byte the same, extension enabled')


def main():
    # Static hygiene checks: POSIX sh/dash syntax and no forbidden process/delete commands.
    run('/bin/sh', '-n', str(SCRIPT))
    if shutil.which('dash'):
        run('dash', '-n', str(SCRIPT))
    for path in (SCRIPT, SYNC_SRC):
        source_lines = [line for line in path.read_text().splitlines()
                        if not line.lstrip().startswith(('#', '//'))]
        code_body = '\n'.join(source_lines)
        for forbidden in ('killall', 'pkill', 'osascript', 'rm -rf', 'piano_video', '"ignore"'):   # an Aerial is never refused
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
        system = tmp / 'system wallpaper'
        system_store = system / 'Store/Index.plist'
        stock = tmp / 'stock DefaultAerial.jpg'
        stock.write_bytes(b'synthetic stock picture')
        pictures = tmp / 'Desktop Pictures'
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
            'PIANO_WALLPAPER_PICTURES': str(pictures),
            'PIANO_WALLPAPER_SYNC': str(sync_bin),
        }
        account = database / GUID.upper()
        store = home / 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'
        wp_prefs = home / 'Library/Preferences/com.apple.wallpaper.plist'
        aerial_dir = home / 'Library/Application Support/com.apple.wallpaper/aerials/videos'

        def boot():
            sips_log.write_text('')
            return run('/bin/sh', str(SCRIPT), str(stage), env=env).stdout

        out = boot()
        assert 'uid 501: login picture written, store written' in out
        assert stamp.is_file()
        link = pictures / 'Golden Gate.jpg'
        assert link.readlink() == stock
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

        link.unlink()
        link.write_bytes(b'a picture of the user')
        out = boot()
        assert 'uid 501: login picture replaced ours, store replaced ours' in out
        assert link.read_bytes() == b'a picture of the user'
        link.unlink()
        link.symlink_to('/nowhere')
        boot()
        assert link.readlink() == stock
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
                assert user_mov.read_bytes() == b'user-selected aerial video'

        # A stale cache label or default fallback cannot turn an Aerial into an old seed.
        mixed = plistlib.dumps({'AllSpacesAndDisplays': linked(aerial_choice), 'History': 'UniXNU Still'})
        store.write_bytes(mixed)
        boot()
        assert store.read_bytes() == mixed

        shutil.rmtree(home / 'Library')
        out = boot()
        assert "uid 501: login picture kept the user's, store unavailable" in out

        # Exercise the in-session Aqua sync helper (piano-wallpaper-sync.m).
        with ThreadPoolExecutor() as pool:                          # mostly waiting: side by side
            for done in [pool.submit(test_sync_helper, tmp, sync_bin), pool.submit(test_default_is_still, tmp, sync_bin, stage)]:
                done.result()

    print('PASS: the stock still picture by its gallery link; the desktop wallpaper is the idle picture too; '
          'StoreIndexMigrationVersion=10; v1.1.0 migration from v1.0.0 DefaultDesktop.heic/default + .mov cleanup; '
          'piano-wallpaper-sync Aqua helper; subsequent manual Aerial kept; fallbacks & cleanup')


if __name__ == '__main__':
    main()
