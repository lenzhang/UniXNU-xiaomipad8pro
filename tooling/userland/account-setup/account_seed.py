# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos image/seed_settings.py, with overlay() and original_settings() of image/build_volumes.py
# (8ba1bacd308cd8c9f370867ffa0f331450a854c4), adapted: NOTICE.md here.
"""The first account of a new Data volume and a completed Setup Assistant, as overlay entries.

SETTINGS is the [settings] table of a private recipe (load()):

    user, password     the account, an administrator as the first one Setup Assistant creates; without them nobody is seeded
    skip_setup         Setup Assistant is done (default: when there is a user). false leaves language, region and pages to it
    language, locale   default zh-Hans and zh_CN (en_US for en; other languages name their locale)
    time_zone          default by the locale's region
    auto_login         log the account in at boot; default no

The password goes into the account's record as macOS stores it, a salted PBKDF2 verifier. A recipe is private: keep it out of
logs, the ESP and git. What runs at every boot for the accounts of an installed system is piano-setup-pages.sh.
"""
import datetime
import hashlib
import io
import os
from pathlib import Path
import plistlib
import re
import shlex
import struct
import tarfile
import tomllib
from urllib.parse import quote
import uuid
import zlib

LOGIN = 'Library/Preferences/com.apple.loginwindow.plist'
USERS = 'private/var/db/dslocal/nodes/Default/users'
STAFF = 'private/var/db/dslocal/nodes/Default/groups/staff.plist'
ADMIN = 'private/var/db/dslocal/nodes/Default/groups/admin.plist'
# The same relative path holds the system-wide and each account's global preferences.
GLOBAL = 'Library/Preferences/.GlobalPreferences.plist'
HITOOLBOX = 'Library/Preferences/com.apple.HIToolbox.plist'
TEMPLATE = 'Library/User Template'
DONE = 'private/var/db/.AppleSetupDone'
SOFTWARE_UPDATE = 'Library/Preferences/com.apple.SoftwareUpdate.plist'
WALLPAPER_DB = 'private/var/db/Wallpapers'
WALLPAPER_STORE = 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'
WALLPAPER_PREFS = 'Library/Preferences/com.apple.wallpaper.plist'
WALLPAPER_STAMP = 'private/var/db/piano-userland/still-wallpaper-v110-static'
# The link that tooling/k27/still-wallpaper.sh keeps, there for the first login already.
WALLPAPER_LINK = 'Library/Desktop Pictures/Golden Gate.jpg'
WALLPAPER_STOCK = 'file:///' + quote(WALLPAPER_LINK)
WALLPAPER_WHEN = datetime.datetime(2026, 11, 12, 0, 0, 0)
ASSISTANT_PREFS = 'Library/Preferences/com.apple.assistant.support.plist'
SIRI_PREFS = 'Library/Preferences/com.apple.Siri.plist'
# Shipped releases open into an empty desktop instead of relaunching previous sessions' windows via loginwindow TAL / Resume.
CLEAN_DESKTOP_LOGIN = {'TALLogoutSavesState': False, 'LoginwindowLaunchesRelaunchApps': False}

# With Setup Assistant skipped, the recipe's language goes where the assistant writes it: AppleLanguages and
# AppleLocale in the system-wide domain (read by the login window) and in the account's.
LANGUAGE = 'zh-Hans'
LOCALES = {'zh-Hans': 'zh_CN', 'en': 'en_US'}
# Localized user templates that still carry pre-ISO folder names.
LEGACY_TEMPLATES = {'en': 'English', 'ja': 'Japanese', 'fr': 'French', 'de': 'German',
                    'es': 'Spanish', 'it': 'Italian', 'nl': 'Dutch'}
# Input method modes enabled beside the ABC layout, which stays selected.
INPUT_MODES = {'zh-Hans': ('com.apple.inputmethod.SCIM', 'com.apple.inputmethod.SCIM.ITABC')}
# The time zone Setup Assistant would set from the location, by the locale's region (recipe key time_zone overrides).
TIME_ZONES = {'CN': 'Asia/Shanghai'}
SYMLINK = 0o120755
# Short names a new account cannot take: every name without a leading underscore in the Data template's user records (a
# service account such as _www also answers to www), and Shared, which on the case-insensitive Data volume is the same
# home folder.
RESERVED = (
    'root daemon nobody shared amavisd appowner appserver atsserver calendar clamav cyrusimap devdocs eppc ftp jabber lp '
    'mailman mcxalr mysql postfix qtss sandbox securityagent spotlight sshd teamsserver tokend unknown windowserver www'
).split()
ABC = {'InputSourceKind': 'Keyboard Layout', 'KeyboardLayout ID': 252, 'KeyboardLayout Name': 'ABC'}
ORIGINALS_SIZE = 16 << 20   # the raw disk the originals' archive is written to


def account_fault(name, password):
    """What keeps NAME and PASSWORD from being an account: 'user', 'reserved' or 'password'; None when nothing does."""
    if not re.fullmatch(r'[a-z][a-z0-9_]{0,30}', name):
        return 'user'
    if name in RESERVED:
        return 'reserved'
    return 'password' if not password or '\0' in password else None


def skips_setup(settings):
    return settings.get('skip_setup', bool(settings.get('user')))


def localization(settings):
    """AppleLanguages, AppleLocale and the user template folders to try, for the recipe's language."""
    language = settings.get('language', LANGUAGE)
    locale = settings.get('locale', LOCALES.get(language, ''))
    parts = re.fullmatch(r'[a-z]{2,3}(?:[-_][A-Z][a-z]{3})?_([A-Z]{2})', locale)
    if not re.fullmatch(r'[a-z]{2,3}(?:-[A-Z][a-z]{3})?', language) or not parts:
        raise ValueError(f'set language and locale, as in zh-Hans and zh_CN (got {language!r}, {locale!r})')
    base, region = language.split('-')[0], parts[1]
    languages = [f'{language}-{region}'] + ([] if base == 'en' else [f'en-{region}'])
    templates = [f'{locale}.lproj', f'{base}.lproj', f'{LEGACY_TEMPLATES.get(base, base)}.lproj']
    return languages, locale, list(dict.fromkeys(templates))


def user_templates(settings):
    """Localized user template folders for the seeded home, first present wins; English.lproj after them."""
    return localization(settings)[2] if skips_setup(settings) else []


def input_sources(language):
    if language not in INPUT_MODES:
        return None
    bundle, mode = INPUT_MODES[language]
    enabled = [ABC, {'Bundle ID': bundle, 'InputSourceKind': 'Keyboard Input Method'},
               {'Bundle ID': bundle, 'Input Mode': mode, 'InputSourceKind': 'Input Mode'}]
    return {'AppleEnabledInputSources': enabled, 'AppleSelectedInputSources': [ABC],
            'AppleCurrentKeyboardLayoutInputSourceID': 'com.apple.keylayout.ABC'}


def keyboard_types():
    """The tablet's own keyboards by name, so that the first login window does not open Keyboard Setup Assistant: the list
    piano-keyboard-type.sh keeps in an installed system."""
    script = Path(__file__).resolve().parents[1].joinpath('piano-keyboard-type.sh').read_text()
    keys, = re.findall(r"^KEYS='([^']+)'$", script, re.M)
    kind, = re.findall(r'^TYPE=(\d+)$', script, re.M)
    return dict.fromkeys(keys.split(), int(kind))


def still_wallpaper_assets():
    """Pre-built static lock-screen and desktop wallpaper store files matching tooling/k27/still-wallpaper.py."""
    row = b'\x00' + bytes((0x5A, 0x4A, 0x2E)) * 3200
    chunk = lambda k, d: struct.pack('>I', len(d)) + k + d + struct.pack('>I', zlib.crc32(k + d) & 0xffffffff)
    png = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 3200, 2136, 8, 2, 0, 0, 0)) +
           chunk(b'IDAT', zlib.compress(row * 2136, 9)) + chunk(b'IEND', b''))
    bplist = lambda v: plistlib.dumps(v, fmt=plistlib.FMT_BINARY, sort_keys=True)
    choice = {'Configuration': bplist({'type': 'systemDesktopPicture', 'url': {'relative': WALLPAPER_STOCK}}),
              'Files': [], 'Provider': 'com.apple.wallpaper.choice.image'}
    linked = {'Linked': {'Content': {'Choices': [choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'},
                         'LastSet': WALLPAPER_WHEN, 'LastUse': WALLPAPER_WHEN}, 'Type': 'linked'}
    metadata = bplist({'Content': {'Choices': [choice], 'OptionValues': '$null', 'Shuffle': '$null',
                                   'UseAsDesktopWallpaperAndScreenSaverWallpaper': True},
                       'ImageFormatVersion': 1, 'IsSystemDefault': False})
    index = bplist({'AllSpacesAndDisplays': linked, 'Displays': {}, 'Idle': linked, 'Spaces': {}, 'SystemDefault': linked})
    return png, metadata, index


def files(settings, originals):
    """Yield (path, bytes, mode, uid, gid) for an optional local desktop account."""
    def updated(path, additions, mode=0o644, uid=0, gid=0):
        values = plistlib.loads(originals[path]) if path in originals else {}
        values.update(additions)
        return path, plistlib.dumps(values, fmt=plistlib.FMT_BINARY), mode, uid, gid

    if skips_setup(settings):
        yield DONE, b'', 0o644, 0, 0
        languages, locale, templates = localization(settings)
        yield updated(GLOBAL, {'AppleLanguages': languages, 'AppleLocale': locale})
        zone = settings.get('time_zone', TIME_ZONES.get(locale.rsplit('_', 1)[-1]))
        if zone:
            if not re.fullmatch(r'[A-Za-z_]+(?:/[A-Za-z0-9_+-]+)*', zone):
                raise ValueError(f'invalid time zone {zone!r}')
            yield 'private/etc/localtime', ('/var/db/timezone/zoneinfo/' + zone).encode(), SYMLINK, 0, 0
        yield updated('Library/Preferences/com.apple.keyboardtype.plist', {'keyboardtype': keyboard_types()})
        yield updated(SOFTWARE_UPDATE, {
            'AutomaticDownload': False, 'AutomaticallyInstallMacOSUpdates': False,
            'ConfigDataInstall': True, 'CriticalUpdateInstall': True})
        still_png, still_meta, still_index = still_wallpaper_assets()
        yield WALLPAPER_LINK, b'/System/Library/Wallpapers/.default/DefaultAerial.jpg', SYMLINK, 0, 0
        for login_guid in ('FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000', 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C'):
            yield f'{WALLPAPER_DB}/{login_guid}/Wallpaper.png', still_png, 0o644, 0, 0
            yield f'{WALLPAPER_DB}/{login_guid}/Metadata.plist', still_meta, 0o644, 0, 0
    name = settings.get('user')
    if not name:
        if settings.get('auto_login'):
            raise ValueError('auto_login requires a user')
        if skips_setup(settings):
            yield updated(LOGIN, CLEAN_DESKTOP_LOGIN)
        return
    fault = account_fault(name, settings.get('password', ''))
    if fault:
        raise ValueError({'user': 'invalid local account name', 'reserved': f'{name} is an account or folder of macOS',
                          'password': 'supply a nonempty account password'}[fault])
    password = settings['password'].encode()
    uid = 501
    accounts = [plistlib.loads(data) for path, data in originals.items() if path.startswith(USERS + '/')]
    if any(name in a.get('name', []) or str(uid) in a.get('uid', []) for a in accounts):
        raise ValueError(f'user name {name} or UID {uid} already present in Data template')
    home = 'Users/' + name
    salt = os.urandom(32)
    rounds = 100000
    verifier = hashlib.pbkdf2_hmac('sha512', password, salt, rounds, 128)
    shadow = plistlib.dumps({'SALTED-SHA512-PBKDF2': dict(entropy=verifier, iterations=rounds, salt=salt)},
                            fmt=plistlib.FMT_BINARY)
    # No ;DisabledTags;SecureToken: opendirectoryd may give the account a software SecureToken at an authentication, as it does
    # for accounts created in System Settings.
    record = dict(name=[name], realname=[name], uid=[str(uid)], gid=['20'], home=['/' + home],
                  shell=['/bin/zsh'], generateduid=[str(uuid.uuid4()).upper()], passwd=['********'],
                  authentication_authority=[';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>'],
                  ShadowHashData=[shadow])
    yield updated(f'{USERS}/{name}.plist', record, 0o600)
    # The only account is an administrator, as the first account Setup Assistant creates on a Mac.
    for group in (STAFF, ADMIN):
        if group in originals:
            members = plistlib.loads(originals[group])
            for key, member in (('users', name), ('groupmembers', record['generateduid'][0])):
                if member not in members.setdefault(key, []):
                    members[key].append(member)
            yield updated(group, members, 0o600)
    system_login = {}
    if skips_setup(settings):
        yield home + '/.skipbuddy', b'', 0o600, uid, 20
        languages, locale, templates = localization(settings)
        # The home starts from the first localized template present (the Data job): keep its values.
        copied = next((originals[p] for p in (f'{TEMPLATE}/{t}/{GLOBAL}' for t in templates + ['English.lproj'])
                       if p in originals), None)
        values = plistlib.loads(copied) if copied else {}
        values.update(AppleLanguages=languages, AppleLocale=locale, NSQuitAlwaysKeepsWindows=False)
        yield f'{home}/{GLOBAL}', plistlib.dumps(values, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        copied_login = next((originals[p] for p in (f'{TEMPLATE}/{t}/{LOGIN}' for t in templates + ['English.lproj'])
                             if p in originals), None)
        login_values = plistlib.loads(copied_login) if copied_login else {}
        login_values.update(CLEAN_DESKTOP_LOGIN)
        yield f'{home}/{LOGIN}', plistlib.dumps(login_values, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        sources = input_sources(settings.get('language', LANGUAGE))
        if sources:
            yield f'{home}/{HITOOLBOX}', plistlib.dumps(sources, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        yield f'{WALLPAPER_DB}/{record["generateduid"][0]}/Wallpaper.png', still_png, 0o644, 0, 0
        yield f'{WALLPAPER_DB}/{record["generateduid"][0]}/Metadata.plist', still_meta, 0o644, 0, 0
        yield f'{home}/{WALLPAPER_STORE}', still_index, 0o644, uid, 20
        yield f'{home}/{WALLPAPER_PREFS}', plistlib.dumps(
            {'SonomaFirstRunMigrationPerformed': True, 'StoreIndexMigrationVersion': 10}, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        yield WALLPAPER_STAMP, b'', 0o644, 0, 0
        # Keep Siri / Apple Intelligence background daemons idle on first boot until the user enables them in System Settings.
        yield f'{home}/{ASSISTANT_PREFS}', plistlib.dumps({'Assistant Enabled': False}, fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        yield f'{home}/{SIRI_PREFS}', plistlib.dumps({'StatusMenuVisible': False, 'VoiceTriggerUserEnabled': False},
                                                     fmt=plistlib.FMT_BINARY), 0o600, uid, 20
        system_login.update(CLEAN_DESKTOP_LOGIN)
    if settings.get('auto_login'):
        key = bytes.fromhex('7d895223d2bcddeaa3b91f')
        padded = password + b'\0'
        padded += bytes(-len(padded) % 12)
        encoded = bytes(b ^ key[i % len(key)] for i, b in enumerate(padded))
        yield 'private/etc/kcpassword', encoded, 0o600, 0, 0
        system_login['autoLoginUser'] = name
    if system_login:
        yield updated(LOGIN, system_login)


def load(path):
    """The settings of the recipe PATH; a fault in them is a ValueError before anything is built."""
    settings = tomllib.loads(Path(path).read_text()).get('settings', {})
    list(files(settings, {}))
    return settings


def originals_script():
    """Guest job: the template's records and preferences that files() adds to. Disk order: read-only OS, raw archive."""
    sources = ' '.join(map(shlex.quote, (USERS, STAFF, ADMIN, LOGIN)))
    return f'''mount -t apfs -o ro /dev/vda /m
cd /m/System/Library/Templates/Data
set --
for path in {sources} {shlex.quote(TEMPLATE)}/*/{shlex.quote(GLOBAL)}; do
    if test -e "$path"; then set -- "$@" "$path"; fi
done
test "$#" -gt 0
/usr/bin/tar -cf /dev/vdb "$@"
cd /
umount /m
'''


def overlay(path, settings, archive):
    """Write files() for SETTINGS over the originals in ARCHIVE (originals_script's) as the tar PATH, private to its owner."""
    with tarfile.open(archive) as tar:
        originals = {e.name: tar.extractfile(e).read() for e in tar if e.isfile()}
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with open(descriptor, 'wb') as out, tarfile.open(fileobj=out, mode='w') as tar:
        for dest, data, mode, uid, gid in files(settings, originals):
            entry = tarfile.TarInfo(dest)
            entry.uid, entry.gid = uid, gid
            if mode == SYMLINK:
                entry.type, entry.linkname, entry.mode = tarfile.SYMTYPE, data.decode(), 0o755
                tar.addfile(entry)
                continue
            entry.mode, entry.size = mode, len(data)
            tar.addfile(entry, io.BytesIO(data))
