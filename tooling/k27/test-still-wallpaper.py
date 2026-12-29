#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of still-wallpaper.py and still-wallpaper.sh on a temporary fake root; no Apple files and no tablet access."""
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
GENERATOR = HERE / 'still-wallpaper.py'
SCRIPT = HERE / 'still-wallpaper.sh'
ROOT_ID = 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000'
AGENT_ID = 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C'
GUID = 'abcdefab-cdef-4abc-8def-abcdefabcdef'
STOCK_URL = 'file:///System/Library/CoreServices/DefaultDesktop.heic'


def run(*args, **kwargs):
    return subprocess.run(args, check=True, capture_output=True, text=True, **kwargs)


def check(choice):
    configuration = plistlib.loads(choice['Configuration'])
    assert configuration == {'type': 'imageFile', 'url': {'relative': STOCK_URL}}
    assert choice['Files'] == [{'relative': STOCK_URL}]
    assert choice['Provider'] == 'com.apple.wallpaper.choice.image'


def main():
    with tempfile.TemporaryDirectory(prefix='still-wallpaper-test-') as temporary:
        tmp = Path(temporary)
        stage = tmp / 'stage'
        made = run(sys.executable, str(GENERATOR), str(stage))
        assert made.stdout.count('--file ') == 3
        png = (stage / 'still.png').read_bytes()
        assert png[:8] == b'\x89PNG\r\n\x1a\n'
        assert struct.unpack('>II', png[16:24]) == (3200, 2136)
        metadata = plistlib.loads((stage / 'Metadata.plist').read_bytes())
        check(metadata['Content']['Choices'][0])
        index = plistlib.loads((stage / 'Index.plist').read_bytes())
        check(index['AllSpacesAndDisplays']['Linked']['Content']['Choices'][0])
        check(index['SystemDefault']['Linked']['Content']['Choices'][0])
        assert "'Provider': 'default'" not in repr(index) and "'Provider': 'default'" not in repr(metadata)
        assert not any('UniXNU Still' in str(value) for value in (metadata, index))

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
        stock = tmp / 'stock Default.heic'
        stock.write_bytes(b'synthetic stock picture')
        database = tmp / 'Wallpapers'
        stamp = tmp / 'piano-userland/still-wallpaper-v100-static'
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
        }
        account = database / GUID.upper()
        store = home / 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'

        def boot():
            sips_log.write_text('')
            return run('/bin/sh', str(SCRIPT), str(stage), env=env).stdout

        out = boot()
        assert 'uid 501: login picture written, store written' in out
        assert stamp.is_file()
        assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        assert not (database / 'Wallpaper.png').exists()
        assert not (database / 'MISSING-UUID').exists()
        assert (account / 'Metadata.plist').read_bytes() == (stage / 'Metadata.plist').read_bytes()
        assert store.read_bytes() == (stage / 'Index.plist').read_bytes()
        for identifier in (ROOT_ID, AGENT_ID):
            assert (database / identifier / 'Wallpaper.png').read_bytes() == stock.read_bytes()
        args = sips_log.read_text().splitlines()
        assert args[:6] == ['-s', 'format', 'png', '--resampleHeight', '2136', str(stock)]
        assert args[6] == '--out' and args[7].startswith(str(database))
        assert args[8:11] == ['-c', '2136', '3200'] and args[11] == args[7]

        out = boot()
        assert 'uid 501: login picture replaced ours, store replaced ours' in out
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

        # One-time v1.0.0 migration (when the stamp is absent): pre-v1.0.0 Provider 'default' and WallpaperAerials /
        # com.apple.wallpaper.choice.aerials stores (binary and XML) are replaced once with the static stock choice; a user's
        # custom static image (even with "default" in its filename) is untouched; once stamped, a manual Aerial choice afterwards
        # is kept byte for byte across boots.
        aerial_choice = {'Configuration': plistlib.dumps({'assetID': '4C108785-A7BA-422E-9C79-B0129F1D5550'}, fmt=plistlib.FMT_BINARY),
                         'Files': [], 'Provider': 'com.apple.wallpaper.choice.aerials'}
        ext_aerial_choice = {'Configuration': b'ext', 'Files': [], 'Provider': 'com.apple.WallpaperAerialsExtension'}
        default_choice = {'Configuration': b'', 'Files': [], 'Provider': 'default'}
        sequoia_choice = {'Configuration': b'', 'Files': [], 'Provider': 'com.apple.wallpaper.choice.sequoia'}
        image_choice = {'Configuration': b'user image', 'Files': [{'relative': 'file:///Library/Desktop%20Pictures/my-default.jpg'}],
                        'Provider': 'com.apple.wallpaper.choice.image'}

        def linked(choice):
            return {'Linked': {'Content': {'Choices': [choice], 'EncodedOptionValues': '$null', 'Shuffle': '$null'}}, 'Type': 'linked'}

        aerial_metadata = plistlib.dumps({'Content': {'Choices': [aerial_choice], 'Shuffle': '$null'}, 'IsSystemDefault': False},
                                         fmt=plistlib.FMT_BINARY)
        ext_aerial_metadata = plistlib.dumps({'Content': {'Choices': [ext_aerial_choice], 'Shuffle': '$null'}}, fmt=plistlib.FMT_XML)
        default_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                        'SystemDefault': linked(default_choice)}, fmt=plistlib.FMT_BINARY)
        sequoia_index = plistlib.dumps({'AllSpacesAndDisplays': linked(sequoia_choice), 'Displays': {}, 'Spaces': {},
                                        'SystemDefault': linked(sequoia_choice)}, fmt=plistlib.FMT_BINARY)
        aerial_index = plistlib.dumps({'AllSpacesAndDisplays': linked(aerial_choice), 'Displays': {}, 'Spaces': {},
                                       'SystemDefault': linked(aerial_choice)}, fmt=plistlib.FMT_BINARY)
        image_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                      'SystemDefault': linked(aerial_choice)}, fmt=plistlib.FMT_BINARY)
        aerial_xml_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice),
                                           'Displays': {'display-1': linked(aerial_choice)}, 'Spaces': {}})
        pure_user_image_metadata = plistlib.dumps({'Content': {'Choices': [image_choice], 'Shuffle': '$null'}}, fmt=plistlib.FMT_BINARY)
        pure_user_image_index = plistlib.dumps({'AllSpacesAndDisplays': linked(image_choice), 'Displays': {}, 'Spaces': {},
                                                'SystemDefault': linked(image_choice)}, fmt=plistlib.FMT_BINARY)

        for old_meta, old_idx in ((aerial_metadata, default_index), (aerial_metadata, sequoia_index),
                                  (aerial_metadata, aerial_index), (ext_aerial_metadata, aerial_xml_index)):
            stamp.unlink(missing_ok=True)
            (account / 'Metadata.plist').write_bytes(old_meta)
            (account / 'Wallpaper.png').write_bytes(b'aerial export')
            store.write_bytes(old_idx)
            out = boot()
            assert 'uid 501: login picture replaced ours, store replaced ours' in out, out
            assert stamp.is_file()
            assert (account / 'Metadata.plist').read_bytes() == (stage / 'Metadata.plist').read_bytes()
            assert (account / 'Wallpaper.png').read_bytes() == stock.read_bytes()
            assert store.read_bytes() == (stage / 'Index.plist').read_bytes()

        # Even before the stamp exists, a user's custom static image (including 'default' in the file URL) is kept, and stamps.
        stamp.unlink(missing_ok=True)
        (account / 'Metadata.plist').write_bytes(pure_user_image_metadata)
        (account / 'Wallpaper.png').write_bytes(b'custom static picture')
        store.write_bytes(pure_user_image_index)
        out = boot()
        assert "uid 501: login picture kept the user's, store kept the user's" in out, out
        assert stamp.is_file()
        assert store.read_bytes() == pure_user_image_index

        # Once stamped, a user who manually selects an Aerial in System Settings keeps it byte for byte across boots.
        (account / 'Metadata.plist').write_bytes(aerial_metadata)
        (account / 'Wallpaper.png').write_bytes(b'aerial export')
        for index in (aerial_index, aerial_xml_index, image_index):
            store.write_bytes(index)
            for _ in range(2):
                out = boot()
                assert "uid 501: login picture kept the user's, store kept the user's" in out, out
                assert (account / 'Metadata.plist').read_bytes() == aerial_metadata and store.read_bytes() == index
                assert (account / 'Wallpaper.png').read_bytes() == b'aerial export'

        shutil.rmtree(home / 'Library')
        out = boot()
        assert "uid 501: login picture kept the user's, store unavailable" in out, out

    print('PASS: generated stock choice (AllSpacesAndDisplays + SystemDefault); stock conversion; one-time v1.0.0 Aerial/default '
          'migration; subsequent manual Aerial kept; both fallbacks; temporary-file cleanup')


if __name__ == '__main__':
    main()
