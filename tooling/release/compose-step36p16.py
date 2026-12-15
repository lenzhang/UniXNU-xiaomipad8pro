#!/usr/bin/env python3
"""Seal successor ESPs with Step 3.6.15 recovery pairs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import types

REPO = Path(__file__).resolve().parents[2]
for name in ('persist', 'adt', 'bootmenu'):
    sys.path.insert(0, str(REPO / 'tooling' / name))
import boot_args
import common
import firmware
import nvram_path_b
from picker_assets import sprite_flags
from payload_update import Fat32Image

ROOT = 'EFI/UniXNU/Payloads/k273/kernel.macho'
SEED = 'EFI/UniXNU/Payloads/k273/scratch-data.img'
MENU = 'EFI/UniXNU/unixnu.toml'
PADS = {
    'pad1': ('private:pad1', '73b18bb3c886a6026d0c723f05b790fdb2fe011c38b6aee570f1e095a7309c72'),
    'pad2': ('private:pad2', 'ffef4e6e5be4a5f7113bca89fca0c690e4e2a38e902b51e7663b74e9f444a9c0'),
}
PREDECESSOR_STAGE_SUMS = {
    '15': 'ddffb0e189ffc3f18673cb22081b3db2e5f52d6a161bc0d61155d0898b32551b',
    '18': 'b9c4b09f4833fe8b43d58cfaa73b3d38f303dc3c63e6891b29e33cd85b1cec74',
    '19': '226ff3cd101bd33e4a38305630fe7575c95eaa61677870371b727c321c66d40d',
    '20': '156f39e4acbc398919eef3ec9f6384280ea927089079361a2b6c7a0f87331a65',
    '21': '580201c82e6d084964b6410d9d74bf8edc1eeea22cc1ae579dce475d0f316b7f',
    '22': '14614bcb7f89bfa23ee651972819d5083bc8e42987e374aeed03f5d90981b35a',
    '23': '826b6b0a7504fc139b84f33d8fec8a494795b602e2235bd84b92f64ea47d7618',
    '25': 'b957c7956518affef6cf9649a050aeac4ed377d5ad514f8dbe3c23774fe14c2f',
    '26': '328f636ba411848bdefa3913008dea50442e719fc2a3404f7a1ea6a098c90b58',
    '27': '7fed3d33628efc15cb12dd7272987587fdae3a71b1e54428c8f6deef831539f8',
    '28': '7fed3d33628efc15cb12dd7272987587fdae3a71b1e54428c8f6deef831539f8',   # S36p28b carried S36p27's stage
    '29': 'f341775f8316967a958251c4e45fee5d513ac270a1296f9ff9ea344e1a04674c',   # S36p29 (pad2 installed)
    '30': '9cb523865af4712424520b83bb6ccfb5a96dc764483eec785737334262a49e5d',   # S36p30 (pad2 installed)
    '31': 'ac8e04c7ade0eeef6e48fbd2db795ff2c7f17654999d99fa3df746cc64662571',   # S36p31 (pad2 installed)
    '32': 'ac8e04c7ade0eeef6e48fbd2db795ff2c7f17654999d99fa3df746cc64662571',   # S36p32 (pad2 installed; userland = S36p31's)
    '33': '94d207018bb8964c183a9fd9bbfed0b9f941f65a0827951dccb6653d421ab9cc',   # S36p33 (pad2 installed)
    '34': '94ba7a084c05f5def37a545d49e4aed14ca9eddcd57329ca46b5f4d3cb35c9ac',   # S36p34 (pad1 and pad2 installed)
    '35': 'ea2e4ce8a2267befdd38151d9027747cf37c2ec3567c29939c72e4663d001f12',   # S36p35 (pad1 and pad2)
    '36': 'ea2e4ce8a2267befdd38151d9027747cf37c2ec3567c29939c72e4663d001f12',   # S36p36 (pad1 and pad2; userland = S36p35's)
    '37': '646851086eefca24690ef6955a179a0000030abee415ad3a905d7d4508149968',   # S36p37 (pad1 installed, producer 5bf1e1d04)
    '38': '93ae5567694d0420f0e44d592b2a142d80627653f52f76521e44a2eba04b08f5',   # S36p38 (pad1 installed)
    '39': 'a80407254ccaed0adf65ccbad11083b03b533f2e5cdd30160aade0d778109dbd',   # S36p39 (pad1 installed, producer 5cf181e12)
    '40': '19b1a5b3942bb5c9cbda8b92fbe046da22ec5fccd014ece11fd3d0e2984ad63f',   # S36p40 (pad1, producer eed0a4859)
}
# {(step, unit): live stage} where the two units installed different builds of one step and the unit's own differs from
# the table's. pad2's installed S36p37 is its last re-roll (ESP 1ac3bcab, kit manifest 2b4ffd1d): its userland is the one
# pad1 installed as S36p38, not pad1's S36p37 (producer 5bf1e1d04) that PREDECESSOR_STAGE_SUMS['37'] names.
UNIT_PREDECESSOR_STAGE_SUMS = {
    ('37', 'pad2'): '93ae5567694d0420f0e44d592b2a142d80627653f52f76521e44a2eba04b08f5',
}
# {release step: installed predecessor step}. A release admits the live stage and the ESP records of the step this
# names beside the Step 3.6.15 rollback pairs, through --step<N>. Step 3.6.24 was held at NO-GO and never installed, so
# Step 3.6.25 follows the installed Step 3.6.23 through the same --step23 as Step 3.6.24, not the step before it.
# Step 3.6.26 follows the installed Step 3.6.25 through --step25: both units run its Path B ESPs. Step 3.6.27 follows the
# installed Step 3.6.26 through --step26, Step 3.6.28 the installed Step 3.6.27 through --step27.
INSTALLED_PREDECESSOR = {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23, 26: 25, 27: 26, 28: 27, 29: 28, 30: 29, 31: 30, 32: 31, 33: 32, 34: 33, 35: 34, 36: 35, 37: 36, 38: 37, 39: 38, 40: 39, 41: 40}
PREDECESSOR_TABLE = dict(INSTALLED_PREDECESSOR)   # as released, never overridden
# From Step 3.6.29 on a release can be built for a unit whose installed line is an earlier step than the table names
# (--predecessor-step N, with --stepN: pad2 runs Step 3.6.26 while pad1 runs Step 3.6.28b). The same content, the unit's own
# installed predecessor as the live stage the installer admits and as the recovery pair.
UNIT_PREDECESSOR_STEP = 29
# From Step 3.6.26 on the forward ESP also carries its own boot menu and ADT: the governed boot defaults (the static-if
# validation_disables=0x800 on the two macOS lines; piano-oryon-prime-pull=1, piano-cpufreq-schedutil=1 and
# piano-vm-mthp64k=<mode> in the ADT tail) and the unit's provisioned Path B NVRAM binding, re-staged from the ledger as
# the installed ADT carries it. The mTHP default is mode 1: on pad2 silicon it scored 7,000 Geekbench multi-core
# against 6,927 for mode 3.
FORWARD_BOOT_STEP = 26
FORWARD_ENTRIES = ('macos-27.3', 'macos-27.3-diag')
VALIDATION_DISABLES = 'validation_disables=0x800'
DISPLAY_ARG = 'piano-dpu-dyn-refresh=1'
MTHP_MODES = (0, 1, 3)
MTHP_DEFAULT = 1
# From Step 3.6.27 on:
# - the recovery pair is the installed predecessor (the --step<N> kit's ESP the ledger names, its live userland and the signed
#   boot_a the unit runs), not Step 3.6.15's;
# - a unit's Mac identity file (docs/identity.md section 10) can be placed in the forward ADT (--unit-identity PAD=FILE): the
#   three properties make-piano-adt.py --unit-identity places (root serial-number and mlb-serial-number, /chosen
#   piano-unit-rom), set on the carried ADT before the Path B handoff is staged. No value is printed or written to a record;
# - a release can name the units it is for (--pads) and register a candidate signed selector for a unit (--selector-v2
#   PAD=SIGNED_IMAGE): AVB-verified with the kit's key, footer-checked against the stock boot, paired with the forward ESP's
#   ADT and FD and Path B check; the installer writes it to boot_a only when asked (its --with-selector).
INSTALLED_ROLLBACK_STEP = 27
IDENTITY_STEP = 27
# From Step 3.6.28 on a unit's --selector-v2 image is the signed boot_a it runs (pad1 took it with Step 3.6.27's
# --with-selector): the forward boot_a and the rollback boot_a are that image, so the install leaves boot_a's bytes as they are.
SELECTOR_INSTALLED_STEP = 28
# From Step 3.6.28 on --cpuidle LEVEL sets the forward ADT's piano-cpuidle (ANALYSIS-cpu3-idle-hang-s36p28-1213.md: level 1's PSCI
# CPU_SUSPEND lost CPU 3 under Gunyah; 0 is WFI-only idle). The kit's tag then carries -ci<LEVEL>, so its ESP image never shares
# a name with an earlier ESP of the same KC.
CPUIDLE_STEP = 28
# From Step 3.6.36 on the forward ADT also carries piano-cpufreq-sweep=1 (kernel lane, 2026-12-15): it only arms the root-written
# cluster pins machdep.piano_cpufreq_sweep0/1 (0 = off, nothing pinned at boot), so one installed boot can A/B the Prime clock.
SWEEP_STEP = 36
SWEEP_ARGS = {'piano-cpufreq-sweep': '1'}
IDENTITY_KEYS = (('', 'serial-number'), ('', 'mlb-serial-number'), ('chosen', 'piano-unit-rom'))


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def read(path):
    return json.loads(path.read_text())


def write(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')


def clone(source, dest):
    subprocess.run(['/bin/cp', '-c', source, dest], check=True)
    subprocess.run(['/usr/bin/cmp', '-s', source, dest], check=True)


def verify_boot(avbtool, android, pubkey, boot, unsigned, policy):
    with tempfile.TemporaryDirectory(dir=unsigned.parent, prefix='verify-avb.') as temp:
        image = Path(temp) / 'boot.img'
        clone(boot, image)
        subprocess.run([sys.executable, avbtool, 'verify_image', '--image', image,
                        '--key', pubkey], check=True)
    subprocess.run([sys.executable, '-I', REPO / 'tooling/switch/pack-selector.py',
                    '--check-signed', boot, android, '--unsigned', unsigned, policy], check=True)


def archive_rollback(prior_live, local, pins):
    local.mkdir(parents=True)
    for name in ('kernel.macho.trustcache', 'userland-update.tar'):
        clone(prior_live / name, local / name)
    # Roll back the payload, using the current installer's receipt and seal
    # checks even when the archived installer predates those checks.
    shutil.copy2(REPO / 'tooling/userland/install.sh', local / 'install-rollback.sh')
    body = (prior_live / 'apply-update.sh').read_text()
    hook = 'S=${PIANO_USERLAND_ROOT:-}/private/var/piano/userland'
    assert body.count(hook) == 1
    body = body.replace(hook, f'''installer="$(cd "$(dirname "$0")" && pwd -P)/install-rollback.sh"
[ -f "$installer" ] && [ ! -L "$installer" ] &&
    [ "$(shasum -a 256 "$installer" | cut -d' ' -f1)" = {digest(local / 'install-rollback.sh')} ] ||
    {{ echo "apply-update.sh: rollback installer checksum mismatch" >&2; exit 1; }}
{hook}''')
    before_activate = 'exec 3> "$STATE/live.log"'
    assert body.count(before_activate) == 1
    preflight = 'sh "$work/new/install.sh" --check-retirements'
    if preflight in body:
        body = body.replace(preflight, 'sh "$installer" --check-retirements')
    else:
        body = body.replace(before_activate, '''PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" PIANO_USERLAND_STAGE="$work/new" \\
    sh "$installer" --check-retirements
''' + before_activate)
    launch = 'nohup sh "$S/install.sh" --live'
    assert body.count(launch) == 1
    body = body.replace(launch, 'PIANO_USERLAND_STAGE="$S" nohup sh "$installer" --live')
    (local / 'apply-update.sh').write_text(body)
    (local / 'apply-update.sh').chmod(0o755)
    pins['userland_rollback'] = {path.name: digest(path) for path in sorted(local.iterdir())}


def rebuilt_kernel_pins(out, release):
    """Use the audited KC artifacts copied into this release directory."""
    pins = {}
    for lane, suffix in (('beta1', ''), ('26c60', '_26c60')):
        kc = out / f'KC-{release}-{lane}.bin'
        kernel = out / f'K-{release}{"-26c60" if suffix else ""}.macho'
        audit = read(kc.with_name(kc.stem + '-audit.json'))
        assert audit['mh_fileset'] and audit['fileset_entries'] > 0
        pins[f'kc{suffix}_sha256'] = digest(kc)
        pins[f'kernel{suffix}'] = {'sha256': digest(kernel), 'uuid': audit['kernel_uuid']}
    return pins


def copy_audited_kernels(source, out, release, audited_step):
    provenance = read(source / 'kc-provenance.json')
    assert provenance['release'] == f'Step 3.6.{audited_step}'
    audited_release = f's36p{audited_step}'
    for lane, kernel_suffix in (('beta1', ''), ('26c60', '-26c60')):
        record = provenance['lanes'][lane]
        audit = record['audit']
        assert audit['result'] == 'PASS'
        for entry, filename in (
            (record['standalone_kernel'], f'K-{audited_release}{kernel_suffix}.macho'),
            (record['kc'], f'KC-{audited_release}-{lane}.bin'),
            (audit['fileset_report'], f'KC-{audited_release}-{lane}-audit.json'),
        ):
            original = source / filename
            assert entry['path'] == filename and digest(original) == entry['sha256'], original
            clone(original, out / filename.replace(audited_release, release))
    clone(source / 'kc-provenance.json', out / 'kc-provenance.json')


# From Step 3.6.23 on every firmware file the forward collection pins must be on the forward ESP: a pin the predecessor ESP
# lacks (Merge #141's private PianoAudio/mic-ns.bin) is added from --firmware-dir, checked against the pin; never silently left
# out, which would leave the kext's loader with PIANO_FW_NOT_FOUND on the installed boot.
ESP_FIRMWARE_STEP = 23


def esp_firmware_additions(kc_bytes, files, firmware_dir):
    """{ESP path: bytes} that the forward ESP (FILES: {path: bytes}) must gain for the pins in KC_BYTES. A pinned file the ESP
    holds with another size or SHA-256, or one that is missing with no checked copy in FIRMWARE_DIR (out/firmware's layout:
    DIR/<pin path>), is refused. No hash of a private pin is printed."""
    added = {}
    for pin in firmware.pins_in(kc_bytes):
        path = f'{firmware.ESP_DIR}/{pin["path"]}'
        private = ' (a private pin: no hash shown)' if pin['private'] else ''
        have = files.get(path)
        if have is not None:
            if len(have) != pin['size'] or sha(have) != pin['sha256']:
                raise SystemExit(f'{path}: the forward ESP holds another file than the collection pins{private}')
            continue
        if firmware_dir is None:
            raise SystemExit(f'the collection pins {path}, which the forward ESP lacks: pass --firmware-dir DIR '
                             f'with DIR/{pin["path"]}{private}')
        found, problems = firmware.staged([pin], firmware_dir)
        if problems:
            raise SystemExit(f'the collection pins {path}; in --firmware-dir: {problems[0][1]}{private}')
        added[path] = found[0][1]
    return added


def add_esp_files(image, added):
    """Write ADDED ({ESP path: bytes}, paths the image lacks) into IMAGE in place and refresh the FSInfo free count."""
    fat = Fat32Image(image)
    for path, data in sorted(added.items()):
        fat.scan()
        assert path.casefold() not in {k.casefold() for k in common.fat32_read(image)['files']}, path
        fat.replace_file(path, data)
    info_sector, backup_sector = struct.unpack_from('<HH', fat.data, 48)
    table = fat.data[fat.fat_off[0] + 8:fat.fat_off[0] + 4 * (fat.clusters + 2)]
    free = [index for index, (entry,) in enumerate(struct.iter_unpack('<I', table), 2) if not entry & 0x0fffffff]
    for sector in (info_sector, backup_sector + info_sector):
        offset = sector * fat.sector
        if fat.data[offset:offset + 4] == b'RRaA' and fat.data[offset + 484:offset + 488] == b'rrAa':
            struct.pack_into('<II', fat.data, offset + 488, len(free), free[0] if free else 0xffffffff)
    fat.flush()


def check_fat(image):
    check = subprocess.run(['/sbin/fsck_msdos', '-n', image], capture_output=True, text=True, check=True)
    assert 'MODIFIED' not in check.stdout + check.stderr
    return check.stdout.splitlines()


def alternate_esp_path(persist, release, pad, tag, alternate_pad):
    """The installed ESP of the predecessor kit's unit: the image its pins name (new_image), else the Path B image a
    provisioning round left beside it, else the forward ESP the predecessor composed."""
    names = ([alternate_pad['new_image']] if alternate_pad.get('new_image') else
             [f"esp-{release}-{pad}-{tag}-pathb.img", f"esp-{release}-{pad}-{tag}.img"])
    for name in names:
        if (persist / name).is_file():
            return persist / name
    raise SystemExit(f'{pad}: no installed {release} ESP in {persist} ({", ".join(names)})')


def forward_menu(data):
    """(menu bytes, {entry id: args}): the boot menu DATA with validation_disables=0x800 leading the args of the two
    macOS entries and nothing else changed. The installed invariants are refused if they do not hold."""
    lines, entry, lines_args = data.decode().split('\n'), None, {}
    for index, line in enumerate(lines):
        if line.strip() == '[[entry]]':
            entry = None
        named = re.fullmatch(r'id = "([^"\\]*)"', line.strip())
        if named:
            entry = named[1]
        quoted = re.fullmatch(r'args = "([^"\\]*)"', line)
        if quoted and entry in FORWARD_ENTRIES:
            if entry in lines_args:
                raise SystemExit(f'unixnu.toml: {entry} has two args lines')
            words = quoted[1].split()
            if VALIDATION_DISABLES not in words:
                if any(boot_args.name_of(word) == 'validation_disables' for word in words):
                    raise SystemExit(f'unixnu.toml: {entry} sets another validation_disables')
                words = [VALIDATION_DISABLES, *words]
            lines_args[entry] = ' '.join(words)
            lines[index] = f'args = "{lines_args[entry]}"'
    new = '\n'.join(lines).encode()
    before, after = common.toml_loads(data.decode()), common.toml_loads(new.decode())
    entries = {item['id']: item for item in after['entry']}
    if sorted(lines_args) != sorted(FORWARD_ENTRIES) or any(entries[k]['args'] != v for k, v in lines_args.items()):
        raise SystemExit(f'unixnu.toml: expected one args line in each of {", ".join(FORWARD_ENTRIES)}')
    if (after['boot'] != before['boot'] or after['boot'].get('timeout') != 0 or
            after['boot'].get('default') != FORWARD_ENTRIES[0]):
        raise SystemExit('unixnu.toml: the forward menu must keep timeout = 0 and default = "macos-27.3"')
    if [{**item, 'args': None} if item['id'] in FORWARD_ENTRIES else item for item in after['entry']] != \
            [{**item, 'args': None} if item['id'] in FORWARD_ENTRIES else item for item in before['entry']] or \
            {k: v for k, v in after.items() if k != 'entry'} != {k: v for k, v in before.items() if k != 'entry'}:
        raise SystemExit('unixnu.toml: only the two macOS args lines may change')
    for name, line in lines_args.items():
        words = line.split()
        if len(line.encode()) > boot_args.LEGACY_MAX:
            raise SystemExit(f'unixnu.toml: {name} args are {len(line.encode())} bytes, over {boot_args.LEGACY_MAX}')
        if DISPLAY_ARG not in words:
            raise SystemExit(f'unixnu.toml: {name} lacks {DISPLAY_ARG}')
    if any(boot_args.name_of(word) == 'piano-reset-after' for word in lines_args[FORWARD_ENTRIES[0]].split()):
        raise SystemExit(f'unixnu.toml: the installed default {FORWARD_ENTRIES[0]} must not carry piano-reset-after')
    return new, lines_args


def adt_prop(node, name):
    found = [p for p in node[0] if p[0] == name]
    if len(found) > 1:
        raise SystemExit(f'the ADT has {len(found)} {name} properties')
    return found[0] if found else None


def unit_identity_values(path):
    """The identity file's three ADT values ({(node, property): text}); a malformed file is refused without its values."""
    sys.path.insert(0, str(REPO / 'tooling/identity'))
    import unit_identity
    if stat.S_IMODE(path.stat().st_mode) & 0o077:
        raise SystemExit(f'{path}: a unit identity file is private (mode 0600)')
    try:
        unit = unit_identity.load(path)
    except ValueError as error:
        raise SystemExit(str(error)) from None
    return {('', 'serial-number'): unit['serial-number'], ('', 'mlb-serial-number'): unit['mlb-serial-number'],
            ('chosen', 'piano-unit-rom'): unit['rom']}


def with_unit_identity(adt, values):
    """ADT bytes with the unit identity VALUES as make-piano-adt.py --unit-identity places them: NUL-terminated strings, an
    existing property replaced where it stands, a new one appended to its node. A placeholder (DarwinBoot fills it) is refused."""
    root = boot_args.load(adt)
    nodes = {'': root, 'chosen': boot_args.chosen(root)}
    for (node, name), text in values.items():
        value = text.encode('ascii') + b'\0'
        found = adt_prop(nodes[node], name)
        if found:
            if found[1] & 0x80000000:
                raise SystemExit(f'/{node}/{name}: a placeholder property (DarwinBoot fills it), not an identity value')
            found[1], found[2] = len(value), value
        else:
            nodes[node][0].append([name, len(value), value, None])
    return boot_args.serialize(root)


def identity_record(adt, values, plain):
    """Proof (lengths only) that ADT carries VALUES and differs from PLAIN, the same ADT made without them, in nothing else."""
    root = boot_args.load(adt)
    nodes = {'': root, 'chosen': boot_args.chosen(root)}
    record = {}
    for (node, name), text in values.items():
        found = adt_prop(nodes[node], name)
        if not found or found[2] != text.encode('ascii') + b'\0':
            raise SystemExit(f'/{node}/{name}: the forward ADT does not carry the identity file\'s value')
        record[f'/{node}/{name}'.replace('//', '/')] = {'present': True, 'bytes': len(found[2])}
    base = boot_args.load(plain)
    base_nodes = {'': base, 'chosen': boot_args.chosen(base)}
    for (node, name), _ in values.items():
        original = adt_prop(base_nodes[node], name)
        found = adt_prop(nodes[node], name)
        if original:
            found[1], found[2] = original[1], original[2]
        else:
            nodes[node][0].remove(found)
    if boot_args.serialize(root) != plain:
        raise SystemExit('the forward ADT differs from the one made without the identity outside its three properties')
    serial = adt_prop(base, 'serial-number')
    record['/serial-number']['replaced_existing'] = serial is not None
    record['other_bytes_identical'] = True
    return record


def forward_adt(adt, line, mthp_mode, cpuidle=None, extra=None):
    """ADT bytes whose /chosen/piano-boot-args-<set of LINE> sets piano-oryon-prime-pull=1,
    piano-cpufreq-schedutil=1 and, for a non-zero MTHP_MODE, piano-vm-mthp64k=MTHP_MODE (mode 0 drops the key: the
    kernel's default is off), and with CPUIDLE (Step 3.6.28 on, --cpuidle) piano-cpuidle=CPUIDLE, and every EXTRA name=value
    (Step 3.6.36 on: SWEEP_ARGS). A key already in the set is replaced where it stands, never repeated."""
    set_name = boot_args.selector(line.split())
    if set_name in (None, '0'):
        raise SystemExit('the macOS line selects no piano-boot-args set')
    current = boot_args.sets(adt).get(boot_args.prop_name(set_name))
    if not current:
        raise SystemExit(f'the ADT has no /chosen/{boot_args.prop_name(set_name)}')
    wanted = {'piano-oryon-prime-pull': '1', 'piano-cpufreq-schedutil': '1',
              'piano-vm-mthp64k': str(mthp_mode) if mthp_mode else None}
    if cpuidle is not None:
        wanted['piano-cpuidle'] = str(cpuidle)
    wanted.update(extra or {})
    words, placed = [], set()
    for word in current.split():
        name = boot_args.name_of(word)
        if name in wanted:
            if name in placed or wanted[name] is None:
                continue
            word = f'{name}={wanted[name]}'
            placed.add(name)
        words.append(word)
    words += [f'{name}={value}' for name, value in wanted.items() if value is not None and name not in placed]
    new = boot_args.with_set(adt, set_name, words)
    merged, status = boot_args.merged(line, new)
    if status != 'appended' or not all(word in merged.split() for word in words):
        raise SystemExit(f'the macOS line does not take the ADT tail ({status})')
    return new


def stage_path_b(adt, binding, seed, store, line, kc):
    """(ADT bytes, record, property) with the unit's provisioned Path B binding staged in /chosen as the loader takes
    it: one 120-byte piano-nvram-path-b."""
    staged, record = nvram_path_b.stage(boot_args, adt, binding, seed, store, line.split(), kc)
    if record is None:
        raise SystemExit('the Path B binding was not staged')
    handoff = [p[2] for p in boot_args.chosen(boot_args.load(staged))[0] if p[0] == nvram_path_b.PROP]
    if len(handoff) != 1 or len(handoff[0]) != nvram_path_b.HANDOFF_BYTES:
        raise SystemExit(f'/chosen/{nvram_path_b.PROP}: expected one {nvram_path_b.HANDOFF_BYTES}-byte property')
    return staged, record, handoff[0]


def installed_handoff(adt):
    """The /chosen/piano-nvram-path-b of an installed ADT, or None."""
    found = [p[2] for p in boot_args.chosen(boot_args.load(adt))[0] if p[0] == nvram_path_b.PROP]
    return found[0] if len(found) == 1 else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sprite_flags(parser)
    for name in ('predecessor', 'out', 'ledger_root', 'avbtool', 'android_boot'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--step', type=int, choices=(16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41), default=16)
    parser.add_argument('--audited-kc-dir', type=Path, help='audited Step 3.6.17 or 3.6.20 through 3.6.41 KC inputs (3.6.34 carries the 3.6.33 collections, 3.6.37 to 3.6.41 the 3.6.36 ones)')
    parser.add_argument('--step18', type=Path, help='verified Step 3.6.18 predecessor kit for Step 3.6.19')
    parser.add_argument('--step19', type=Path, help='verified Step 3.6.19 predecessor kit for Step 3.6.20')
    parser.add_argument('--step20', type=Path, help='verified Step 3.6.20 predecessor kit for Step 3.6.21')
    parser.add_argument('--step21', type=Path, help='verified Step 3.6.21 predecessor kit for Step 3.6.22')
    parser.add_argument('--step22', type=Path, help='verified Step 3.6.22 predecessor kit for Step 3.6.23')
    parser.add_argument('--step23', type=Path, help='verified Step 3.6.23 predecessor kit for Steps 3.6.24 and 3.6.25')
    parser.add_argument('--step25', type=Path, help='verified Step 3.6.25 predecessor kit for Step 3.6.26')
    parser.add_argument('--step26', type=Path, help='verified Step 3.6.26 predecessor kit for Step 3.6.27')
    parser.add_argument('--step27', type=Path, help='verified Step 3.6.27 predecessor kit for Step 3.6.28')
    parser.add_argument('--step28', type=Path, help='verified Step 3.6.28 predecessor kit (the installed S36p28b) for Step 3.6.29')
    parser.add_argument('--step29', type=Path, help='verified Step 3.6.29 kit a unit runs, for Step 3.6.30 or a Step 3.6.29 '
                                                    'respin over it (--predecessor-step 29)')
    parser.add_argument('--step30', type=Path, help='verified Step 3.6.30 kit a unit runs (pad2\'s installed S36p30), '
                                                    'for Step 3.6.31')
    parser.add_argument('--step31', type=Path, help='verified Step 3.6.31 kit a unit runs (pad2\'s installed S36p31), '
                                                    'for Step 3.6.32')
    parser.add_argument('--step32', type=Path, help='verified Step 3.6.32 kit a unit runs (pad2\'s installed S36p32), '
                                                    'for Step 3.6.33')
    parser.add_argument('--step33', type=Path, help='verified Step 3.6.33 kit a unit runs (pad2\'s installed S36p33), '
                                                    'for Step 3.6.34')
    parser.add_argument('--step34', type=Path, help='verified Step 3.6.34 kit a unit runs (pad1\'s or pad2\'s installed '
                                                    'S36p34), for Step 3.6.35')
    parser.add_argument('--step35', type=Path, help='verified Step 3.6.35 kit a unit runs (pad1\'s or pad2\'s installed '
                                                    'S36p35), for Step 3.6.36')
    parser.add_argument('--step36', type=Path, help='verified Step 3.6.36 kit a unit runs (pad1\'s or pad2\'s installed '
                                                    'S36p36), for Step 3.6.37')
    parser.add_argument('--step37', type=Path, help='verified Step 3.6.37 kit a unit runs (pad1\'s installed S36p37), '
                                                    'for Step 3.6.38')
    parser.add_argument('--step38', type=Path, help='verified Step 3.6.38 kit a unit runs (pad1\'s installed S36p38), '
                                                    'for Step 3.6.39')
    parser.add_argument('--step39', type=Path, help='verified Step 3.6.39 kit a unit runs (pad1\'s installed S36p39), '
                                                    'for Step 3.6.40')
    parser.add_argument('--step40', type=Path, help='verified Step 3.6.40 kit a unit runs (pad1\'s installed S36p40), '
                                                    'for Step 3.6.41')
    parser.add_argument('--predecessor-step', type=int, metavar='N',
                        help='Step 3.6.29 on: the installed step of the unit(s) this kit is for, when not the table\'s')
    parser.add_argument('--pads', default=','.join(PADS), help='the units this release is for (comma-separated; default all)')
    parser.add_argument('--unit-identity', action='append', default=[], metavar='PAD=FILE',
                        help=f'Step 3.6.{IDENTITY_STEP} on: the unit\'s Mac identity file, placed in its forward ADT')
    parser.add_argument('--selector-v2', action='append', default=[], metavar='PAD=SIGNED_IMAGE',
                        help=f'Step 3.6.{INSTALLED_ROLLBACK_STEP} on: a candidate signed selector boot_a image registered for '
                        'the unit (its unsigned pack beside it, NAME.img for NAME-signed.img); written only by --with-selector')
    parser.add_argument('--cpuidle', type=int, choices=(0, 1),
                        help=f'Step 3.6.{CPUIDLE_STEP} on: the piano-cpuidle the forward ADT sets (default: as carried)')
    parser.add_argument('--mthp-mode', type=int, choices=MTHP_MODES,
                        help=f'Step 3.6.{FORWARD_BOOT_STEP} on: the vm.piano_mthp64k boot default the forward ADT sets '
                        f'(piano-vm-mthp64k; 0 leaves it off; default {MTHP_DEFAULT})')
    parser.add_argument('--firmware-dir', type=Path, help='Step 3.6.23 on: checked copies (DIR/<pin path>) of the firmware '
                        'files the collection pins and the predecessor ESP lacks, e.g. DIR/PianoAudio/mic-ns.bin')
    args = parser.parse_args()
    if (args.step >= 18) != (args.audited_kc_dir is not None):
        parser.error('--audited-kc-dir is required only for Steps 3.6.18 through 3.6.26')
    if args.predecessor_step is not None and (args.step < UNIT_PREDECESSOR_STEP or
                                              (args.predecessor_step not in set(INSTALLED_PREDECESSOR.values())
                                               and args.predecessor_step != args.step)):
        parser.error(f'--predecessor-step names an installed step, from Step 3.6.{UNIT_PREDECESSOR_STEP} on')
    if args.predecessor_step is not None:
        INSTALLED_PREDECESSOR[args.step] = args.predecessor_step
    for prior_step in sorted(set(INSTALLED_PREDECESSOR.values())):
        followers = [step for step, prior in INSTALLED_PREDECESSOR.items() if prior == prior_step]
        if (getattr(args, f'step{prior_step}') is not None) != (INSTALLED_PREDECESSOR.get(args.step) == prior_step):
            parser.error(f'--step{prior_step} is required only for Step 3.6.{followers[0]}'
                         + (f' and Step 3.6.{followers[-1]}' if len(followers) > 1 else ''))
    if args.firmware_dir is not None and (args.step < ESP_FIRMWARE_STEP or not args.firmware_dir.is_dir()):
        parser.error(f'--firmware-dir is a directory, from Step 3.6.{ESP_FIRMWARE_STEP} on')
    if args.mthp_mode is not None and args.step < FORWARD_BOOT_STEP:
        parser.error(f'--mthp-mode is for Step 3.6.{FORWARD_BOOT_STEP} on')
    if args.cpuidle is not None and args.step < CPUIDLE_STEP:
        parser.error(f'--cpuidle is for Step 3.6.{CPUIDLE_STEP} on')
    if args.step >= FORWARD_BOOT_STEP and args.mthp_mode is None:
        args.mthp_mode = MTHP_DEFAULT
    pads = args.pads.split(',')
    if not pads or len(set(pads)) != len(pads) or not set(pads) <= set(PADS):
        parser.error(f'--pads: a comma-separated subset of {", ".join(PADS)}')

    def per_pad(specs, option, first_step):
        table = {}
        for spec in specs:
            pad, sep, value = spec.partition('=')
            if not sep or pad not in pads or pad in table or not value:
                parser.error(f'{option} PAD=VALUE with PAD one of --pads, once each')
            table[pad] = Path(value)
        if table and args.step < first_step:
            parser.error(f'{option} is for Step 3.6.{first_step} on')
        return table
    identities = {pad: unit_identity_values(path) for pad, path in
                  per_pad(args.unit_identity, '--unit-identity', IDENTITY_STEP).items()}
    selectors = per_pad(args.selector_v2, '--selector-v2', INSTALLED_ROLLBACK_STEP)
    if args.step >= SELECTOR_INSTALLED_STEP and set(selectors) != set(pads) and args.predecessor_step is None:
        parser.error(f'Step 3.6.{SELECTOR_INSTALLED_STEP} on: --selector-v2 names the signed boot_a of every unit of --pads')
    if args.predecessor_step is not None and args.predecessor_step < SELECTOR_INSTALLED_STEP - 1 and selectors:
        parser.error('--selector-v2: a unit on a line before Step 3.6.27 runs its inherited selector')
    assert digest(args.avbtool) == 'e5a664a38db623da00f080219bc0ee60a640a9dc4a872803616fae4938ac749b'
    out = args.out.resolve()
    prior = args.predecessor.resolve()
    release = f's36p{args.step}'
    kit = out / f'inst-{release}'
    old = prior / 'inst-s36p15'
    live = out / f'ul-{release}/live'
    prior_live = prior / 'ul-s36p15/live'
    # Check the inherited selector before copying any release files. Older
    # kits can lack provenance or carry metadata from another build.
    policy = '--allow-neutral-sprites' if args.allow_neutral_sprites else '--require-private-sprites'
    packed = old / 'boot/boot-piano-selector-s36p15-v12.img'
    packer = runpy.run_path(str(REPO / 'tooling/switch/pack-selector.py'))
    try:
        sprites = packer['selector_sprites'](packed, allow_neutral=args.allow_neutral_sprites)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    pins = read(old / 'pins.json')
    status = read(live / 'live.json')
    trust = (out / f'K-{release}.macho.trustcache').read_bytes()
    assert sha(trust) == status['trust']['sha256'] == digest(live / 'kernel.macho.trustcache')
    assert digest(live / 'userland-update.tar') == status['archive_sha256']
    assert digest(prior_live / 'userland-update.tar') == pins['archive_sha256']
    assert digest(prior_live / 'staging/SHA256SUMS') == pins['stage_sums_sha256']
    alternate = (getattr(args, f'step{INSTALLED_PREDECESSOR[args.step]}')
                 if args.step in INSTALLED_PREDECESSOR else None)
    if alternate:
        alternate = alternate.resolve()
        alternate_step = str(INSTALLED_PREDECESSOR[args.step])
        alternate_release = f's36p{alternate_step}'
        alternate_kit = alternate / f'inst-{alternate_release}'
        alternate_pins = read(alternate_kit / 'pins.json')
        unit_sums = {UNIT_PREDECESSOR_STAGE_SUMS.get((alternate_step, pad), PREDECESSOR_STAGE_SUMS[alternate_step]) for pad in pads}
        assert len(unit_sums) == 1, f'the units of --pads run different Step 3.6.{alternate_step} builds: compose them apart'
        pins['live_predecessors'] = {'15': PREDECESSOR_STAGE_SUMS['15'], alternate_step: unit_sums.pop()}
        assert pins['stage_sums_sha256'] == pins['live_predecessors']['15']
        assert (digest(alternate / f'ul-{alternate_release}/live/staging/SHA256SUMS') ==
                alternate_pins['stage_sums_sha256'] == pins['live_predecessors'][alternate_step])
        if args.step >= 20:
            assert status['installed_trust_sha256'] == alternate_pins['trust_sha256']

    release_helpers = types.ModuleType('release')
    release_helpers.sha = sha
    sys.modules['release'] = release_helpers
    replace = runpy.run_path(str(REPO / 'tooling/w49-ultimate-r5u9d/esp_payloads.py'))['replace_esp_payloads']
    del sys.modules['release']
    if args.audited_kc_dir:
        copy_audited_kernels(args.audited_kc_dir, out, release,
                             {20: 20, 21: 21, 22: 22, 23: 23, 24: 24, 25: 25, 26: 26, 27: 27, 28: 28, 29: 29, 30: 30, 31: 31, 32: 32, 33: 33, 34: 33, 35: 35, 36: 36, 37: 36, 38: 36, 39: 36, 40: 36, 41: 36}.get(args.step, 17))
    new_kernels = rebuilt_kernel_pins(out, release) if args.step >= 17 else {}
    old_tag = pins['tag']
    tag = f"k{new_kernels['kc_sha256'][:8]}" if new_kernels else old_tag
    if args.cpuidle is not None:
        tag += f'-ci{args.cpuidle}'
    replacements = {ROOT + '.trustcache': trust}
    if new_kernels:
        replacements[ROOT] = (out / f'KC-{release}-beta1.bin').read_bytes()
    if args.step >= ESP_FIRMWARE_STEP:
        # Both lanes pin the same files: the 26C60 collection boots from the same ESP firmware directory.
        lane_pins = [firmware.pins_in((out / f'KC-{release}-{lane}.bin').read_bytes()) for lane in ('beta1', '26c60')]
        assert lane_pins[0] == lane_pins[1], 'the two collections pin different firmware files'
    for folder in ('fd', 'boot'):
        (kit / folder).mkdir(parents=True)
        for source in sorted((old / folder).iterdir()):
            clone(source, kit / folder / source.name.replace('s36p15', release))
    boot_dir = kit / 'boot'
    unsigned = boot_dir / f'boot-piano-selector-{release}-v12.img'
    pubkey = boot_dir / 'boot-signing.pub.pem'
    for record in (boot_dir / 'boot-v12.json', unsigned.with_suffix(unsigned.suffix + '.avb.json')):
        write(record, {**read(record), **sprites})

    for pad, (serial, expected_seed) in PADS.items():
        if pad not in pads:
            continue
        old_pins = pins['pads'][pad]
        old_persist = old / 'persist' / pad
        old_esp = old_persist / f'esp-s36p15-{pad}-{old_tag}.img'
        old_selector = old_persist / f'boot-piano-selector-s36p15-v12-{pad}-signed.img'
        selector = boot_dir / f'boot-piano-selector-{release}-v12-{pad}-signed.img'
        old_meta = read(old_esp.with_suffix('.json'))
        if alternate:
            old_pins['live_esps'] = {'15': {'image': old_esp.name, 'sha256': old_pins['new']}}
            alternate_pad = alternate_pins['pads'][pad]
            # The composed forward ESP, f"esp-{alternate_release}-{pad}-{alternate_pins['tag']}.img", unless the unit
            # runs a later image of the same release (Path B provisioning: new_image, or the -pathb.img beside it).
            alternate_esp = alternate_esp_path(alternate_kit / 'persist' / pad, alternate_release, pad,
                                               alternate_pins['tag'], alternate_pad)
            alternate_meta = read(alternate_esp.with_suffix('.json'))
            assert alternate_meta['sha256'] == alternate_pad['new'] == digest(alternate_esp)
            assert alternate_meta['seed'] == old_meta['seed']
            assert alternate_pad['signed_boot']['sha256'] == old_pins['signed_boot']['sha256']
            if int(alternate_step) < INSTALLED_ROLLBACK_STEP:
                assert (alternate_pad['rollback']['image'], alternate_pad['rollback']['sha256']) == (old_esp.name, old_pins['new'])
            else:
                # The predecessor itself rolled back to its own installed predecessor (Step 3.6.27 on): the table's, or an
                # earlier step's for a unit built with --predecessor-step (pad2's S36p29 rolls back to S36p26), or, for a
                # respin over its own step (pad2's S36p29b over S36p29), an image of that step under another KC tag.
                held = re.fullmatch(rf'esp-s36p(\d+)-{pad}-(k[0-9a-f]{{8}}(?:-ci\d+)?)(-pathb)?\.img', alternate_pad['rollback']['image'])
                assert held and (int(held[1]) <= PREDECESSOR_TABLE[int(alternate_step)] or
                                 (held[1] == alternate_step and held[2] != alternate_pins['tag'])), alternate_pad['rollback']['image']
                assert alternate_pins['tag'] != tag or alternate_step != str(args.step), 'a respin needs a new KC tag'
            old_pins['live_esps'][alternate_step] = {'image': alternate_esp.name, 'sha256': alternate_pad['new']}
        admissible = old_pins['live_esps'].values() if alternate else (
            {'image': old_esp.name, 'sha256': old_pins['new']},)
        ledger = read(args.ledger_root / serial / 'installed.json')
        assert any((ledger['image'], ledger['sha256']) == (entry['image'], entry['sha256'])
                   for entry in admissible)
        assert old_meta['sha256'] == old_pins['new'] == digest(old_esp)
        assert old_meta['seed']['identity_sha256'] == ledger['seed']['identity_sha256']
        assert old_meta['files'][ROOT] == pins['kc_sha256']
        assert old_meta['files'][ROOT + '.trustcache'] == pins['trust_sha256']
        assert digest(selector) == digest(old_selector) == old_pins['signed_boot']['sha256']
        verify_boot(args.avbtool, args.android_boot, pubkey, selector, unsigned, policy)
        verify_boot(args.avbtool, args.android_boot, pubkey, old_selector, unsigned, policy)

        local = kit / 'persist' / pad
        final = kit / 'esp' / pad / tag
        local.mkdir(parents=True)
        final.mkdir(parents=True)
        image = local / f'esp-{release}-{pad}-{tag}.img'
        pad_replacements, cmdlines, nvram_meta = dict(replacements), {}, None
        if args.step >= FORWARD_BOOT_STEP:
            old_files = common.fat32_read(old_esp, expected_sha=old_pins['new'])['files']
            new_menu, cmdlines = forward_menu(old_files[MENU])
            line = cmdlines[FORWARD_ENTRIES[0]]
            binding = args.ledger_root / serial / 'nvram-binding.bin'
            if 'nvram_path_b_binding_sha256' in ledger:
                assert digest(binding) == ledger['nvram_path_b_binding_sha256'], binding
            plain_adt = forward_adt(old_files[ROOT + '.adt'], line, args.mthp_mode, args.cpuidle,
                                    SWEEP_ARGS if args.step >= SWEEP_STEP else None)
            identity_meta = None
            if pad in identities:
                identity_adt = with_unit_identity(plain_adt, identities[pad])
                new_adt, nvram_meta, handoff = stage_path_b(identity_adt, binding, old_meta['seed'], old_meta['store'], line,
                                                            replacements[ROOT])
                staged_plain = stage_path_b(plain_adt, binding, old_meta['seed'], old_meta['store'], line,
                                            replacements[ROOT])
                identity_meta = identity_record(new_adt, identities[pad], staged_plain[0])
                print(f'PASS {pad}: unit Mac identity in the forward ADT: ' + ', '.join(
                    f'{name} {entry["bytes"]} bytes' for name, entry in identity_meta.items() if isinstance(entry, dict))
                    + ' (values not shown); every other ADT byte is the identity-free forward ADT\'s', flush=True)
            else:
                new_adt, nvram_meta, handoff = stage_path_b(plain_adt, binding, old_meta['seed'], old_meta['store'], line,
                                                            replacements[ROOT])
            if alternate:
                # The installed Path B ADT carries this binding: the forward ADT re-stages the same 120 bytes.
                carried = installed_handoff(subprocess.check_output(['mtype', '-i', alternate_esp,
                                                                     '::/' + ROOT + '.adt']))
                assert carried in (None, handoff), f'{pad}: the staged Path B handoff is not the installed one'
            pad_replacements.update({ROOT + '.adt': new_adt, MENU: new_menu})
            print(f'PASS {pad}: forward menu ({VALIDATION_DISABLES}), ADT piano-oryon-prime-pull=1 '
                  f'piano-cpufreq-schedutil=1 piano-vm-mthp64k={args.mthp_mode}'
                  + (f' piano-cpuidle={args.cpuidle}' if args.cpuidle is not None else '')
                  + ''.join(f' {k}={v}' for k, v in (SWEEP_ARGS.items() if args.step >= SWEEP_STEP else ())) + f', Path B handoff {len(handoff)} bytes '
                  f'(binding {nvram_meta["binding_sha256"][:16]})', flush=True)
        layout, extents, unchanged = replace(Fat32Image, old_esp, image, old_meta['files'], pad_replacements)
        added = {}
        if args.step >= ESP_FIRMWARE_STEP:
            added = esp_firmware_additions(replacements[ROOT], common.fat32_read(image)['files'], args.firmware_dir)
            if added:
                add_esp_files(image, added)
                print(f'PASS {pad}: added {len(added)} pinned firmware file(s) the predecessor ESP lacks: '
                      + ', '.join(sorted(added)), flush=True)
        image_hash = digest(image)
        fat = common.fat32_read(image, expected_sha=image_hash)
        assert not fat['problems'] and all(fat[k] == v for k, v in old_meta['fat32'].items())
        files = fat['files']
        hashes = {name: sha(data) for name, data in files.items()}
        assert hashes == {**old_meta['files'],
                          **{name: sha(data) for name, data in {**pad_replacements, **added}.items()}}
        if args.step >= ESP_FIRMWARE_STEP:
            assert not esp_firmware_additions(replacements[ROOT], files, None)
        new_cmdlines = {**old_meta['cmdlines'], **cmdlines}
        assert common.check_esp_payloads(files, dict(old_meta, cmdlines=new_cmdlines)) == old_meta['ram_window']
        fsck = check_fat(image)
        print(f'PASS {pad}: forward ESP fsck_msdos -n', flush=True)
        for name, wanted in hashes.items():
            assert sha(subprocess.check_output(['mtype', '-i', image, '::/' + name])) == wanted, name
        with tempfile.TemporaryDirectory(dir=out / 'tmp', prefix=f'{pad}-seed.') as folder:
            paths = [Path(folder) / 'before', Path(folder) / 'after']
            for esp, target in zip((old_esp, image), paths):
                with target.open('wb') as stream:
                    subprocess.run(['mtype', '-i', esp, '::/' + SEED], stdout=stream, check=True)
                assert digest(target) == old_meta['seed']['file_sha256'] == expected_seed
            subprocess.run(['/usr/bin/cmp', *paths], check=True)
            if alternate:
                with paths[1].open('wb') as stream:
                    subprocess.run(['mtype', '-i', alternate_esp, '::/' + SEED], stdout=stream, check=True)
                subprocess.run(['/usr/bin/cmp', *paths], check=True)

        rollback = {'image': old_esp.name, 'sha256': old_pins['new']}
        rollback_boot = {'boot_a': old_selector.name, 'esp': old_esp.name, 'sha256': digest(old_selector)}
        rollback_live = prior_live
        if args.step >= INSTALLED_ROLLBACK_STEP:
            # The unit returns to what it runs now: the installed predecessor's ESP (the ledger's image), its live userland and
            # its signed boot_a (the same bytes as the inherited selector: asserted above against the predecessor's pins).
            rollback = {'image': alternate_esp.name, 'sha256': alternate_pad['new']}
            rollback_boot = {'boot_a': old_selector.name, 'esp': alternate_esp.name, 'sha256': digest(old_selector)}
            rollback_live = alternate / f'ul-{alternate_release}/live'
            assert (ledger['image'], ledger['sha256']) == (rollback['image'], rollback['sha256']), \
                f'{pad}: the ledger does not name the installed predecessor ESP'
        (final / 'kernel.macho.adt').write_bytes(files[ROOT + '.adt'])
        (final / 'unixnu.toml').write_bytes(files[MENU])
        metadata = dict(old_meta, image=image.name, variant=f'step3.6.{args.step}', sha256=image_hash,
                        files=hashes, trust={'sha256': sha(trust)}, rollback=rollback)
        if new_kernels:
            metadata['kc'] = {'sha256': new_kernels['kc_sha256'], 'kernel': new_kernels['kernel']}
        metadata['adt'] = dict(old_meta['adt'], path=str(final / 'kernel.macho.adt'))
        if args.step >= FORWARD_BOOT_STEP:
            metadata.update(cmdlines=new_cmdlines, nvram_path_b=nvram_meta)
            if identity_meta:
                metadata['unit_identity'] = identity_meta
            if args.cpuidle is not None:
                metadata['piano_cpuidle'] = args.cpuidle
            metadata['adt'].update(bytes=len(files[ROOT + '.adt']), sha256=sha(files[ROOT + '.adt']))
            old_pins['menu_sha256'] = sha(files[MENU])
        metadata['step36'] = dict(old_meta['step36'], base_sha256=old_meta['sha256'],
                                  base_path=str(old_esp), replaced=sorted(pad_replacements), layout=layout,
                                  **({'added_from_firmware_dir': sorted(added)} if added else {}),
                                  changed_ranges=extents, outside_bytes_verified=unchanged,
                                  fat_files_mtype_verified=len(hashes), fsck=fsck)
        write(image.with_suffix('.json'), metadata)
        write(final / 'esp.json', dict(metadata, image='esp.img'))
        (final / 'esp.img.sha256').write_text(f'{image_hash}  esp.img\n')
        image.chmod(0o444)
        os.chflags(image, stat.UF_IMMUTABLE)
        (final / 'esp.img').symlink_to(os.path.relpath(image, final))
        (out / f'esp-{release}-{pad}').symlink_to(os.path.relpath(final, out), target_is_directory=True)
        if args.step >= FORWARD_BOOT_STEP:
            # The installer's own offline gates, on the forward set: DarwinBoot writes the ADT's memory plan and the
            # signed image carries the FD; the Path B loader and kernel receipts take the new ADT with the unit's Data.
            subprocess.run([sys.executable, '-I', REPO / 'tooling/persist/check-fastrpc-boot-pair.py',
                            '--adt', final / 'kernel.macho.adt', '--fd', kit / 'fd' / f'fd-{release}.fd',
                            '--boot-image', selector], check=True)
            subprocess.run(['/bin/sh', REPO / 'tooling/persist/qualify-nvram-pathb.sh', '--check', '--unit', pad,
                            '--record', final / 'esp.json', '--esp', final / 'esp.img', '--firmware', selector],
                           check=True)
        for source in (old_esp, old_esp.with_suffix('.json'), old_selector, selector, unsigned):
            clone(source, local / source.name)
        if alternate:
            for source in (alternate_esp, alternate_esp.with_suffix('.json')):
                clone(source, local / source.name)
        rollback_image = local / rollback['image']
        assert digest(rollback_image) == rollback['sha256'], rollback_image
        check_fat(rollback_image)
        os.chflags(rollback_image, stat.UF_IMMUTABLE)
        print(f'PASS {pad}: rollback ESP {rollback["image"]} fsck_msdos -n', flush=True)
        boot_record = read(old_persist / 'boot-v12-s36p15.json')
        boot_record['images'][unsigned.name] = boot_record['images'].pop(unsigned.name.replace(release, 's36p15'))
        boot_record['signed'] = {selector.name: old_pins['signed_boot'], old_selector.name: old_pins['signed_boot']}
        boot_record.update(rollback=rollback_boot, status='AVB verified offline', **sprites)
        if pad in selectors:
            candidate = selectors[pad].resolve()
            if not candidate.name.endswith('-signed.img'):
                raise SystemExit(f'--selector-v2 {pad}: {candidate.name} is not a NAME-signed.img')
            candidate_unsigned = candidate.with_name(candidate.name.removesuffix('-signed.img') + '.img')
            source_dir = str(candidate.parent)
            for source in (candidate, candidate_unsigned):   # verified from the kit's copies, never in the source folder
                clone(source, local / source.name)
            candidate, candidate_unsigned = local / candidate.name, local / candidate_unsigned.name
            verify_boot(args.avbtool, args.android_boot, pubkey, candidate, candidate_unsigned, policy)
            # The DarwinBoot of the candidate takes the forward ESP: the FD pair and the Path B loader receipts.
            subprocess.run([sys.executable, '-I', REPO / 'tooling/persist/check-fastrpc-boot-pair.py',
                            '--adt', final / 'kernel.macho.adt', '--fd', kit / 'fd' / f'fd-{release}.fd',
                            '--boot-image', candidate], check=True)
            subprocess.run(['/bin/sh', REPO / 'tooling/persist/qualify-nvram-pathb.sh', '--check', '--unit', pad,
                            '--record', final / 'esp.json', '--esp', final / 'esp.img', '--firmware', candidate],
                           check=True)
            entry = {'bytes': candidate.stat().st_size, 'sha256': digest(candidate)}
            boot_record['signed'][candidate.name] = entry
            boot_record['images'][candidate_unsigned.name] = {'bytes': candidate_unsigned.stat().st_size,
                                                              'sha256': digest(candidate_unsigned)}
            old_pins['selector_v2'] = {'signed': {'image': candidate.name, **entry},
                                       'unsigned': {'image': candidate_unsigned.name,
                                                    'sha256': digest(candidate_unsigned)},
                                       'source': source_dir}
            if args.step >= SELECTOR_INSTALLED_STEP:
                # The unit runs this image: it is the forward boot_a and the recovery pair's boot_a.
                old_pins['selector_v2']['installed'] = True
                rollback_boot = {'boot_a': candidate.name, 'esp': rollback['image'], 'sha256': entry['sha256']}
                boot_record['rollback'] = rollback_boot
                print(f'PASS {pad}: installed selector {candidate.name} {entry["sha256"]}: AVB, stock footer, FD pair and '
                      'Path B with the forward ESP; the forward and the rollback boot_a (bytes unchanged)', flush=True)
            else:
                print(f'PASS {pad}: candidate selector {candidate.name} {entry["sha256"]}: AVB, stock footer, FD pair and '
                      'Path B with the forward ESP; registered, written only with --with-selector', flush=True)
        write(local / f'boot-v12-{release}.json', boot_record)
        old_pins.update(new=image_hash, rollback=rollback, rollback_boot=rollback_boot,
                        esp_allocated=image.stat().st_blocks * 512,
                        rollback_allocated=rollback_image.stat().st_blocks * 512)
        archive_rollback(rollback_live, kit / 'rollback-userland' / pad, old_pins)
        print(f'PASS {pad}: {len(hashes)} FAT files verified, ESP {image_hash}, cmp Data seed {expected_seed}',
              flush=True)

    shutil.copytree(old / 'pad-side', kit / 'pad-side')
    shutil.copy2(REPO / 'tooling/regress/checks.tsv', kit / 'checks.tsv')
    pins.update(new_kernels)
    pins['pads'] = {pad: entry for pad, entry in pins['pads'].items() if pad in pads}
    pins.update(tag=tag, predecessor_stage_sums_sha256=pins['stage_sums_sha256'],
                stage_sums_sha256=digest(live / 'staging/SHA256SUMS'),
                trust_sha256=sha(trust), archive_sha256=status['archive_sha256'],
                apply_sha256=digest(live / 'apply-update.sh'), checks_sha256=digest(kit / 'checks.tsv'))
    write(kit / 'pins.json', pins)
    (kit / 'FINAL-TAG').write_text(tag + '\n')


if __name__ == '__main__':
    main()
