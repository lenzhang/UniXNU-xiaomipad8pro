#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host check of Mesa patch 0033 (Turnip driconf entry for WindowServer), no tablet.

    check-turnip-driconf-host.py [--mesa-base DIR] [--icd LIBVULKAN_FREEDRENO.DYLIB]

Applies tooling/metal/turnip-a830/mesa/0033-*.patch to a copy of the Mesa base's src/freedreno/vulkan/00-turnip-defaults.conf (the
way build-turnip-a830.sh applies it: patch -p1 -F 0), then parses the result as XML and checks that
  - exactly one <application> names executable "WindowServer", under the turnip device, setting only tu_autotune_algorithm=prefer_sysmem;
  - the option is declared by the base's tu_drirc_gen.py and the value is one tu_autotune.cc accepts;
  - the DXVK/vkd3d engine entry, the other application entries and the device list are unchanged against the base;
  - with xmllint present, the file validates against the base's src/util/driconf.dtd.
With --icd the built driver must contain the strings "WindowServer", "tu_autotune_algorithm" and "prefer_sysmem" (the static driconf
is compiled in: the release build has xmlconfig disabled).
--mesa-base defaults to $TURNIP_MESA_DIR, then out/turnip-a830/mesa.
"""
import argparse, os, re, shutil, subprocess, sys, tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

D = Path(__file__).resolve().parents[2]
PATCH = next((D / 'tooling/metal/turnip-a830/mesa').glob('0033-*.patch'))
CONF = 'src/freedreno/vulkan/00-turnip-defaults.conf'


def fail(msg):
    raise SystemExit(f'FAIL {msg}')


def summary(root):
    out = []
    for dev in root.findall('device'):
        for el in dev:
            out.append((el.tag, tuple(sorted(el.attrib.items())),
                        tuple((o.get('name'), o.get('value')) for o in el.findall('option'))))
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--mesa-base', type=Path)
    p.add_argument('--icd', type=Path)
    a = p.parse_args()
    base = a.mesa_base or Path(os.environ.get('TURNIP_MESA_DIR') or D / 'out/turnip-a830/mesa')
    if not (base / CONF).is_file():
        fail(f'{base / CONF}: set --mesa-base or TURNIP_MESA_DIR')
    with tempfile.TemporaryDirectory() as t:
        tree = Path(t)
        (tree / CONF).parent.mkdir(parents=True)
        shutil.copy(base / CONF, tree / CONF)
        with open(PATCH, 'rb') as f:
            r = subprocess.run(['/usr/bin/patch', '-f', '-s', '-F', '0', '-V', 'never', '-r', '/dev/null', '-p1', '-d', str(tree)],
                               stdin=f, capture_output=True, text=True, env={**os.environ, 'LC_ALL': 'C'})
        if r.returncode:
            fail(f'0033 does not apply: {r.stdout}{r.stderr}')
        new = ET.parse(tree / CONF).getroot()      # parse error = FAIL
        old = ET.parse(base / CONF).getroot()
        devs = new.findall('device')
        if len(devs) != 1 or devs[0].get('driver') != 'turnip':
            fail('expected one <device driver="turnip">')
        hits = [x for x in devs[0].findall('application') if x.get('executable') == 'WindowServer']
        if len(hits) != 1:
            fail(f'{len(hits)} application entries with executable="WindowServer", expected 1')
        opts = [(o.get('name'), o.get('value')) for o in hits[0].findall('option')]
        if opts != [('tu_autotune_algorithm', 'prefer_sysmem')]:
            fail(f'WindowServer options {opts}')
        for attr in ('application_name_match', 'application_versions', 'executable_regexp', 'blake3'):
            if hits[0].get(attr) is not None:
                fail(f'WindowServer entry has {attr}: executable would no longer be the only match')
        gen = (base / 'src/freedreno/vulkan/tu_drirc_gen.py').read_text()
        if '"tu_autotune_algorithm"' not in gen:
            fail('tu_autotune_algorithm is not declared in tu_drirc_gen.py')
        at = (base / 'src/freedreno/vulkan/tu_autotune.cc').read_text()
        if '"prefer_sysmem"' not in at:
            fail('tu_autotune.cc does not accept prefer_sysmem')
        rest_new = [s for s in summary(new) if dict(s[1]).get('executable') != 'WindowServer']
        if rest_new != summary(old):
            fail('other driconf entries changed')
        xl = shutil.which('xmllint')
        dtd = base / 'src/util/driconf.dtd'
        if xl and dtd.is_file():
            v = subprocess.run([xl, '--noout', '--dtdvalid', str(dtd), str(tree / CONF)], capture_output=True, text=True)
            if v.returncode:
                fail(f'driconf.dtd: {v.stderr}')
            print('PASS dtd-valid')
        # util_get_process_name() on Apple is getprogname() (the same name patches 0005/0014 compare with "WindowServer")
        up = (base / 'src/util/u_process.c').read_text()
        if not re.search(r'__APPLE__.*?getprogname\(\)', up, re.S):
            fail('u_process.c: no getprogname() path for Apple')
        xc = (base / 'src/util/xmlconfig.c').read_text()
        if 'strcmp(exec, data->execName)' not in xc or 'util_get_process_name()' not in xc:
            fail('xmlconfig.c: executable matching against util_get_process_name() not found')
        print('PASS driconf-0033: WindowServer -> tu_autotune_algorithm=prefer_sysmem, xml parses, option and value exist, rest unchanged')
    if a.icd:
        data = a.icd.read_bytes()
        for s in (b'WindowServer', b'tu_autotune_algorithm', b'prefer_sysmem'):
            if s not in data:
                fail(f'{a.icd}: string {s.decode()} not found')
        print(f'PASS icd-strings: WindowServer, tu_autotune_algorithm, prefer_sysmem in {a.icd.name}')


if __name__ == '__main__':
    main()
