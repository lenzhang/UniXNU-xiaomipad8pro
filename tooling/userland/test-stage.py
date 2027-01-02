#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests of the userland pipeline (docs/userland.md section 8); no tablet, nothing outside a temporary directory is written
(the repository's out/ gets the build outputs of the real units in part 7):

1. manifest   configs/userland.toml loads and checks; every refusal of load_manifest / check_jobs on a broken manifest
2. installer  install.sh (under /bin/sh and /bin/dash) on a scratch root with launchctl and logger stand-ins: the first install,
              a second run that changes nothing, --check and tampering, a torn staged file, a changed program (kickstart) and job
              file (bootout + bootstrap), the owner's launchctl disable, an off job (Disabled), nobody logged in, the receipt's removals;
              the system layer: a Metal plugin bundle already in place (the base's) taken over with a copy kept, given back when its
              unit goes, never taken over when that copy cannot be made
3. pmset      piano-pmset-defaults.sh with a pmset stand-in: AC and Power Nap, keys this model lacks, AC appearing later,
              the owner's timers first, the owner's change after a partial run, once and only once;
              piano-keyboard-type.sh with the real defaults(1): the four keys into an absent file, nothing on the second run, the
              owner's other keyboards and an owner's own type for one of ours kept, a non-dictionary refused and left as it was
4. trust      add_trust: one module first with the missing CDHashes only; none when all are there (byte for byte the input)
5. cdhash     stage-soft-metal.py's cdhash against codesign's CDHash for a fresh ad hoc (linker-signed) binary
5b. fat       a fat Mach-O: every slice's CDHash derived from the staged bytes (macho_cdhash per slice); the emitted trust
              cache follows a re-sign of either slice and never ships a carried (stale) pin
6. seed       stage.py on a 64 MiB APFS image made here with hdiutil (packed as a DBRDISK1 seed): the staged files, modes and
              sha256s on the volume, the boot job's command inserted once after settime.sh and before an endless loop, a stale
              file removed, the Disabled plist, the trust cache and the record; the second run up to date (outputs byte for byte the
              same), --force restages with the command still once, the input seed never changed, --out over the input refused;
              install.sh run from the staged directory of the output seed (end to end)
7. live       stage.py --live on the test manifest (the trust check against an installed trust cache that lacks a CDHash, the
              archive's determinism and its SHA256SUMS) and on configs/userland.toml itself (every real unit builds and checks)
7b. carry    stage.py --live --carry: the installed addon units carried byte for byte (--carry-file: one replaced), the refusals (no --carry, a unit it
              would prune, a torn staging, seed mode), idempotence, and install.sh --live on a scratch root leaving them untouched
7d. addon    --recognizeme-dir / PIANO_RECOGNIZEME_DIR on a synthetic signed app (nested framework, XPC service, relative links) and
              preference pane: every nested CDHash in the emitted trust cache, the consent client's only recorded, install.sh --live on a
              scratch root with strict seals, a carried second update, and every refusal
7c. npu      the NPU DSP runtime (stage.py's piano-npu-dsp unit): the owner's local copy of the stock dsp_a set, every file checked
              against source.json, the three files PianoFastrpc opens staged under /private/var/piano/npu-dsp by --live and
              install.sh, the same bytes with --npu-runtime and PIANO_NPU_RUNTIME, off with --no-npu-runtime, and every refusal

  python3 tooling/userland/test-stage.py [--quick]      (--quick: parts 1-3 only; PIANO_NPU_RUNTIME is off for every stage.py
                                                       run of this suite unless a test sets it: a host's own firmware/npu never
                                                       changes another part's archive)
"""
import contextlib
import hashlib
import io
import json
import os
import plistlib
import pwd
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
D = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(D / 'tooling/k27'))
import importlib.util  # noqa: E402

spec = importlib.util.spec_from_file_location('stage', HERE / 'stage.py')
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)

failures = []
SHELLS = [s for s in ('/bin/sh', '/bin/dash') if Path(s).exists()]


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def refused(fn, *args, match=''):
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            fn(*args)
    except SystemExit as e:
        return match in str(e)
    return False


def sha(data):
    return hashlib.sha256(data).hexdigest()


def sh(command, *, timeout=120, **kw):
    """subprocess.run for every external command this test starts, always bounded: a command that stops answering (this Mac's
    diskutil hung over ten minutes on a mount on 2026-11-14) fails the run with a clear message instead of hanging the test."""
    try:
        return subprocess.run(command, timeout=timeout, **kw)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'{command[0]}: no answer within {timeout} s ({" ".join(map(str, command))}); the test stops here') from None


def write(path, text, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text) if isinstance(text, str) else path.write_bytes(text)
    os.chmod(path, mode)
    return path


def job_plist(label, argv, **extra):
    return plistlib.dumps({'Label': label, 'ProgramArguments': argv, 'RunAtLoad': True, **extra}, fmt=plistlib.FMT_XML)


# ---- 1. the manifest ---------------------------------------------------------------------------------------------------------

BASE = '''format = 1
staging = "/private/var/piano/userland"
'''


def unit_toml(name, files, default_on=True, extra=''):
    out = f'[[unit]]\nname = "{name}"\nabout = "test"\ndefault_on = {"true" if default_on else "false"}\n{extra}'
    for f in files:
        out += '\n[[unit.file]]\n' + ''.join(f'{k} = {json.dumps(v)}\n' for k, v in f.items())
    return out + '\n'


def write_tree(root, tree):
    stage.sync_tree(root, tree)
    return root


def manifest_tests(tmp):
    print('1. manifest')
    plan = stage.load_manifest(D / 'configs/userland.toml')
    names = {u['name']: u for u in plan['units']}
    display_scale_tests(tmp / 'display', dict(plan, units=[names['piano-display-scales']]))
    check(set(names) >= {'pianousb-shell', 'piano-policy-agent', 'piano-rotated', 'piano-torch', 'piano-ir', 'piano-pmset-defaults',
                         'piano-still-wallpaper', 'piano-wifi', 'piano-boot-quiet', 'piano-job-lists', 'piano-keepawake',
                         'piano-swap-vm', 'piano-vm'}, 'configs/userland.toml: the expected units')
    ane_files = names['piano-ane-helper']['files']
    rpc_files = names['piano-fastrpc-tools']['files']
    rpc_links = names['piano-fastrpc-tools']['links']
    rpc_headers = {f'/usr/local/include/piano-fastrpc/{h}' for h in (
        'remote.h', 'remote64.h', 'rpcmem.h', 'dspqueue.h', 'AEEStdDef.h', 'AEEStdErr.h', 'fastrpc_import.h')}
    check(all(f['build'] == 'script' for f in ane_files) and
          {f['dest'] for f in ane_files} == {'/usr/local/libexec/piano-aned-helper', '/usr/local/libexec/piano-ane-cpu',
              '/usr/local/libexec/piano-ane-dsp', '/private/var/piano/npu-dsp/libpiano_npu_skel.so'} and
          {f['dest'] for f in rpc_files if f['build'] == 'script'} == {'/usr/local/lib/libcdsprpc.dylib',
              '/usr/local/libexec/piano-fastrpc/piano-fastrpc-hello', '/usr/local/libexec/piano-fastrpc/piano-fastrpc-dspqueue'} and
          {f['dest'] for f in rpc_files if f['build'] == 'copy'} == rpc_headers and
          rpc_links == [('/usr/local/lib/libcdsprpc.so', 'libcdsprpc.dylib')],
          'native source builds and public libcdsprpc contract for piano-ane-helper and piano-fastrpc-tools')
    vm = dict(plan, units=[names['piano-vm']])
    tree = stage.staging_tree(vm, stage.build_all(vm, tmp / 'vm'))
    rows = [line.split('\t') for line in tree['manifest.tsv'][0].decode().splitlines() if line and not line.startswith('#')]
    check(len(rows) == 1 and rows[0][:4] == ['piano-vm', 'file', '1', '0755']
          and rows[0][7:] == ['files/piano-vm/piano-vm', '/usr/local/bin/piano-vm', '-']
          and tree['files/piano-vm/piano-vm'][0][:4] == b'\xcf\xfa\xed\xfe',
          'piano-vm: unit stages one thin arm64 Mach-O at /usr/local/bin/piano-vm (root:wheel 0755)')
    quiet = dict(plan, units=[names['piano-boot-quiet'], names['piano-job-lists']])
    tree = stage.staging_tree(quiet, stage.build_all(quiet, tmp / 'quiet'))
    rows = [line.split('\t') for line in tree['manifest.tsv'][0].decode().splitlines() if line and not line.startswith('#')]
    staged = {r[8]: (r[0], r[2], r[3], r[7]) for r in rows}
    reads = dict(re.findall(r'^(JOBS|RESTORED)=\$R(\S+)$', (HERE / 'piano-boot-quiet.sh').read_text(), re.M))
    check(reads == {'JOBS': '/usr/local/libexec/piano-disabled-jobs', 'RESTORED': '/usr/local/libexec/piano-restored-jobs'}
          and staged == {
              '/usr/local/libexec/piano-boot-quiet.sh': ('piano-boot-quiet', '1', '0755', 'files/piano-boot-quiet/piano-boot-quiet.sh'),
              '/usr/local/libexec/piano-disabled-jobs': ('piano-job-lists', '1', '0644', 'files/piano-job-lists/piano-disabled-jobs'),
              '/usr/local/libexec/piano-restored-jobs': ('piano-job-lists', '1', '0644', 'files/piano-job-lists/piano-restored-jobs')}
          and tree['files/piano-job-lists/piano-disabled-jobs'] == ((HERE / 'services/disabled-jobs').read_bytes(), 0o644)
          and tree['files/piano-job-lists/piano-restored-jobs'] == ((HERE / 'services/restored-jobs').read_bytes(), 0o644),
          'piano-job-lists: the unit stages the two lists at the exact paths piano-boot-quiet.sh reads at boot')
    scoped = dict(plan, units=[names['piano-spotlight-scope']])
    tree = stage.staging_tree(scoped, stage.build_all(scoped, tmp))
    staged = 'files/piano-spotlight-scope/'
    helper = 'piano-spotlight-scope'
    check(tree[staged + helper] == ((HERE / 'spotlight-scope/live-apply-item.sh').read_bytes(), 0o755)
          and scoped['units'][0]['on'], 'Spotlight scope: staging carries the live apply script byte for byte')
    editor = 'piano-spotlight-plist.pl'
    check(tree[staged + editor] == ((HERE / 'spotlight-scope' / editor).read_bytes(), 0o644),
          'Spotlight scope: the plist editor is staged beside the transaction script')
    check(len(scoped['units'][0]['files']) == 2, 'Spotlight scope has no launchd job: it is a task of PianoHelper')
    osk = names['piano-osk']
    app = '/Library/Input Methods/PianoTouchKeyboard.app'
    inside = [f'{app}/Contents/{name}' for name in ('Info.plist', 'MacOS/PianoTouchKeyboard', 'Resources/en.lproj/InfoPlist.strings',
                                                    'Resources/zh-Hans.lproj/InfoPlist.strings', '_CodeSignature/CodeResources')]
    check(osk['on'] and sorted(f['dest'] for f in osk['files']) == sorted([*inside, '/usr/local/libexec/piano-osk']) and
          'piano-osk-first-boot' not in names, 'the on-screen keyboard: its task and its input method, nothing of the earlier watcher')
    check(all(stage.dest_kind(d) == 'file' for d in inside) and not any(map(stage.dest_kind, (
        '/Library/Input Methods/Other.app/Contents/Info.plist', '/Library/Input Methods/x', f'{app}/Contents/MacOS/x',
        f'{app}/Contents/Resources/../Info.plist', f'{app}/x', '/Library/Application Support/x'))),
          'the only destination with a space is the touch keyboard\'s')
    monitor = '/Applications/PianoMonitor.app/Contents'
    resources = [f'{monitor}/Resources/{name}' for name in ('AppIcon.icns', 'NOTICE', 'VERSION', 'en.lproj/Localizable.strings',
                                                            'status-profile.json5', 'zh-Hans.lproj/Localizable.strings')]
    check({f['dest'] for f in names['piano-monitor-app']['files']} >= set(resources) and
          all(stage.dest_kind(d) == 'file' for d in resources) and
          not any(map(stage.dest_kind, (f'{monitor}/Resources/../x', f'{monitor}/Resources/.x', f'{monitor}/Resources/a/b'))),
          'Piano Monitor: its icon, profile, version, notice and both languages are staged')
    scoped = dict(plan, units=[osk])
    tree = stage.staging_tree(scoped, stage.build_all(scoped, tmp))
    root = tmp / 'osk-root'
    done = sh(['sh', '-c', 'cp -R "$1/." "$2" && sh "$2/install.sh" --live && sh "$2/install.sh" --check', 'sh',
               str(write_tree(tmp / 'osk-tree', tree)), str(tmp / 'osk-stage')], timeout=120, capture_output=True, text=True,
              env={**os.environ, 'PIANO_USERLAND_ROOT': str(root), 'PIANO_USERLAND_NOCHOWN': '1'})
    placed = root / app[1:]
    check(done.returncode == 0 and sh(['codesign', '--verify', '--strict', str(placed)], timeout=30).returncode == 0 and
          all((root / d[1:]).is_file() for d in inside), 'install.sh puts the input method in place and its seal holds: ' + done.stdout[-300:])
    check({p.stat().st_mode & 0o777 for p in [placed, *placed.rglob('*')] if p.is_dir()} == {0o755}, 'its directories are 0755')
    unlock = names['piano-unlock']
    unlock_bundle = '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle'
    unlock_inside = [f'{unlock_bundle}/Contents/{name}' for name in ('Info.plist', 'MacOS/PianoUnlock', '_CodeSignature/CodeResources')]
    check(unlock['on'] and sorted(f['dest'] for f in unlock['files']) == sorted([
        *unlock_inside, '/usr/local/bin/piano-unlock-ctl', '/usr/local/libexec/piano-unlock/restore_authdb.sh',
        '/usr/local/libexec/piano-unlock/piano-facecam', '/usr/local/libexec/piano-unlock/face.model',
        '/usr/local/libexec/piano-unlock/face.NOTICE', '/usr/local/libexec/piano-unlockd']) and all(stage.dest_kind(d) == 'file' for d in unlock_inside) and
        not any(map(stage.dest_kind, ('/Library/Security/SecurityAgentPlugins/x', f'{unlock_bundle}/x',
                                      f'{unlock_bundle}/Contents/../Info.plist'))),
        'piano-unlock: AuthorizationPlugin bundle, daemon, CLI, camera helper, face networks and emergency recovery script staged')
    scoped = dict(plan, units=[unlock])
    tree = stage.staging_tree(scoped, stage.build_all(scoped, tmp))
    unlock_root = tmp / 'unlock-root'
    done = sh(['sh', '-c', 'umask 077 && cp -R "$1/." "$2" && sh "$2/install.sh" --live && sh "$2/install.sh" --check', 'sh',
               str(write_tree(tmp / 'unlock-tree', tree)), str(tmp / 'unlock-stage')], timeout=180, capture_output=True, text=True,
              env={**os.environ, 'PIANO_USERLAND_ROOT': str(unlock_root), 'PIANO_USERLAND_NOCHOWN': '1'})
    placed_unlock = unlock_root / unlock_bundle[1:]
    check(done.returncode == 0 and sh(['codesign', '--verify', '--strict', str(placed_unlock)], timeout=30).returncode == 0 and
          all((unlock_root / d[1:]).is_file() for d in unlock_inside),
          'install.sh puts PianoUnlock.bundle in place under umask 077 and its seal holds: ' + done.stdout[-300:])
    check({p.stat().st_mode & 0o777 for p in [placed_unlock, *placed_unlock.rglob('*')] if p.is_dir()} == {0o755},
          'PianoUnlock.bundle directories are 0755')
    # The bundle of codec names: sealed, both slices trusted (VideoToolbox takes it by the trust cache alone), its records the driver's names.
    encoders = names['piano-video-encoders']
    encoder_bundle = '/Library/Video/Plug-Ins/PianoVideoEncoders.bundle'
    encoder_inside = [f'{encoder_bundle}/Contents/{name}' for name in ('Info.plist', 'MacOS/PianoVideoEncoders', '_CodeSignature/CodeResources')]
    check(encoders['on'] and sorted(f['dest'] for f in encoders['files']) == sorted(encoder_inside) and
          all(stage.dest_kind(d) == 'file' for d in encoder_inside) and
          not any(map(stage.dest_kind, ('/Library/Video/Plug-Ins/x', f'{encoder_bundle}/x', f'{encoder_bundle}/Contents/../Info.plist'))),
          'piano-video-encoders: the encoder bundle and nothing else')
    scoped = dict(plan, units=[encoders])
    built = stage.build_all(scoped, tmp)
    program = next(f for f, _ in built if f['dest'] == encoder_inside[1])
    check(sorted(program['slice_cdhashes']) == ['arm64', 'arm64e'], 'PianoVideoEncoders: the CDHash of each slice goes to the trust cache')
    encoder_root = tmp / 'encoder-root'
    done = sh(['sh', '-c', 'umask 077 && cp -R "$1/." "$2" && sh "$2/install.sh" --live && sh "$2/install.sh" --check', 'sh',
               str(write_tree(tmp / 'encoder-tree', stage.staging_tree(scoped, built))), str(tmp / 'encoder-stage')], timeout=180,
              capture_output=True, text=True, env={**os.environ, 'PIANO_USERLAND_ROOT': str(encoder_root), 'PIANO_USERLAND_NOCHOWN': '1'})
    placed_encoder = encoder_root / encoder_bundle[1:]
    check(done.returncode == 0 and sh(['codesign', '--verify', '--strict', str(placed_encoder)], timeout=30).returncode == 0 and
          {p.stat().st_mode & 0o777 for p in [placed_encoder, *placed_encoder.rglob('*')] if p.is_dir()} == {0o755},
          'install.sh puts PianoVideoEncoders.bundle in place under umask 077, its seal holds, its directories are 0755: ' + done.stdout[-300:])
    classes = plistlib.loads((placed_encoder / 'Contents/Info.plist').read_bytes())['CMClassImplementations']
    decoders = [r for r in classes if r['CMClassID'] == 'com.apple.videotoolbox.videodecoder']
    records = {r['CMClassImplementationID'].removeprefix('com.apple.videotoolbox.videoencoder.'): r for r in classes if r not in decoders}
    published = re.findall(r'^#define PIANO_VT_ENCODER_\w+ "com\.apple\.videotoolbox\.videoencoder\.([a-z.]+)"$',
                           (D / 'package/PianoVideo/vt/PianoVideoVTEncoderNames.h').read_text(), re.M)
    check(published == ['ave.avc', 'ave.hevc'] and sorted(records) == published and
          all(r['CMFactoryFunction'] == 'PianoVideoEncoderCreate' and r['CMMatchingInfo']['VTRating'] == -1 for r in records.values()) and
          all(records[n]['CMMatchingInfo'].get('VTIsHardwareAccelerated') is True for n in published),
          "the bundle has the driver's two names, taken by name only")
    # HEVC the chip has no mode for (4:4:4): VideoToolbox finds this record by the name in the driver's list, behind a newer version of it.
    # A program that insists on hardware gets only records that say so, and the service decodes, not the program.
    software = re.search(r'^#define PIANO_VT_DECODER_HEVC_SOFTWARE "([a-z.]+)"$',
                         (D / 'package/PianoVideo/vt/PianoVideoVTEncoderNames.h').read_text(), re.M)
    check(software and [r['CMClassImplementationID'] for r in decoders] == [f'paravirtualized:{software[1]}'] and
          all(r['CMFactoryFunction'] == 'PianoVideoDecoderCreate' and r['CMClassImplementationVersion'] == 2 and
              r['CMMatchingInfo'] == {'VTCodecType': 'hvc1', 'VTRating': -1, 'VTIsHardwareAccelerated': True, 'VTAllowSandboxedDecode': True}
              for r in decoders),
          "the bundle stands behind the driver's second HEVC decoder")
    exported = sh(['nm', '-gU', str(placed_encoder / 'Contents/MacOS/PianoVideoEncoders')], timeout=30, capture_output=True, text=True).stdout
    check(all(f' T _{r["CMFactoryFunction"]}\n' in exported for r in classes), "every record's function is in the bundle")
    # VideoToolbox's registry drops a record whose name it has with the same version, and it reads Apple's folder first.
    apple = Path('/System/Library/Video/Plug-Ins/AppleVideoEncoder.bundle/Contents/Info.plist')
    theirs = {r['CMClassImplementationID'].removeprefix('com.apple.videotoolbox.videoencoder.'): r['CMClassImplementationVersion']
              for r in plistlib.loads(apple.read_bytes())['CMClassImplementations']} if apple.exists() else {}
    check(all(records[n]['CMClassImplementationVersion'] > theirs.get(n, 1) for n in published),
          f"the bundle's records are newer than Apple's of the same names ({theirs})")
    # A kit without the unit: the login rule is the stock one again before the plugin goes, and the plugin stays if that fails.
    other = dict(plan, units=[names['piano-job-lists']])
    other_stage = write_tree(tmp / 'unlock-without', stage.staging_tree(other, stage.build_all(other, tmp)))
    rule = tmp / 'unlock-rule.plist'
    mock = tmp / 'unlock-security'
    mock.write_text(f'#!/bin/sh\ncase "$2" in read) cat "{rule}" ;; write) [ ! -e "{rule}.fixed" ] && cat > "{rule}" ;; esac\n')
    mock.chmod(0o755)
    enabled = ('<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>mechanisms</key><array>'
               '<string>PianoUnlock:pin</string><string>builtin:authenticate,privileged</string></array></dict></plist>\n')
    for fixed in (True, False):
        rule.write_text(enabled)
        flag = Path(f'{rule}.fixed')
        flag.touch() if fixed else flag.unlink()
        done = sh(['sh', str(other_stage / 'install.sh'), '--live'], timeout=180, capture_output=True, text=True,
                  env={**os.environ, 'PIANO_USERLAND_ROOT': str(unlock_root), 'PIANO_USERLAND_NOCHOWN': '1',
                       'PIANO_UNLOCK_SECURITY_BIN': str(mock)})
        kept = [(unlock_root / f['dest'][1:]).exists() for f in unlock['files']]
        if fixed:
            check(done.returncode != 0 and all(kept) and 'PianoUnlock:pin' in rule.read_text(),
                  'the plugin stays while the login rule cannot be put back: ' + (done.stdout + done.stderr)[-300:])
        else:
            check(done.returncode == 0 and not any(kept) and 'loginwindow:login' in rule.read_text() and
                  'PianoUnlock' not in rule.read_text(),
                  'a kit without piano-unlock puts the stock login rule back, then removes it: ' + (done.stdout + done.stderr)[-300:])
    loose = {f['dest'] for u in plan['units'] for f in u['files'] if f['kind'] == 'agent'}
    check(loose == set(), 'no loose /Library agent (docs/startup-jobs.md)')
    wall = {f['dest']: f for f in names['piano-still-wallpaper']['files']}
    check(sorted(wall) == ['/usr/local/libexec/piano-still-wallpaper', '/usr/local/libexec/piano-wallpaper-sync',
                           '/usr/local/share/piano/wallpaper/Index.plist', '/usr/local/share/piano/wallpaper/Metadata.plist',
                           '/usr/local/share/piano/wallpaper/still.png'] and
          wall['/usr/local/libexec/piano-wallpaper-sync']['trust'] and
          all(not f['trust'] and f['mode'] == '0644' for d, f in wall.items() if d.startswith('/usr/local/share/')),
          'piano-still-wallpaper: the boot script, Aqua sync Mach-O and three data files (0644, no CDHash)')
    check(names['piano-wifi']['planned'] and {n for n, u in names.items() if u['planned']} == {'piano-wifi'},
          'piano-wifi is the only planned unit')
    check(all(u['on'] for u in plan['units']), 'every unit is on')
    dests = [f['dest'] for u in plan['units'] for f in u['files']]
    check(len(dests) == len(set(dests)) and all(d.rsplit('/', 1)[0] in stage.DIRS or stage.dest_kind(d) for d in dests),
          'destinations unique, in the allowed directories')
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        stage.show_plan(plan)
    check('/private/var/ngpu/app-library/LaunchAgents/com.unixnu.piano-session.plist  root:wheel 0644  file' in out.getvalue(),
          '--plan lists the session helper as a view job')

    src = write(tmp / 'm/tool.c', 'int main(void) { return 0; }\n')
    plist = write(tmp / 'm/com.test.a.plist', job_plist('com.test.a', ['/usr/local/libexec/tool']).decode())
    good_tool = {'source': str(src), 'build': 'cc', 'dest': '/usr/local/libexec/tool', 'mode': '0755'}
    good_job = {'source': str(plist), 'dest': '/Library/LaunchDaemons/com.test.a.plist', 'mode': '0644'}

    def load(text, *, on=(), off=()):
        path = write(tmp / 'm/userland.toml', BASE + text)
        return stage.load_manifest(path, on, off)

    check(load(unit_toml('a', [good_tool, good_job]))['units'][0]['files'][1]['kind'] == 'daemon', 'a good manifest loads')
    first = dict(good_tool, staged='files/a/shared')
    for path in ('files/a/shared', 'files/a/shared/nested', 'files/a/SHARED'):
        second = dict(good_tool, dest='/usr/local/bin/other', staged=path)
        check(refused(load, unit_toml('a', [first, second]), match='staging path conflicts'),
              f'manifest refuses conflicting staged files at files/a/shared and {path}')
    bad = {
        'a dest outside the allowed directories': (unit_toml('a', [{**good_tool, 'dest': '/usr/bin/tool'}]), 'dest must be'),
        'a group-writable mode': (unit_toml('a', [{**good_tool, 'mode': '0775'}]), 'not writable'),
        'a job file not 0644': (unit_toml('a', [good_tool, {**good_job, 'mode': '0755'}]), 'launchd refuses'),
        'a job file not root\'s': (unit_toml('a', [good_tool, {**good_job, 'owner': 'nobody:wheel'}]), 'launchd refuses'),
        'a duplicate destination': (unit_toml('a', [good_tool]) + unit_toml('b', [good_tool]), 'is also unit a'),
        'two jobs in a unit': (unit_toml('a', [good_job, {**good_job, 'dest': '/Library/LaunchDaemons/com.test.b.plist'}]),
                               'at most one'),
        'off without a job': (unit_toml('a', [good_tool], default_on=False), 'needs a launchd job'),
        'an unknown key': (unit_toml('a', [{**good_tool, 'owners': 'x'}]), 'unknown keys'),
        'a missing source': (unit_toml('a', [{**good_tool, 'source': str(tmp / 'm/none.c')}]), 'no source'),
        'an unknown build': (unit_toml('a', [{**good_tool, 'build': 'make'}]), "build 'make'"),
        'an unknown arch': (unit_toml('a', [{**good_tool, 'arch': 'x86_64'}]), 'arch'),
        'a bad unit name': (unit_toml('A_b', [good_tool]), 'the name must be'),
        'an absolute staged path': (unit_toml('a', [{**good_tool, 'staged': '/tmp/tool'}]), 'a relative path under files/a/'),
        'a staged path outside the unit': (unit_toml('a', [{**good_tool, 'staged': 'files/a/../tool'}]),
                                           'a relative path under files/a/'),
        'a staged path reserved for the installer': (unit_toml('a', [{**good_tool, 'staged': 'manifest.tsv'}]),
                                                    'a relative path under files/a/'),
        'a script without inputs': (unit_toml('a', [{'build': 'script', 'command': ['true'], 'output': 'x',
                                                      'dest': '/usr/local/bin/x', 'mode': '0755'}]), 'needs command'),
        'a staging outside /private/var': ('', 'staging'),
    }
    for what, (text, match) in bad.items():
        if what == 'a staging outside /private/var':
            path = write(tmp / 'm/userland.toml', BASE.replace('/private/var/piano/userland', '/usr/local/stage') + unit_toml('a', [good_tool]))
            check(refused(stage.load_manifest, path, match=match), f'refused: {what}')
        else:
            check(refused(load, text, match=match), f'refused: {what}')
    check(refused(lambda: load(unit_toml('a', [good_tool]), off=['a']), match='no job to turn off'), 'refused: --off of a tool')
    check(refused(lambda: load(unit_toml('a', [good_tool]), on=['zz']), match='no such unit'), 'refused: --on of no unit')
    planned = load(unit_toml('a', [{**good_tool, 'source': str(tmp / 'm/later.c')}], extra='status = "planned"\n'))
    check(planned['units'][0]['planned'], 'a planned unit may name a source that is not written yet')

    def jobs(data, dest='/Library/LaunchDaemons/com.test.a.plist'):
        plan = load(unit_toml('a', [good_tool, good_job]))
        f = {**plan['units'][0]['files'][1], 'dest': dest, 'name': dest.rsplit('/', 1)[1]}
        return stage.check_jobs(plan, [(f, data)])
    check(jobs(job_plist('com.test.a', ['/usr/local/libexec/tool'])) is None, 'check_jobs: a good job')
    check(refused(jobs, job_plist('com.test.b', ['/usr/local/libexec/tool']), match='is not the file name'), 'refused: a Label that is not the file name')
    check(refused(jobs, job_plist('com.test.a', ['/opt/x/tool']), match='neither installed'), 'refused: a program nobody installs')
    check(refused(jobs, job_plist('com.test.a', ['/bin/sh', '/usr/local/libexec/other']), match='does not install'),
          'refused: a /usr/local path the manifest does not install')
    check(refused(jobs, job_plist('com.test.a', ['/usr/local/libexec/tool'], Disabled=True), match='has Disabled'),
          'refused: Disabled written by hand')
    check(refused(jobs, b'not a plist', match='not a property list'), 'refused: a job file that is no plist')

    # --gpu-bundle: a Metal plugin bundle as one more unit (the system layer, docs/data-store.md section 9)
    b = tmp / 'm/T_x.bundle'
    write(b / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    write(b / 'Contents/MacOS/T', b'\xcf\xfa\xed\xfe' + bytes(60), 0o644)       # a Mach-O, even without its x bit
    write(b / 'Contents/MacOS/libt.dylib', b'\xcf\xfa\xed\xfe' + bytes(60), 0o755)
    plan = stage.add_gpu_bundles(load(unit_toml('a', [good_tool])), [b])
    unit = plan['units'][-1]
    files = {f['dest']: f for f in unit['files']}
    root = '/Library/GPUBundles/T_x.bundle/Contents'
    check(unit['name'] == 'gpu-t-x' and unit['on'] and sorted(files) == [f'{root}/Info.plist', f'{root}/MacOS/T', f'{root}/MacOS/libt.dylib'],
          '--gpu-bundle: one unit, every file of the bundle at /Library/GPUBundles')
    check(files[f'{root}/Info.plist']['mode'] == '0644' and files[f'{root}/MacOS/T']['mode'] == '0755' and
          files[f'{root}/MacOS/T']['staged'] == 'files/gpu-t-x/Contents/MacOS/T' and all(f['trust'] and f['kind'] == 'file' for f in files.values()),
          '--gpu-bundle: modes, staged paths below the unit, trusted, no job')
    check(refused(stage.add_gpu_bundles, load(unit_toml('a', [good_tool])), [tmp / 'm'], match='not a plugin bundle'), 'refused: --gpu-bundle of no bundle')
    check(refused(stage.add_gpu_bundles, load(unit_toml('a', [good_tool])), [b, b], match='twice'), 'refused: the same bundle twice')
    os.symlink('T', b / 'Contents/MacOS/link')
    check(refused(stage.add_gpu_bundles, load(unit_toml('a', [good_tool])), [b], match='neither a file'), 'refused: a symlink in the bundle')
    (b / 'Contents/MacOS/link').unlink()
    # --hal-bundle (audio/ns4: PianoMicNS.driver, "Mic (noise reduced)"): a Core Audio HAL plug-in as one more unit, its signature seal
    # included (Contents/_CodeSignature/CodeResources)
    h = tmp / 'h/T_x.driver'
    write(h / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    write(h / 'Contents/MacOS/T', b'\xcf\xfa\xed\xfe' + bytes(60), 0o644)
    write(h / 'Contents/_CodeSignature/CodeResources', plistlib.dumps({'files': {}}))
    plan = stage.add_hal_bundles(load(unit_toml('a', [good_tool])), [h])
    unit = plan['units'][-1]
    files = {f['dest']: f for f in unit['files']}
    hroot = '/Library/Audio/Plug-Ins/HAL/T_x.driver/Contents'
    check(unit['name'] == 'audio-t-x' and unit['on'] and
          sorted(files) == [f'{hroot}/Info.plist', f'{hroot}/MacOS/T', f'{hroot}/_CodeSignature/CodeResources'],
          '--hal-bundle: one unit, every file of the driver at /Library/Audio/Plug-Ins/HAL, its seal included')
    check(files[f'{hroot}/Info.plist']['mode'] == '0644' and files[f'{hroot}/MacOS/T']['mode'] == '0755' and
          files[f'{hroot}/_CodeSignature/CodeResources']['mode'] == '0644' and
          files[f'{hroot}/MacOS/T']['staged'] == 'files/audio-t-x/Contents/MacOS/T' and
          all(f['trust'] and f['kind'] == 'file' and f['owner'] == 'root:wheel' for f in files.values()),
          '--hal-bundle: root:wheel, 0755 the Mach-O and 0644 the rest, staged below the unit, trusted, no job')
    plan = stage.add_hal_bundles(stage.add_gpu_bundles(load(unit_toml('a', [good_tool])), [b]), [h])
    check([u['name'] for u in plan['units']][-2:] == ['gpu-t-x', 'audio-t-x'], '--gpu-bundle and --hal-bundle together: two units')
    check(refused(stage.add_hal_bundles, load(unit_toml('a', [good_tool])), [b], match='not a plugin bundle'),
          'refused: --hal-bundle of a .bundle (a HAL plug-in is <name>.driver)')
    check(refused(stage.add_hal_bundles, load(unit_toml('a', [good_tool])), [h, h], match='twice'), 'refused: the same driver twice')
    os.symlink('T', h / 'Contents/MacOS/link')
    check(refused(stage.add_hal_bundles, load(unit_toml('a', [good_tool])), [h], match='neither a file'), 'refused: a symlink in the driver')
    (h / 'Contents/MacOS/link').unlink()
    hok = [f'{hroot}/Info.plist', f'{hroot}/MacOS/T', f'{hroot}/Resources/x.dat', f'{hroot}/_CodeSignature/CodeResources']
    hno = ['/Library/Audio/Plug-Ins/HAL/T_x.driver/Info.plist', '/Library/Audio/Plug-Ins/HAL/T_x.bundle/Contents/Info.plist',
           f'{hroot}/MacOS/sub/x', f'{hroot}/MacOS/../../x', f'{hroot}/_CodeSignature/.hidden', '/Library/Audio/Plug-Ins/HAL/x',
           '/Library/GPUBundles/A.bundle/Contents/_CodeSignature/CodeResources', f'{hroot}/Other/x']
    check(all(stage.dest_kind(d) == 'file' for d in hok) and not any(stage.dest_kind(d) for d in hno),
          'dest_kind: a HAL plug-in\'s Contents/Info.plist, MacOS/, Resources/ and _CodeSignature/ files only')
    ok = ['/Library/GPUBundles/A.bundle/Contents/Info.plist', '/Library/GPUBundles/A.bundle/Contents/MacOS/A',
          '/Library/GPUBundles/A.bundle/Contents/Resources/x.metallib', '/usr/local/bin/x', '/usr/local/share/piano/wallpaper/x.png']
    no = ['/Library/GPUBundles/A.bundle/Info.plist', '/Library/GPUBundles/A.bundle/Contents/MacOS/../../x',
          '/Library/GPUBundles/A.bundle/Contents/MacOS/.hidden', '/Library/GPUBundles/x', '/Library/GPUBundles/A.kext/Contents/Info.plist',
          '/Library/GPUBundles/A.bundle/Contents/MacOS/sub/x', '/System/Library/Extensions/A.bundle/Contents/Info.plist',
          '/usr/local/share/x', '/usr/local/share/piano/x', '/usr/local/share/piano/wallpaper/sub/x']
    check(all(stage.dest_kind(d) == 'file' for d in ok) and not any(stage.dest_kind(d) for d in no),
          'dest_kind: a bundle\'s Contents/Info.plist, MacOS/ and Resources/ files only; /usr/local/share/piano/wallpaper/ only')
    pp = '/Library/PreferencePanes/Example.prefPane/Contents'
    settings = '/Applications/PianoTabletSettings.app/Contents'
    seal = '_CodeSignature/CodeResources'
    pok = [f'{pp}/Info.plist', f'{pp}/MacOS/Example', f'{pp}/Resources/icon.icns', f'{pp}/{seal}',
           f'{settings}/Info.plist', f'{settings}/MacOS/PianoTabletSettings', f'{settings}/{seal}']
    pno = ['/Library/PreferencePanes/Example.prefPane/Info.plist', '/Library/PreferencePanes/Example.bundle/Contents/Info.plist',
           f'{pp}/MacOS/sub/x', f'{pp}/MacOS/../../x', f'{pp}/MacOS/.hidden', f'{pp}/Other/x', '/Library/PreferencePanes/x',
           '/Applications/PianoTabletSettings.app/Info.plist', '/Applications/Other.app/Contents/Info.plist',
           '/Applications/PianoTabletSettings.app/Contents/Resources/x', '/Applications/PianoTabletSettings.app/Contents/MacOS/sub/x']
    check(all(stage.dest_kind(d) == 'file' for d in pok) and not any(stage.dest_kind(d) for d in pno),
          'dest_kind: a preference pane\'s and the settings app\'s Contents files only')
    ra = '/Applications/PianoRemote.app/Contents'
    rok = [f'{ra}/Info.plist', f'{ra}/MacOS/PianoRemote', f'{ra}/Resources/irlib.bin', f'{ra}/Resources/LICENCES.txt', f'{ra}/{seal}']
    rno = ['/Applications/PianoRemote.app/Info.plist', f'{ra}/MacOS/Other', f'{ra}/MacOS/sub/x', f'{ra}/Frameworks/x',
           '/Applications/Other.app/Contents/MacOS/PianoRemote', f'{ra}/Resources/sub/x', f'{ra}/_CodeSignature/other']
    check(all(stage.dest_kind(d) == 'file' for d in rok) and not any(stage.dest_kind(d) for d in rno),
          'dest_kind: the remote app\'s Info.plist, executable, Resources files and CodeResources')
    # The real manifest carries the daemon and PianoMonitor.app; the retired settings app, remote app and legacy pane are absent.
    real = stage.load_manifest(stage.D / 'configs/userland.toml')
    units = {u['name']: u for u in real['units']}
    daemon = units['piano-power-settings']
    check('piano-tablet-settings-app' not in units and 'piano-remote-app' not in units and
          'piano-tablet-settings-pane' not in units,
          'the manifest: the retired settings app, PianoRemote.app and legacy preference pane are not staged')
    check((real.get('camera') or {}).get('apps') == ['PianoCamera.app'],
          'the manifest: camera_package stages only PianoCamera.app (diagnostic PianoCameraCapture.app omitted)')
    check(daemon['on'] and not daemon['planned'] and sorted(f['dest'] for f in daemon['files']) ==
          ['/usr/local/libexec/piano-power-settings'], 'the manifest: piano-power-settings is a default-on program')
    for unit, root, name in ((units['piano-monitor-app'], '/Applications/PianoMonitor.app/Contents', 'PianoMonitor'),):
        files = {f['dest']: f for f in unit['files']}
        exe, resource_seal = files[f'{root}/MacOS/{name}'], files[f'{root}/{seal}']
        check(not unit['planned'] and exe['trust'] and exe['mode'] == '0755' and f'{root}/Info.plist' in files and
              resource_seal['mode'] == '0644' and not resource_seal['trust'] and
              exe['command'] == resource_seal['command'] and exe['inputs'] == resource_seal['inputs'],
              f'the manifest: {name} stages the executable and the seal from the same bundle build')
    probs = []
    stage.check_file({'dest': f'{pp}/MacOS/PianoTablet', 'build': 'cc', 'arch': stage.FAT_ARCH, 'mode': '0755', 'source': 'configs/userland.toml'},
                     {'name': 'u', 'planned': False}, probs)
    check(not probs, 'a fat cc file that is trusted passes the manifest check (every slice\'s CDHash derived from the staged file)')
    bundle_files = [{**good_tool, 'dest': f'{ra}/MacOS/PianoRemote'},
                    {**good_tool, 'dest': f'{ra}/Resources/irlib.bin', 'mode': '0644'}]
    check(refused(load, unit_toml('remote', bundle_files), match=f'missing {ra}/{seal}'),
          'refused: a signed app with resources and no CodeResources entry')
    check(refused(load, unit_toml('remote', bundle_files + [{**good_tool, 'dest': f'{ra}/{seal}', 'mode': '0644'}]),
                  match='mode 0644 and trust = false'), 'refused: a resource seal marked trusted')
    probs = []
    stage.check_file({'dest': f'{pp}/MacOS/PianoTablet', 'build': 'cc', 'arch': stage.FAT_ARCH, 'trust': False, 'mode': '0755',
                      'source': 'configs/userland.toml'}, {'name': 'u', 'planned': False}, probs)
    check(not probs, 'a fat cc file with trust = false passes the manifest check')
    if sys.platform == 'darwin':
        stage._TOOLCHAIN = None
        tc1 = stage.toolchain()
        stage._TOOLCHAIN = None
        tc2 = stage.toolchain()
        check(bool(tc1) and tc1 == tc2 and 'xcodebuild: error:' not in tc1 and 'xcrun: error:' not in tc1,
              'toolchain(): stable across fresh evaluations with no xcrun/xcodebuild errors')


# ---- 2. the installer --------------------------------------------------------------------------------------------------------

LAUNCHCTL = r'''#!/bin/sh
# launchctl's stand-in: "domain/label" lines in $LAUNCHD/loaded, $LAUNCHD/disabled, $LAUNCHD/enabled; every call in $LAUNCHD/calls
L=$LAUNCHD
touch "$L/loaded" "$L/disabled" "$L/enabled"
echo "$*" >> "$L/calls"
case "$1" in
  print) grep -qxF "$2" "$L/loaded" || exit 113
    echo "$2 = {"
    service=$2; label=${service##*/}
    case "$label" in
      com.unixnu.piano*)
        case "$label" in com.unixnu.piano-*-support) ;;
          *) case "$service" in
               system/*) printf '\tpath = /System/Cryptexes/App/System/Library/LaunchDaemons/%s.plist\n' "$label" ;;
               gui/*) printf '\tpath = /System/Cryptexes/App/System/Library/LaunchAgents/%s.plist\n' "$label" ;;
             esac ;;
        esac ;;
    esac
    echo '}' ;;
  # The LoginWindow domain has no override list; user/<uid> and gui/<uid> share one. launchd answers before its file
  # (disabled.plist, disabled.<uid>.plist) is written; $LAUNCHD/override-delay is that delay ("never": it is not written).
  # $LAUNCHD/no-user-domain: no process of uid 501 yet, so its domain exists only once an override makes it.
  print-disabled|disable|enable)
    case "$2" in gui/0|gui/0/*) echo 'Domain does not support specified action' >&2; exit 125 ;; gui/*) t=user/${2#gui/} ;; *) t=$2 ;; esac
    if [ "$1" = print-disabled ]; then
      case "$t" in user/*) if [ -e "$L/no-user-domain" ]; then echo "Could not find domain for user: ${t#user/}" >&2; exit 113; fi ;; esac
      echo 'disabled services = {'
      while read -r x; do case $x in "$t"/*) printf '\t"%s" => disabled\n' "${x#"$t"/}" ;; esac; done < "$L/disabled"
      while read -r x; do case $x in "$t"/*) printf '\t"%s" => enabled\n' "${x#"$t"/}" ;; esac; done < "$L/enabled"
      echo '}'
      exit 0
    fi
    label=${t##*/}; d=${t%/*}
    rm -f "$L/no-user-domain"
    for f in disabled enabled; do grep -vxF "$t" "$L/$f" > "$L/$f.new"; mv "$L/$f.new" "$L/$f"; done
    if [ "$1" = disable ]; then echo "$t" >> "$L/disabled"; value=true; else echo "$t" >> "$L/enabled"; value=false; fi
    delay=0; [ ! -f "$L/override-delay" ] || delay=$(cat "$L/override-delay")
    [ "$delay" != never ] || exit 0
    db=$PIANO_USERLAND_ROOT/private/var/db/com.apple.xpc.launchd
    case "$d" in system) f=$db/disabled.plist ;; *) f=$db/disabled.${d#user/}.plist ;; esac
    record() {
      mkdir -p "$db"
      /usr/libexec/PlistBuddy -c "Set :$label $value" "$f" > /dev/null 2>&1 ||
        /usr/libexec/PlistBuddy -c "Add :$label bool $value" "$f" > /dev/null 2>&1
    }
    if [ "$delay" = 0 ]; then record; else (sleep "$delay"; record) > /dev/null 2>&1 & fi ;;
  bootstrap) label=$(basename "$3" .plist)
    if grep -qxF "$2/$label" "$L/disabled"; then echo "Bootstrap failed: 119: Service is disabled" >&2; exit 119; fi
    if [ "$(plutil -extract Disabled raw -o - "$3" 2>/dev/null)" = true ] && ! grep -qxF "$2/$label" "$L/enabled"; then
      echo "Bootstrap failed: 119: Service is disabled" >&2; exit 119; fi
    if grep -qxF "$2/$label" "$L/loaded"; then echo "Bootstrap failed: 5: Input/output error" >&2; exit 5; fi
    echo "$2/$label" >> "$L/loaded" ;;
  bootout) grep -vxF "$2" "$L/loaded" > "$L/loaded.new"; mv "$L/loaded.new" "$L/loaded" ;;
  kickstart) grep -qxF "$3" "$L/loaded" ;;
  kill) grep -qxF "$3" "$L/loaded" ;;
  *) exit 64 ;;
esac
'''


class Rig:
    """A scratch root for install.sh: stage/ (the staged directory), root/ (standing for /), bin/ (stand-ins), launchd/ (state)."""

    def __init__(self, tmp, shell):
        self.tmp, self.shell = tmp, shell
        for d in ('stage', 'root', 'bin', 'launchd'):
            shutil.rmtree(tmp / d, ignore_errors=True)
            (tmp / d).mkdir(parents=True)
        write(tmp / 'bin/launchctl', LAUNCHCTL, 0o755)
        write(tmp / 'bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
        write(tmp / 'root/dev/console', '')
        (tmp / 'root/private/var/run').mkdir(parents=True, exist_ok=True)   # every macOS root has it (piano-swap-vm writes its status there)
        self.env = {**os.environ, 'PATH': f'{tmp / "bin"}:{os.environ["PATH"]}', 'LAUNCHD': str(tmp / 'launchd'),
                    'PIANO_USERLAND_ROOT': str(tmp / 'root'), 'PIANO_USERLAND_NOCHOWN': '1'}
        self.uid = os.getuid()

    def files(self, units):
        """Stage UNITS ([(name, on, [(dest, mode, bytes)])]) through stage.staging_tree, as stage.py would."""
        built = []
        for name, on, files in units:
            for dest, mode, data in files:
                kind = stage.dest_kind(dest)
                f = {'unit': name, 'dest': dest, 'name': dest.rsplit('/', 1)[1], 'kind': kind, 'owner': 'root:wheel', 'mode': mode,
                     'on': on, 'sha256': sha(data)}
                if dest.startswith(stage.GPU_BUNDLES + '/'):
                    f['staged'] = f'files/{name}/' + dest.split('.bundle/', 1)[1]
                elif name == 'piano-camera-apps' and dest.startswith('/Applications/'):
                    f['staged'] = f'files/{name}/' + dest.removeprefix('/Applications/')
                if kind != 'file':
                    f['label'] = plistlib.loads(data)['Label']
                built.append((f, data))
        tree = stage.staging_tree({'staging': '/private/var/piano/userland'}, built)
        stage.sync_tree(self.tmp / 'stage', tree)
        return tree

    def run(self, mode='--boot', installer=None, *, umask=-1, timeout=120):
        (self.tmp / 'launchd/calls').write_text('')
        stage_path = self.tmp / 'stage'
        script = installer if installer is not None else stage_path / 'install.sh'
        env = self.env if installer is None else dict(self.env, PIANO_USERLAND_STAGE=str(stage_path))
        r = sh([self.shell, str(script), mode], timeout=timeout, env=env, capture_output=True, text=True, umask=umask)
        self.calls = (self.tmp / 'launchd/calls').read_text().splitlines()
        return r.returncode, r.stdout + r.stderr

    def loaded(self):
        return set((self.tmp / 'launchd/loaded').read_text().split()) if (self.tmp / 'launchd/loaded').exists() else set()

    def root(self, dest):
        return self.tmp / 'root' / dest.lstrip('/')


def display_scale_tests(tmp, plan):
    """Install the real manifest unit into a scratch Data volume and read it by the identity CoreGraphics gives a built-in panel."""
    vendor, product = 0x610, 0x756e6b6e
    dest = f'/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-{vendor:x}/DisplayProductID-{product:x}'
    tree = stage.staging_tree(plan, stage.build_all(plan, tmp / 'build'))
    rows = [s.split('\t') for s in tree['manifest.tsv'][0].decode().splitlines() if s and not s.startswith('#')]
    check([r[:6] + [r[8]] for r in rows] == [['piano-display-scales', 'file', '1', '0644', 'root', 'wheel', dest]],
          'display override ships enabled at the panel vendor/product path')
    rig = Rig(tmp, '/bin/sh')
    stage.sync_tree(tmp / 'stage', tree)
    code, log = rig.run('--live')
    check(code == 0 and rig.root(dest).is_file(), 'display override installed by the live layer' + (log if code else ''))
    with rig.root(dest).open('rb') as stream:
        override = plistlib.load(stream)
    check((override['DisplayVendorID'], override['DisplayProductID']) == (vendor, product)
          and not (override.get('IOGFlags', 0) & 4) and 'default-resolution' not in override,
          'panel keeps generated modes (including 1024x684) and native default selection')
    pixels = [struct.unpack('>II', pair) for pair in override['scale-resolutions']]
    check(pixels == [(400 * n, 267 * n) for n in (9, 8, 7, 6, 5)],
          'five distinct exact-eighth backings without aspect or height rounding')
    # SkyLight rounds positive half points up after dividing the backing by the scale.
    check([((w + 1) // 2, (h + 1) // 2) for w, h in pixels] ==
          [(1800, 1202), (1600, 1068), (1400, 935), (1200, 801), (1000, 668)],
          'HiDPI point dimensions, including all three odd pixel heights')

    # The maker's measured matrix for both panels, XYZ to panel RGB (lcm_array, /odm/etc/mdss_dsi_p81_*_vid_mi.xml). Each primary and
    # the white, taken through it from the override's numbers, must be that one channel of the panel, and all three equally.
    lcm = ((3.18020013778823, -1.33485852025382, -0.525944903273713), (-0.738722345742797, 1.61454541467235, 0.0634813982173785),
           (0.018280308219805, -0.0692271509463269, 0.855379964771293))
    for color, want in (('Red', (1, 0, 0)), ('Green', (0, 1, 0)), ('Blue', (0, 0, 1)), ('White', (1, 1, 1))):
        x, y = (override.get(f'Display{color}Point{axis}', 0) for axis in 'XY')
        rgb = [sum(a * b for a, b in zip(row, (x, y, 1 - x - y))) for row in lcm]
        check(all(abs(have / max(max(rgb), 1e-9) - w) < 0.002 for have, w in zip(rgb, want)), f"the panel's measured {color.lower()} is told to ColorSync")


def charge_default_tests(tmp):
    rig = Rig(tmp, '/bin/sh')
    dest = '/Library/Preferences/com.unixnu.piano.plist'
    path = rig.root(dest)
    stage.seed_charge_limit(rig.root('/'))
    check(plistlib.loads(path.read_bytes()) == {'ChargeLimit': 'off'} and path.stat().st_mode & 0o777 == 0o644,
          'charge default: fresh Data seed explicitly ships off')
    old = {'ChargeLimit': 'on', 'LidCloseOnBattery': 'displayOff'}
    path.write_bytes(plistlib.dumps(old, fmt=plistlib.FMT_BINARY))
    stage.seed_charge_limit(rig.root('/'))
    seed = path.read_bytes()
    check(seed.startswith(b'bplist00') and plistlib.loads(seed) == {**old, 'ChargeLimit': 'off'},
          'charge default: base seed with the old 80/75 hold keeps other keys and plist format')
    stage.seed_charge_limit(rig.root('/'))
    check(path.read_bytes() == seed, 'charge default: restaging off is byte-identical')
    # Install the power-settings unit over both possible owner choices.
    plan = stage.load_manifest(D / 'configs/userland.toml')
    power = next(u for u in plan['units'] if u['name'] == 'piano-power-settings')
    scoped = dict(plan, units=[power])
    stage.sync_tree(tmp / 'stage', stage.staging_tree(scoped, stage.build_all(scoped, tmp / 'build')))
    for choice in ('off', 'on'):
        before = plistlib.dumps({**old, 'ChargeLimit': choice})
        path.write_bytes(before)
        code, _ = rig.run('--live')
        check(code == 0 and path.read_bytes() == before, f'live install preserves existing ChargeLimit={choice}')


def bundle_seal_tests(tmp):
    print('2a. signed app install')
    app = tmp / 'source/PianoRemote.app'
    contents = app / 'Contents'
    exe = contents / 'MacOS/PianoRemote'
    exe.parent.mkdir(parents=True)
    shutil.copy2(build_c(tmp / 'build', 'remote', 'int main(void) { return 0; }\n'), exe)
    write(contents / 'Info.plist', plistlib.dumps({'CFBundleExecutable': 'PianoRemote',
          'CFBundleIdentifier': 'com.example.piano.remote', 'CFBundlePackageType': 'APPL'}))
    write(contents / 'Resources/irlib.bin', b'sealed resource fixture\n')
    sh(['codesign', '--force', '--sign', '-', str(app)], timeout=60, check=True)
    dest = '/Applications/PianoRemote.app'
    seal = '_CodeSignature/CodeResources'
    files = [{'source': str(contents / name), 'dest': f'{dest}/Contents/{name}',
              'mode': '0755' if name.startswith('MacOS/') else '0644', 'trust': name.startswith('MacOS/')}
             for name in ('MacOS/PianoRemote', 'Info.plist', 'Resources/irlib.bin', seal)]
    manifest = write(tmp / 'userland.toml', BASE + unit_toml('remote', files))
    plan = stage.load_manifest(manifest)
    built = stage.build_all(plan, tmp / 'build')
    rig = Rig(tmp / 'install', '/bin/sh')
    stage.sync_tree(rig.tmp / 'stage', stage.staging_tree(plan, built))
    code, output = rig.run('--boot')
    check(code == 0, 'the signed app installs through install.sh --boot' + (f'\n{output}' if code else ''))
    installed_seal = rig.root(f'{dest}/Contents/{seal}')
    check(installed_seal.is_file() and installed_seal.stat().st_mode & 0o777 == 0o644 and
          installed_seal.read_bytes() == (contents / seal).read_bytes(), 'the original CodeResources installs as 0644')
    check([f['dest'] for f, _ in built if f['cdhash']] == [f'{dest}/Contents/MacOS/PianoRemote'],
          'only the bundle executable has a trust CDHash')
    command = ['codesign', '--verify', '--deep', '--strict', str(rig.root(dest))]
    signed = sh(command, timeout=60, capture_output=True, text=True)
    check(signed.returncode == 0, 'strict codesign verification passes on the installed app' + signed.stderr)
    installed_seal.unlink(missing_ok=True)
    missing = sh(command, timeout=60, capture_output=True, text=True)
    check(missing.returncode != 0, 'strict codesign verification refuses the same app without CodeResources')


def historical_monitor_agent(name):
    """An agent an older Piano Monitor bundle carried (Step 3.6.92k and before; docs/startup-jobs.md)."""
    rev = ('e1176c0aa' if sh(['git', '-C', str(D), 'merge-base', '--is-ancestor', 'e1176c0aa', 'HEAD'],
                             env=GIT_ENV, stderr=subprocess.DEVNULL).returncode == 0
           else 'db562eea9357a78ca910efbce6b253023163b22f')
    return sh(['git', '-C', str(D), 'show', f'{rev}:tooling/native/piano-monitor-app/LaunchAgents/{name}'], env=GIT_ENV, timeout=30,
              check=True, capture_output=True).stdout


def stale_user_app_tests(tmp):
    print('2a. stale per-user Piano Monitor retirement')
    name = 'com.unixnu.piano-aerial-idle-still.plist'
    source = tmp / 'source/PianoMonitor.app'
    files = {
        'Contents/Info.plist': (D / 'tooling/native/piano-monitor-app/Info-app.plist').read_bytes(),
        'Contents/PkgInfo': b'APPL????',
        'Contents/MacOS/PianoMonitor': build_c(tmp / 'build', 'monitor', 'int main(void) { return 0; }\n').read_bytes(),
        'Contents/Library/LaunchAgents/' + name: historical_monitor_agent(name),
    }
    for path, data in files.items():
        write(source / path, data, 0o755 if '/MacOS/' in path else 0o644)
    sh(['codesign', '--force', '--sign', '-', str(source)], timeout=60, check=True)
    seal = 'Contents/_CodeSignature/CodeResources'
    files['Contents/MacOS/PianoMonitor'] = (source / 'Contents/MacOS/PianoMonitor').read_bytes()
    files[seal] = (source / seal).read_bytes()
    worker = '/usr/local/libexec/piano-first-login'
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        rig.files([
            ('piano-monitor-app', True, [('/Applications/PianoMonitor.app/' + p, '0755' if '/MacOS/' in p else '0644', data)
                                         for p, data in files.items()]),
            ('piano-first-login', True, [(worker, '0755', (HERE / 'login-items/piano-first-login.sh').read_bytes())]),
        ])
        user = pwd.getpwuid(rig.uid).pw_name
        code, output = rig.run('--live')
        check(code == 0, f'{tag}: the sealed app and first-login worker install before the stale-copy check'
              + (f'\n{output}' if code else ''))
        original = f'/Users/{user}/Applications/PianoMonitor.app'
        stale = rig.root(original)
        info = plistlib.loads((D / 'tooling/native/piano-monitor-app/Info-app.plist').read_bytes())
        write(stale / 'Contents/Info.plist', plistlib.dumps(info))
        write(stale / 'Contents/old-copy', b'keep me for revert')
        code, output = rig.run('--check')
        check(code != 0 and 'stale per-user Piano Monitor copy still present' in output and stale.is_dir()
              and not rig.root('/private/var/piano').exists(), f'{tag}: --check reports but never moves the stale copy')
        code, output = rig.run('--live')
        backups = list(rig.root('/private/var/piano').glob(f'PianoMonitor.app.{user}.*'))
        check(code == 0 and not stale.exists() and len(backups) == 1
              and re.fullmatch(rf'PianoMonitor\.app\.{re.escape(user)}\.\d{{8}}T\d{{6}}Z', backups[0].name)
              and (backups[0] / 'Contents/old-copy').read_bytes() == b'keep me for revert',
              f'{tag}: our stale copy moves intact to one dated backup' + (f'\n{output}' if code else ''))
        backup = f'/private/var/piano/{backups[0].name}'
        receipt = rig.root('/private/var/db/piano-userland/retired-user-apps.tsv')
        rows = [line.split('\t') for line in receipt.read_text().splitlines()]
        check(rows == [[original, backup, f'mv {backup} {original}']],
              f'{tag}: the receipt names the original, dated backup and exact revert')
        before = receipt.read_bytes()
        code, output = rig.run('--live')
        check(code == 0 and receipt.read_bytes() == before
              and list(rig.root('/private/var/piano').glob(f'PianoMonitor.app.{user}.*')) == backups,
              f'{tag}: a second install neither moves nor receipts anything again')
        write(stale / 'Contents/Info.plist', plistlib.dumps({**info, 'CFBundleIdentifier': 'com.example.not-piano'}))
        write(stale / 'Contents/owner-file', b'not ours')
        code, output = rig.run('--live')
        check(code == 0 and (stale / 'Contents/owner-file').read_bytes() == b'not ours'
              and receipt.read_bytes() == before and list(rig.root('/private/var/piano').glob(f'PianoMonitor.app.{user}.*')) == backups,
              f'{tag}: another bundle id at the same path is left alone')
        stale.rename(rig.root(original + '.foreign'))
        shutil.move(str(backups[0]), str(stale))
        check((stale / 'Contents/old-copy').read_bytes() == b'keep me for revert',
              f'{tag}: moving the receipt backup back restores the original copy')


def applications_cleanup_tests(tmp):
    print('2b. retired desktop bundle cleanup and PianoCamera.app Finder hidden flag')
    retired = (
        ('piano-tablet-settings-app', '/Applications/PianoTabletSettings.app', 'PianoTabletSettings'),
        ('piano-remote-app', '/Applications/PianoRemote.app', 'PianoRemote'),
        ('piano-camera-apps', '/Applications/PianoCameraCapture.app', 'PianoCameraCapture'),
        ('piano-tablet-settings-pane', '/Library/PreferencePanes/PianoTablet.prefPane', 'PianoTablet'),
    )
    cam_src = tmp / 'source/PianoCamera.app'
    cam_files = {
        'Contents/Info.plist': plistlib.dumps({'CFBundleIdentifier': 'com.unixnu.PianoCamera',
                                               'CFBundleExecutable': 'PianoCamera',
                                               'CFBundleIconFile': 'AppIcon'}),
        'Contents/MacOS/PianoCamera': build_c(tmp / 'build-cam', 'cam', 'int main(void) { return 0; }\n').read_bytes(),
        'Contents/Resources/AppIcon.icns': b'icns\x00\x00\x00\x08',
    }
    for rel_p, data in cam_files.items():
        write(cam_src / rel_p, data, 0o755 if '/MacOS/' in rel_p else 0o644)
    sh(['codesign', '--force', '--sign', '-', str(cam_src)], timeout=60, check=True)
    cam_files['Contents/MacOS/PianoCamera'] = (cam_src / 'Contents/MacOS/PianoCamera').read_bytes()
    cam_files['Contents/_CodeSignature/CodeResources'] = (cam_src / 'Contents/_CodeSignature/CodeResources').read_bytes()

    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        # 1) an old receipted install containing all four retired bundles + PianoCamera.app
        old_units = [
            ('piano-camera-apps', True,
             [('/Applications/PianoCamera.app/' + p, '0755' if '/MacOS/' in p else '0644', data) for p, data in cam_files.items()] +
             [('/Applications/PianoCameraCapture.app/Contents/Info.plist', '0644', b'info'),
              ('/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture', '0755', b'exe')]),
            ('piano-tablet-settings-app', True,
             [('/Applications/PianoTabletSettings.app/Contents/Info.plist', '0644', b'info'),
              ('/Applications/PianoTabletSettings.app/Contents/MacOS/PianoTabletSettings', '0755', b'exe')]),
            ('piano-remote-app', True,
             [('/Applications/PianoRemote.app/Contents/Info.plist', '0644', b'info'),
              ('/Applications/PianoRemote.app/Contents/MacOS/PianoRemote', '0755', b'exe')]),
            ('piano-tablet-settings-pane', True,
             [('/Library/PreferencePanes/PianoTablet.prefPane/Contents/Info.plist', '0644', b'info'),
              ('/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet', '0755', b'exe')]),
        ]
        rig.files(old_units)
        code, output = rig.run('--live')
        check(code == 0 and all(rig.root(app).is_dir() for _, app, _ in retired),
              f'{tag}: the old baseline places all four legacy bundles' + (f'\n{output}' if code else ''))
        # 2) Upgrade to the current manifest (only PianoCamera.app remains) -> all four retired bundle directories disappear
        rig.files([
            ('piano-camera-apps', True,
             [('/Applications/PianoCamera.app/' + p, '0755' if '/MacOS/' in p else '0644', data) for p, data in cam_files.items()]),
        ])
        code, output = rig.run('--live')
        check(code == 0 and all(not rig.root(app).exists() for _, app, _ in retired),
              f'{tag}: the upgrade removes all four retired bundle directories' + (f'\n{output}' if code else ''))
        cam_st = rig.root('/Applications/PianoCamera.app').lstat()
        check(bool(cam_st.st_flags & stat.UF_HIDDEN),
              f'{tag}: PianoCamera.app is marked UF_HIDDEN for Finder while remaining in /Applications')
        code, output = rig.run('--check')
        check(code == 0, f'{tag}: --check passes after retired bundle cleanup' + (f'\n{output}' if code else ''))
        # 3) Pre-seeded / unreceipted leftover bundles are detected by --check and moved aside by --live
        for _, app, exe in retired:
            write(rig.root(f'{app}/Contents/MacOS/{exe}'), b'unreceipted leftover', 0o755)
        code, output = rig.run('--check')
        check(code != 0 and all(f'{app}: stale retired application bundle still present' in output for _, app, _ in retired),
              f'{tag}: --check flags unreceipted stale white-icon bundles')
        code, output = rig.run('--live')
        check(code == 0 and all(not rig.root(app).exists() for _, app, _ in retired),
              f'{tag}: --live moves unreceipted stale white-icon bundles aside' + (f'\n{output}' if code else ''))
        code, output = rig.run('--check')
        check(code == 0, f'{tag}: --check passes after moving unreceipted bundles aside' + (f'\n{output}' if code else ''))



def boot_quiet_install_tests(tmp):
    print('2a. boot quiet install and rollback')
    unit = 'piano-boot-quiet'
    helper = '/usr/local/libexec/piano-boot-quiet.sh'   # a task of PianoHelper (docs/startup-jobs.md)
    helper_body = b'''#!/bin/sh
state=$PIANO_USERLAND_ROOT/private/var/db/piano-userland/boot-quiet
[ "$1" = --rollback ] || exit 2
[ ! -f "$state/fail" ] || exit 4
rm -f "$state/receipt.tsv" "$state/powernap.orig"
'''
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        policy = rig.root('/private/var/db/piano-userland/boot-quiet/receipt.tsv')
        files = [(helper, '0755', helper_body)]
        rig.files([(unit, True, [*files, ('/usr/local/libexec/other', '0755', b'')])])
        code, _ = rig.run()
        check(code != 0 and not rig.root(helper).exists(), f'{tag}: a policy unit with a foreign file is refused before file writes')
        tree = rig.files([(unit, True, files)])
        staged_helper = next(key for key in tree if key.endswith('/piano-boot-quiet.sh'))
        (rig.tmp / 'stage' / staged_helper).write_text('torn copy')
        code, _ = rig.run()
        check(code != 0 and not rig.root(helper).exists(), f'{tag}: a torn boot quiet helper fails the install')
        rig.files([(unit, True, files)])
        code, _ = rig.run('--live')
        check(code == 0 and rig.root(helper).is_file(), f'{tag}: the boot quiet unit installs')
        write(policy, 'prior override\n')
        write(policy.parent / 'fail', '')
        rig.files([])
        code, _ = rig.run('--live')
        file_receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
        check(code != 0 and policy.exists() and (policy.parent / 'retiring').is_file() and rig.root(helper).is_file()
              and file_receipt.read_text().count(unit + '\t') == 1, f'{tag}: rollback failure keeps policy, helper and file receipt')
        rig.files([(unit, True, files)])
        code, _ = rig.run('--live')
        check(code == 0 and policy.exists() and not (policy.parent / 'retiring').exists(), f'{tag}: the unit back in the kit clears the retirement')
        (policy.parent / 'fail').unlink()
        rig.files([])
        code, _ = rig.run('--live')
        check(code == 0 and not policy.exists() and not rig.root(helper).exists(), f'{tag}: retirement restores the policy before removing the helper')


def installer_tests(tmp):
    print('2. installer')
    tool = b'#!/bin/sh\necho tool\n'
    daemon = job_plist('com.test.d', ['/usr/local/libexec/tool'], KeepAlive=True)
    off = plistlib.dumps({**plistlib.loads(job_plist('com.test.off', ['/usr/local/libexec/tool'])), 'Disabled': True})
    agent = job_plist('com.test.ag', ['/usr/local/libexec/tool'])
    units = [('d', True, [('/usr/local/libexec/tool', '0755', tool), ('/Library/LaunchDaemons/com.test.d.plist', '0644', daemon)]),
             ('off', False, [('/Library/LaunchDaemons/com.test.off.plist', '0644', off)]),
             ('ag', True, [('/Library/LaunchAgents/com.test.ag.plist', '0644', agent)]),
             ('cli', True, [('/usr/local/bin/cli', '0755', b'#!/bin/sh\necho cli\n')])]
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        rig.files(units)
        code, out = rig.run()
        gui = f'gui/{rig.uid}'
        check(code == 0, f'{tag}: the first install succeeds')
        check(all(rig.root(d).is_file() for _, _, fs in units for d, _, _ in fs), f'{tag}: every file in place')
        check(oct(rig.root('/usr/local/libexec/tool').stat().st_mode & 0o7777) == '0o755' and
              oct(rig.root('/Library/LaunchDaemons/com.test.d.plist').stat().st_mode & 0o7777) == '0o644', f'{tag}: modes as the manifest says')
        check(rig.loaded() == {'system/com.test.d', f'{gui}/com.test.ag'}, f'{tag}: the on daemon and the agent loaded, the off one not')
        check((tmp / tag / 'root/private/var/db/piano-userland/receipt.tsv').read_text().count('\n') == 5, f'{tag}: the receipt has the five files')
        check('--boot done: ok' in (tmp / tag / 'root/private/var/db/piano-userland/last.txt').read_text(), f'{tag}: last.txt')
        code, out = rig.run()
        check(code == 0 and 'changed:)' in out and not [c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart')],
              f'{tag}: a second run changes nothing and touches no job')
        code, out = rig.run('--check')
        check(code == 0 and 'com.test.off: off' in out, f'{tag}: --check passes, the off job reported off')
        rig.root('/usr/local/libexec/tool').write_bytes(b'#!/bin/sh\necho changed by hand\n')
        os.chmod(rig.root('/usr/local/bin/cli'), 0o700)
        code, out = rig.run('--check')
        check(code == 1 and '/usr/local/libexec/tool: sha256' in out and '/usr/local/bin/cli: 0700, the manifest\'s 0755' in out,
              f'{tag}: --check finds a changed file and a changed mode')
        code, out = rig.run('--live')
        check(code == 0 and 'kickstart -k system/com.test.d' in rig.calls and rig.root('/usr/local/libexec/tool').read_bytes() == tool and
              oct(rig.root('/usr/local/bin/cli').stat().st_mode & 0o7777) == '0o755', f'{tag}: repaired; the loaded daemon restarted (kickstart -k)')
        units2 = [('d', True, [('/usr/local/libexec/tool', '0755', tool),
                               ('/Library/LaunchDaemons/com.test.d.plist', '0644', job_plist('com.test.d', ['/usr/local/libexec/tool']))]),
                  *units[1:]]
        rig.files(units2)
        code, out = rig.run('--live')
        check(code == 0 and 'bootout system/com.test.d' in rig.calls and
              any(c.startswith('bootstrap system ') and c.endswith('com.test.d.plist') for c in rig.calls) and 'system/com.test.d' in rig.loaded(),
              f'{tag}: a changed job file: bootout and bootstrap')
        flipped = plistlib.dumps({**plistlib.loads(units2[0][2][1][2]), 'Disabled': True}, fmt=plistlib.FMT_XML)
        rig.files([('d', False, [units2[0][2][0], (units2[0][2][1][0], '0644', flipped)]), *units2[1:]])
        code, out = rig.run('--live')
        check(code == 0 and 'com.test.d: off now' in out and 'system/com.test.d' not in rig.loaded(), f'{tag}: a loaded job turned off: booted out')
        rig.files(units2)
        code, out = rig.run('--live')
        check(code == 0 and 'system/com.test.d' in rig.loaded(), f'{tag}: and on again: loaded')
        staged = tmp / tag / 'stage/files/cli/cli'
        staged.write_bytes(b'torn')
        rig.root('/usr/local/bin/cli').unlink()
        code, out = rig.run()
        check(code == 1 and 'a torn copy' in out and not rig.root('/usr/local/bin/cli').exists(), f'{tag}: a torn staged file is not installed')
        rig.files(units2)
        rig.run()
        (tmp / tag / 'launchd/loaded').write_text(f'{gui}/com.test.ag\n')
        (tmp / tag / 'launchd/disabled').write_text('system/com.test.d\n')
        code, out = rig.run()
        check(code == 0 and 'turned off by the owner' in out and 'system/com.test.d' not in rig.loaded(), f'{tag}: the owner\'s launchctl disable is kept')
        code, out = rig.run('--check')
        check(code == 0 and 'turned off by the owner' in out, f'{tag}: --check accepts a job the owner turned off')
        (tmp / tag / 'launchd/disabled').write_text('')
        check('system/com.test.off' not in rig.loaded(), f'{tag}: an off job is not loaded by the installer')
        (tmp / tag / 'launchd/enabled').write_text('system/com.test.off\n')
        rig.root('/Library/LaunchDaemons/com.test.off.plist').unlink()
        rig.run()
        check('system/com.test.off' in rig.loaded(), f'{tag}: an off job the owner enabled is loaded')
        (tmp / tag / 'root/dev/console').unlink()
        (tmp / tag / 'launchd/loaded').write_text('')
        code, out = rig.run()
        check('com.test.ag: an agent; nobody is logged in' in out and f'{gui}/com.test.ag' not in rig.loaded(), f'{tag}: nobody logged in: the agent waits')
        write(tmp / tag / 'root/dev/console', '')
        rig.root('/usr/local/bin/cli').write_bytes(b'#!/bin/sh\necho the owner\'s own\n')
        rig.files([u for u in units2 if u[0] not in ('d', 'cli')])
        (tmp / tag / 'launchd/loaded').write_text('system/com.test.d\n')
        code, out = rig.run()
        check(code == 0 and not rig.root('/usr/local/libexec/tool').exists() and not rig.root('/Library/LaunchDaemons/com.test.d.plist').exists()
              and 'bootout system/com.test.d' in rig.calls, f'{tag}: a unit dropped from the manifest: removed, its job booted out')
        check(rig.root('/usr/local/bin/cli').exists() and 'changed since it was installed: left' in out, f'{tag}: a dropped file changed since is left')
        check(sh([shell, str(tmp / tag / 'stage/install.sh'), '--bogus'], timeout=60, env=rig.env, capture_output=True).returncode == 2,
              f'{tag}: an unknown mode is refused')
        layer_tests(tmp, shell, tag)
        own_overlay_tests(tmp, shell, tag)


def reload_tests(tmp):
    print('2a. release stage waits for launchd to finish removing a job')
    label = 'com.test.reload'
    dest = f'/Library/LaunchDaemons/{label}.plist'
    service = f'system/{label}'
    # The old service disappears only after launchd has been polled twice.
    # Even then, the first bootstrap returns a transient I/O error.
    launchctl = LAUNCHCTL.replace('  print) ', '''  print)
    if [ -f "$L/exiting" ]; then
      if [ -f "$L/polled" ]; then
        grep -vxF "$2" "$L/loaded" > "$L/loaded.new"; mv "$L/loaded.new" "$L/loaded"
        rm "$L/exiting"
        touch "$L/busy"
      else touch "$L/polled"; fi
    fi
    ''').replace('  bootout) grep -vxF "$2" "$L/loaded" > "$L/loaded.new"; mv "$L/loaded.new" "$L/loaded" ;;',
                  '  bootout) touch "$L/exiting" ;;').replace('  bootstrap) ', '''  bootstrap)
    if [ -f "$L/busy" ]; then
      rm "$L/busy"; echo 'Bootstrap failed: 5: Input/output error' >&2; exit 5
    fi
    ''')
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        write(rig.tmp / 'bin/launchctl', launchctl, 0o755)
        write(rig.tmp / 'bin/sleep', '#!/bin/sh\nexit 0\n', 0o755)
        for keep_alive in (True, False):
            plist = job_plist(label, ['/usr/bin/true'], KeepAlive=keep_alive)
            rig.files([('reload', True, [(dest, '0644', plist)])])
            code, out = rig.run('--live')
        bootout = f'bootout {service}'
        following = rig.calls[rig.calls.index(bootout) + 1:] if bootout in rig.calls else []
        check(code == 0 and f'{label}: reloaded in system' in out and service in rig.loaded() and
              following[:2] == [f'print {service}'] * 2 and len(following) == 4 and
              following[2] == following[3] and following[2].startswith('bootstrap system '),
              f'{tag}: fresh stage polls for the old system service and retries a transient bootstrap failure')


def own_overlay_tests(tmp, shell, tag):
    """A file in Piano's own namespace that this installer took over (an earlier overlay's hand-deployed copy, from before the
    receipt) is removed when its row is dropped, never put back (r5u9z pad2: the 12-02 piano-lw-quiet came back and launchd
    relaunched it at boot); a non-Piano file taken over the same way still comes back; the snapshots stay in $STATE/prev."""
    rig = Rig(tmp / f'{tag}-own', shell)
    label = 'com.unixnu.piano-oldq'
    job, helper, other = f'/Library/LaunchDaemons/{label}.plist', '/usr/local/libexec/piano-oldq', '/usr/local/libexec/oldq-tool'
    old = {job: job_plist(label, ['/bin/sh', helper, 'v0']), helper: b'#!/bin/sh\n# the 12-02 overlay copy\n', other: b'owner conf\n'}
    for dest, data in old.items():
        write(rig.root(dest), data, 0o644)
    cli = ('cli', True, [('/usr/local/bin/cli', '0755', b'#!/bin/sh\necho cli\n')])
    unit = ('piano-oldq', True, [(job, '0644', job_plist(label, ['/bin/sh', helper])), (helper, '0755', b'#!/bin/sh\n# release\n'),
                                 (other, '0644', b'release conf\n')])
    rig.files([cli, unit])
    code, out = rig.run('--live')
    prev = tmp / f'{tag}-own/root/private/var/db/piano-userland/prev'
    check(code == 0 and out.count('was not installed by this installer') == 3,
          f'{tag}: own overlay: the earlier copies taken over (snapshots made) ({out[-200:]})')
    rig.files([cli])
    code, out = rig.run('--live')
    check(code == 0 and not rig.root(job).exists() and not rig.root(helper).exists() and f'system/{label}' not in rig.loaded() and
          out.count("an earlier Piano overlay's") == 2, f'{tag}: own overlay: the dropped Piano rows are removed, not put back ({out[-200:]})')
    check(rig.root(other).read_bytes() == b'owner conf\n' and out.count('the file it had replaced is back') == 1,
          f'{tag}: own overlay: a file outside the Piano namespace still comes back byte for byte')
    check((prev / job.lstrip('/')).read_bytes() == old[job] and (prev / helper.lstrip('/')).read_bytes() == old[helper],
          f'{tag}: own overlay: the snapshots of the earlier copies stay')
    code, out = rig.run('--check')
    check(code == 0, f'{tag}: own overlay: --check passes after the drop ({out[-160:]})')


def layer_tests(tmp, shell, tag):
    """The system layer (docs/data-store.md section 9) on the owner's Data: the base seed's plugin is in place, not installed by
    install.sh; the layer replaces one file and adopts two; taking the layer out gives the base's files back."""
    rig = Rig(tmp / f'{tag}-layer', shell)
    c = '/Library/GPUBundles/T.bundle/Contents'
    base = {f'{c}/Info.plist': (b'<plist/>', 0o644), f'{c}/MacOS/T': (b'exe', 0o755), f'{c}/MacOS/libx.dylib': (b'old dylib', 0o755)}
    for dest, (data, mode) in base.items():
        write(rig.root(dest), data, mode)
    cli = ('cli', True, [('/usr/local/bin/cli', '0755', b'#!/bin/sh\necho cli\n')])
    layer = ('gpu-t', True, [(f'{c}/Info.plist', '0644', b'<plist/>'), (f'{c}/MacOS/T', '0755', b'exe'),
                             (f'{c}/MacOS/libx.dylib', '0755', b'new dylib')])
    prev = tmp / f'{tag}-layer/root/private/var/db/piano-userland/prev'
    rig.files([cli, layer])
    code, out = rig.run('--live')
    check(code == 0 and rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'new dylib' and
          rig.root(f'{c}/MacOS/T').read_bytes() == b'exe', f'{tag}: layer: the changed file installed, the same ones adopted')
    check(all((prev / d.lstrip('/')).read_bytes() == data for d, (data, _) in base.items()) and out.count('was not installed by this installer') == 3
          and not (prev / 'usr/local/bin/cli').exists(), f'{tag}: layer: a copy of each base file it took over, none of a new file')
    check((tmp / f'{tag}-layer/stage/files/gpu-t/Contents/MacOS/libx.dylib').is_file(),
          f'{tag}: layer: staged below its unit with the bundle\'s paths')
    code, out = rig.run('--live')
    check(code == 0 and 'changed:)' in out and (prev / c.lstrip('/') / 'MacOS/libx.dylib').read_bytes() == b'old dylib',
          f'{tag}: layer: a second run changes nothing; the copy is still the base\'s file')
    layer2 = ('gpu-t', True, [*layer[2][:2], (f'{c}/MacOS/libx.dylib', '0755', b'newer dylib')])
    rig.files([cli, layer2])
    code, out = rig.run('--live')
    check(code == 0 and rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'newer dylib' and
          (prev / c.lstrip('/') / 'MacOS/libx.dylib').read_bytes() == b'old dylib', f'{tag}: layer: an update; the copy stays the base\'s')
    rig.files([cli])
    code, out = rig.run('--live')
    check(code == 0 and all(rig.root(d).read_bytes() == data for d, (data, _) in base.items()) and out.count('the file it had replaced is back') == 3,
          f'{tag}: layer taken out: the base\'s files back, byte for byte')
    check(not any(p.is_file() for p in prev.rglob('*')) and oct(rig.root(f'{c}/MacOS/T').stat().st_mode & 0o777) == '0o755',
          f'{tag}: layer taken out: no copies left, the modes of before')
    rig.files([cli, layer])
    rig.run('--live')
    receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
    prior_receipt = receipt.read_bytes()
    rig.root(f'{c}/MacOS/libx.dylib').write_bytes(b'the owner\'s own')
    rig.files([cli])
    code, out = rig.run('--live')
    check(code != 0 and receipt.read_bytes() == prior_receipt and
          rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'the owner\'s own' and
          (prev / c.lstrip('/') / 'MacOS/libx.dylib').is_file() and
          'changed signed-bundle retirement refused' in out,
          f'{tag}: layer: a changed bundle file blocks retirement and preserves the receipt and saved copy')
    # a HAL plug-in (--hal-bundle) as a layer unit on a root that has no such driver: the bundle's directories made, root:wheel
    # modes as staged, nothing of the base to keep; taking the unit out takes its files out again
    rig = Rig(tmp / f'{tag}-layer-hal', shell)
    hc = '/Library/Audio/Plug-Ins/HAL/T.driver/Contents'
    hal = ('audio-t', True, [(f'{hc}/Info.plist', '0644', b'<plist/>'), (f'{hc}/MacOS/T', '0755', b'exe'),
                             (f'{hc}/_CodeSignature/CodeResources', '0644', b'<plist>seal</plist>')])
    rig.files([cli, hal])
    old_umask = os.umask(0o077)   # the layer apply's umask (layer-common.sh)
    try:
        code, out = rig.run('--live')
    finally:
        os.umask(old_umask)
    check(code == 0 and rig.root(f'{hc}/MacOS/T').read_bytes() == b'exe' and
          rig.root(f'{hc}/_CodeSignature/CodeResources').read_bytes() == b'<plist>seal</plist>' and
          oct(rig.root(f'{hc}/MacOS/T').stat().st_mode & 0o777) == '0o755' and
          oct(rig.root(f'{hc}/Info.plist').stat().st_mode & 0o777) == '0o644' and 'was not installed by this installer' not in out,
          f'{tag}: HAL layer: the driver installed into new directories with its modes, nothing taken over')
    # v13.1y8 (INSTALLED-CLASSIFY.md 1): the layer apply runs install.sh under umask 077; every directory it makes is 0755 at every level
    # (v13.1y7's install -d left PianoMicNS.driver/ at 0700: the HAL plug-in unreadable for coreaudiod's driver service)
    dmode = lambda p: oct(rig.root(p).stat().st_mode & 0o777)
    hdirs = ['/Library/Audio/Plug-Ins/HAL/T.driver', '/Library/Audio/Plug-Ins/HAL/T.driver/Contents', f'{hc}/MacOS', f'{hc}/_CodeSignature']
    check(all(dmode(d) == '0o755' for d in hdirs), f'{tag}: HAL layer under umask 077: every new bundle directory 0755 ({[dmode(d) for d in hdirs]})')
    rig.root('/Library/Audio/Plug-Ins/HAL/T.driver').chmod(0o700)   # as v13.1y7's installer left it
    code, out = rig.run('--check')
    check(code == 1 and 'a plugin bundle directory is 0755' in out, f'{tag}: HAL layer: --check reports a 0700 bundle directory')
    code, out = rig.run('--live')
    check(code == 0 and dmode('/Library/Audio/Plug-Ins/HAL/T.driver') == '0o755' and 'directory 0700 -> 0755 (a plugin bundle directory)' in out and
          'changed:)' in out, f'{tag}: HAL layer: --live repairs the bundle directory with no file change, and logs it')
    code, out = rig.run('--check')
    check(code == 0, f'{tag}: HAL layer: --check passes after the repair')
    rig.files([cli])
    code, out = rig.run('--live')
    check(code == 0 and not any(rig.root(d).exists() for d, _, _ in hal[2]), f'{tag}: HAL layer taken out: its files gone')
    rig = Rig(tmp / f'{tag}-layer2', shell)
    for dest, (data, mode) in base.items():
        write(rig.root(dest), data, mode)
    write(rig.root('/private/var/db/piano-userland/prev'), 'not a directory')
    rig.files([cli, layer])
    code, out = rig.run('--live')
    check(code == 1 and rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'old dylib' and 'not installed (gpu-t)' in out and
          rig.root('/usr/local/bin/cli').is_file(), f'{tag}: layer: no copy possible: the base\'s file is not replaced, the rest goes on')


# ---- 3. pmset defaults -------------------------------------------------------------------------------------------------------

PMSET = r'''#!/bin/sh
# pmset's stand-in: -g custom prints $PMSET_CUSTOM; -b/-c KEY VALUE writes powerd's settings file as powerd would; calls in $PMSET_CALLS.
# With PMSET_REFUSE=KEY every write of that key fails (pmset's refusal).
echo "$*" >> "$PMSET_CALLS"
if [ "$1" = -g ]; then cat "$PMSET_CUSTOM"; exit 0; fi
[ "$2" != "${PMSET_REFUSE:-}" ] || exit 1
case "$1" in -b) s='Battery Power' ;; -c) s='AC Power' ;; *) exit 1 ;; esac
case "$2" in sleep) k='System Sleep Timer' ;; displaysleep) k='Display Sleep Timer' ;; powernap) k=DarkWakeBackgroundTasks ;; *) k=$2 ;; esac
f=$PIANO_USERLAND_ROOT/Library/Preferences/com.apple.PowerManagement.plist
mkdir -p "$(dirname "$f")"
[ -f "$f" ] || plutil -create xml1 "$f"
plutil -extract "$s" xml1 -o - "$f" > /dev/null 2>&1 || plutil -insert "$s" -dictionary "$f"
plutil -replace "$s.$k" -integer "$3" "$f"
'''
CUSTOM_BATTERY = 'Battery Power:\n Sleep On Power Button 1\n standby              1\n hibernatemode        3\n powernap             1\n' \
                 ' displaysleep         10\n sleep                1\n tcpkeepalive         1\n'
CUSTOM_AC = 'AC Power:\n Sleep On Power Button 1\n hibernatemode        3\n displaysleep         10\n sleep                1\n'
# An older kit also set battery preferences. They must survive an AC timer update, and nothing is seeded beside them.
AC_SET = ['-c sleep 0', '-c displaysleep 15']
NAP_SET, NAP_LINE = ['-b powernap 0'], 'battery applied powernap 0'
AC_LINE = 'ac applied sleep 0 displaysleep 15'
OLD_SET = ['-b sleep 5', '-b displaysleep 2', '-b hibernatemode 0', '-b standby 0', '-b powernap 0', '-b tcpkeepalive 0',
           '-c sleep 0', '-c displaysleep 10']
OLD_STATE = ('battery applied sleep 5 displaysleep 2 hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0\n'
             'ac applied sleep 0 displaysleep 10\nprefs none\n')


def link_tests(tmp):
    """2c. install.sh kind link (LT-B3, gpu/cryptex2): the y12j -> y12k transition of the plugin rows (three real files under
    /private/var/ngpu/addons -> stage.gpu_app2_layer's app2 rows: the bundle real under app-library, the addons Mach-Os links), the
    check, the receipt, a tampered link repaired, the way back to files, a non-installer file kept and put back, under sh and dash."""
    print('2c. installer: link rows (app2 layout)')
    macho = b'\xcf\xfa\xed\xfe' + b'plugin' * 10
    vk = b'\xcf\xfa\xed\xfe' + b'vulkan' * 10
    info = b'<plist>info</plist>\n'
    files = [('Contents/Info.plist', info), ('Contents/MacOS/NativeAdrenoMetal', macho), ('Contents/MacOS/libvulkan_freedreno.dylib', vk)]
    unit = 'gpu-nativeadrenometal'
    base = f'{stage.GPU_ADDONS}/NativeAdrenoMetal.bundle'
    app = f'{stage.GPU_APP_LIBRARY}/{stage.GPU_APP_DIR}/NativeAdrenoMetal.bundle'
    view = f'{stage.GPU_APP_POINT}/{stage.GPU_APP_DIR}/NativeAdrenoMetal.bundle'
    plain = [({'unit': unit, 'name': i.rsplit('/', 1)[1], 'owner': 'root:wheel', 'on': True, 'label': '-', 'kind': 'file',
               'mode': '0755' if d[:4] == b'\xcf\xfa\xed\xfe' else '0644', 'staged': f'files/{unit}/{i}', 'sha256': sha(d),
               'dest': f'{base}/{i}'}, d) for i, d in files]
    app2 = stage.gpu_app2_layer(unit, 'NativeAdrenoMetal', files)
    os_link = f'{stage.GPU_APP_LIBRARY}/FrameworksInOS/NativeAdrenoMetal.bundle'
    os_target = '/System/Volumes/Preboot/Cryptexes/OS/System/Library/Frameworks/NativeAdrenoMetal.bundle'
    check([f['kind'] for f, _ in app2] == ['file'] * 3 + ['file', 'link', 'link', 'link'] and app2[-1][0]['dest'] == os_link and
          [f['dest'] for f, _ in app2][:3] == [f'{app}/{i}' for i, _ in files] and
          [d for f, d in app2 if f['kind'] == 'link'] == [f'{view}/Contents/MacOS/NativeAdrenoMetal'.encode(),
                                                          f'{view}/Contents/MacOS/libvulkan_freedreno.dylib'.encode(), os_target.encode()],
          'gpu_app2_layer: the real bundle under app-library first, then the addons Info.plist real and both Mach-Os links into the App '
          'view, last the bundle\'s link into the OS cryptex')
    tree = stage.staging_tree({'staging': '/private/var/piano/userland'}, app2)
    check(tree[f'files/{unit}/links/Contents/MacOS/NativeAdrenoMetal'][0] == f'{view}/Contents/MacOS/NativeAdrenoMetal'.encode() and
          sum(1 for n in tree if n.startswith(f'files/{unit}/')) == 6,
          'the staging: the three bundle files once (shared by both trees) and the three link targets')
    refused(stage.gpu_app2_layer, unit, 'NativeAdrenoMetal', [('Contents/Info.plist', info)], match='no Mach-O')
    no_vk = [(f, d) for f, d in app2 if not f['dest'].endswith('/libvulkan_freedreno.dylib')]
    without_vk = stage.staging_tree({'staging': '/private/var/piano/userland'}, no_vk)
    empty = stage.staging_tree({'staging': '/private/var/piano/userland'}, [])
    locales = set(sh(['/usr/bin/locale', '-a'], capture_output=True, text=True, check=True).stdout.splitlines())
    vk_dest = f'{base}/Contents/MacOS/libvulkan_freedreno.dylib'
    vk_target = f'{view}/Contents/MacOS/libvulkan_freedreno.dylib'
    state = '/private/var/db/piano-userland'

    def seed_bundle(path, shell):
        seeded = Rig(path, shell)
        link = seeded.root(vk_dest)
        link.parent.mkdir(parents=True)
        link.symlink_to(vk_target)
        stage.sync_tree(path / 'stage', tree)
        return seeded, link

    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)

        def stage_rows(rows):
            stage.sync_tree(rig.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, rows))

        receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
        stage_rows(plain)
        code, out = rig.run()
        check(code == 0 and rig.root(f'{base}/Contents/MacOS/NativeAdrenoMetal').read_bytes() == macho, f'{tag}: base: the y12j files')
        stage_rows(app2)
        code, out = rig.run('--live', umask=0o077)
        lk = rig.root(f'{base}/Contents/MacOS/NativeAdrenoMetal')
        vk_link = rig.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib')
        check(code == 0 and lk.is_symlink() and os.readlink(lk) == f'{view}/Contents/MacOS/NativeAdrenoMetal' and
              os.readlink(vk_link) == f'{view}/Contents/MacOS/libvulkan_freedreno.dylib',
              f'{tag}: app2: the addons Mach-Os replaced by links into the App view\n{out}')
        check(all(stat.S_IMODE(link.lstat().st_mode) == 0o755 for link in (lk, vk_link)),
              f'{tag}: app2: both new symlinks have mode 0755 under umask 077')
        check(rig.root(f'{app}/Contents/MacOS/NativeAdrenoMetal').read_bytes() == macho and
              not rig.root(f'{base}/Contents/Info.plist').is_symlink() and rig.root(f'{base}/Contents/Info.plist').read_bytes() == info,
              f'{tag}: app2: the real bundle under app-library, the addons Info.plist still a real file')
        check(not list(rig.root(base).rglob('*.piano-link')) and
              not rig.root('/private/var/db/piano-userland/prev').exists(),
              f'{tag}: app2: no temporary link left, nothing kept in prev/ (the replaced files were the installer\'s own)')
        rows = [l.split('\t') for l in receipt.read_text().splitlines()]
        check(sorted((r[1], r[8]) for r in rows) == sorted((f['kind'], f['dest']) for f, _ in app2),
              f'{tag}: app2: the receipt lists the seven rows with their kinds')
        check(os.readlink(rig.root(os_link)) == os_target, f'{tag}: app2: the bundle\'s link into the OS cryptex')
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: app2: --check passes\n{out}')
        code, out = rig.run('--boot')
        check(code == 0 and 'link ->' not in out and 'changed:)' in out, f'{tag}: app2: a second run changes nothing\n{out}')
        # Step 93's transition manifest carries the ABI-5 rollback unit and the new ABI-6 unit together.
        rig_abi = Rig(tmp / (tag + '-abi5-abi6'), shell)
        abi6 = stage.gpu_app2_layer('gpu-nativeadrenometal6', 'NativeAdrenoMetal6', files)
        app6 = f'{stage.GPU_APP_LIBRARY}/{stage.GPU_APP_DIR}/NativeAdrenoMetal6.bundle'
        stage.sync_tree(rig_abi.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, [*app2, *abi6]))
        code, out = rig_abi.run('--live')
        check(code == 0 and
              rig_abi.root(f'{app}/Contents/MacOS/NativeAdrenoMetal').is_file() and
              rig_abi.root(f'{app6}/Contents/MacOS/NativeAdrenoMetal').is_file(),
              f'{tag}: app2: the ABI-5 and ABI-6 units coexist\n{out}')
        code, out = rig_abi.run('--check')
        check(code == 0, f'{tag}: app2: --check accepts both ABI-named units\n{out}')
        sh(['/bin/chmod', '-h', '0700', lk], check=True)
        inode = lk.lstat().st_ino
        code, out = rig.run('--check')
        check(code == 1 and 'link mode 0700, expected 0755' in out and stat.S_IMODE(lk.lstat().st_mode) == 0o700,
              f'{tag}: --check reports a 0700 symlink without changing it')
        code, out = rig.run('--boot', umask=0o077)
        check(code == 0 and lk.lstat().st_ino == inode and stat.S_IMODE(lk.lstat().st_mode) == 0o755,
              f'{tag}: --boot repairs a 0700 symlink in place under umask 077\n{out}')
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: --check accepts the repaired symlink\n{out}')
        lk.unlink(); os.symlink('/elsewhere/NativeAdrenoMetal', lk)
        code, out = rig.run('--check')
        check(code == 1 and 'link target SHA-256' in out, f'{tag}: a tampered link: --check fails')
        code, out = rig.run('--boot')
        check(code == 0 and os.readlink(lk) == f'{view}/Contents/MacOS/NativeAdrenoMetal', f'{tag}: a tampered link is put right')
        lk.unlink(); lk.write_bytes(macho)
        code, out = rig.run('--check')
        check(code == 1 and 'not a symbolic link' in out, f'{tag}: a file where a link belongs: --check fails')
        rig.run('--boot')
        check(lk.is_symlink(), f'{tag}: a file where a link belongs is replaced by the link')
        stage_rows(plain)
        code, out = rig.run('--live')
        check(code == 0 and not lk.is_symlink() and lk.read_bytes() == macho and
              rig.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib').read_bytes() == vk,
              f'{tag}: back to the y12j rows: the links replaced by the files (not adopted through the link)\n{out}')
        check(not rig.root(f'{app}/Contents/MacOS/NativeAdrenoMetal').exists() and
              not rig.root(f'{app}/Contents/Info.plist').exists() and not os.path.lexists(rig.root(os_link)),
              f'{tag}: back to the y12j rows: the app-library files removed (no longer in the manifest)')
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: back to the y12j rows: --check passes\n{out}')
        # a link row taken out of the manifest: the link is removed; a non-installer file it replaced comes back
        rig2 = Rig(tmp / (tag + '-own'), shell)
        own = rig2.root(f'{base}/Contents/MacOS/NativeAdrenoMetal')
        own.parent.mkdir(parents=True); own.write_bytes(b'owner file')
        stage.sync_tree(rig2.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, app2))
        code, out = rig2.run()
        check(code == 0 and own.is_symlink() and
              rig2.root(f'/private/var/db/piano-userland/prev{base}/Contents/MacOS/NativeAdrenoMetal').read_bytes() == b'owner file',
              f'{tag}: a file the installer did not place is kept in prev/ before the link replaces it\n{out}')
        stage.sync_tree(rig2.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, []))
        code, out = rig2.run()
        check(code == 0 and not own.is_symlink() and own.read_bytes() == b'owner file' and
              not rig2.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib').exists() and
              not rig2.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib').is_symlink(),
              f'{tag}: the unit taken out: the kept file is back, the other link removed\n{out}')
        # a row dropped from a bundle the kit still ships: retired, never put back from prev (pad2 S36p37 12-15: the seed's 12-02
        # Vulkan ICD link, adopted by S36p36, came back after "remove Vulkan outright"); the bundle dropped whole still restores
        rig3, seed_vk = seed_bundle(tmp / (tag + '-seed'), shell)
        code, out = rig3.run()
        prev_vk = rig3.root(f'{state}/prev{vk_dest}')
        check(code == 0 and seed_vk.is_symlink() and prev_vk.is_symlink(),
              f'{tag}: seed link: the seed\'s Vulkan link is taken over, its snapshot kept in prev/\n{out}')
        check(len(no_vk) == len(app2) - 2, 'seed link: both Vulkan rows (app-library file, addons link) dropped')
        stage.sync_tree(rig3.tmp / 'stage', without_vk)
        code, out = rig3.run('--live')
        check(code == 0 and not seed_vk.exists() and not seed_vk.is_symlink() and
              not rig3.root(f'{app}/Contents/MacOS/libvulkan_freedreno.dylib').exists() and
              out.count('retired from the staged bundle') == 2 and 'the file it had replaced is back' not in out,
              f'{tag}: seed link: a Vulkan row dropped from the still-shipped bundles is retired, not put back\n{out}')
        check(rig3.root(f'{base}/Contents/MacOS/NativeAdrenoMetal').is_symlink() and prev_vk.is_symlink() and
              os.readlink(prev_vk) == f'{view}/Contents/MacOS/libvulkan_freedreno.dylib',
              f'{tag}: seed link: the plugin link stays, the seed link\'s snapshot stays in prev/ for rollback')
        code, out = rig3.run('--check')
        check(code == 0, f'{tag}: seed link: --check passes after the retirement\n{out}')

        stage.sync_tree(rig3.tmp / 'stage', empty)
        code, out = rig3.run('--live')
        check(code == 0 and seed_vk.is_symlink() and os.readlink(seed_vk) == vk_target and
              not os.path.lexists(prev_vk) and not rig3.root(f'{state}/prev-sha256{vk_dest}').exists() and
              rig3.root(f'{state}/receipt.tsv').read_bytes() == b'',
              f'{tag}: dropping the rest of the bundle restores the partially retired seed link and consumes its snapshot\n{out}')

        for locale in ('zh_HK.Big5HKSCS', 'kk_KZ.PT154'):
            if locale not in locales:
                continue
            localized, seed_vk = seed_bundle(tmp / f'{tag}-{locale}', shell)
            adopted, _ = localized.run()
            stage.sync_tree(localized.tmp / 'stage', without_vk)
            localized.env['LC_ALL'] = locale
            code, out = localized.run('--live')
            check(adopted == code == 0 and not os.path.lexists(seed_vk) and
                  localized.root(f'{state}/prev{vk_dest}').is_symlink(),
                  f'{tag}: {locale}: a still-staged bundle keeps the seed Vulkan link retired\n{out}')

        raced, seed_vk = seed_bundle(tmp / f'{tag}-stage-swap', shell)
        adopted, _ = raced.run()
        active = raced.tmp / 'stage'
        incoming = raced.tmp / 'incoming'
        stage.sync_tree(incoming, empty)
        # Try publishing the empty stage after the final policy preflight read.
        # The publisher uses its own lock descriptor, just as apply-update.sh does.
        write(raced.tmp / 'bin/awk', r'''#!/bin/sh
/usr/bin/awk "$@"
status=$?
if [ "${4:-}" = unit=piano-swap-vm ] && [ -d "$INCOMING" ]; then
    /usr/bin/lockf -kns -t 0 "$PIANO_USERLAND_ROOT/private/var/db/piano-userland/install.lock" \
        /bin/sh -c 'mv "$1" "$1.prev" && mv "$2" "$1"' sh "$ACTIVE" "$INCOMING"
    printf '%s\n' "$?" > "$ACTIVE.swap-status"
fi
exit "$status"
''', 0o755)
        raced.env.update(ACTIVE=str(active), INCOMING=str(incoming))
        preflight_code, out = raced.run()
        code = preflight_code
        attempt = active.with_suffix('.swap-status')
        swap_status = attempt.read_text().strip() if attempt.is_file() else ''
        if swap_status == '75':
            active.rename(active.with_suffix('.prev'))
            incoming.rename(active)
            code, out = raced.run()
        check(adopted == preflight_code == code == 0 and swap_status in ('0', '75') and seed_vk.is_symlink() and
              os.readlink(seed_vk) == vk_target and raced.root(f'{state}/receipt.tsv').read_bytes() == b'',
              f'{tag}: a stage swap at preflight cannot make whole-bundle rollback discard the seed link\n{out}')


def pmset_tests(tmp):
    """Seed unclaimed AC timers and Power Nap off on battery once, and leave the rest of battery power alone."""
    print('3. pmset defaults')
    script = HERE / 'piano-pmset-defaults.sh'
    for shell in SHELLS:
        tag = Path(shell).name

        def rig(custom, refuse=None):
            base = tmp / f'pm-{tag}'
            shutil.rmtree(base, ignore_errors=True)
            write(base / 'bin/pmset', PMSET, 0o755)
            write(base / 'bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
            write(base / 'custom', custom)
            env = {**os.environ, 'PATH': f'{base / "bin"}:{os.environ["PATH"]}', 'PIANO_USERLAND_ROOT': str(base / 'root'),
                   'PMSET_CUSTOM': str(base / 'custom'), 'PMSET_CALLS': str(base / 'calls')}
            if refuse:
                env['PMSET_REFUSE'] = refuse
            return base, env

        def run(base, env):
            (base / 'calls').write_text('')
            r = sh([shell, str(script)], timeout=120, env=env, capture_output=True, text=True)
            return r.returncode, r.stdout, [c for c in (base / 'calls').read_text().splitlines() if not c.startswith('-g')]

        def mark(base):   # the state file's lines
            f = base / 'root/private/var/db/piano-userland/pmset-defaults'
            return f.read_text().splitlines() if f.exists() else []

        def owner(*args):   # a pmset call of the owner's (or of the script's earlier version), through the stand-in
            sh([str(args[0] / 'bin/pmset'), *args[2:]], timeout=60, env=args[1], check=True)

        def logged(out):
            return [l for l in out.splitlines() if l.strip()]

        def prefs(base, source, key):
            r = sh(['plutil', '-extract', f'{source}.{key}', 'raw', '-o', '-',
                    str(base / 'root/Library/Preferences/com.apple.PowerManagement.plist')], timeout=60, capture_output=True, text=True)
            return r.stdout.strip() if r.returncode == 0 else None

        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        code, out, calls = run(base, env)
        check(code == 0 and calls == AC_SET + NAP_SET, f'{tag}: the AC timers, then Power Nap on battery, in order\n{calls}')
        check(prefs(base, 'Battery Power', 'System Sleep Timer') is None and prefs(base, 'Battery Power', 'Display Sleep Timer') is None and
              prefs(base, 'AC Power', 'System Sleep Timer') == '0' and prefs(base, 'AC Power', 'Display Sleep Timer') == '15',
              f'{tag}: powerd\'s settings hold the timers')
        lines_logged = logged(out)
        check(len(lines_logged) == 2 and all(l.startswith('piano-pmset-defaults: ') for l in lines_logged) and
              'AC Power: set sleep 0 displaysleep 15' in lines_logged[0] and 'Battery Power: set powernap 0' in lines_logged[1],
              f'{tag}: one logged line per source, with the values it set\n{out}')
        state = mark(base)
        check(len(state) == 3 and state[:2] == [NAP_LINE, AC_LINE] and state[2].startswith('prefs '),
              f'{tag}: the state: battery, AC, then the settings\' sum\n{state}')
        code, out, calls = run(base, env)
        check(code == 0 and calls == [] and out == '' and mark(base) == state,
              f'{tag}: once: a second boot calls nothing, logs nothing, writes nothing\n{out}')
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC, refuse='displaysleep')
        code, out, calls = run(base, env)
        check(code == 0 and calls == AC_SET + NAP_SET and 'pmset refused: displaysleep (tried again at the next boot)' in out and
              'displaysleep' not in mark(base)[1], f'{tag}: a key pmset refused is said so and stays out of the state\n{out}')
        del env['PMSET_REFUSE']
        code, out, calls = run(base, env)
        check(code == 0 and calls == ['-c displaysleep 15'] and mark(base)[1] == AC_LINE,
              f'{tag}: ...the next boot writes that key alone\n{calls}')
        code, out, calls = run(base, env)
        check(code == 0 and calls == [] and out == '', f'{tag}: ...and nothing after that')
        base, env = rig(CUSTOM_AC.replace(' displaysleep         10\n', '') + CUSTOM_BATTERY)
        code, out, calls = run(base, env)
        check(calls == ['-c sleep 0'] + NAP_SET and 'left out (not offered here): displaysleep' in out and
              mark(base)[1] == 'ac applied sleep 0 left displaysleep', f'{tag}: a key missing on AC is left out and said so')
        code, out, calls = run(base, env)
        check(calls == [] and out == '', f'{tag}: ...and is not asked for again at the next boot')
        base, env = rig(CUSTOM_BATTERY)
        code, out, calls = run(base, env)
        check(calls == [] and 'AC Power: not offered by pmset yet' in out, f'{tag}: battery alone stays untouched until AC is there')
        write(base / 'custom', CUSTOM_BATTERY + CUSTOM_AC)
        code, out, calls = run(base, env)
        check(calls == AC_SET + NAP_SET and mark(base)[1] == AC_LINE, f'{tag}: AC once it appears\n{calls}')
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        owner(base, env, '-b', 'sleep', '15')
        code, out, calls = run(base, env)
        check(calls == AC_SET + NAP_SET and prefs(base, 'Battery Power', 'System Sleep Timer') == '15',
              f'{tag}: the owner\'s battery timers first: kept, AC and Power Nap set')
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        owner(base, env, '-b', 'powernap', '1')
        code, out, calls = run(base, env)
        check(calls == AC_SET + NAP_SET and prefs(base, 'Battery Power', 'DarkWakeBackgroundTasks') == '0' and mark(base)[0] == NAP_LINE,
              f'{tag}: a Power Nap of 1 in powerd\'s files is macOS\'s default: off, once\n{calls}')
        code, out, calls = run(base, env)
        check(calls == [] and out == '', f'{tag}: ...and not again')
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        run(base, env)
        owner(base, env, '-b', 'powernap', '1')
        code, out, calls = run(base, env)
        check(calls == [] and prefs(base, 'Battery Power', 'DarkWakeBackgroundTasks') == '1', f'{tag}: Power Nap switched on again stays on')
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC, refuse='powernap')
        code, out, calls = run(base, env)
        check(calls == AC_SET + NAP_SET and 'pmset refused: powernap (tried again at the next boot)' in out and mark(base)[0] == AC_LINE,
              f'{tag}: Power Nap refused is said so\n{out}')
        del env['PMSET_REFUSE']
        code, out, calls = run(base, env)
        check(calls == NAP_SET and mark(base)[:2] == [NAP_LINE, AC_LINE], f'{tag}: ...the next boot writes it alone\n{calls}')
        base, env = rig(CUSTOM_AC, refuse='displaysleep')
        run(base, env)
        del env['PMSET_REFUSE']
        owner(base, env, '-c', 'displaysleep', '7')
        write(base / 'custom', CUSTOM_BATTERY + CUSTOM_AC)
        code, out, calls = run(base, env)
        check(calls == NAP_SET and "the owner's timers are set" in out and prefs(base, 'AC Power', 'Display Sleep Timer') == '7',
              f'{tag}: the owner\'s change after a partial run is kept')
        # Only the old AC display timer is eligible for an update.
        for owner_ac in (False, True):
            base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
            for c in OLD_SET:
                owner(base, env, *c.split())
            if owner_ac:
                owner(base, env, '-c', 'displaysleep', '0')   # the owner: never dark on AC
            write(base / 'root/private/var/db/piano-userland/pmset-defaults', OLD_STATE)
            what = 'the owner\'s AC timer is kept' if owner_ac else 'only the AC display timer is written'
            code, out, calls = run(base, env)
            check(code == 0 and calls == ([] if owner_ac else ['-c displaysleep 15']) and
                  prefs(base, 'Battery Power', 'Display Sleep Timer') == '2' and
                  prefs(base, 'AC Power', 'Display Sleep Timer') == ('0' if owner_ac else '15'),
                  f'{tag}: the update from the old display timers: {what}\n{calls}')
            check(prefs(base, 'Battery Power', 'System Sleep Timer') == '5' and prefs(base, 'AC Power', 'System Sleep Timer') == '0',
                  f'{tag}: the update from the old display timers: the system sleep timers are not written')
            state = mark(base)
            check(len(state) == 3 and state[0] == OLD_STATE.splitlines()[0] and
                  state[1] == ("ac skipped the owner's AC Power timers were there first" if owner_ac else AC_LINE) and
                  state[2].startswith('prefs '),
                  f'{tag}: the update from the old display timers: the old battery line stays, AC state\n{state}')
            lines_logged = logged(out)
            check(len(lines_logged) == 1 and ('AC Power: the owner\'s timers are set: left as they are' in lines_logged[0] if owner_ac else
                  'AC Power: set displaysleep 15 (already sleep 0)' in lines_logged[0]),
                  f'{tag}: the update from the old display timers: one logged line\n{out}')
            code, out, calls = run(base, env)
            check(code == 0 and calls == [] and out == '' and mark(base) == state,
                  f'{tag}: the update from the old display timers: idempotent from then on\n{out}')
        # The old script appended a line per run: its state file is folded to one line per key, nothing written.
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        for c in AC_SET:
            owner(base, env, *c.split())
        write(base / 'root/private/var/db/piano-userland/pmset-defaults', f'prefs aaa\n{AC_LINE}\nprefs bbb\n{AC_LINE}\nprefs ccc\n')
        code, out, calls = run(base, env)
        check(code == 0 and calls == NAP_SET and mark(base)[:2] == [NAP_LINE, AC_LINE] and len(mark(base)) == 3,
              f'{tag}: the old script\'s appended state is folded to one line per key, only Power Nap written')


KEYBOARDS = ('20555-6900-0', '20564-6900-0', '20565-6900-0', '4178-6900-0')


def keyboard_tests(tmp):
    print('3b. keyboard types')
    script = HERE / 'piano-keyboard-type.sh'
    # under /tmp: this Mac's cfprefsd accepts a write to a path in the per-user temporary directory (/var/folders) and drops it
    tmp = Path(tempfile.mkdtemp(prefix='userland-kb-', dir='/tmp'))
    for shell in SHELLS:
        tag = Path(shell).name
        case = 0

        def rig(plist=None):
            nonlocal case
            case += 1   # a fresh path per case: cfprefsd caches a domain by its path
            base = tmp / f'kb-{tag}-{case}'
            write(base / 'bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
            prefs = base / 'root/Library/Preferences/com.apple.keyboardtype.plist'
            prefs.parent.mkdir(parents=True)
            if plist is not None:
                prefs.write_bytes(plistlib.dumps(plist))
            env = {**os.environ, 'PATH': f'{base / "bin"}:{os.environ["PATH"]}', 'PIANO_USERLAND_ROOT': str(base / 'root')}
            return prefs, env

        def run(env):
            r = sh([shell, str(script)], timeout=120, env=env, capture_output=True, text=True)
            return r.returncode, r.stdout

        def types(prefs):
            r = sh(['defaults', 'read', str(prefs.with_suffix('')), 'keyboardtype'], timeout=60, capture_output=True, text=True)
            return dict(re.findall(r'"?([0-9-]+)"? = ([0-9]+);', r.stdout)) if r.returncode == 0 else None

        prefs, env = rig()
        code, out = run(env)
        check(code == 0 and types(prefs) == {k: '40' for k in KEYBOARDS} and 'added ' + ' '.join(KEYBOARDS) in out,
              f'{tag}: no file: the four keyboards added as 40 (ANSI)')
        before = types(prefs)
        code, out = run(env)
        check(code == 0 and 'all four keyboards known already' in out and types(prefs) == before, f'{tag}: the second run changes nothing')
        prefs, env = rig({'keyboardtype': {'1452-591-0': 41, '20555-6900-0': 43}, 'other': 'kept'})
        code, out = run(env)
        got = types(prefs)
        check(code == 0 and got == {'1452-591-0': '41', '20555-6900-0': '43', **{k: '40' for k in KEYBOARDS[1:]}} and
              'already known: 20555-6900-0' in out, f'{tag}: the owner\'s other keyboard and own type for the cover kept, three added')
        r = sh(['defaults', 'read', str(prefs.with_suffix('')), 'other'], timeout=60, capture_output=True, text=True)
        check(r.stdout.strip() == 'kept', f'{tag}: every other key of the file kept')
        prefs, env = rig({'keyboardtype': 'not a dictionary'})
        original = prefs.read_bytes()
        code, out = run(env)
        check(code == 1 and 'could not be added' in out and prefs.read_bytes() == original, f'{tag}: a non-dictionary refused, file unchanged')
        prefs, env = rig()
        shutil.rmtree(prefs.parent)
        code, out = run(env)
        check(code == 1 and 'nothing written' in out and not prefs.exists(), f'{tag}: no Library/Preferences: refused, nothing written')
    shutil.rmtree(tmp, ignore_errors=True)


# ---- 4-7: trust cache, cdhash, seed, live ------------------------------------------------------------------------------------

def btm_tests(tmp):
    script = '/usr/local/libexec/tool'
    for shebang, expected in [(b'#!/bin/sh', True), (b'#!/bin/bash', False), (b'', False)]:
        job = {'ProgramArguments': ['/bin/sh', script, '--run', 'a b']}
        check(stage.name_script(job, {script: shebang}) == expected and
              job['ProgramArguments'] == ([] if expected else ['/bin/sh']) + [script, '--run', 'a b'],
              f'name only directly executable scripts with the same interpreter: {shebang}')


def trust_cache(hash_lists):
    """A trust cache bundle of version 2 modules, one per list of 20-byte hashes."""
    modules = [struct.pack('<I16sI', 2, bytes([i + 1]) * 16, len(hs)) + b''.join(h + bytes([2, 0, 0, 0]) for h in sorted(hs))
               for i, hs in enumerate(hash_lists)]
    offsets, cursor = [], 4 + 4 * len(modules)
    for m in modules:
        offsets.append(cursor)
        cursor += len(m)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def hashes_of(data, tmp):
    p = write(tmp / 'tc.bin', data)
    import common
    return common.trust_hashes(p)


def module_count(data):
    return struct.unpack_from('<I', data)[0]


def trust_tests(tmp):
    print('4. trust cache')
    a, b, c = (bytes([x]) * 20 for x in (0xaa, 0xbb, 0xcc))
    base = trust_cache([[a]])
    out, added = stage.add_trust(base, [c.hex(), b.hex()])
    check(module_count(out) == 2 and added == [b.hex(), c.hex()] and hashes_of(out, tmp) == {a, b, c}, 'the missing CDHashes as one module, sorted')
    first = struct.unpack_from('<I', out, 4)[0]
    check(out[first + 24:first + 44] == b and out.endswith(base[8:]), 'the new module first, the input\'s modules kept as they were')
    again, added = stage.add_trust(out, [b.hex(), c.hex()])
    check(again == out and added == [], 'all there: the input byte for byte, nothing added')
    d = bytes([0xdd]) * 20
    some, added = stage.add_trust(out, [a.hex(), d.hex()])
    check(added == [d.hex()] and module_count(some) == 3, 'only what is missing is added')

    base39 = trust_cache([[a]] * 39)
    full, _ = stage.add_trust(base39, [b.hex()])
    merged, added = stage.add_trust(full, [c.hex()])
    check(module_count(merged) == 40 and added == [c.hex()] and merged.endswith(base39[160:])
          and hashes_of(merged, tmp) == {a, b, c}, '40-module release merges into its own module, preserving all pinned base bytes')
    check(refused(stage.add_trust, trust_cache([[a]] * 40), [c.hex()], match='reproducible Piano'),
          'a full cache with an unfamiliar first module is refused')

    # --trust-rekey-release: a full cache whose first module an earlier set re-keyed (r5u9r-b, v3nam) merges into that module only
    full40 = trust_cache([[a, b]] + [[a]] * 39)
    parts = lambda blob: [blob[o:e] for o, e in zip(struct.unpack_from('<40I', blob, 4), [*struct.unpack_from('<40I', blob, 4)[1:], len(blob)])]
    merged, added = stage.add_trust(full40, [c.hex(), a.hex()], rekey_release=True)
    check(module_count(merged) == 40 and added == [c.hex()] and hashes_of(merged, tmp) == {a, b, c}
          and parts(merged)[1:] == parts(full40)[1:] and parts(merged)[0][:4] == parts(full40)[0][:4]
          and parts(merged)[0][4:20] != parts(full40)[0][4:20],
          'a re-keyed release module takes the new CDHashes: modules 1..39 byte for byte, a new identity, nothing dropped')
    check(stage.add_trust(full40, [c.hex()], rekey_release=True)[0] == merged, 'the re-keyed merge is deterministic (same input, same bytes)')
    check(stage.add_trust(merged, [c.hex(), b.hex()], rekey_release=True) == (merged, []), 'all there: the input byte for byte')
    check(refused(stage.add_trust, full40, [c.hex()], match='--trust-rekey-release'), 'without the flag the same cache is still refused, and the message names it')
    first = parts(full40)[0]
    swapped = first[:24] + first[48:72] + first[24:48]
    unsorted_cache = full40[:struct.unpack_from('<I', full40, 4)[0]] + swapped + b''.join(parts(full40)[1:])
    check(refused(stage.add_trust, unsorted_cache, [c.hex()], True, match='sorted'), 'an unsorted first module is refused even with the flag')
    vendor = trust_cache([[a, b]] + [[a]] * 38 + [[b]])
    check(parts(stage.add_trust(vendor, [c.hex()], rekey_release=True)[0])[-1] == parts(vendor)[-1], 'the last vendor module is untouched')


def build_c(tmp, name, text):
    src = write(tmp / f'{name}.c', text)
    out = tmp / name
    sh(['xcrun', 'clang', '-arch', 'arm64', '-mmacosx-version-min=14.0', '-O2', str(src), '-o', str(out)], timeout=300, check=True)
    return out


def cdhash_tests(tmp):
    print('5. cdhash')
    exe = build_c(tmp, 'hello', '#include <stdio.h>\nint main(void) { puts("hello"); return 0; }\n')
    info = sh(['codesign', '-dvvv', str(exe)], timeout=60, capture_output=True, text=True).stderr
    want = re.search(r'^CDHash=([0-9a-f]+)', info, re.M).group(1)
    check(stage.soft_metal().cdhash(exe).hex() == want, f'cdhash = codesign\'s CDHash ({want[:16]}), linker-signed ad hoc')
    check(stage.soft_metal().cdhash(write(tmp / 'script.sh', '#!/bin/sh\n')) is None, 'a script has no CDHash')


def fat_cdhash_tests(tmp):
    """5b. a fat Mach-O: EVERY slice's CDHash derived from the staged bytes (macho_cdhash per slice), and the emitted trust cache
    follows a re-sign of either slice — a carried (stale) pin can never ship."""
    print('5b. fat slice cdhash')
    text = '#include <stdio.h>\nint main(void) { puts("hello"); return 0; }\n'
    src = write(tmp / 'hello.c', text)
    dest = '/usr/local/libexec/piano-fat-test'
    thin = {}
    for arch in ('arm64', 'arm64e'):
        out = tmp / f'hello.{arch}'
        sh(['xcrun', 'clang', '-arch', arch, '-mmacosx-version-min=14.0', '-O2', str(src), '-o', str(out)], timeout=300, check=True)
        thin[arch] = out
    fat = tmp / 'hello.fat'
    sh(['xcrun', 'lipo', '-create', *[str(p) for p in thin.values()], '-output', str(fat)], timeout=60, check=True)
    sh(['codesign', '--force', '--sign', '-', str(fat)], timeout=60, check=True)
    data = fat.read_bytes()
    slices = stage.fat_slices(data)
    check([name for name, _ in slices] == ['arm64', 'arm64e'] and all(b[:4] == b'\xcf\xfa\xed\xfe' for _, b in slices),
          'fat_slices: both slices, in the file\'s order, each a thin Mach-O')
    hashes = stage.fat_cdhashes(dest, data)
    check(sorted(hashes) == ['arm64', 'arm64e'], f'fat_cdhashes: every slice derived ({", ".join(sorted(hashes))})')
    for arch in ('arm64', 'arm64e'):
        t = tmp / f'x.{arch}'
        sh(['xcrun', 'lipo', '-thin', arch, str(fat), '-output', str(t)], timeout=60, check=True)
        check(stage.soft_metal().cdhash(t).hex() == hashes[arch],
              f'the {arch} slice\'s CDHash = that thin file\'s ({hashes[arch][:16]})')
    base = trust_cache([[bytes([0x11]) * 20]])
    out, added = stage.add_trust(base, [*hashes.values()])
    check(added == sorted(hashes.values(), key=bytes.fromhex) and
          hashes_of(out, tmp) == {bytes([0x11]) * 20, *(bytes.fromhex(h) for h in hashes.values())},
          'the emitted trust cache carries both derived slice CDHashes')
    # the drift the c17 line shipped: the arm64 slice re-signed slice-wise (a new CD identifier), arm64e kept its old seal
    fat2 = tmp / 'hello.resigned.fat'
    resign, keep = tmp / 'resign.arm64', tmp / 'keep.arm64e'
    shutil.copyfile(fat, fat2)
    sh(['xcrun', 'lipo', '-thin', 'arm64', str(fat2), '-output', str(resign)], timeout=60, check=True)
    sh(['xcrun', 'lipo', '-thin', 'arm64e', str(fat2), '-output', str(keep)], timeout=60, check=True)
    sh(['codesign', '--force', '--sign', '-', '--identifier', 'fat-test-resigned', str(resign)], timeout=60, check=True)
    sh(['xcrun', 'lipo', '-create', str(resign), str(keep), '-output', str(fat2)], timeout=60, check=True)
    re_signed = stage.fat_cdhashes(dest, fat2.read_bytes())
    check(re_signed['arm64'] != hashes['arm64'] and re_signed['arm64e'] == hashes['arm64e'],
          'a re-sign of the arm64 slice alone moves exactly that slice\'s CDHash')
    out2, added2 = stage.add_trust(base, [*re_signed.values()])
    check(re_signed['arm64'] in added2 and
          hashes_of(out2, tmp) == {bytes([0x11]) * 20, *(bytes.fromhex(h) for h in re_signed.values())},
          'the re-signed staged file: the emitted cache carries its new arm64 CDHash')
    check(bytes.fromhex(hashes['arm64']) not in hashes_of(out2, tmp), 'the stale arm64 pin never ships')
    out3, added3 = stage.add_trust(out, [*re_signed.values()])
    check(added3 == [re_signed['arm64']] and module_count(out3) == 3,
          'a rebuild over the old bundle adds exactly the moved slice (the arm64e pin still valid)')


@contextlib.contextmanager
def attached(raw, readonly=False):
    """RAW (a bare APFS container image) attached and its volume mounted by hdiutil alone, read-only when asked; yields the mount
    point. No diskutil: its mount hung for ten minutes plus on this Mac on 2026-11-14 while hdiutil answered; the old two-step
    (hdiutil -nomount + diskutil mount of ssm.data_volume) is one hdiutil step now."""
    mount = Path(tempfile.mkdtemp(prefix='mnt-', dir=raw.parent))
    # hdiutil answers the mount point through its realpath (/private/var/folders/... where tempfile.mkdtemp gave /var/folders/...;
    # confirmed on the host 2026-11-14: attaching /tmp/... reports mount-point /private/tmp/...). Compare that form.
    mount_real = str(mount.resolve())
    attached = plistlib.loads(sh(['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nobrowse', '-mountpoint',
                                  str(mount), '-plist'] + (['-readonly'] if readonly else []) + [str(raw)], timeout=300, check=True,
                                 capture_output=True).stdout)['system-entities']
    whole = min((e['dev-entry'] for e in attached), key=lambda d: (len(d), d))   # the image's disk, before its synthesized container
    detached = False
    try:
        if not any(e.get('mount-point') == mount_real for e in attached):   # attached but nothing mounted here: say so, don't read air
            raise SystemExit(f'{raw.name}: hdiutil attached it but mounted no volume at {mount} '
                             f'(entities: {", ".join(e["dev-entry"] for e in attached)})')
        try:
            yield mount
        finally:
            import time
            for attempt in range(6):
                res = sh(['hdiutil', 'detach', whole], timeout=120, check=False, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                if res.returncode == 0:
                    detached = True
                    break
                if attempt < 5:
                    time.sleep(0.5)
            if not detached:
                raise subprocess.CalledProcessError(res.returncode, res.args, stderr=res.stderr)
    finally:
        if not detached:   # the refusal above, or a failed detach: force the image off so nothing is left attached
            sh(['hdiutil', 'detach', '-force', whole], timeout=120, check=False, stdout=subprocess.DEVNULL)
        shutil.rmtree(mount, ignore_errors=True)


def unpack(seed, raw):
    logical, extents = stage.soft_metal().packed_ramdisk.regions(seed.read_bytes())
    with raw.open('wb') as h:
        h.truncate(logical)
        for offset, data in extents:
            h.seek(offset)
            h.write(data)
    return raw


BOOT_SCRIPT = 'sleep 0; sh /private/var/settime.sh; while :; do log show --last 25s 2>/dev/null; sleep 20; done'


def make_seed(tmp):
    """A 64 MiB APFS volume named Data (hdiutil), with a boot job like the seed's (settime.sh, then an endless loop) and a stale file
    in the staging directory, packed as DBRDISK1."""
    ssm = stage.soft_metal()
    tmp.mkdir(parents=True, exist_ok=True)
    sh(['hdiutil', 'create', '-size', '64m', '-layout', 'NONE', '-fs', 'APFS', '-volname', 'Data', str(tmp / 'data.dmg')],
       timeout=300, check=True, stdout=subprocess.DEVNULL)
    sh(['hdiutil', 'convert', str(tmp / 'data.dmg'), '-format', 'UDTO', '-o', str(tmp / 'data')], timeout=300, check=True,
       stdout=subprocess.DEVNULL)
    raw = tmp / 'data.cdr'
    with attached(raw) as mnt:
        write(mnt / ssm.BOOT_JOB, plistlib.dumps({'Label': Path(ssm.BOOT_JOB).stem, 'ProgramArguments': ['/bin/sh', '-c', BOOT_SCRIPT],
                                                  'RunAtLoad': True}, fmt=plistlib.FMT_XML))
        write(mnt / 'private/var/settime.sh', 'exit 0\n')
        write(mnt / 'private/var/piano/userland/files/old/stale', 'from an earlier userland\n')
        write(mnt / 'Library/GPUBundles/T.bundle/Contents/MacOS/T', b'the old plugin', 0o755)
        write(mnt / 'Library/GPUBundles/T.bundle/Contents/MacOS/retained.dylib', b'the unchanged backend', 0o755)
    seed = tmp / 'seed/scratch-data.img'
    seed.parent.mkdir()
    ssm.packed_ramdisk.pack(raw, seed)
    raw.unlink()
    (tmp / 'data.dmg').unlink()
    return seed


def test_manifest(tmp):
    tool = write(tmp / 'src/tool.c', '#include <stdio.h>\nint main(void) { puts("tool"); return 0; }\n')
    daemon = write(tmp / 'src/com.test.tool.plist', job_plist('com.test.tool', ['/usr/local/libexec/tool'], KeepAlive=True).decode())
    script = write(tmp / 'src/helper.sh', '#!/bin/sh\necho helper\n', 0o755)
    helper = write(tmp / 'src/com.test.helper.plist', job_plist('com.test.helper', ['/bin/sh', '/usr/local/libexec/helper']).decode())
    text = BASE + unit_toml('tool', [{'source': str(tool), 'build': 'cc', 'dest': '/usr/local/libexec/tool', 'mode': '0755'},
                                     {'source': str(daemon), 'dest': '/Library/LaunchDaemons/com.test.tool.plist', 'mode': '0644'}]) \
        + unit_toml('helper', [{'source': str(script), 'dest': '/usr/local/libexec/helper', 'mode': '0755'},
                               {'source': str(helper), 'dest': '/Library/LaunchDaemons/com.test.helper.plist', 'mode': '0644'}],
                    default_on=False) \
        + unit_toml('cli', [{'source': str(tool), 'build': 'cc', 'dest': '/usr/local/bin/tool2', 'mode': '0755'}])
    return write(tmp / 'userland.toml', text)


def stage_run(*args, env=None):
    environment = {k: v for k, v in os.environ.items() if not k.startswith('PIANO_GPU_ADDON')}
    environment['PIANO_NPU_RUNTIME'] = 'off'   # a firmware/npu on this host is part 7c's business, never another part's
    environment.pop('PIANO_RECOGNIZEME_DIR', None)
    environment.update(env or {})
    r = sh([sys.executable, str(HERE / 'stage.py'), *map(str, args)], timeout=720, capture_output=True, text=True, env=environment)
    return r.returncode, r.stdout + r.stderr


def addon_tests(tmp):
    """PIANO_GPU_ADDON (gpu/safari1): the seed's own plugin cloned to /private/var/ngpu/addons/<name>.bundle, the view's source for
    sheng-gpu-addon=1; copy keeps /Library/GPUBundles, move removes it; a Mach-O outside the trust cache, move against a staged
    --gpu-bundle, a bad mode and a live layer are refused."""
    print('6b. GPU addon (PIANO_GPU_ADDON, a 64 MiB APFS image)')
    seed = make_seed(tmp)
    manifest = test_manifest(tmp)
    trust = write(tmp / 'seed/kernel.macho.trustcache', trust_cache([[bytes([0x11]) * 20]]))
    bundle = tmp / 'T.bundle'
    write(bundle / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    exe = build_c(tmp, 'T', '#include <stdio.h>\nint main(void) { puts("plugin"); return 0; }\n')
    write(bundle / 'Contents/MacOS/T', exe.read_bytes(), 0o755)
    want_cd = stage.soft_metal().cdhash(bundle / 'Contents/MacOS/T').hex()
    base = tmp / 'out/base'   # a seed whose /Library/GPUBundles/T.bundle holds a trusted Mach-O, as the recipe seed holds the plugin
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', base, '--gpu-bundle', bundle)
    check(code == 0, 'the base seed with a trusted plugin' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code:
        return
    seed_a, trust_a = base / 'scratch-data.img', base / 'kernel.macho.trustcache'
    copy = tmp / 'out/copy'
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', copy,
                           env={'PIANO_GPU_ADDON': 'copy', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code == 0 and 'seed GPU addon (copy): /private/var/ngpu/addons/T.bundle' in text,
          'copy: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        rec = json.loads((copy / 'userland.json').read_text())['seed_gpu_addon']
        with attached(unpack(copy / 'scratch-data.img', tmp / 'copy.raw'), readonly=True) as mnt:
            view, kept = mnt / 'private/var/ngpu/addons/T.bundle', mnt / 'Library/GPUBundles/T.bundle'
            same = all((view / f).read_bytes() == (kept / f).read_bytes() for f in ('Contents/Info.plist', 'Contents/MacOS/T',
                                                                                  'Contents/MacOS/retained.dylib'))
            check(same and os.access(view / 'Contents/MacOS/T', os.X_OK), 'copy: the addon holds the seed plugin\'s bytes and modes')
            names = set(sh(['xattr', str(view)], timeout=30, capture_output=True, text=True).stdout.split())
            check(names <= {'com.apple.provenance'}, f'copy: no xattrs carried but the build Mac\'s provenance tag ({sorted(names)})')
            check(oct((mnt / 'private/var/ngpu/addons').stat().st_mode & 0o777) == '0o755', 'copy: the addons directory 0755')
        check(rec['mode'] == 'copy' and rec['gpu_bundles_copy_kept'] and rec['boot_arg'] == 'sheng-gpu-addon=1' and
              {f['path']: f['cdhash'] for f in rec['files']}.get('Contents/MacOS/T') == want_cd,
              'copy: the record names the mode, the boot argument and the Mach-O\'s CDHash')
    move = tmp / 'out/move'
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', move,
                           env={'PIANO_GPU_ADDON': 'move', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code == 0, 'move: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        with attached(unpack(move / 'scratch-data.img', tmp / 'move.raw'), readonly=True) as mnt:
            check((mnt / 'private/var/ngpu/addons/T.bundle/Contents/MacOS/T').read_bytes() == exe.read_bytes() and
                  not (mnt / 'Library/GPUBundles/T.bundle').exists(), 'move: the addon present, /Library/GPUBundles/T.bundle gone')
    app = tmp / 'out/app'   # LT-B3: PIANO_GPU_ADDON_PLACE=app (kernel 0074's App cryptex view)
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', app,
                           env={'PIANO_GPU_ADDON': 'move', 'PIANO_GPU_ADDON_NAME': 'T', 'PIANO_GPU_ADDON_PLACE': 'app'})
    check(code == 0, 'app place: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        rec = json.loads((app / 'userland.json').read_text())['seed_gpu_addon']
        with attached(unpack(app / 'scratch-data.img', tmp / 'app.raw'), readonly=True) as mnt:
            real = mnt / 'private/var/ngpu/app-library/Frameworks/T.bundle'
            link = mnt / 'private/var/ngpu/addons/T.bundle'
            check((real / 'Contents/MacOS/T').read_bytes() == exe.read_bytes() and os.access(real / 'Contents/MacOS/T', os.X_OK),
                  'app place: the real bundle in app-library/Frameworks with the seed plugin\'s bytes')
            check(link.is_symlink() and os.readlink(link) == '/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/T.bundle',
                  'app place: the addons entry is the absolute symlink into the App cryptex view')
            check(all(oct(d.stat().st_mode & 0o777) == '0o755' for d in (real.parent, real.parent.parent, link.parent)),
                  'app place: app-library, Frameworks and addons are 0755')
            check(not (mnt / 'Library/GPUBundles/T.bundle').exists(), 'app place + move: /Library/GPUBundles/T.bundle gone')
        check(rec['place'] == 'app' and rec['real'] == '/private/var/ngpu/app-library/Frameworks/T.bundle' and
              {f['path']: f['cdhash'] for f in rec['files']}.get('Contents/MacOS/T') == want_cd, 'app place: the record')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/badplace',
                           env={'PIANO_GPU_ADDON': 'copy', 'PIANO_GPU_ADDON_NAME': 'T', 'PIANO_GPU_ADDON_PLACE': 'x'})
    check(code != 0 and 'sle, app, app2 or view3' in text, 'PIANO_GPU_ADDON_PLACE=x: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/move2', '--gpu-bundle',
                           bundle, env={'PIANO_GPU_ADDON': 'move', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code != 0 and 'would put /Library/GPUBundles/T.bundle back' in text, 'move with a staged --gpu-bundle of that name: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust, '--out', tmp / 'out/untrusted',
                           env={'PIANO_GPU_ADDON': 'copy', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code != 0 and 'not in the trust cache' in text, 'a plugin Mach-O outside the trust cache: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/bad',
                           env={'PIANO_GPU_ADDON': 'yes'})
    check(code != 0 and 'copy or move' in text, 'PIANO_GPU_ADDON=yes: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/none',
                           env={'PIANO_GPU_ADDON': 'copy'})
    check(code != 0 and 'no /Library/GPUBundles/NativeAdrenoMetal6.bundle' in text, 'the default name without that plugin: refused')
    code, text = stage_run('--manifest', manifest, '--live', tmp / 'out/live', env={'PIANO_GPU_ADDON': 'copy'})
    check(code != 0 and 'seed-only' in text, 'a live layer with PIANO_GPU_ADDON: refused')
    unset = tmp / 'out/unset'
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', unset)
    rec = json.loads((unset / 'userland.json').read_text()) if code == 0 else {}
    check(code == 0 and 'seed_gpu_addon' not in rec and 'seed GPU addon' not in text, 'unset: no addon, no record entry')


def seed_bootstrap_tests(tmp):
    ssm = stage.soft_metal()
    tmp.mkdir()
    job = tmp / stage.SEED_BOOTSTRAP
    command = 'sh /private/var/piano/userland/install.sh --boot'
    state = {}

    with patch.object(stage, 'sh', return_value=subprocess.CompletedProcess([], 0)):
        script, changed = stage.seed_boot_job(tmp, ssm.BOOT_JOB, command, ssm.SETTIME, desktop=True, record=state)
    spec = plistlib.loads(job.read_bytes())
    check(changed and script == command and spec['RunAtLoad'] and spec['Label'] == job.stem and
          spec['ProgramArguments'] == ['/bin/sh', '-c', command] and job.stat().st_mode & 0o777 == 0o644 and
          state.get('bootstrap_ownership') == stage.SEED_BOOTSTRAP, 'blank desktop seed stages a bootstrap for root ownership')
    entities = plistlib.dumps({'system-entities': [{'dev-entry': '/dev/testseed', 'mount-point': str(tmp.resolve())}]})
    with patch.object(stage, 'sh', side_effect=[subprocess.CompletedProcess([], 0, stdout=entities),
                                             subprocess.CompletedProcess([], 1), subprocess.CompletedProcess([], 0)]) as calls:
        denied = refused(lambda: stage.seed_ownership(tmp / 'copy.raw', tmp, camera=False, plists=[state['bootstrap_ownership']]),
                         match='Noninteractive sudo is required')
    check(denied and [call.args[0][:2] for call in calls.call_args_list]
          == [['hdiutil', 'attach'], ['sudo', '-n'], ['hdiutil', 'detach']],
          'seed bootstrap permission failure detaches the copy')


def seed_tests(tmp):
    print('6. seed (hdiutil, a 64 MiB APFS image)')
    ssm = stage.soft_metal()
    seed = make_seed(tmp)
    manifest = test_manifest(tmp)
    trust = write(tmp / 'seed/kernel.macho.trustcache', trust_cache([[bytes([0x11]) * 20]]))
    seed_sha, trust_sha = sha(seed.read_bytes()), sha(trust.read_bytes())
    out = tmp / 'out/stage'
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', out)
    check(code == 0, 'stage.py stages the test seed' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code:
        return
    record = json.loads((out / 'userland.json').read_text())
    staged = {f['dest']: f for f in record['files']}
    check(set(staged) == {'/usr/local/libexec/tool', '/Library/LaunchDaemons/com.test.tool.plist', '/usr/local/libexec/helper',
                          '/Library/LaunchDaemons/com.test.helper.plist', '/usr/local/bin/tool2'}, 'the record lists the five files')
    cd = {staged['/usr/local/libexec/tool']['cdhash'], staged['/usr/local/bin/tool2']['cdhash']}
    check(None not in cd and len(cd) == 2 and staged['/usr/local/libexec/helper']['cdhash'] is None,
          'two Mach-Os with CDHashes (named as installed: they differ), the script none')
    check({h.hex() for h in hashes_of((out / 'kernel.macho.trustcache').read_bytes(), tmp)} == cd | {'11' * 20} and
          module_count((out / 'kernel.macho.trustcache').read_bytes()) == 2, 'the trust cache: the input module and one with both CDHashes')
    check(sha(seed.read_bytes()) == seed_sha and sha(trust.read_bytes()) == trust_sha, 'the input seed and trust cache are unchanged')
    with attached(unpack(out / 'scratch-data.img', tmp / 'check.raw'), readonly=True) as mnt:
        root = mnt / 'private/var/piano/userland'
        on_volume = {p.relative_to(root).as_posix(): p for p in root.rglob('*') if p.is_file()}
        manifest_tsv = (root / 'manifest.tsv').read_text()
        ok = all(sha(on_volume[f'files/{f["unit"]}/{Path(d).name}'].read_bytes()) == f['sha256'] for d, f in staged.items())
        check(ok, 'every staged file on the volume has the record\'s sha256')
        check(set(on_volume) == {'install.sh', 'manifest.tsv', 'SHA256SUMS', *[f'files/{f["unit"]}/{Path(d).name}' for d, f in staged.items()]},
              'the staging directory holds exactly the plan (the stale file removed)')
        check(oct(on_volume['install.sh'].stat().st_mode & 0o777) == '0o755' and
              oct(on_volume['files/tool/com.test.tool.plist'].stat().st_mode & 0o777) == '0o644', 'modes 755/644 on the volume')
        check(sh(['shasum', '-a', '256', '-c', '-s', 'SHA256SUMS'], timeout=60, cwd=root).returncode == 0, 'SHA256SUMS verifies on the volume')
        helper = plistlib.loads(on_volume['files/helper/com.test.helper.plist'].read_bytes())
        check(helper.get('Disabled') is True and '\nhelper\tdaemon\t0\t' in manifest_tsv, 'the off job: Disabled in its plist, on 0 in manifest.tsv')
        job = plistlib.loads((mnt / ssm.BOOT_JOB).read_bytes())['ProgramArguments'][2]
        check(job == BOOT_SCRIPT.replace('settime.sh;', 'settime.sh; sh /private/var/piano/userland/install.sh --boot;', 1),
              'the boot job: install.sh right after settime.sh, before the endless loop')
        with tempfile.TemporaryDirectory(dir=tmp) as e2e:
            e2e = Path(e2e)
            shutil.copytree(root, e2e / 'stage')
            rig = Rig(e2e, SHELLS[0])
            shutil.rmtree(e2e / 'stage')
            shutil.copytree(root, e2e / 'stage')
            code2, out2 = rig.run()
            check(code2 == 0 and rig.loaded() == {'system/com.test.tool'} and
                  sha(rig.root('/usr/local/libexec/tool').read_bytes()) == staged['/usr/local/libexec/tool']['sha256'],
                  'end to end: install.sh from the output seed installs it (the on job loaded, the off one not)')
    before = {n: sha((out / n).read_bytes()) for n in ('scratch-data.img', 'kernel.macho.trustcache', 'userland.json')}
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', out)
    after = {n: sha((out / n).read_bytes()) for n in before}
    check(code == 0 and 'up to date' in text and before == after, 'the second run: up to date, the outputs byte for byte the same')
    # A first WindowServer can load Metal before the independent boot installer runs.
    # Inspect the real packed APFS output without running install.sh: the loader must already see the new plugin.
    bundle = tmp / 'T.bundle'
    write(bundle / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    write(bundle / 'Contents/MacOS/T', b'#!/bin/sh\necho the fixed plugin\n', 0o755)
    gpu_out = tmp / 'out/gpu'
    code_gpu, text_gpu = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', gpu_out,
                                   '--gpu-bundle', bundle)
    check(code_gpu == 0, 'GPU seed staging succeeds' + ('' if code_gpu == 0 else ':\n' + text_gpu[-2000:]))
    if code_gpu == 0:
        gpu_record = json.loads((gpu_out / 'userland.json').read_text())
        with attached(unpack(gpu_out / 'scratch-data.img', tmp / 'gpu.raw'), readonly=True) as mnt:
            dest = '/Library/GPUBundles/T.bundle/Contents/MacOS/T'
            check((mnt / dest.lstrip('/')).read_bytes() == (bundle / 'Contents/MacOS/T').read_bytes(),
                  'before any boot job: the GPU loader path already holds the fixed executable')
            check((mnt / 'Library/GPUBundles/T.bundle/Contents/MacOS/retained.dylib').read_bytes() == b'the unchanged backend',
                  'a delta bundle retains the base seed backend')
            check(not (mnt / 'usr/local/libexec/tool').exists(), 'ordinary userland still waits for the root installer')
            check(dest in gpu_record['seed_early_files'] and len(gpu_record['seed_early_files']) == 2,
                  'the build record distinguishes preinstalled GPU files')
        check(sha(seed.read_bytes()) == seed_sha, 'preinstalling GPU files leaves the recipe seed unchanged')
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', out, '--force')
    with attached(unpack(out / 'scratch-data.img', tmp / 'check2.raw'), readonly=True) as mnt:
        job = plistlib.loads((mnt / ssm.BOOT_JOB).read_bytes())['ProgramArguments'][2]
        files = {p.relative_to(mnt).as_posix(): sha(p.read_bytes()) for p in (mnt / 'private/var/piano/userland').rglob('*') if p.is_file()}
    record2 = json.loads((out / 'userland.json').read_text())
    check(code == 0 and job.count('install.sh --boot') == 1 and record2['files'] == record['files'] and
          sha((out / 'kernel.macho.trustcache').read_bytes()) == before['kernel.macho.trustcache'],
          f'--force restages: the same files and trust cache, the command once (seed identity {record["outputs"]["seed"]["identity_sha256"][:8]}'
          f' -> {record2["outputs"]["seed"]["identity_sha256"][:8]}: a restage is a new seed)')
    check(len(files) == 8, 'the restaged directory: the same eight files')
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', seed.parent)
    check(code != 0 and 'would overwrite the input' in text and sha(seed.read_bytes()) == seed_sha, '--out over the input seed is refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', tmp / 'out/stage-off', '--on', 'helper',
                           '--off', 'tool')
    rec = json.loads((tmp / 'out/stage-off/userland.json').read_text()) if code == 0 else {'files': []}
    onoff = {f['unit']: f['on'] for f in rec['files']}
    check(code == 0 and onoff.get('helper') is True and onoff.get('tool') is False, '--on/--off override the profile for one build')


def derived_desktop_seed_tests(tmp, trust):
    seed = make_seed(tmp / 'input')
    staged = tmp / 'desktop'
    code, output = stage_run('--desktop-apps', '--seed', seed, '--trust', trust, '--out', staged)
    check(code == 0, 'desktop seed stages all mandatory bundles' + ('' if code == 0 else ':\n' + output[-1500:]))
    if code:
        return
    original = json.loads((staged / 'userland.json').read_text())
    manifest_rows = (row.split('\t') for row in (staged / 'staging/manifest.tsv').read_text().splitlines() if row)
    sealed = next(row[7] for row in manifest_rows if row[8].endswith('/PianoMonitor.app/Contents/Info.plist'))
    payload = write(tmp / 'fixture', 'derived desktop seed fixture\n')
    command = [sys.executable, str(D / 'tooling/k27/stage-boot-run.py'), '--seed', str(staged / 'scratch-data.img'),
               '--trust', str(staged / 'kernel.macho.trustcache')]
    derived = tmp / 'derived'
    result = sh([*command, '--out', str(derived), '--file', f'{payload}:private/var/fixture'],
                capture_output=True, text=True)
    if result.returncode == 0:
        packed = derived / 'scratch-data.img'
        receipt = stage.common.desktop_seed_stage(packed, stage.common.sha(packed))
    else:
        receipt = None
    check(receipt is not None and receipt['manifest_sha256'] == original['desktop_manifest_sha256'],
          'derived desktop seed carries a receipt for its own packed bytes')
    edited = tmp / 'edited'
    result = sh([*command, '--out', str(edited), '--file', f'{payload}:{original["staging"]}/{sealed}'],
                capture_output=True, text=True)
    check(result.returncode != 0 and 'staged file differs from manifest SHA-256' in result.stderr and
          not (edited / 'scratch-data.img').exists(), 'derived seed refuses an altered file of a bundle')


def live_tests(tmp):
    print('7. live update bundle')
    manifest = test_manifest(tmp / 'l')
    installed = write(tmp / 'l/installed.trustcache', trust_cache([[bytes([0x22]) * 20]]))
    code, text = stage_run('--manifest', manifest, '--live', tmp / 'l/live', '--installed-trust', installed)
    check(code == 0, 'stage.py --live' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code:
        return
    report = json.loads((tmp / 'l/live/live.json').read_text())
    check(sorted(report['untrusted']) == ['/usr/local/bin/tool2', '/usr/local/libexec/tool'] and 'NOT in the installed trust cache' in text,
          'the two new Mach-Os are not in the installed trust cache: said so')
    tc = (tmp / 'l/live/kernel.macho.trustcache').read_bytes()
    check(module_count(tc) == 2 and len(hashes_of(tc, tmp)) == 3, 'the ESP trust cache: the installed one plus a module of the new CDHashes')
    first = (tmp / 'l/live/userland-update.tar').read_bytes()
    stage_run('--manifest', manifest, '--live', tmp / 'l/live', '--installed-trust', installed)
    check((tmp / 'l/live/userland-update.tar').read_bytes() == first, 'the archive is the same byte for byte on a second run')
    with tarfile.open(tmp / 'l/live/userland-update.tar') as tar:
        members = tar.getmembers()
        check(all(m.uid == 0 and m.gid == 0 and m.mtime == 0 for m in members), 'archive entries: owner 0:0, time 0')
        tar.extractall(tmp / 'l/x', filter='tar')
    check(sh(['shasum', '-a', '256', '-c', '-s', 'SHA256SUMS'], timeout=60, cwd=tmp / 'l/x/userland').returncode == 0,
          'the extracted archive verifies against its SHA256SUMS')
    apply = (tmp / 'l/live/apply-update.sh').read_text()
    apply_code = '\n'.join(line for line in apply.splitlines() if not line.lstrip().startswith('#'))
    check(sha(first) in apply and 'install.sh --live' in apply_code and "trap '' HUP" in apply_code and 'nohup' not in apply_code,
          'apply-update.sh names the archive and runs install.sh --live detached without /usr/bin/nohup')
    check(all(sh([s, '-n', str(tmp / 'l/live/apply-update.sh')], timeout=30).returncode == 0 for s in SHELLS), 'apply-update.sh parses (sh -n)')
    trusted = write(tmp / 'l/all.trustcache', tc)
    code, text = stage_run('--manifest', manifest, '--live', tmp / 'l/live2', '--installed-trust', trusted)
    check(code == 0 and json.loads((tmp / 'l/live2/live.json').read_text())['untrusted'] == [] and
          not (tmp / 'l/live2/kernel.macho.trustcache').exists(), 'every CDHash trusted: live only, no ESP trust cache')
    print('   (configs/userland.toml: every real unit; piano-rotated\'s build runs PianoAuto\'s host tests)')
    if not (D / 'out/ir/irlib.bin').is_file() and not (D / 'out/ir/irlib-mini.bin').is_file():
        # Piano Remote's staged build script needs an IR library; the public repo does not
        # carry the local irext fixture backups the real and mini builds read (see
        # scripts/ci/self-tests.skip), so stand in synthetic data for this build check.
        (D / 'out/ir').mkdir(parents=True, exist_ok=True)
        (D / 'out/ir/irlib.bin').write_bytes(b'synthetic irlib fixture\n')
    code, text = stage_run('--live', tmp / 'real/live', '--installed-trust', installed, '--no-carry')
    check(code == 0, 'configs/userland.toml --live: every real unit builds and checks' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code == 0:
        real = json.loads((tmp / 'real/live/live.json').read_text())
        machos = {f['dest']: f['cdhash'] for f in real['files'] if f['cdhash']}
        check(set(machos) == {'/usr/local/libexec/pianousb-shell', '/usr/local/libexec/piano-rotated', '/usr/local/bin/piano-torch',
                              '/usr/local/bin/piano-ir',
                              '/usr/local/libexec/piano-wifi-join', '/usr/local/bin/piano-camera-grab',
                              '/usr/local/libexec/piano-camera-activate',
                              '/usr/local/libexec/piano-wifi-supplicant', '/usr/local/bin/piano-camera-default',
                              '/usr/local/bin/piano-camera-runtime', '/usr/local/bin/vtenc-probe', '/usr/local/bin/vdec-probe',
                              '/usr/local/libexec/PianoHelper', '/usr/local/libexec/piano-brightness-sync',
                              '/usr/local/lib/libcdsprpc.dylib',
                              '/usr/local/libexec/piano-fastrpc/piano-fastrpc-hello',
                              '/usr/local/libexec/piano-fastrpc/piano-fastrpc-dspqueue',
                              '/usr/local/libexec/piano-aned-helper',
                              '/usr/local/libexec/piano-ane-cpu', '/usr/local/libexec/piano-ane-dsp',
                              '/usr/local/libexec/piano-login-readiness', '/usr/local/libexec/piano-wifi-controls',
                              '/usr/local/libexec/piano-mic-probe', '/usr/local/libexec/piano-bt-probe', '/usr/local/libexec/piano-keepawake',
                              '/usr/local/bin/piano-vm', '/usr/local/libexec/piano-sleepd', '/usr/local/libexec/piano-power-settings', '/usr/local/libexec/piano-store-apps',
                              '/usr/local/bin/piano-top', '/usr/local/libexec/piano-osk',
                              '/usr/local/libexec/piano-pen-agent', '/usr/local/bin/piano-pen', '/usr/local/bin/piano-pen-pair',
                              '/usr/local/libexec/piano-thermald', '/usr/local/libexec/piano-panel-rate', '/usr/local/bin/boot-switch',
                              '/usr/local/libexec/piano-update/piano-esp-fat', '/usr/local/libexec/piano-biometrickitd',
                              '/usr/local/libexec/piano-update/python/bin/python3',
                              *(f'/usr/local/libexec/piano-update/python/lib/python3.14/lib-dynload/{name}.cpython-314-darwin.so' for name in
                                ('_blake2 _lzma _posixsubprocess _random _scproxy _socket _struct _zstd binascii grp math pyexpat select '
                                 'unicodedata zlib').split()),
                              '/usr/local/bin/piano-unlock-ctl', '/usr/local/libexec/piano-unlockd', '/usr/local/libexec/piano-unlock/piano-facecam',
                              '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS/PianoUnlock',
                              '/usr/local/libexec/piano-wallpaper-sync',
                              '/Library/Input Methods/PianoTouchKeyboard.app/Contents/MacOS/PianoTouchKeyboard',
                              '/usr/local/bin/piano-bench', '/usr/local/bin/piano-metal-bench', '/usr/local/bin/piano-mem-bw',
                              '/usr/local/bin/piano-gpu-microbench', '/usr/local/bin/piano-pixel-regression',
                              '/usr/local/bin/piano-mouse-drag', '/usr/local/bin/piano-window-drag', '/usr/local/bin/piano-safari-drag',
                              '/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor'},
              'staged Mach-Os with CDHashes: ' + ', '.join(f'{Path(d).name} {h[:12]}' for d, h in sorted(machos.items())))
        jobs = {}
        for f in real['files']:
            if stage.view_job(f['dest']):
                jobs[f['dest']] = plistlib.loads((tmp / 'real/live/staging/files' / f['unit'] / Path(f['dest']).name).read_bytes())
        # A job's identity must be a real program, not a shell or open. A /bin/sh -c wrapper
        # is acceptable only when its last action execs a staged Mach-O.
        def job_identity(j):
            argv = j['ProgramArguments']
            prog = j.get('Program') or argv[0]
            if prog in ('/bin/sh', '/bin/bash', '/usr/bin/open'):
                if argv[:2] == ['/bin/sh', '-c'] and len(argv) == 3:
                    m = re.search(r'exec\s+(/[^\s;&|]+)[^;&|]*$', argv[2])
                    if m and m[1] in machos:
                        return m[1]
                return prog
            return prog
        bad = [d for d, j in jobs.items() if job_identity(j) in ('/bin/sh', '/bin/bash', '/usr/bin/open')]
        check(jobs and not bad, f'no installed launch job has a shell or open identity: {bad}')
        staged_at = {row[8]: row[7] for row in (line.split('\t') for line in
                                                (tmp / 'real/live/staging/manifest.tsv').read_text().splitlines()[1:])}
        archs = {d: sh(['lipo', '-archs', str(tmp / 'real/live/staging' / staged_at[d])], timeout=60,
                       capture_output=True, text=True).stdout.strip() for d in machos}
        arm64e = {'/usr/local/libexec/piano-thermald',
                  '/usr/local/libexec/piano-update/piano-esp-fat',
                  '/usr/local/bin/piano-unlock-ctl',
                  '/usr/local/libexec/piano-unlockd',
                  '/usr/local/libexec/piano-unlock/piano-facecam',
                  '/Library/Security/SecurityAgentPlugins/PianoUnlock.bundle/Contents/MacOS/PianoUnlock',
                  '/usr/local/libexec/piano-sleepd',
                  '/usr/local/libexec/piano-osk',
                  '/Library/Input Methods/PianoTouchKeyboard.app/Contents/MacOS/PianoTouchKeyboard',
                  '/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor'}
        wrong = {d: a for d, a in archs.items() if a != ('arm64e' if d in arm64e else 'arm64')}
        check(archs and not wrong, f'each staged Mach-O matches its declared arm64/arm64e slice: {wrong}')
        code, text = stage_run('--live', tmp / 'real/live', '--installed-trust', installed, '--no-carry')
        again = json.loads((tmp / 'real/live/live.json').read_text())
        check(code == 0 and again['archive_sha256'] == real['archive_sha256'], 'the real bundle is reproducible (the build stamps hold)')
        rig = Rig(tmp / 'real/rig', SHELLS[0])
        shutil.rmtree(tmp / 'real/rig/stage')
        shutil.copytree(tmp / 'real/live/staging', tmp / 'real/rig/stage')
        code, out = rig.run()
        want = set()   # the three startup jobs are view plists: launchd reads them at boot, an install loads nothing
        check(code == 0 and rig.loaded() == want and rig.root('/usr/local/bin/piano-torch').is_file() and
              rig.root('/usr/local/bin/piano-ir').is_file() and
              rig.root('/usr/local/lib/libcdsprpc.dylib').is_file() and
              rig.root('/usr/local/lib/libcdsprpc.so').is_symlink() and
              os.readlink(rig.root('/usr/local/lib/libcdsprpc.so')) == 'libcdsprpc.dylib' and
              rig.root('/usr/local/include/piano-fastrpc/remote64.h').is_file() and
              rig.root('/usr/local/lib/piano-dsp').is_dir() and
              rig.root('/usr/local/lib/piano-dsp').stat().st_mode & 0o777 == 0o775 and
              not rig.root('/Library/PreferencePanes/PianoTablet.prefPane').exists() and
              rig.root('/usr/local/share/piano/wallpaper/still.png').read_bytes()[:8] == b'\x89PNG\r\n\x1a\n',
              f'the real staging installed on a scratch root ({sorted(rig.loaded() ^ want) or "as wanted"}): expected jobs '
              'loaded, piano-torch and piano-ir in /usr/local/bin, '
              'the still picture in /usr/local/share/piano/wallpaper')
        # The next boot's system domain. No GUI domain here: the session helper reports its deferred state.
        write(rig.tmp / 'launchd/loaded', ''.join(f'system/{Path(d).stem}\n' for d in jobs if stage.view_job(d) == 'system'))
        # No GUI domain in this fixture: the console does not claim a UID 501 Aqua session, so the registration queue and
        # session agents report deferred instead of requiring live evidence that this next-boot model intentionally lacks.
        rig.root('/dev/console').unlink()
        code, out = rig.run('--check')
        check(code == 0, 'and --check passes on it' + (f'\n{out}' if code else ''))
        derived_desktop_seed_tests(tmp / 'real/seed', installed)
        # The owner's Data: the base's Metal plugin in place; the real layer with --gpu-bundle over it, then the empty layer
        # (configs/userland-none.toml) takes it all out again (docs/persistent-boot.md section 11.6, the layer's rollback).
        b = tmp / 'real/T.bundle'
        write(b / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
        write(b / 'Contents/MacOS/T', b'#!/bin/sh\necho the layer\'s plugin\n', 0o755)   # no Mach-O: no CDHash to compute
        code, text = stage_run('--live', tmp / 'real/live-gpu', '--installed-trust', installed, '--gpu-bundle', b, '--no-carry')
        rig = Rig(tmp / 'real/rig2', SHELLS[0])
        base = {'/Library/GPUBundles/T.bundle/Contents/Info.plist': b'<plist>the base\'s</plist>',
                '/Library/GPUBundles/T.bundle/Contents/MacOS/T': b'the base\'s plugin'}
        for dest, data in base.items():
            write(rig.root(dest), data, 0o755)
        shutil.rmtree(tmp / 'real/rig2/stage')
        shutil.copytree(tmp / 'real/live-gpu/staging', tmp / 'real/rig2/stage')
        code1, _ = rig.run('--live')
        installed_files = [f['dest'] for f in json.loads((tmp / 'real/live-gpu/live.json').read_text())['files']]
        code2, text2 = stage_run('--manifest', D / 'configs/userland-none.toml', '--live', tmp / 'real/none', '--installed-trust', installed)
        shutil.rmtree(tmp / 'real/rig2/stage')
        shutil.copytree(tmp / 'real/none/staging', tmp / 'real/rig2/stage')
        code3, out = rig.run('--live')
        left = [d for d in installed_files if d not in base and rig.root(d).exists()]
        check(code1 == 0 and code2 == 0 and code3 == 0 and not left and rig.loaded() == set() and
              all(rig.root(d).read_bytes() == data for d, data in base.items()),
              'the empty layer (configs/userland-none.toml) after the real one: every unit out, every job booted out, the base\'s '
              'plugin back byte for byte' + (f' (left: {left})' if left else ''))


def carry_tests(tmp):
    """7b. --carry (Q31, 2026-11-29): a routine live update keeps the installed addon units byte for byte (the v10-daily update
    pruned four of them); refusals for a missing --carry, a unit it would prune, a tampered staging; the dry run on a scratch root."""
    print('7b. live update: carried addons')
    exe = build_c(tmp, 'diag', '#include <stdio.h>\nint main(void) { puts("diag"); return 0; }\n')
    macho = exe.read_bytes()
    gpu = stage.gpu_app2_layer('gpu-t', 'T', [('Contents/Info.plist', b'<plist>t</plist>\n'), ('Contents/MacOS/T', macho)])
    hal = b'<plist>hal</plist>\n'

    def row(unit, dest, data, mode='0644'):
        return ({'unit': unit, 'dest': dest, 'name': dest.rsplit('/', 1)[1], 'kind': 'file',
                 'staged': f'files/{unit}/{dest.rsplit("/", 1)[1]}', 'owner': 'root:wheel', 'mode': mode,
                 'on': True, 'label': '-', 'sha256': sha(data)}, data)

    addons = [*gpu, row('audio-t', '/Library/Audio/Plug-Ins/HAL/T.driver/Contents/Info.plist', hal),
              row('diag-t', '/usr/local/libexec/piano-diag-t', macho, '0755')]
    stale = [row('stale', '/usr/local/bin/stale', b'#!/bin/sh\necho stale\n', '0755')]
    installed = tmp / 'installed'
    stage.sync_tree(installed, stage.staging_tree({'staging': '/private/var/piano/userland'}, addons + stale))
    base = test_manifest(tmp / 'm')
    manifest = write(tmp / 'm/addons.toml', base.read_text().replace(BASE, BASE + 'addons = ["gpu-t", "audio-t", "diag-t"]\n', 1))
    trust = write(tmp / 'installed.trustcache', trust_cache([[bytes([0x22]) * 20]]))
    live = ('--manifest', manifest, '--installed-trust', trust)
    code, text = stage_run(*live, '--live', tmp / 'o/a')
    check(code != 0 and 'has addons' in text and '--carry' in text, 'a manifest with addons: --live without --carry is refused')
    code, text = stage_run(*live, '--live', tmp / 'o/a', '--carry', installed)
    check(code != 0 and 'would prune: stale' in text, 'an installed unit neither planned nor carried: refused (it would be pruned)')
    code, text = stage_run(*live, '--live', tmp / 'o/a', '--carry', installed, '--drop', 'stale')
    check(code == 0, '--carry with --drop stale' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code:
        return
    new = tmp / 'o/a/staging'
    want_rows = [l for l in (installed / 'manifest.tsv').read_text().splitlines()[1:] if not l.startswith('stale\t')]
    got_rows = (new / 'manifest.tsv').read_text().splitlines()
    check(all(r in got_rows for r in want_rows) and not any(r.startswith('stale\t') for r in got_rows),
          'every addon row carried as installed (unit, kind, mode, owner, sha256, staged path, dest), the dropped unit gone')
    check(all((new / f['staged']).read_bytes() == (installed / f['staged']).read_bytes() for f, _ in addons) and
          (new / 'files/gpu-t/links/Contents/MacOS/T').read_bytes() == f'{stage.GPU_APP_POINT}/Frameworks/T.bundle/Contents/MacOS/T'.encode(),
          'every carried staged file byte for byte, the link target included')
    report = json.loads((tmp / 'o/a/live.json').read_text())
    carried = {f['dest']: f for f in report['files'] if f.get('carried')}
    check(len(carried) == 7 and report['carry']['carried'] == ['gpu-t', 'audio-t', 'diag-t'] and report['carry']['dropped'] == ['stale']
          and sorted(report['carry']['new_units']) == ['cli', 'helper', 'tool'], 'live.json: the carried rows and units, the drop, the new units')
    check(sorted(report['carry']['untrusted_as_installed']) == ['/private/var/ngpu/app-library/Frameworks/T.bundle/Contents/MacOS/T',
                                                                '/usr/local/libexec/piano-diag-t'] and
          not any(d in report['untrusted'] for d in carried) and 'carried, CDHash not in the installed trust cache' in text,
          'carried Mach-Os keep their installed trust (reported, never added to the ESP trust cache)')
    first = (tmp / 'o/a/userland-update.tar').read_bytes()
    code, text = stage_run(*live, '--live', tmp / 'o/b', '--carry', new)
    check(code == 0 and (tmp / 'o/b/userland-update.tar').read_bytes() == first,
          'idempotent: carried again from the staging it made, the same archive byte for byte')
    # A driver installed by v1.3.7 has no link into the OS cryptex: the update adds it, as the driver's own build writes it (W-581)
    before = tmp / 'installed-1.3.7'
    stage.sync_tree(before, stage.staging_tree({'staging': '/private/var/piano/userland'},
                                               [x for x in addons + stale if '/FrameworksInOS/' not in x[0]['dest']]))
    check('/FrameworksInOS/' not in (before / 'manifest.tsv').read_text(), 'the driver of v1.3.7: no link into the OS cryptex')
    code, text = stage_run(*live, '--live', tmp / 'o/a7', '--carry', before, '--drop', 'stale')
    check(code == 0 and (tmp / 'o/a7/userland-update.tar').read_bytes() == first,
          'an update over the driver of v1.3.7 has the link too: the same archive' + ('' if code == 0 else ':\n' + text[-1500:]))
    shutil.copytree(installed, tmp / 'torn')
    (tmp / 'torn/files/diag-t/piano-diag-t').write_bytes(b'torn')
    code, text = stage_run(*live, '--live', tmp / 'o/c', '--carry', tmp / 'torn', '--drop', 'stale')
    check(code != 0 and 'SHA256SUMS says' in text, 'a carried staging whose file differs from its SHA256SUMS: refused')
    code, text = stage_run(*live, '--live', tmp / 'o/d', '--carry', installed, '--drop', 'stale', '--drop', 'diag-t')
    check(code == 0 and 'piano-diag-t' not in (tmp / 'o/d/staging/manifest.tsv').read_text(), '--drop of an addon leaves it out on purpose')
    code, text = stage_run(*live, '--live', tmp / 'o/e', '--no-carry')
    check(code == 0 and 'gpu-t' not in (tmp / 'o/e/staging/manifest.tsv').read_text(), '--no-carry: the plan alone (the old behaviour, explicit)')
    # --carry-file (S2b, 2026-11-29: Turnip 0015 into the carried Metal plugin unit at its installed app-library path, not through a
    # live copy under the App cryptex view): the row stays, its bytes, sha256 and trust are the new file's.
    plug = '/private/var/ngpu/app-library/Frameworks/T.bundle/Contents/MacOS/T'
    exe2 = build_c(tmp, 'diag2', '#include <stdio.h>\nint main(void) { puts("turnip 0015"); return 0; }\n')
    new_cd = stage.soft_metal().cdhash(exe2).hex()
    code, text = stage_run(*live, '--live', tmp / 'o/h', '--carry', installed, '--drop', 'stale', '--carry-file', f'{plug}={exe2}')
    check(code == 0, '--carry-file of the plugin Mach-O' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code == 0:
        rows_h = {l.split('\t')[8]: l.split('\t') for l in (tmp / 'o/h/staging/manifest.tsv').read_text().splitlines()[1:]}
        rows_a = {l.split('\t')[8]: l.split('\t') for l in (tmp / 'o/a/staging/manifest.tsv').read_text().splitlines()[1:]}
        r_h, r_a = rows_h[plug], rows_a[plug]
        check(r_h[6] == sha(exe2.read_bytes()) and r_h[:6] == r_a[:6] and r_h[7:] == r_a[7:] and
              (tmp / 'o/h/staging' / r_h[7]).read_bytes() == exe2.read_bytes(),
              'the replaced row keeps unit, kind, mode, owner, staged path and dest; its sha256 and staged bytes are the new file\'s')
        check(all(rows_h[d] == rows_a[d] for d in rows_a if d != plug), 'every other carried row unchanged')
        rep = json.loads((tmp / 'o/h/live.json').read_text())
        check(rep['carry']['replaced_files'][0]['cdhash'] == new_cd and plug in rep['untrusted'] and
              plug not in rep['carry']['untrusted_as_installed'] and new_cd in rep['trust']['added_cdhashes'],
              'live.json: the replacement recorded, its CDHash added to the trust cache the ESP takes (no longer "as installed")')
        check(bytes.fromhex(new_cd) in hashes_of((tmp / 'o/h/kernel.macho.trustcache').read_bytes(), tmp),
              'the output trust cache holds the new CDHash')
    for bad, why, label in (
            ([f'/usr/local/bin/nosuch={exe2}'], 'no carried row', 'an unknown destination'),
            ([f'/private/var/ngpu/addons/T.bundle/Contents/MacOS/T={exe2}'], 'only a carried plugin bundle file', 'a carried link'),
            ([f'{plug}={write(tmp / "plain.txt", "text")}'], 'not both thin Mach-Os', 'text for a Mach-O'),
            ([f'{plug}={exe2}', f'{plug}={exe2}'], 'given twice', 'the same destination twice')):
        code, text = stage_run(*live, '--live', tmp / 'o/i', '--carry', installed, '--drop', 'stale',
                               *[x for b in bad for x in ('--carry-file', b)])
        check(code != 0 and why in text, f'--carry-file refused: {label}')
    code, text = stage_run(*live, '--live', tmp / 'o/j', '--no-carry', '--carry-file', f'{plug}={exe2}')
    check(code != 0 and 'need --carry' in text, '--carry-file without --carry: refused')
    code, text = stage_run('--manifest', manifest, '--carry', installed, '--seed', tmp / 'none.img', '--trust', trust, '--out', tmp / 'o/s')
    check(code != 0 and 'for a live update' in text, '--carry in seed mode: refused')
    code, text = stage_run(*live, '--live', tmp / 'o/f', '--carry', installed, '--drop', 'stale', '--exclude', 'cli')
    check(code == 0 and '/usr/local/bin/tool2' not in (tmp / 'o/f/staging/manifest.tsv').read_text(), '--exclude leaves a manifest unit out')
    code, text = stage_run(*live, '--live', tmp / 'o/g', '--no-carry', '--exclude', 'nosuch')
    check(code != 0 and 'no such manifest unit' in text, '--exclude of an unknown unit: refused')
    # --carry-dest (r5u9z R2, 12-09): one installed row of a dropped unit carried byte for byte by its destination
    code, text = stage_run(*live, '--live', tmp / 'o/k', '--carry', installed, '--drop', 'stale', '--carry-dest', '/usr/local/bin/stale')
    stale_row = next(l for l in (installed / 'manifest.tsv').read_text().splitlines() if l.startswith('stale\t'))
    check(code == 0 and stale_row in (tmp / 'o/k/staging/manifest.tsv').read_text().splitlines()
          and (tmp / 'o/k/staging/files/stale/stale').read_bytes() == (installed / 'files/stale/stale').read_bytes()
          and 'carried row /usr/local/bin/stale' in text,
          '--carry-dest: the installed row of a dropped unit stays, as installed' + ('' if code == 0 else ':\n' + text[-1500:]))
    code, text = stage_run(*live, '--live', tmp / 'o/l', '--carry', installed, '--drop', 'stale', '--carry-dest', '/usr/local/bin/nosuch')
    check(code != 0 and 'no installed row has this destination' in text, '--carry-dest of a destination nothing installed: refused')
    code, text = stage_run(*live, '--live', tmp / 'o/m', '--no-carry', '--carry-dest', '/usr/local/bin/stale')
    check(code != 0 and 'need --carry' in text, '--carry-dest without --carry: refused')
    code, text = stage_run(*live, '--live', tmp / 'o/n', '--carry', installed, '--drop', 'stale', '--keep-loose-agents')
    check(code != 0 and 'no loose overlay copy of a bundled agent' in text,
          '--keep-loose-agents with no installed loose copy of a bundled agent: refused (nothing to keep is a wrong input)')
    # the dry run: the installed staging on a scratch root, then the update's (install.sh --live): the addons untouched
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / f'rig-{tag}', shell)
        shutil.rmtree(rig.tmp / 'stage')
        shutil.copytree(installed, rig.tmp / 'stage')
        code1, _ = rig.run('--live')
        before = {f['dest']: (rig.root(f["dest"]).lstat().st_ino, rig.root(f["dest"]).lstat().st_mtime_ns) for f, _ in addons}
        shutil.rmtree(rig.tmp / 'stage')
        shutil.copytree(new, rig.tmp / 'stage')
        code2, out = rig.run('--live')
        after = {f['dest']: (rig.root(f["dest"]).lstat().st_ino, rig.root(f["dest"]).lstat().st_mtime_ns) for f, _ in addons}
        touched = [d for d in before if f'{d}: installed' in out or f'{d}: removed' in out or f'{d}: link' in out]
        check(code1 == 0 and code2 == 0 and before == after and not touched and not rig.root('/usr/local/bin/stale').exists() and
              rig.root('/usr/local/bin/tool2').is_file(), f'{tag}: dry run: the carried addons not rewritten (same inodes), '
              f'the plan installed, the dropped unit removed' + (f' (touched: {touched})' if touched else ''))
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: and install.sh --check passes on the result')

    # An older desktop kit carries the legacy pane. With Piano Monitor in the new plan, the pane is retired automatically rather
    # than carried into the update or reported as an unexplained prune.
    old_desktop = tmp / 'desktop-installed'
    pane_unit = 'piano-tablet-settings-pane'
    old_rows = [row('piano-monitor-app', '/Applications/PianoMonitor.app/Contents/Info.plist', b'monitor'),
                row(pane_unit, '/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet', b'pane', '0755')]
    stage.sync_tree(old_desktop, stage.staging_tree({'staging': '/private/var/piano/userland'}, old_rows))
    args = SimpleNamespace(carry=old_desktop, no_carry=False, carry_unit=[], drop=[], carry_file=[], carry_dest=[],
                           keep_loose_agents=False)
    carried, retired = stage.carry_units(args, {'units': [{'name': 'piano-monitor-app', 'planned': False, 'files': []}]}, [])
    check(carried == [] and retired['dropped'] == [pane_unit] and not retired['files'],
          'an update from a desktop kit with the legacy pane drops that unit instead of carrying it')


def npu_runtime_tests(tmp):
    """7c. The NPU DSP runtime: stage.py's piano-npu-dsp unit, the device's own CDSP files PianoFastrpc opens (the unsigned PD's
    shell and the libc++ pair; package/PianoFastrpc/PianoFastrpcPlan.h, PF_LIBDIR_STAGED) under /private/var/piano/npu-dsp.
    The set is a stand-in made here (four synthetic files and their source.json): the real stock dsp_a files are never in this
    repository."""
    print('7c. NPU DSP runtime (piano-npu-dsp; a stand-in firmware/npu, never the real bytes)')
    names = ('fastrpc_shell_3', *stage.NPU_FILES)
    contents = {name: b'\x7fELF' + bytes([0x40 + i]) * (1000 + 700 * i) for i, name in enumerate(names)}
    rows = [{'name': name, 'source': f'dsp_a:/cdsp/{name}', 'bytes': len(data), 'sha256': sha(data)}
            for name, data in contents.items()]
    root = tmp / 'firmware/npu'

    def write_set(source=None):
        """The stand-in set under ROOT: the four files and their source.json (SOURCE replaces that document)."""
        shutil.rmtree(root, ignore_errors=True)
        for name, data in contents.items():
            write(root / name, data)
        write(root / 'source.json', json.dumps(source if source is not None else {
            'schema': 1, 'device': 'piano', 'stock_build': 'OS3.0.303.0.WPYCNXM', 'files': rows}))

    def refused_plan(match, directory=None):
        """add_npu_runtime on a fresh test manifest refuses with MATCH in its message."""
        return refused(stage.add_npu_runtime, stage.load_manifest(test_manifest(tmp)), directory or root, match=match)

    write_set()
    dests = [f'{stage.NPU_ROOT}/{name}' for name in stage.NPU_FILES]
    check(all(stage.dest_kind(d) == 'file' for d in dests) and not any(
        stage.dest_kind(d) for d in (f'{stage.NPU_ROOT}/fastrpc_shell_3', f'{stage.NPU_ROOT}/libother.so', f'{stage.NPU_ROOT}/sub/x')),
        'the staged directory takes the three files PianoFastrpc opens, and nothing else')
    check(stage.dest_kind(stage.NPU_SKEL) == 'file' and stage.NPU_SKEL == f'{stage.NPU_ROOT}/libpiano_npu_skel.so' and
          stage.NPU_SKEL not in stage.NPU_DATA and not stage.dest_kind(stage.NPU_SKEL + '.old'),
          'and the built DSP skeleton, which is none of the stock files')
    plan = stage.add_npu_runtime(stage.load_manifest(test_manifest(tmp)), root)
    unit = plan['units'][-1]
    check(unit['name'] == stage.NPU_UNIT and unit['on'] and not unit['planned'] and [f['dest'] for f in unit['files']] == dests and
          all(f['mode'] == '0644' and f['owner'] == 'root:wheel' and f['build'] == 'copy' and f['kind'] == 'file' for f in unit['files']),
          'the unit: the three files, root:wheel 0644, copied byte for byte')
    check(plan['npu_runtime'] == {'source': 'xiaomipad-8pro-mainline/firmware/npu/source.json', 'stock_build': 'OS3.0.303.0.WPYCNXM',
                                  'files': {name: sha(contents[name]) for name in stage.NPU_FILES}},
          'the record: the stock build and the three digests (the signed shell is checked, not staged)')
    check(stage.NPU_UNIT not in {u['name'] for u in stage.add_npu_runtime(stage.load_manifest(test_manifest(tmp)), None)['units']},
          'no directory on the host: no unit')

    # every refusal
    changed = bytearray(contents['libc++.so.1'])
    changed[5] ^= 1
    write(root / 'libc++.so.1', bytes(changed))
    check(refused_plan('libc++.so.1: sha256 differs'), 'a file whose bytes differ from the digest in source.json')
    write_set()
    write(root / 'libc++abi.so.1', contents['libc++abi.so.1'][:-1])
    check(refused_plan('libc++abi.so.1:'), 'a file shorter than source.json says')
    write_set()
    (root / 'fastrpc_shell_3').unlink()
    check(refused_plan('fastrpc_shell_3: not a regular file'), 'a missing file of source.json (one this unit does not stage)')
    write_set()
    (root / 'libc++.so.1').unlink()
    (root / 'libc++.so.1').symlink_to('fastrpc_shell_3')
    check(refused_plan('libc++.so.1: not a regular file'), 'a symbolic link')
    write_set(source={'schema': 1, 'files': [r for r in rows if r['name'] != 'libc++abi.so.1']})
    check(refused_plan('libc++abi.so.1: not in source.json'), 'a file PianoFastrpc opens that source.json does not list')
    write_set(source={'schema': 1, 'files': [dict(r, source=f'dsp_a:/cdsp/other/{r["name"]}') if r['name'] == stage.NPU_FILES[0] else r
                                             for r in rows]})
    check(refused_plan("not dsp_a:/cdsp/fastrpc_shell_unsigned_3"), 'a device path that is not the one the driver names')
    write_set(source={'schema': 2, 'files': rows})
    check(refused_plan('not schema 1'), 'source.json schema 2')
    write_set(source={'schema': 1, 'files': []})
    check(refused_plan('not schema 1'), 'source.json without rows')
    write_set(source={'schema': 1, 'files': [dict(rows[0], name='../escape'), *rows[1:]]})
    check(refused_plan('without a plain name'), 'a name with a path in it')
    write_set(source={'schema': 1, 'files': [*rows, rows[0]]})
    check(refused_plan('listed twice'), 'a file listed twice')
    write_set()
    (root / 'source.json').unlink()
    check(refused_plan('no readable source.json'), 'no source.json')
    write_set()
    check(refused_plan('inside this checkout', stage.D), 'a directory inside this checkout')
    check(refused(stage.add_npu_runtime, plan, root, match='twice'), 'the unit twice in one plan')

    # which directory: the flag, the environment, the default places, off
    class Args:
        npu_runtime = None
        no_npu_runtime = False
    a = Args()
    with patch.object(stage, 'npu_runtime_defaults', return_value=(tmp / 'no-clone', root)):
        check(stage.npu_runtime_root(a) == root.resolve(), 'nothing given: the first default place that exists')
        a.npu_runtime = 'default'
        check(stage.npu_runtime_root(a) == root.resolve(), '--npu-runtime alone: the default place')
        with patch.dict(os.environ, {'PIANO_NPU_RUNTIME': 'off'}):
            check(stage.npu_runtime_root(a) == root.resolve(), 'the flag wins over the environment')
        with patch.dict(os.environ, {'PIANO_NPU_RUNTIME': 'off'}):
            a.npu_runtime = None
            check(stage.npu_runtime_root(a) is None, 'PIANO_NPU_RUNTIME=off')
        with patch.dict(os.environ, {'PIANO_NPU_RUNTIME': ''}):
            check(stage.npu_runtime_root(a) is None, 'PIANO_NPU_RUNTIME empty: off')
        with patch.dict(os.environ, {'PIANO_NPU_RUNTIME': str(root)}):
            check(stage.npu_runtime_root(a) == root.resolve(), 'PIANO_NPU_RUNTIME=DIR')
    a.npu_runtime, a.no_npu_runtime = str(root), True
    check(stage.npu_runtime_root(a) is None, '--no-npu-runtime wins over --npu-runtime')
    a.no_npu_runtime, a.npu_runtime = False, str(tmp / 'nowhere')
    check(refused(stage.npu_runtime_root, a, match='no such directory'), '--npu-runtime DIR: a directory that does not exist')
    a.npu_runtime = 'default'
    with patch.object(stage, 'npu_runtime_defaults', return_value=(tmp / 'no-clone', tmp / 'no-home')):
        check(refused(stage.npu_runtime_root, a, match='name the directory'), '--npu-runtime alone with no default place')

    # the live bundle, and what the installer does with it
    write_set()
    manifest = test_manifest(tmp)
    installed = write(tmp / 'installed.trustcache', trust_cache([[bytes([0x22]) * 20]]))
    out = tmp / 'live'
    code, text = stage_run('--manifest', manifest, '--live', out, '--installed-trust', installed, env={'PIANO_NPU_RUNTIME': str(root)})
    check(code == 0 and f'{stage.NPU_UNIT}: 3 files from xiaomipad-8pro-mainline/firmware/npu (stock build OS3.0.303.0.WPYCNXM)'
          in text, 'stage.py --live with PIANO_NPU_RUNTIME' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code:
        return
    report = json.loads((out / 'live.json').read_text())
    files = {f['dest']: f for f in report['files']}
    check(all(files[d]['unit'] == stage.NPU_UNIT and files[d]['sha256'] == sha(contents[Path(d).name]) and
              files[d]['from'] == f'xiaomipad-8pro-mainline/firmware/npu/{Path(d).name}' for d in dests) and
          f'{stage.NPU_ROOT}/fastrpc_shell_3' not in files and report['npu_runtime']['stock_build'] == 'OS3.0.303.0.WPYCNXM',
          'live.json: the three rows with their digests, named by their place in the Ubuntu clone (no path of this host); the '
          'signed shell is not staged')
    first = (out / 'userland-update.tar').read_bytes()
    with tarfile.open(out / 'userland-update.tar') as tar:
        members = {m.name: m for m in tar.getmembers()}
        staged = [f'userland/files/{stage.NPU_UNIT}/{name}' for name in stage.NPU_FILES]
        check(all(members[m].mode == 0o644 and tar.extractfile(members[m]).read() == contents[name] for m, name in zip(staged, stage.NPU_FILES))
              and f'userland/files/{stage.NPU_UNIT}/fastrpc_shell_3' not in members,
              'the archive: the three files byte for byte, 0644; the signed shell is not in it')
        table = [line.split('\t') for line in tar.extractfile('userland/manifest.tsv').read().decode().splitlines()]
    mine = [r for r in table if not r[0].startswith('#') and r[0] == stage.NPU_UNIT]
    check([r[8] for r in mine] == dests and all(r[1] == 'file' and r[3] == '0644' and r[4] == 'root' and r[5] == 'wheel' and
                                                 r[6] == sha(contents[Path(r[8]).name]) and
                                                 r[7] == f'files/{stage.NPU_UNIT}/{Path(r[8]).name}' and r[9] == '-' for r in mine),
          'manifest.tsv: the three rows, file, root:wheel 0644, their digests and staged paths')
    out_flag = tmp / 'live-flag'
    code, text = stage_run('--manifest', manifest, '--live', out_flag, '--installed-trust', installed, '--npu-runtime', root)
    check(code == 0 and (out_flag / 'userland-update.tar').read_bytes() == first,
          '--npu-runtime DIR: the same archive byte for byte' + ('' if code == 0 else ':\n' + text[-1500:]))
    out_off = tmp / 'live-off'
    code, text = stage_run('--manifest', manifest, '--live', out_off, '--installed-trust', installed, '--no-npu-runtime',
                           env={'PIANO_NPU_RUNTIME': str(root)})
    check(code == 0 and 'npu_runtime' not in json.loads((out_off / 'live.json').read_text()) and
          not (out_off / 'staging/files' / stage.NPU_UNIT).exists(),
          '--no-npu-runtime: the unit left out, also with PIANO_NPU_RUNTIME set' + ('' if code == 0 else ':\n' + text[-1500:]))
    rig = Rig(tmp / 'rig', SHELLS[0])
    shutil.rmtree(rig.tmp / 'stage')
    shutil.copytree(out / 'staging', rig.tmp / 'stage')
    code, out_text = rig.run()
    check(code == 0 and all(rig.root(d).is_file() and rig.root(d).read_bytes() == contents[Path(d).name] and
                            oct(rig.root(d).stat().st_mode & 0o7777) == '0o644' for d in dests),
          'install.sh installs the three files under /private/var/piano/npu-dsp, 0644' + ('' if code == 0 else ':\n' + out_text[-1200:]))
    code, out_text = rig.run('--check')
    check(code == 0, 'and --check passes on the result')
    rig.root(dests[0]).write_bytes(b'changed by hand\n')
    code, out_text = rig.run('--check')
    check(code == 1 and f'{dests[0]}: sha256' in out_text, '--check finds a changed DSP file')
    shutil.copyfile(out / 'staging/files' / stage.NPU_UNIT / stage.NPU_FILES[0], rig.root(dests[0]))
    shutil.rmtree(rig.tmp / 'stage')
    shutil.copytree(out_off / 'staging', rig.tmp / 'stage')
    code, out_text = rig.run('--live')
    check(code == 0 and not any(rig.root(d).exists() for d in dests) and rig.root('/usr/local/bin/tool2').is_file(),
          'a later layer built without the unit removes the three files (install.sh --live), the rest installed'
          + ('' if code == 0 else ':\n' + out_text[-1200:]))


def recognizeme_tests(tmp):
    """7d. The external Face ID add-on, from a synthetic fixture (no file of the real one): app > framework > XPC service, all signed."""
    print('7d. external add-on (--recognizeme-dir)')
    source = tmp / 'addon'
    app, pane = source / 'RecognizeMe.app', source / 'RecognizeMe.prefPane'
    framework = app / 'Contents/Frameworks/Fixture.framework'
    version = framework / 'Versions/B'
    xpc = version / 'XPCServices/Fixture.xpc'

    def binary(path, name):
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(build_c(tmp / 'build-c', name, f'int main(void) {{ return {len(name)}; }}\n'), path)

    def info(path, name, kind):
        write(path, plistlib.dumps({'CFBundleExecutable': name, 'CFBundleIdentifier': f'org.example.{name.lower()}',
                                    'CFBundlePackageType': kind}))

    binary(app / 'Contents/MacOS/RecognizeMe', 'RecognizeMe')
    info(app / 'Contents/Info.plist', 'RecognizeMe', 'APPL')
    write(app / 'Contents/Resources/en.lproj/Fixture.strings', '"a" = "b";\n')
    write(app / 'Contents/Resources/Fixture.mlmodelc/weights/icon@2x', 'synthetic\n')
    binary(version / 'Fixture', 'Fixture')
    binary(version / 'Helper', 'Helper')
    info(version / 'Resources/Info.plist', 'Fixture', 'FMWK')
    binary(xpc / 'Contents/MacOS/Service', 'Service')
    info(xpc / 'Contents/Info.plist', 'Service', 'XPC!')
    links = {'Versions/Current': 'B', 'Fixture': 'Versions/Current/Fixture', 'Resources': 'Versions/Current/Resources',
             'XPCServices': 'Versions/Current/XPCServices'}
    for name, target in links.items():
        (framework / name).symlink_to(target)
    binary(pane / 'Contents/MacOS/RecognizeMe', 'RecognizeMePane')
    info(pane / 'Contents/Info.plist', 'RecognizeMe', 'BNDL')

    def sign(*paths):
        for path in paths:
            sh(['codesign', '--force', '--sign', '-', str(path)], timeout=60, check=True, capture_output=True)

    sign(xpc, version / 'Helper', framework, app, pane)
    job = write(source / 'ryo.RecognizeMe.agent.plist',
                job_plist('ryo.RecognizeMe.agent', [stage.RECOGNIZEME_CLIENT, '--background'], LimitLoadToSessionType='Aqua'))

    def cd(path):
        text = sh(['codesign', '-dvvv', str(path)], timeout=60, capture_output=True, text=True).stderr
        return re.search(r'^CDHash=([0-9a-f]+)', text, re.M).group(1)

    base = '/Applications/RecognizeMe.app/Contents/Frameworks/Fixture.framework'
    want = {f'{base}/Versions/B/Fixture': cd(version / 'Fixture'), f'{base}/Versions/B/Helper': cd(version / 'Helper'),
            f'{base}/Versions/B/XPCServices/Fixture.xpc/Contents/MacOS/Service': cd(xpc / 'Contents/MacOS/Service'),
            '/Library/PreferencePanes/RecognizeMe.prefPane/Contents/MacOS/RecognizeMe': cd(pane / 'Contents/MacOS/RecognizeMe')}
    client = cd(app / 'Contents/MacOS/RecognizeMe')
    manifest = write(tmp / 'userland.toml', BASE + unit_toml('tool', [
        {'source': str(write(tmp / 'tool.sh', '#!/bin/sh\n', 0o755)), 'dest': '/usr/local/bin/tool', 'mode': '0755', 'trust': False}]))
    old = bytes([0x11]) * 20
    trust = write(tmp / 'kernel.macho.trustcache', trust_cache([[old]]))

    def live(name, *args, env=None):
        code, text = stage_run('--manifest', manifest, '--installed-trust', trust, '--live', tmp / name, *args, env=env)
        check(code == 0, f'{name}: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
        return json.loads((tmp / name / 'live.json').read_text()) if code == 0 else None

    plain = live('plain')
    report = live('with', '--recognizeme-dir', source)
    by_env = live('by-env', env={'PIANO_RECOGNIZEME_DIR': str(source)})
    if not (plain and report and by_env):
        return
    check(not any('RecognizeMe' in f['dest'] for f in plain['files']), 'without the option nothing of the add-on is staged')
    check(by_env['archive_sha256'] == report['archive_sha256'], 'PIANO_RECOGNIZEME_DIR stages the same bytes as --recognizeme-dir')
    files = {f['dest']: f for f in report['files'] if f['unit'] == stage.RECOGNIZEME_UNIT}
    check({d: f['cdhash'] for d, f in files.items() if f['cdhash']} == want, 'every nested Mach-O has codesign\'s CDHash')
    check(files[stage.RECOGNIZEME_CLIENT]['cdhash'] is None and
          files[stage.RECOGNIZEME_CLIENT]['untrusted_cdhashes'] == {'thin': client}, 'the consent client\'s CDHash is recorded, not trusted')
    hashes = hashes_of((tmp / 'with/kernel.macho.trustcache').read_bytes(), tmp)
    check(hashes == {old, *map(bytes.fromhex, want.values())}, 'the emitted trust cache: the installed one and the four nested CDHashes')
    check({d.removeprefix(base + '/'): f['from'] for d, f in files.items() if f['kind'] == 'link'} ==
          {name: f'link:{target}' for name, target in links.items()}, 'the framework\'s links are recorded with their relative targets')
    check(files[stage.RECOGNIZEME_JOB]['label'] == 'ryo.RecognizeMe.agent' and files[stage.RECOGNIZEME_JOB]['kind'] == 'agent',
          'the agent is one launchd job of the unit')

    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / f'rig-{tag}', shell)
        shutil.copytree(tmp / 'with/staging', rig.tmp / 'stage', dirs_exist_ok=True)
        code, out = rig.run('--live', umask=0o077)
        root = rig.root('/Applications/RecognizeMe.app')
        check(code == 0 and all(os.readlink(rig.root(f'{base}/{n}')) == t for n, t in links.items()),
              f'{tag}: install.sh accepts the three destinations and the relative links' + ('' if code == 0 else '\n' + out[-1500:]))
        seals = [sh(['codesign', '--verify', '--deep', '--strict', str(p)], timeout=60, capture_output=True, text=True)
                 for p in (root, rig.root('/Library/PreferencePanes/RecognizeMe.prefPane'))]
        check(all(r.returncode == 0 for r in seals), f'{tag}: both installed seals pass codesign --deep --strict ' +
              ''.join(r.stderr for r in seals))
        check(all(stat.S_IMODE(d.stat().st_mode) == 0o755 for d in (root, *root.rglob('*')) if d.is_dir() and not d.is_symlink()),
              f'{tag}: every bundle directory is 0755 under umask 077')
        check(rig.run('--check')[0] == 0, f'{tag}: --check passes')
        code, out = rig.run('--live')
        check(code == 0 and '(changed:)' in out, f'{tag}: a second run changes nothing')
        # The confinement rule on its own: a staged link that would leave the framework is refused, and nothing is made.
        manifest_file = rig.tmp / 'stage/manifest.tsv'
        original = manifest_file.read_text()
        staged = rig.tmp / f'stage/files/{stage.RECOGNIZEME_UNIT}/links{base}/Versions/Current'
        for target in ('../../../../../../etc', 'B/../../..', './B', '-B', 'B/', 'B//C', ''):
            staged.write_text(target)
            manifest_file.write_text(original.replace(sha(b'B'), sha(target.encode())))
            code, out = rig.run('--live')
            check(code != 0 and 'is not absolute' in out and os.readlink(rig.root(f'{base}/Versions/Current')) == 'B',
                  f'{tag}: link target {target!r} is refused')
        staged.write_text('B')
        manifest_file.write_text(original)
        # A symbolic link in the way of a bundle directory is never followed.
        outside = rig.tmp / 'outside'
        outside.mkdir()
        (root / 'Contents/Resources/en.lproj').rename(rig.tmp / 'moved.lproj')
        (root / 'Contents/Resources/en.lproj').symlink_to(outside)
        code, out = rig.run('--live')
        check(code != 0 and 'symbolic link in destination directory' in out and not list(outside.iterdir()),
              f'{tag}: a symlinked destination directory is refused')

    code, text = stage_run('--manifest', manifest, '--installed-trust', trust, '--live', tmp / 'carried', '--carry', tmp / 'with/staging',
                           '--carry-unit', stage.RECOGNIZEME_UNIT)
    check(code == 0, 'an installed add-on is carried by the next update without its directory' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        carried = {f['dest']: f['sha256'] for f in json.loads((tmp / 'carried/live.json').read_text())['files']
                   if f['unit'] == stage.RECOGNIZEME_UNIT}
        check(carried == {d: f['sha256'] for d, f in files.items()}, 'the carried rows are the same files and links')
    code, text = stage_run('--manifest', manifest, '--installed-trust', trust, '--live', tmp / 'pruned', '--carry', tmp / 'with/staging')
    check(code != 0 and 'would prune: ' + stage.RECOGNIZEME_UNIT in text, 'an update that would silently drop the add-on is refused')

    def reject(what, match, change, directory=None):
        copy = tmp / 'reject' / what.replace(' ', '-')
        shutil.copytree(source, copy, symlinks=True)
        change(copy)
        code, text = stage_run('--manifest', manifest, '--plan', '--recognizeme-dir', directory or copy)
        check(code != 0 and match in text, f'refused: {what}' + ('' if match in text else f' ({text[-300:]})'))

    def link(name, target):
        return lambda d: (d / 'RecognizeMe.app/Contents/Resources' / name).symlink_to(target)

    reject('a changed resource', 'RecognizeMe.app', lambda d: write(d / 'RecognizeMe.app/Contents/Resources/en.lproj/Fixture.strings', 'x'))
    reject('no preference pane', 'not a signed bundle', lambda d: (d / 'RecognizeMe.prefPane').rename(d / 'other'))
    reject('no agent plist', 'no ryo.RecognizeMe.agent.plist', lambda d: (d / job.name).unlink())
    reject('a missing directory', 'not a directory', lambda d: None, tmp / 'nowhere')
    reject('a directory inside the repository', 'outside this repository', lambda d: None, D / 'tooling')

    def resealed(change):
        def apply(d):
            change(d)
            sign(d / 'RecognizeMe.app')
        return apply

    reject('an absolute link', 'invalid destination for symbolic link', resealed(link('absolute', '/etc/hosts')))
    reject('a link outside a framework', 'only a framework', resealed(link('inside', 'en.lproj')))


def main():
    quick = '--quick' in sys.argv
    with tempfile.TemporaryDirectory(prefix='userland-test-') as tmp:
        tmp = Path(tmp)
        manifest_tests(tmp / 'm1')
        installer_tests(tmp / 'i')
        reload_tests(tmp / 'reload')
        charge_default_tests(tmp / 'charge')
        if sys.platform == 'darwin':
            bundle_seal_tests(tmp / 'bundle-seal')
            stale_user_app_tests(tmp / 'stale-user-app')
            applications_cleanup_tests(tmp / 'apps-cleanup')
        boot_quiet_install_tests(tmp / 'boot-quiet')
        pmset_tests(tmp / 'p')
        keyboard_tests(tmp / 'k')
        btm_tests(tmp / 'b')
        link_tests(tmp / 'l')
        if quick:
            print('(--quick: parts 4-7 skipped)')
        else:
            trust_tests(tmp / 't')
            cdhash_tests(tmp / 'c')
            fat_cdhash_tests(tmp / 'cf')
            seed_bootstrap_tests(tmp / 'empty-seed')
            seed_tests(tmp / 's')
            addon_tests(tmp / 'a')
            live_tests(tmp / 'v')
            carry_tests(tmp / 'cy')
            npu_runtime_tests(tmp / 'n')
            recognizeme_tests(tmp / 'rm')
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
