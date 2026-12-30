#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos tests/image/test_seed_settings.py (8ba1bacd308cd8c9f370867ffa0f331450a854c4), adapted.
"""account_seed.py: the first account, a finished Setup Assistant, the language; and what the seed must not force."""
import hashlib
import io
from pathlib import Path
import plistlib
import re
import sys
import tarfile
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
import account_seed as seed  # noqa: E402

HOME = 'Users/local'
WORD = 'secret'
ACCOUNT = f'{seed.USERS}/local.plist'
SYSTEM_GLOBAL = seed.GLOBAL
USER_GLOBAL = f'{HOME}/{seed.GLOBAL}'
HITOOLBOX = f'{HOME}/{seed.HITOOLBOX}'
# As in the macOS 27.3 Data template, System/Library/Templates/Data/Library/User Template.
TEMPLATES = {'zh_CN.lproj': {'AppleAntiAliasingThreshold': 4, 'AppleLanguages': ['zh-Hans']},
             'English.lproj': {'AppleAntiAliasingThreshold': 4}, 'Japanese.lproj': {'AppleAntiAliasingThreshold': 4}}
ORIGINALS = {f'{seed.TEMPLATE}/{name}/{seed.GLOBAL}': plistlib.dumps(values) for name, values in TEMPLATES.items()}
ORIGINALS |= {seed.STAFF: plistlib.dumps({'name': ['staff'], 'gid': ['20'], 'users': ['root']}),
              seed.ADMIN: plistlib.dumps({'name': ['admin'], 'gid': ['80'], 'users': ['root'], 'groupmembers': ['ROOT-ID']}),
              f'{seed.USERS}/root.plist': plistlib.dumps({'name': ['root'], 'uid': ['0']})}


def seeded(originals=None, **settings):
    entries = seed.files({'user': 'local', 'password': WORD, **settings}, originals or {})
    return {path: (plistlib.loads(data) if path.endswith('.plist') else data, mode, uid, gid)
            for path, data, mode, uid, gid in entries}


class Account(unittest.TestCase):
    def test_setup_is_finished_only_with_an_account_to_log_in_to(self):
        entries = seeded()
        self.assertEqual(entries[seed.DONE], (b'', 0o644, 0, 0))
        self.assertEqual(entries[f'{HOME}/.skipbuddy'], (b'', 0o600, 501, 20))
        self.assertEqual(list(seed.files({}, ORIGINALS)), [])   # nobody named: Setup Assistant runs and makes the account
        entries = seeded(skip_setup=False)
        self.assertFalse({seed.DONE, f'{HOME}/.skipbuddy'} & set(entries))
        # The page list is the boot step's: macOS deletes a seeded one at the first start.
        self.assertFalse([p for p in seeded() if p.startswith('Library/Managed Preferences')])

    def test_the_first_account_is_an_administrator(self):
        entries = seeded(ORIGINALS)
        record, *owner = entries[ACCOUNT]
        self.assertEqual(owner, [0o600, 0, 0])
        self.assertEqual((record['uid'], record['gid'], record['home']), (['501'], ['20'], ['/' + HOME]))
        for group in (seed.STAFF, seed.ADMIN):
            members, *owner = entries[group]
            self.assertEqual(owner, [0o600, 0, 0])
            self.assertEqual(members['users'], ['root', 'local'])
            self.assertEqual(members['groupmembers'][-1], record['generateduid'][0])
        self.assertEqual(entries[seed.ADMIN][0]['groupmembers'][0], 'ROOT-ID')

    def test_the_password_is_a_salted_verifier(self):
        records = [seeded()[ACCOUNT][0] for _ in range(2)]
        for record in records:
            shadow = plistlib.loads(record['ShadowHashData'][0])['SALTED-SHA512-PBKDF2']
            self.assertEqual(shadow['entropy'], hashlib.pbkdf2_hmac('sha512', b'secret', shadow['salt'], shadow['iterations'], 128))
            self.assertNotIn(b'secret', plistlib.dumps(record))
        self.assertNotEqual(records[0]['ShadowHashData'], records[1]['ShadowHashData'])

    def test_seeded_account_allows_software_securetoken(self):
        self.assertEqual(seeded()[ACCOUNT][0]['authentication_authority'], [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>'])

    def test_an_account_takes_no_name_macos_uses(self):
        for name, fault in (('root', 'reserved'), ('nobody', 'reserved'), ('shared', 'reserved'), ('www', 'reserved'),
                            ('_mbsetupuser', 'user'), ('Local', 'user'), ('a/b', 'user'), ('', 'user')):
            with self.subTest(name=name):
                self.assertEqual(seed.account_fault(name, 'secret'), fault)
                if name:
                    with self.assertRaises(ValueError):
                        seeded(user=name)
        for password in ('', 'a\0b'):
            self.assertEqual(seed.account_fault('local_1', password), 'password')
            with self.assertRaises(ValueError):
                seeded(password=password)
        self.assertIsNone(seed.account_fault('local_1', 'secret'))
        with self.assertRaises(ValueError):
            seeded({f'{seed.USERS}/first.plist': plistlib.dumps({'name': ['first'], 'uid': ['501']})})

    def test_automatic_login_is_a_choice(self):
        entries = seeded()
        self.assertNotIn('private/etc/kcpassword', entries)
        self.assertEqual(entries[seed.LOGIN], (seed.CLEAN_DESKTOP_LOGIN, 0o644, 0, 0))
        entries = seeded({seed.LOGIN: plistlib.dumps({'kept': 1})}, auto_login=True)
        self.assertEqual(entries[seed.LOGIN], ({'kept': 1, **seed.CLEAN_DESKTOP_LOGIN, 'autoLoginUser': 'local'}, 0o644, 0, 0))
        encoded, *owner = entries['private/etc/kcpassword']
        self.assertEqual(owner, [0o600, 0, 0])
        key = bytes.fromhex('7d895223d2bcddeaa3b91f')
        self.assertEqual(bytes(b ^ key[i % 11] for i, b in enumerate(encoded)), b'secret' + bytes(6))
        with self.assertRaises(ValueError):
            list(seed.files({'auto_login': True}, {}))

    def test_nothing_of_the_login_window_is_forced(self):
        for auto in (True, False):
            entries = seeded(ORIGINALS, auto_login=auto)
            self.assertFalse([p for p in entries if '/dslocal/nodes/Default/computers/' in p or p.endswith('screensaver.plist')])
            self.assertLessEqual(set(entries.get(seed.LOGIN, ({},))[0]), {'autoLoginUser', *seed.CLEAN_DESKTOP_LOGIN})
            self.assertFalse([p for p, (v, *_) in entries.items() if isinstance(v, dict) and {'mcx_settings', 'mcx_flags'} & set(v)])

    def test_clean_empty_desktop_defaults_disable_window_relaunch(self):
        entries = seeded(ORIGINALS)
        self.assertEqual(entries[seed.LOGIN], (seed.CLEAN_DESKTOP_LOGIN, 0o644, 0, 0))
        self.assertEqual(entries[f'{HOME}/{seed.LOGIN}'], (seed.CLEAN_DESKTOP_LOGIN, 0o600, 501, 20))
        self.assertIs(entries[USER_GLOBAL][0]['NSQuitAlwaysKeepsWindows'], False)
        # First-boot pre-seeds: static lock-screen & desktop wallpaper (no 577 MB Aerial download), quiet Siri & SoftwareUpdate.
        guid = entries[ACCOUNT][0]['generateduid'][0]
        self.assertIn(f'{seed.WALLPAPER_DB}/{guid}/Wallpaper.png', entries)
        self.assertIn(f'{seed.WALLPAPER_DB}/FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C/Wallpaper.png', entries)
        wp_store, *wp_owner = entries[f'{HOME}/{seed.WALLPAPER_STORE}']
        self.assertEqual(wp_owner, [0o644, 501, 20])
        self.assertEqual(wp_store['SystemDefault']['Linked']['Content']['Choices'][0]['Provider'],
                         'com.apple.wallpaper.choice.image')
        self.assertEqual(wp_store['Idle']['Linked']['Content']['Choices'][0]['Provider'],
                         'com.apple.wallpaper.choice.image')
        self.assertEqual(plistlib.loads(wp_store['SystemDefault']['Linked']['Content']['Choices'][0]['Configuration'])['type'],
                         'systemDesktopPicture')   # macOS cannot read imageFile here and plays the Aerial
        wp_prefs, *wp_prefs_owner = entries[f'{HOME}/{seed.WALLPAPER_PREFS}']
        self.assertEqual(wp_prefs_owner, [0o600, 501, 20])
        self.assertEqual(wp_prefs, {'SonomaFirstRunMigrationPerformed': True, 'StoreIndexMigrationVersion': 10})
        self.assertIs(entries[f'{HOME}/{seed.ASSISTANT_PREFS}'][0]['Assistant Enabled'], False)
        self.assertIs(entries[seed.SOFTWARE_UPDATE][0]['AutomaticDownload'], False)

    def test_the_tablets_keyboards_are_known_before_the_first_login_window(self):
        keyboards, *owner = seeded()['Library/Preferences/com.apple.keyboardtype.plist']
        self.assertEqual(owner, [0o644, 0, 0])
        self.assertEqual(keyboards, {'keyboardtype': dict.fromkeys(
            ('20555-6900-0', '20564-6900-0', '20565-6900-0', '4178-6900-0'), 40)})


class Language(unittest.TestCase):
    ABC = {'InputSourceKind': 'Keyboard Layout', 'KeyboardLayout ID': 252, 'KeyboardLayout Name': 'ABC'}

    def test_default_is_simplified_chinese_with_pinyin(self):
        entries = seeded(ORIGINALS)
        system, *owner = entries[SYSTEM_GLOBAL]
        self.assertEqual(owner, [0o644, 0, 0])
        self.assertEqual(system, {'AppleLanguages': ['zh-Hans-CN', 'en-CN'], 'AppleLocale': 'zh_CN'})
        account, *owner = entries[USER_GLOBAL]
        self.assertEqual(owner, [0o600, 501, 20])
        # The template's own values stay; the language, region and clean-desktop window-quit setting are the seed's.
        self.assertEqual(account, {'AppleAntiAliasingThreshold': 4, 'AppleLanguages': ['zh-Hans-CN', 'en-CN'],
                                   'AppleLocale': 'zh_CN', 'NSQuitAlwaysKeepsWindows': False})
        sources, *owner = entries[HITOOLBOX]
        self.assertEqual(owner, [0o600, 501, 20])
        self.assertEqual(sources, {
            'AppleEnabledInputSources': [
                self.ABC,
                {'Bundle ID': 'com.apple.inputmethod.SCIM', 'InputSourceKind': 'Keyboard Input Method'},
                {'Bundle ID': 'com.apple.inputmethod.SCIM', 'Input Mode': 'com.apple.inputmethod.SCIM.ITABC',
                 'InputSourceKind': 'Input Mode'}],
            'AppleSelectedInputSources': [self.ABC],
            'AppleCurrentKeyboardLayoutInputSourceID': 'com.apple.keylayout.ABC'})
        self.assertEqual(entries['private/etc/localtime'], (b'/var/db/timezone/zoneinfo/Asia/Shanghai', seed.SYMLINK, 0, 0))
        self.assertEqual(seed.user_templates({'user': 'local'})[0], 'zh_CN.lproj')

    def test_recipe_language(self):
        for settings, languages, locale, template in (
                ({'language': 'en'}, ['en-US'], 'en_US', 'English.lproj'),
                ({'language': 'en', 'locale': 'en_GB'}, ['en-GB'], 'en_GB', 'en_GB.lproj'),
                ({'language': 'ja', 'locale': 'ja_JP'}, ['ja-JP', 'en-JP'], 'ja_JP', 'Japanese.lproj')):
            with self.subTest(settings):
                entries = seeded(ORIGINALS, **settings)
                expected = {'AppleLanguages': languages, 'AppleLocale': locale}
                self.assertEqual(entries[SYSTEM_GLOBAL][0], expected)
                self.assertEqual(entries[USER_GLOBAL][0], {'AppleAntiAliasingThreshold': 4, **expected,
                                                           'NSQuitAlwaysKeepsWindows': False})
                self.assertNotIn(HITOOLBOX, entries)
                self.assertNotIn('private/etc/localtime', entries)
                self.assertIn(template, seed.user_templates({'user': 'local', **settings}))
        for bad in ({'language': 'ja'}, {'time_zone': '../../etc/passwd'}):
            with self.subTest(bad), self.assertRaises(ValueError):
                seeded(**bad)

    def test_setup_assistant_chooses_when_it_runs(self):
        entries = seeded(skip_setup=False)
        self.assertFalse({SYSTEM_GLOBAL, USER_GLOBAL, HITOOLBOX} & set(entries))
        self.assertEqual(seed.user_templates({'user': 'local', 'skip_setup': False}), [])


class Recipe(unittest.TestCase):
    def test_a_recipe_becomes_a_private_overlay(self):
        with tempfile.TemporaryDirectory() as folder:
            recipe, archive, out = (Path(folder) / name for name in ('recipe.toml', 'originals.tar', 'overlay.tar'))
            recipe.write_text('[settings]\nuser = "local"\npassword = "quoted\\"\\\\value"\n')
            settings = seed.load(recipe)
            self.assertEqual(settings['password'], 'quoted"\\value')
            with archive.open('wb') as raw:   # as the guest leaves it on the raw disk: the tar, then the disk's zeros
                with tarfile.open(fileobj=raw, mode='w') as tar:
                    for path, data in ORIGINALS.items():
                        entry = tarfile.TarInfo(path)
                        entry.size = len(data)
                        tar.addfile(entry, io.BytesIO(data))
                raw.truncate(seed.ORIGINALS_SIZE)
            seed.overlay(out, settings, archive)
            self.assertEqual(out.stat().st_mode & 0o777, 0o600)
            self.assertNotIn(b'quoted', out.read_bytes())
            with tarfile.open(out) as tar:
                self.assertEqual((tar.getmember(ACCOUNT).mode, tar.getmember(f'{HOME}/.skipbuddy').uid), (0o600, 501))
                self.assertEqual(tar.getmember('private/etc/localtime').linkname, '/var/db/timezone/zoneinfo/Asia/Shanghai')
                self.assertIn('local', plistlib.loads(tar.extractfile(seed.ADMIN).read())['users'])

    def test_a_fault_shows_before_anything_is_built(self):
        with tempfile.TemporaryDirectory() as folder:
            recipe = Path(folder) / 'recipe.toml'
            for text in ('[settings]\nuser = "root"\npassword = "hidden"\n', '[settings]\nuser = "local"\n',
                         '[settings]\nuser = "local"\npassword = "hidden\n', '[settings]\nauto_login = true\n'):
                recipe.write_text(text)
                with self.subTest(text), self.assertRaises(ValueError) as fault:
                    seed.load(recipe)
                self.assertFalse(re.search('hidden', str(fault.exception)))


if __name__ == '__main__':
    unittest.main()
