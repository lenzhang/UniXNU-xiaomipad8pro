#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: the stage decomposition follows yzddmr6/onepluspad-2pro-macos tools/build (kernel.py, drivers.py,
# collection.py, volumes.py) and image/ (apfs_vm.py, assemble_root.py, write_root.py), all BSD-2-Clause-Patent;
# the stage graph, the stamps and the dry-run plans are this repository's (tooling/build/content_hash.py).
"""The volume, trust and ESP stages of the piano 27.3 line on Linux (x86_64 + Docker): plan or run them without
a Mac, skipping stages whose content-hash stamp is still fresh.

    build_linux.py build --stage preflight|adt|apfs|trust|esp|all
                         --inputs DIR --output DIR --collection FILE [--panel boe|csot] [--hw-serial 8HEX]
                         [--unit-identity FILE] [--unique-chip-id HEX] [--systemos-uuid UUID] [--root-volume-uuid UUID]
                         [--trust-bundle FILE] [--account FILE]
                         [--dry-run] [--force] [--json]

    build_linux.py assemble-root MANIFEST_DIR OUT     (the SHNGROOT windows into OUT, OUT.json write plan)
    build_linux.py make-trust STREAM... --base FILE --out FILE   (the inventory streams' trust bundle + gate)

Stage graph: preflight -> adt, apfs -> trust -> esp (adt is independent, esp takes the collection, the ADT and
the trust cache). The kernel, the kexts and the collection come from tooling/pipeline/build-linux; --collection
names the file (out/k27/kc-k27-native.bin of its folder). --dry-run plans on any host: the exact argv of every
step and the stamps' freshness, nothing executed.
K27_* and PIANO_* environment variables pass through to the container unchanged. Steps are never run on macOS: the live stages need Docker and, for the
APFS helper VM, /dev/kvm on Linux.
"""
import argparse
import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path

TOOLING = Path(__file__).resolve().parent
REPO = TOOLING.parents[1]
sys.path.insert(0, str(REPO / 'tooling' / 'build'))
sys.path.insert(0, str(TOOLING))
sys.path.insert(0, str(REPO / 'tooling/pipeline/linux'))
sys.path.insert(0, str(REPO / 'tooling' / 'identity'))
import apfs_vm  # noqa: E402
import content_hash  # noqa: E402
import preflight  # noqa: E402
import unit_identity  # noqa: E402
from image import image  # noqa: E402

PIN = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())
STAGES = ('preflight', 'adt', 'apfs', 'trust', 'esp')
# adt is independent of the collection; the ESP takes the collection, the ADT and the trust cache; the
# single-pool APFS images take the collection (the SystemOS window carries it).
DEPENDS = {
    'preflight': (), 'adt': (), 'apfs': (), 'trust': ('apfs',), 'esp': ('adt', 'trust'),
}
PANELS = ('boe', 'csot')
# Environment prefixes passed through to every container (the pinned-input contract lives there).
ENV_PASS = ('K27_', 'PIANO_', 'JOBS')
MIB = 1 << 20
ESP_SECTORS = 256 * MIB // 512   # the payload is about 85 MB (the collection), and FAT32 starts at 33 MiB


class PlanError(Exception):
    pass


@dataclass
class Step:
    """One command of a stage plan: argv, extra env, working dir."""
    argv: list
    desc: str = ''
    env: dict = field(default_factory=dict)
    cwd: Path = None

    def display(self):
        argv = [str(a) for a in self.argv]
        prefix = ''
        if self.env:
            prefix = ' '.join(f'{k}={v}' for k, v in sorted(self.env.items())) + ' '
        if self.cwd is not None:
            prefix += f'(cd {self.cwd}) '
        return prefix + shlex.join(argv)


@dataclass
class Settings:
    inputs: Path
    output: Path
    panel: str = ''
    hw_serial: str = ''
    unit_identity: Path = None
    unique_chip_id: str = ''
    systemos_uuid: str = ''
    root_volume_uuid: str = ''
    trust_bundle: Path = None
    collection: Path = None
    account: Path = None
    force: bool = False
    jobs: str = ''
    dry_run: bool = False


def resolve(stage):
    """The stage and its dependencies, in run order."""
    order, seen = [], set()

    def visit(name):
        if name in seen:
            return
        seen.add(name)
        for dep in DEPENDS[name]:
            visit(dep)
        order.append(name)

    if stage == 'all':
        for name in STAGES:
            visit(name)
    else:
        visit(stage)
    return order


def check_settings(args):
    """The parsed options into a Settings; every problem at once, before any plan exists."""
    problems = []
    if args.panel and args.panel not in PANELS:
        problems.append(f'--panel must be one of {", ".join(PANELS)}')
    if args.hw_serial:
        serial = args.hw_serial.strip().lower()
        if len(serial) != 8 or any(c not in '0123456789abcdef' for c in serial):
            problems.append('--hw-serial must be exactly 8 hex digits (the ABL fastboot serial)')
        args.hw_serial = serial
    if args.unique_chip_id:
        chip = args.unique_chip_id.strip().lower()
        if len(chip) != 16 or any(c not in '0123456789abcdef' for c in chip):
            problems.append('--unique-chip-id must be exactly 16 hex digits')
        args.unique_chip_id = chip
    inputs, output = Path(args.inputs or ''), Path(args.output or '')
    if not args.json:
        if not args.inputs:
            problems.append('--inputs is required (the Apple downloads and the private inputs live there)')
        elif not inputs.is_dir():
            problems.append(f'inputs directory not found: {inputs}')
        if not args.output:
            problems.append('--output is required (the build tree)')
    if problems:
        raise PlanError('; '.join(problems))
    unit_identity = getattr(args, 'unit_identity', None)
    if not isinstance(unit_identity, (str, os.PathLike)) or not str(unit_identity):
        unit_identity = None
    return Settings(inputs=inputs, output=output, panel=args.panel or '', hw_serial=args.hw_serial or '',
                    unit_identity=Path(unit_identity) if unit_identity is not None else None,
                    unique_chip_id=args.unique_chip_id or '', systemos_uuid=args.systemos_uuid or '',
                    root_volume_uuid=args.root_volume_uuid or '', trust_bundle=args.trust_bundle,
                    collection=args.collection, account=args.account,
                    force=args.force, jobs=os.environ.get('JOBS', ''),
                    dry_run=args.dry_run)


def unit_identity_path(settings):
    """The unit's Mac identity file: --unit-identity, else $PIANO_DEV_HOME/units/<hw-serial>/mac-identity.toml."""
    if settings.unit_identity is not None:
        return Path(settings.unit_identity)
    if not settings.hw_serial:
        return None
    root = Path(os.environ.get('PIANO_DEV_HOME', Path.home() / '.config/piano'))
    return root / 'units' / settings.hw_serial.lower() / 'mac-identity.toml'


def ensure_unit_identity(settings):
    """The unit's mac-identity.toml, created once (mode 0600, fresh random values) when a unit is named."""
    path = unit_identity_path(settings)
    if path is None or path.is_file():
        return path
    text = unit_identity.render(unit_identity.generate())
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        return path
    except OSError as error:
        raise PlanError(f'{path}: unit identity not written ({error.strerror or type(error).__name__})') from None
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as stream:
            os.fchmod(fd, 0o600)   # whatever the umask
            stream.write(text)
    except OSError as error:
        path.unlink(missing_ok=True)
        raise PlanError(f'{path}: unit identity not written ({error.strerror or type(error).__name__})') from None
    return path


def stamp_args(settings, stage):
    """The build args that participate in a stage's freshness."""
    parts = [stage]
    if stage in ('adt', 'esp'):
        parts += [f'panel={settings.panel}' if settings.panel else 'panel=',
                  f'hw-serial={settings.hw_serial}' if settings.hw_serial else 'hw-serial=']
    if stage == 'adt':
        parts += [f'unique-chip-id={settings.unique_chip_id}' if settings.unique_chip_id
                  else 'unique-chip-id=']
        identity = unit_identity_path(settings)
        if identity is not None:
            digest = content_hash.sha256_file(identity) if identity.is_file() else 'missing'
            parts.append(f'unit-identity={digest}')
    if stage in ('adt', 'apfs', 'esp'):
        parts += [f'systemos-uuid={settings.systemos_uuid}' if settings.systemos_uuid else 'systemos-uuid=',
                  f'root-uuid={settings.root_volume_uuid}' if settings.root_volume_uuid else 'root-uuid=']
    parts.append(f'container={image()}')
    return parts


def stamp_env(settings, stage):
    """The passed-through environment values that participate in the stage's freshness: every effective
    K27_*/PIANO_*/JOBS variable and the selected macOS build's K273_PINS."""
    return sorted(set(pass_env()) | {'K273_PINS'})


def stage_target(settings, stage):
    out = settings.output
    return {
        'adt': out / 'adt' / ('piano-k273.adt' if not settings.panel else f'piano-k273-{settings.panel}.adt'),
        'apfs': out / 'apfs' / 'root.img',
        'trust': out / 'trust' / 'kernel.macho.trustcache',
        'esp': out / 'esp' / 'esp.img',
    }.get(stage)


STAMP_INPUTS = {
    'adt': lambda s: ['dts/piano.dts', 'configs/k273-adt.toml', 'tooling/adt/make-piano-adt.py'],
    'apfs': lambda s: ['pins/linux-build.lock.toml', 'tooling/linux-build/preflight.py', 'tooling/linux-build/apfs_vm.py',
                       'tooling/userland/account-setup/account_seed.py', 'tooling/userland/piano-keyboard-type.sh',
                       'tooling/linux-build/patches', 'tooling/native/make-root-manifest.py',
                       'tooling/k273/systemos-shims', str(preflight.selected_pins_path()), *apfs_artifact_specs(s)],
    'trust': lambda s: ['tooling/linux-build/preflight.py', 'tooling/linux-build/trust_gate.py',
                        'tooling/linux-build/macho_inventory.c', str(preflight.selected_pins_path()),
                        *trust_artifact_specs(s)],
    'esp': lambda s: ['tooling/bootimg', str(preflight.selected_pins_path()), *esp_artifact_specs(s)],
}


def apfs_artifact_specs(settings):
    """The apfs stage's consumed artifacts: the collection, the selected build's Apple images and the
    private Data seed when one is given."""
    specs = [str(settings.collection)]
    for name in ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg'):
        specs.append(str(settings.inputs / preflight.apple_dir() / name))
    if settings.account is not None:
        specs.append(str(settings.account))
    return specs


def trust_artifact_specs(settings):
    """The trust stage's consumed artifacts: the scanned images (the SystemOS window, the selected build's
    OS window and the Data seed) and the private base bundle."""
    specs = [str(settings.output / 'apfs' / 'systemos.img'),
             str(settings.inputs / preflight.apple_dir() / 'OS.dmg'),
             str(settings.output / 'apfs' / 'data.img')]
    if settings.trust_bundle is not None:
        specs.append(str(settings.trust_bundle))
    return specs


def esp_artifact_specs(settings):
    """The esp stage's consumed artifacts: the collection, the trust cache and the ADT."""
    return [str(settings.collection),
            str(settings.output / 'trust' / 'kernel.macho.trustcache'),
            str(stage_target(settings, 'adt'))]


def is_fresh(settings, stage):
    target = stage_target(settings, stage)
    if target is None or not content_hash.read_stamp(target):
        return False, ['no stamp recorded']
    return content_hash.is_fresh(target, root=REPO, inputs=STAMP_INPUTS[stage](settings),
                                 args=stamp_args(settings, stage), env=stamp_env(settings, stage))


def record_stamp(settings, stage):
    target = stage_target(settings, stage)
    if target is None:
        return
    content_hash.record(target, root=REPO, inputs=STAMP_INPUTS[stage](settings),
                        args=stamp_args(settings, stage), env=stamp_env(settings, stage))


def pass_env():
    """The K27_*/PIANO_*/JOBS variables the container inherits."""
    return {k: v for k, v in os.environ.items() if k.startswith(ENV_PASS) and k != 'PIANO_HW_SERIAL'}


def collection(settings):
    """The linked collection the caller names, or a plan error saying where it comes from."""
    if settings.collection is None or not settings.collection.is_file():
        raise PlanError(f'--collection FILE is required (now {settings.collection}): tooling/pipeline/build-linux makes it')
    return settings.collection


def verify_apple_images(settings):
    """Check the selected build's three images against its member pins before APFS or trust planning."""
    problems = [message for _, message in preflight.image_problems(settings.inputs)]
    if problems:
        raise PlanError('; '.join(problems))


# ---- stage builders: each returns its steps; the target lives in stage_target() ----

def stage_preflight(settings):
    argv = [sys.executable, REPO / 'tooling/linux-build/preflight.py', '--inputs', settings.inputs,
            '--output', settings.output, '--platform', 'linux']
    if settings.trust_bundle is not None:
        argv += ['--trust-bundle', settings.trust_bundle]
    return [Step(argv, 'the one-pass host, Docker, KVM, disk and Apple-input check')]


def container_run(step_args, settings, desc, mounts=(), env=None):
    """A docker run of build-linux's image: the project at /project, the stage products at /build/out, MOUNTS
    [(host folder, folder in the container)] read-only beside them."""
    argv = ['docker', 'run', '--rm', '--network', 'none', '--user', f'{os.getuid()}:{os.getgid()}',
            '--memory', '14g', '--memory-swap', '20g', '-v', f'{REPO}:/project:ro', '-v', f'{settings.output}:/build/out']
    for host, inside in mounts:
        argv += ['-v', f'{host}:{inside}:ro']
    for key, value in sorted({**pass_env(), **(env or {})}.items()):
        argv += ['-e', f'{key}={value}']
    argv += [image(), *step_args]
    return Step(argv, desc)


def stage_adt(settings):
    """The piano ADT for the k273 line: the repo's generator with the per-unit hw serial, in the image (it has
    dtc); the panel variant (BOE or CSOT, the GPIO100 panel id) is recorded in the stamp and passed on in
    PIANO_PANEL. UNIXNU_RESEARCH names the folder of the pinned source checkouts, as for the other builders."""
    research = os.environ.get('UNIXNU_RESEARCH')
    if not research:
        raise PlanError('UNIXNU_RESEARCH is required: the folder with UniXNU and UniXNU-sm8750-common '
                        '(build-linux --setup keeps them in $PIANO_DEV_HOME/linux/sources)')
    argv = ['python3', '-B', '/project/tooling/adt/make-piano-adt.py', Path('/build/out') / stage_target(settings, 'adt').relative_to(settings.output),
            '--unique-chip-id', settings.unique_chip_id, '--identity', '/project/configs/k273-adt.toml',
            '--data', '--trust']
    if settings.hw_serial:
        argv += ['--hw-serial', settings.hw_serial]
    mounts = [(research, '/research')]
    identity = ensure_unit_identity(settings)
    if identity is not None:
        identity = identity.resolve()
        mounts.append((identity.parent, '/unit-identity'))
        argv += ['--unit-identity', f'/unit-identity/{identity.name}']
    if settings.systemos_uuid:
        argv += ['--systemos-uuid', settings.systemos_uuid]
    if settings.root_volume_uuid:
        argv += ['--root-volume-uuid', settings.root_volume_uuid]
    env = {'UNIXNU_RESEARCH': '/research', **({'PIANO_PANEL': settings.panel} if settings.panel else {})}
    return [Step(['mkdir', '-p', stage_target(settings, 'adt').parent], 'the stage folder'),
            container_run(argv, settings, 'the k114cap piano ADT (BOE/CSOT panel variant recorded)',
                          mounts=mounts, env=env)]


# ---- step helper subcommands (the steps invoke build_linux.py itself) ----

def cmd_assemble_root(manifest_dir, out):
    """The SHNGROOT root image: the 4096-byte manifest at byte 0, every window of the layout at its
    1 MiB-aligned offset, each checked against its layout digest, then the image digest and the write
    plan (tooling/k273/make-root-image.sh's record)."""
    import hashlib
    manifest_dir, out = Path(manifest_dir), Path(out)
    layout = json.loads((manifest_dir / 'layout.json').read_text())
    windows = layout['windows']
    total = max(w['offset'] + w['size'] for w in windows)
    if total % MIB:
        raise SystemExit(f'layout does not end 1 MiB-aligned: {total}')
    manifest_bytes = (manifest_dir / 'manifest.bin').read_bytes()
    with out.open('wb') as image:
        image.truncate(total)
        image.seek(0)
        image.write(manifest_bytes)
        for window in windows:
            source = Path(window['image'])
            digest = hashlib.sha256()
            image.seek(window['offset'])
            with source.open('rb') as stream:
                while chunk := stream.read(64 << 20):
                    digest.update(chunk)
                    image.write(chunk)
            if digest.hexdigest() != window['sha256']:
                sys.exit(f"{source}: sha256 {digest.hexdigest()} is not the layout's {window['sha256']}")
            print(f"{window['name']}: {window['size']} bytes at {window['offset']:#x}")
    with out.open('rb') as stream:
        root_sha = hashlib.file_digest(stream, 'sha256').hexdigest()
    record = dict(image_bytes=total, image_sha256=root_sha,
                  manifest_sha256=hashlib.sha256(manifest_bytes).hexdigest(),
                  windows=[{k: w[k] for k in ('name', 'offset', 'size', 'sha256')} for w in windows])
    Path(str(out) + '.json').write_text(json.dumps(record, indent=2) + '\n')
    out.chmod(0o600)
    print(f'{out}: {total} bytes, sha256 {root_sha}')


def cmd_make_trust(streams, base, out):
    """The trust bundle from Mach-O inventory streams: trust_gate.make_trust (the own module prepended to
    the base), then the coverage gate; an unsigned signable record fails the stage, and an unexpectedly
    empty inventory (a mounted-tree scan that found nothing) fails it too."""
    import trust_gate
    records = []
    for stream in streams:
        records += trust_gate.inventory_records(stream)
    if not records:
        sys.exit('the inventory streams hold no Mach-O records: refusing an empty trust bundle '
                 '(the mounted-tree scan found nothing)')
    try:
        bundle = trust_gate.make_trust(records, Path(base).read_bytes())
    except ValueError as error:
        sys.exit(f'{error}')
    absent = trust_gate.coverage(dict(records=records), bundle)
    Path(out).write_bytes(bundle)
    Path(str(out) + '.inventory.json').write_text(json.dumps(dict(records=records), indent=2) + '\n')
    if absent:
        sys.exit(1)


def cmd_esp_record(esp, out, panel=''):
    """The ESP build record: the payload files read back through mtools (independent of the writer), their
    digests, and the ESP's own. No per-unit value is recorded."""
    esp, out = Path(esp), Path(out)
    import hashlib as _hashlib
    payloads = {}
    for dest in ('Payloads/k273/kernel.macho', 'Payloads/k273/kernel.macho.adt',
                 'Payloads/k273/kernel.macho.trustcache'):
        result = subprocess.run(['mcopy', '-i', str(esp), '::' + dest, '-'], capture_output=True, check=True)
        payloads[dest] = _hashlib.sha256(result.stdout).hexdigest()
    record = dict(esp=str(esp), esp_sha256=_hashlib.file_digest(esp.open('rb'), 'sha256').hexdigest(),
                  payloads=payloads, line='k273', panel=panel or 'default',
                  entry='Payloads/k273 (DarwinBoot loads PATH, PATH.adt and PATH.trustcache per entry)')
    out.write_text(json.dumps(record, indent=2) + '\n')
    print(f'{out}: {len(payloads)} payload files, esp sha256 {record["esp_sha256"][:16]}...')


def stage_apfs(settings):
    """The single-pool APFS products: plan (any host), then the mkapfs host commands, the KVM helper jobs
    (SystemOS window, Data seed) and the SHNGROOT root manifest, all through tooling/linux-build/apfs_vm.py.
    The plan record is written beside the stage's steps; --dry-run regenerates it, nothing else runs."""
    apple = preflight.apple_dir()
    os_img = settings.inputs / apple / 'OS.dmg'
    cryptex = settings.inputs / apple / 'SystemOS.cryptex.dmg'
    app = settings.inputs / apple / 'App.cryptex.dmg'
    collection(settings)
    verify_apple_images(settings)
    work = settings.output / 'apfs'
    try:
        record = apfs_vm.plan(work, os_img, cryptex, app, REPO / 'tooling/k273/systemos-shims',
                              account=settings.account,
                              systemos_uuid=settings.systemos_uuid or apfs_vm.SYSTEMOS_UUID,
                              premounted=[settings.root_volume_uuid, settings.systemos_uuid] if
                              (settings.root_volume_uuid and settings.systemos_uuid) else None)
    except apfs_vm.PlanError as error:
        raise PlanError(str(error)) from None
    problems = apfs_vm.check_plan(record)
    if problems:
        raise PlanError('; '.join(problems))
    plan_path = work / 'apfs-plan.json'
    plan_path.write_text(json.dumps(record, indent=2, default=str) + '\n')
    steps = [Step(['cat', plan_path], 'the plan record (host commands, jobs, root manifest)')]
    for argv in record['host_commands']:
        steps.append(Step(argv, 'mkapfs / shims staging on the Linux host'))
    steps.append(Step([sys.executable, TOOLING / 'apfs_vm.py', 'run', plan_path, '--work', work / 'vm-work'],
                      'the KVM helper jobs: SystemOS window and Data seed (plan anywhere, run on Linux)'))
    steps.append(root_command_step(record, work))
    steps.append(Step([sys.executable, TOOLING / 'build_linux.py', 'assemble-root', work / 'manifest',
                       work / 'root.img'], 'the SHNGROOT manifest and its two windows as the root image'))
    return steps


def root_command_step(record, work):
    """The plan's root_command as a step: the SHNGROOT manifest generation executed after the guest jobs,
    validated (layout.json and manifest.bin must exist) before assemble-root reads them."""
    manifest = Path(work) / 'manifest'
    command = ' '.join(shlex.quote(str(c)) for c in record['root_command'])
    validate = f'test -f {shlex.quote(str(manifest / "layout.json"))} && ' \
               f'test -f {shlex.quote(str(manifest / "manifest.bin"))}'
    return Step(['bash', '-c', f'{command} && {validate}'],
                'the plan root_command: the SHNGROOT manifest generation (layout.json + manifest.bin)')


def stage_trust(settings):
    """The full Mach-O scan of the final images and the trust cache: the static scanner compiled in the
    kit container, run inside the isolated APFS helper VM over the mounted SystemOS, OS and Data trees
    (the expected /image/... path prefixes preserved; the raw image files are never directory-walked),
    then the own module prepended to the private base bundle and the coverage gate (any unsigned ARM64
    userspace slice fails the stage)."""
    verify_apple_images(settings)
    base = settings.inputs / preflight.apple_dir() / 'OS.dmg'
    images = [settings.output / 'apfs' / 'systemos.img', base, settings.output / 'apfs' / 'data.img']
    for path in images:
        if not path.is_file():
            raise PlanError(f'{path} missing: the apfs stage provides it')
    if not settings.trust_bundle:
        raise PlanError('--trust-bundle is required for the trust stage (the private 27.0.1 base bundle)')
    work = settings.output / 'trust'
    scanner = work / 'macho_inventory'
    stream = work / 'inventory.bin'
    try:
        record = apfs_vm.plan_inventory(work, images[0], images[1], images[2], scanner)
    except apfs_vm.PlanError as error:
        raise PlanError(str(error)) from None
    problems = apfs_vm.check_plan(record)
    if problems:
        raise PlanError('; '.join(problems))
    plan_path = work / 'inventory-plan.json'
    plan_path.write_text(json.dumps(record, indent=2, default=str) + '\n')
    steps = [Step(argv, 'stage the raw MACHINV1 stream disk on the Linux host')
             for argv in record['host_commands']]
    steps += [
        container_run(['bash', '-c',
                       'mkdir -p /build/out/trust && '
                       'cc -O2 -static -std=c11 /project/tooling/linux-build/macho_inventory.c '
                       '-o /build/out/trust/macho_inventory'],
                      settings, 'the static Mach-O inventory scanner compiled in the kit container'),
        Step([sys.executable, TOOLING / 'apfs_vm.py', 'run', plan_path, '--work', settings.output / 'apfs/vm-work'],
              'the KVM inventory job: the mounted SystemOS, OS and Data trees scanned in the helper VM'),
        Step([sys.executable, TOOLING / 'build_linux.py', 'make-trust', stream,
              '--base', settings.trust_bundle, '--out', stage_target(settings, 'trust')],
             'the trust bundle: own module + base, then the coverage gate'),
    ]
    return steps


def stage_esp(settings):
    """The ESP payload: the collection, the panel-variant ADT and the trust cache into a FAT image
    (mtools), a record with every digest."""
    adt = stage_target(settings, 'adt')
    for path in (collection(settings), settings.output / 'trust' / 'kernel.macho.trustcache', adt):
        if not path.is_file():
            raise PlanError(f'{path} missing: the adt and trust stages provide it')
    esp = stage_target(settings, 'esp')
    payload = [('Payloads/k273/kernel.macho', settings.collection),
               ('Payloads/k273/kernel.macho.adt', adt),
               ('Payloads/k273/kernel.macho.trustcache', settings.output / 'trust' / 'kernel.macho.trustcache')]
    copy = ' && '.join(f'mcopy -i {shlex.quote(str(esp))} {shlex.quote(str(src))} ::{dest}'
                       for dest, src in payload)
    steps = [
        Step(['mkdir', '-p', esp.parent], 'the stage folder'),
        Step(['mformat', '-C', '-F', '-T', ESP_SECTORS, '-i', esp, '::'], 'the ESP FAT32 image'),
        Step(['bash', '-c', f'mmd -i {shlex.quote(str(esp))} ::Payloads && '
                            f'mmd -i {shlex.quote(str(esp))} ::Payloads/k273 && ' + copy],
             'the entry payload: the collection, the ADT and the trust cache'),
        Step([sys.executable, TOOLING / 'build_linux.py', 'esp-record', esp,
              '--out', settings.output / 'esp' / 'build-esp.json'],
             'the ESP record: every payload file, its digest and the line'),
    ]
    return steps


# ---- runner ----

BUILDERS = {
    'preflight': stage_preflight, 'adt': stage_adt, 'apfs': stage_apfs, 'trust': stage_trust, 'esp': stage_esp,
}
# Stages that run containers or the APFS helper VM: on a non-Linux host they refuse live execution
# (plan with --dry-run there; docs/linux-build.md).
LIVE_ONLY = ('apfs', 'trust', 'esp')


def execute(steps):
    """Run the steps of a stage (live)."""
    for step in steps:
        argv = [str(a) for a in step.argv]
        env = dict(os.environ, **{k: str(v) for k, v in step.env.items()}) if step.env else None
        print('+', shlex.join(argv), flush=True)
        subprocess.run(argv, check=True, env=env, cwd=step.cwd)


def plan_text(stage, steps, settings, fresh, reasons):
    """The --dry-run rendering: every step."""
    lines = [f'stage {stage}: target {stage_target(settings, stage) or "-"} '
             f'({"fresh" if fresh else "stale: " + "; ".join(reasons)})']
    for step in steps:
        lines.append('  ' + step.display())
    return '\n'.join(lines)


def run_stage(settings, stage, want_json=False):
    """Plan the stage, then print the plan (--dry-run) or run it (Linux host; stamp skips fresh stages)."""
    if not settings.dry_run and not want_json and stage in LIVE_ONLY and sys.platform != 'linux':
        raise PlanError(f'{stage} runs its containers/helper VM only on a Linux host; on this host use '
                        '--dry-run to plan (docs/linux-build.md)')
    steps = BUILDERS[stage](settings)
    target = stage_target(settings, stage)
    fresh, reasons = (False, ['no stamp recorded']) if target is None else is_fresh(settings, stage)
    if settings.dry_run or want_json:
        if want_json:
            print(json.dumps(dict(stage=stage, target=str(target) if target else None, fresh=fresh,
                                  stale_reasons=reasons,
                                  steps=[dict(argv=[str(a) for a in s.argv], desc=s.desc, env=s.env)
                                          for s in steps]), indent=2))
            return
        print(plan_text(stage, steps, settings, fresh, reasons))
        return
    if fresh and not settings.force:
        print(f'{stage}: fresh (stamp {content_hash.stamp_path(target).name}); skip (--force rebuilds)')
        return
    execute(steps)
    if target is not None and Path(target).is_file():
        record_stamp(settings, stage)
        print(f'{stage}: done, stamp {content_hash.stamp_path(target).name}')


def cmd_build(args):
    settings = check_settings(args)
    stages = resolve(args.stage)
    if not settings.dry_run and not args.json and sys.platform != 'linux':
        live = [stage for stage in stages if stage in LIVE_ONLY]
        if live:
            raise PlanError(f'{", ".join(live)} run their containers/helper VM only on a Linux host; '
                            'on this host use --dry-run to plan (docs/linux-build.md)')
    for stage in stages:
        try:
            run_stage(settings, stage, want_json=args.json)
        except PlanError as error:
            if settings.dry_run or args.json:
                print(f'{stage}: cannot plan yet: {error}')
                continue
            raise


UTILITY = {
    'assemble-root': lambda a: cmd_assemble_root(a.manifest_dir, a.out),
    'make-trust': lambda a: cmd_make_trust(a.streams, a.base, a.out),
    'esp-record': lambda a: cmd_esp_record(a.esp, a.out, os.environ.get('PIANO_PANEL', '')),
}


def parse_utility(argv):
    name, rest = argv[0], argv[1:]
    ap = argparse.ArgumentParser(prog=f'build_linux.py {name}')
    if name == 'assemble-root':
        ap.add_argument('manifest_dir'); ap.add_argument('out')
    elif name == 'make-trust':
        ap.add_argument('streams', nargs='+'); ap.add_argument('--base', required=True); ap.add_argument('--out', required=True)
    elif name == 'esp-record':
        ap.add_argument('esp'); ap.add_argument('--out', required=True)
    return name, UTILITY[name](ap.parse_args(rest))


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if sys.version_info < (3, 12):
        sys.exit(f'Python 3.12 or newer is required; this is {sys.version.split()[0]}')
    if argv and argv[0] in UTILITY:
        parse_utility(argv)
        return 0
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', nargs='?', default='build', choices=('build',), help=argparse.SUPPRESS)
    parser.add_argument('--stage', default='all', help='one stage or all (default all)')
    parser.add_argument('--inputs', help='inputs directory (Apple downloads and private inputs)')
    parser.add_argument('--output', help='build output directory')
    parser.add_argument('--panel', default='', help='BOE or CSOT (the GPIO100 panel id variant of the ADT)')
    parser.add_argument('--hw-serial', default='', help='the unit 8-hex ABL fastboot serial')
    parser.add_argument('--unit-identity', type=Path,
                        help="the unit's mac-identity.toml (created once for --hw-serial when absent; default "
                             "$PIANO_DEV_HOME/units/<hw-serial>/mac-identity.toml)")
    parser.add_argument('--unique-chip-id', default=os.environ.get('PIANO_UNIQUE_CHIP_ID', ''),
                        help='the unit 16-hex unique chip id (the ADT requires one)')
    parser.add_argument('--systemos-uuid', default=os.environ.get('PIANO_SYSTEMOS_UUID', ''),
                        help='the SystemOS volume UUID the apfs stage formats and the ADT names')
    parser.add_argument('--root-volume-uuid', default=os.environ.get('PIANO_ROOT_VOLUME_UUID', ''),
                        help='the OS volume UUID the ADT root-matching names')
    parser.add_argument('--trust-bundle', type=Path, help='the private 27.0.1 base trust bundle')
    parser.add_argument('--collection', type=Path, help='the linked collection of tooling/pipeline/build-linux')
    parser.add_argument('--account', type=Path, help="the first account's private recipe for the made Data seed "
                        '(docs/linux-build.md); without it Setup Assistant runs')
    parser.add_argument('--dry-run', action='store_true', help='print the plan, run nothing')
    parser.add_argument('--force', action='store_true', help='rebuild even when the stamp is fresh')
    parser.add_argument('--json', action='store_true', help='machine-readable plan of the requested stage')
    args = parser.parse_args(argv)
    if args.stage not in STAGES and args.stage != 'all':
        parser.error(f'--stage must be one of {", ".join(STAGES)}, all')
    cmd_build(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())


