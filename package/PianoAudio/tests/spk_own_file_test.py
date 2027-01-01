#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""spk-own.bin from end to end: the file tooling/installer/speaker_tuning.py packs is one the driver's own readers take (AudioSpkOwn.h,
AudioSpkProt.c). Made-up data."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

PACKAGE = Path(__file__).resolve().parents[1]
REPO = PACKAGE.parents[1]
sys.dont_write_bytecode = True
sys.path[:0] = [str(REPO / 'tooling/installer')]
import speaker_tuning  # noqa: E402

READER = """
#include <stdio.h>
#include <string.h>
#include "AudioSpkOwn.h"
static uint8_t file[SPK_OWN_MAX + 1];
static SpkProt prot;
int main(int argc, char **argv)
{
    uint8_t mark[16];
    SpkOwn own;
    const char *why = 0;
    FILE *f = argc == 3 ? fopen(argv[1], "rb") : 0;
    if (!f || !spk_own_mark(argv[2], (uint32_t)strlen(argv[2]), mark)) return 2;
    const uint32_t bytes = (uint32_t)fread(file, 1, sizeof file, f);
    fclose(f);
    const int bad = spk_own_parse(&own, file, bytes, mark, &why) || spk_params_parse(&prot, own.params, own.params_bytes, &why) ||
                    spk_re25_parse(&prot, own.re25, own.re25_bytes, &why);
    if (bad) printf("%s\\n", why);
    else printf("taken %u %u %u %u %u %u\\n", prot.count, prot.re25[0], prot.re25[1], prot.re25[2], prot.re25[3], own.dolby_bytes);
    return 0;
}
"""

tool = speaker_tuning._tool('spk-prot-extract')
entries = tool.collect(tool.Acdb(tool.synthetic_acdb()[0]))
coils = (27001, 27502, 28003, 28504)
with tempfile.TemporaryDirectory() as folder:
    folder = Path(folder)
    (folder / 'reader.c').write_text(READER)
    reader, path = folder / 'reader', folder / 'spk-own.bin'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-I', PACKAGE, folder / 'reader.c',
                    *(PACKAGE / name for name in ('AudioSpkProt.c', 'AudioSha256.c', 'AudioSequence.c', 'PianoAudioReach.c', 'PianoGpr.c')),
                    *([] if len(sys.argv) < 2 else ['-I', sys.argv[1], Path(sys.argv[1]) / 'PianoFwSets.c']), '-o', reader], check=True)

    def read(data, serial='0A1B2C3D'):
        path.write_bytes(data)
        return subprocess.run([reader, path, serial], check=True, capture_output=True, text=True).stdout.strip()
    taken = f'taken {len(entries)} ' + ' '.join(map(str, coils))
    params, packed = tool.pack(entries), struct.pack('<4I', *coils)
    plain, dolby = (speaker_tuning.pack(params, packed, more, '0a1b2c3d') for more in (b'', bytes(7484)))
    assert read(plain) == taken + ' 0', read(plain)
    assert read(dolby) == taken + ' 7484', read(dolby)
    assert read(plain, '0a1b2c3e') == "the speaker file is another tablet's"
    assert read(plain[:-1]) == "this tablet's speaker file is damaged"
    cold = speaker_tuning.pack(params, bytes(16), b'', '0a1b2c3d')
    assert 'outside 2..16 ohm' in read(cold), read(cold)   # what the installer refuses, the driver refuses on its own
    try:
        speaker_tuning.pack(params, packed, bytes(speaker_tuning.MOST), '0a1b2c3d')
        raise SystemExit('FAIL a file larger than the driver takes')
    except ValueError:
        pass
print('PASS spk-own.bin: the installer\'s file is the driver\'s')
