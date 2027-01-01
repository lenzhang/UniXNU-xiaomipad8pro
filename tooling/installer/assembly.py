# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/build-support/tablet.py.
# Changed: the transfers are transfer.py and the disk is tooling/persist/volumes/direct.py; the boot files are this repository's
# payload folder (kernel, device tree, trust cache, seed) and the drivers' files; vendor images come from this tablet's Android.
"""Install and update on the tablet: the steps a build on a computer takes, run in the installation environment as root from the release's
prebuilt archives, Apple's own files and this tablet's Android partitions, with the system disk assembled on the macOS partition: in place
(assemble), or beside the installed one (assemble_beside). update() makes the boot files alone, for a macOS that stays.

Every function returns or stages the same things: the ESP files of one version, whose folder below EFI/UniXNU/Payloads the menu names,
the parts of boot_a, and this repository's programs for macOS's own updater. RELEASE says what they are made for."""
from concurrent.futures import ThreadPoolExecutor, wait
from dataclasses import dataclass
import functools
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import threading

from board import REPO
from layout import note
import adopted
import device_tree
import macos_release
import menu_config
import network
import release_files
import stock_firmware
import transfer
from transfer import Progress, download, parse_sha256sums, preflight  # noqa: F401 - environment.Environment takes them from here
import userland_seed

for folder in ('', 'tooling/linux-build', 'tooling/persist', 'tooling/k273', 'tooling/userland/account-setup'):
    sys.path.insert(0, str(REPO / folder))
import account_seed  # noqa: E402
import firmware as run_time_firmware  # noqa: E402
import memory_check  # noqa: E402
from memory_check import until_right  # noqa: E402
import trust_gate  # noqa: E402
from tooling.adt import boot_args  # noqa: E402
from tooling.persist.volumes import apfs_vm, boot, build_volumes, direct, system_disk  # noqa: E402
from tooling.persist.volumes.installation import Window, resume  # noqa: E402, F401

BESIDE, SCRATCH, GIB, PAGE = direct.BESIDE, direct.SCRATCH, direct.GIB, direct.PAGE
MODULE = Path('/lib/modules/apfs.ko')
PROGRAMS = Path('/opt/piano/bin')          # mkapfs, apfsck, macho-inventory and lzma-encode built for the tablet
SUMS = Path('/opt/piano/prebuilt.sha256')  # the release's prebuilt archives: SHA-256, two spaces, file name
PREBUILT = REPO / 'tooling/build/support/prebuilt.py'
UEFI_BYTES = 8 << 20   # of the modules together, when their list is not here yet
ROLES = ('kernel', 'kexts', 'setup')       # the archives an installation takes; the programs are in the last one, as their package
SCAN = 'EFI/UniXNU/scan'                   # what an update needs of the installed system: its volumes and the code it trusts
TRUST_CACHES = ('StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache')   # Apple's, of one macOS
COVER = 'nanosic/piano/MCU_Upgrade.bin'    # the keyboard cover's controller image, as boards/piano/modules.toml names it
BOOT_PARTS = dict(selector='selector.bin', uefi=release_files.UEFI)   # of the setup archive: what boot_a gets behind Android's kernel


def tool(relative):
    return runpy.run_path(str(REPO / relative))


def imported(name, relative):
    spec = importlib.util.spec_from_file_location(name, REPO / relative)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@dataclass
class Release:
    """What the boot files are made for. IDENTITY: identity.load(); HW_SERIAL: the bootloader's; MENU(folder, args): how
    unixnu.toml starts macOS from FOLDER, as (the function that gives its bytes for a line, ARGS with the user's changes); SHELL: the
    environment's (local.LocalSerial)."""
    identity: dict
    hw_serial: str
    menu: object
    shell: object
    out: Path
    progress: object = None
    source: str = None     # the release's download URL, or a directory
    sums: Path = SUMS
    archive_sizes: dict = None
    mirror: Path = None    # a directory of Apple's members, for a test
    published: str = None  # in place of https://raw.githubusercontent.com, for a test: where the UEFI's vendor modules are published
    module: Path = MODULE
    programs: Path = PROGRAMS
    status: object = lambda *args: None   # optional event sink, separate from the download/cancel callback

    def __post_init__(self):
        self.version = (REPO / 'VERSION').read_text().strip()
        self.names = [tool(PREBUILT.relative_to(REPO))['ARCHIVE_NAMES'][role] for role in ROLES]
        self.source = self.source or f'{tool(PREBUILT.relative_to(REPO))["DEFAULT_RELEASE_BASE"]}/v{self.version}'
        self.out = Path(self.out)


def store_window(first, pages, part):
    """tooling/persist/volumes Window of the Data store layout.pool() places on the partition PART."""
    return Window(part.name, (first - part.first) * PAGE, pages, first)


class _LockedProgress:
    """Thread-safe wrapper over transfer.Progress for concurrent UEFI module fetches and network_change cancellation."""

    def __init__(self, progress):
        self.progress = progress
        self.lock = threading.Lock()

    def add(self, count):
        with self.lock:
            return self.progress.add(count)


def _recipe_rows_from_stream(stream):
    recipe = None
    has_image = False
    with tarfile.open(fileobj=stream, mode='r|') as tar:
        for member in tar:
            if not member.isfile():
                continue
            if member.name == f'setup/{release_files.UEFI}':
                has_image = True
            elif member.name == f'setup/{release_files.RECIPE[0]}':
                recipe = json.loads(tar.extractfile(member).read().decode('utf-8'))
    if has_image or not recipe:
        return []
    return [row for row in release_files.recipe_rows(recipe) if not row[0].startswith('tablet://stock/')]


def setup_recipe_rows(cache):
    """Remote [(url, sha256, bytes)] rows of the setup archive's UEFI recipe in CACHE, or [] when uefi.img is prebuilt."""
    archive = Path(cache) / tool(PREBUILT.relative_to(REPO))['ARCHIVE_NAMES']['setup']
    if not archive.is_file():
        return []
    proc = subprocess.Popen(['zstd', '-d', '-q', '-c', str(archive)], stdout=subprocess.PIPE)
    try:
        rows = _recipe_rows_from_stream(proc.stdout)
    finally:
        proc.stdout.close()
        rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f'{archive.name}: zstd exited with {rc}')
    return rows


def setup_recipe_rows_from_bytes(data):
    """Remote [(url, sha256, bytes)] rows from raw .tar.zst bytes DATA of the setup archive."""
    proc = subprocess.Popen(['zstd', '-d', '-q', '-c'], stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def feed():
        try:
            proc.stdin.write(data)
        except BrokenPipeError:
            pass
        finally:
            proc.stdin.close()

    writer = threading.Thread(target=feed, daemon=True)
    writer.start()
    try:
        rows = _recipe_rows_from_stream(proc.stdout)
    finally:
        proc.stdout.close()
        writer.join(5)
        rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f'setup archive: zstd exited with {rc}')
    return rows


def absent(mode, esp_has_env=False, adopted_system=False, change=False, sums=SUMS, sizes=None):
    """(name, bytes) of every file MODE needs that no cache holds whole, checked by SHA-256, among the caches that survive the partition
    step of MODE. SIZES: {archive: bytes} as the release manifest says. bytes None: not known here, or MODE cannot be told at all."""
    if mode == 'restore-android':
        return
    sizes, sums_path = sizes or {}, Path(sums)
    try:
        want = transfer.parse_sha256sums(sums_path.read_text())
        if mode not in ('update', 'reinstall-macos', 'install'):
            raise ValueError(mode)
    except (OSError, ValueError):
        yield mode, None
        return
    # Clean install formats ESP and Shared during the partition step before downloads run, so only RAM / external USB count.
    include_internal = mode != 'install'
    if not (include_internal and esp_has_env):
        if not transfer.find_cached_file('installer.img', sha256=want.get('installer.img'), include_internal=include_internal):
            yield 'installer.img', sizes.get('installer.img')
    archives = tool(PREBUILT.relative_to(REPO))['ARCHIVE_NAMES']
    for role in ROLES:
        name = archives[role]
        expected_sha = want.get(name)
        if role == 'setup':
            data = transfer.read_cached_bytes(name, expected_sha, include_internal=include_internal) if expected_sha else None
            if data is None:
                yield name, sizes.get(name)
                yield 'uefi', UEFI_BYTES   # its list is in that archive
                continue
            try:
                unique_uefi = {row[1]: row for row in reversed(setup_recipe_rows_from_bytes(data))}
            except (OSError, RuntimeError, tarfile.TarError, ValueError):
                yield 'uefi', UEFI_BYTES
                continue
            for url, uefi_sha, uefi_size in unique_uefi.values():
                filename = Path(str(url).split('?', 1)[0]).name
                if not transfer.find_cached_file(filename, sha256=uefi_sha, size=uefi_size, include_internal=include_internal):
                    yield filename, uefi_size
        elif not expected_sha or not transfer.find_cached_file(name, sha256=expected_sha, include_internal=include_internal):
            yield name, sizes.get(name)
    build = macos_release.build()
    _, members = transfer.apple_members(build)
    if mode == 'update' and not change:
        needed = ('KernelCache', *(TRUST_CACHES if adopted_system else ()))
    else:
        needed = transfer.ASSEMBLY
    for comp in needed:
        member = members[comp]
        require_key = comp == 'OS' or bool(member.get('plain'))
        if not transfer.has_cached_apple_member(build, member, require_key=require_key, include_internal=include_internal):
            yield member['file'], member.get('compressed', member['bytes'])


def offline_ready(mode, esp_has_env=False, adopted_system=False, change=False, sums=SUMS):
    """True when 100% of files required by MODE are already present and SHA-256-verified in local caches that survive
    any partition step of MODE, allowing Maintenance Linux to skip Wi-Fi setup completely."""
    return not any(True for _ in absent(mode, esp_has_env, adopted_system, change, sums))


def missing_bytes(*args, **options):
    """What MODE still has to download, for the Wi-Fi page; None when a size is not known. The arguments of absent()."""
    sizes = [size for _, size in absent(*args, **options)]
    return None if None in sizes else sum(sizes)


KEPT_MODULES = 'uefi-modules'   # in release.out: what tablet.py keep_modules() leaves on the tablet for the next version


def prefetch_uefi(release, cache, progress=None):
    """Pre-fetch remote UEFI recipe modules into CACHE/uefi during the download step (while 'Change network or proxy'
    is active), so unpacked() at 65% builds uefi.img completely offline."""
    remote = setup_recipe_rows(cache)
    if not remote:
        return
    unique = {}
    for row in remote:
        unique.setdefault(row[1], row)
    if progress is not None:
        progress.total += sum(size for *_, size in unique.values())
    release.status('uefi')
    published(release, Path(cache) / 'uefi', list(unique.values()), progress=progress)


def published(release, cache, rows, progress=None):
    """The files ROWS, [(url, sha256, bytes)], from their publishers' repositories (or this tablet's Android for tablet://stock/)."""
    cache = Path(cache)
    cache.mkdir(parents=True, exist_ok=True)
    tablet_prefix = 'tablet://stock/'
    tablet_wanted = [row[0].removeprefix(tablet_prefix) for row in rows if row[0].startswith(tablet_prefix)]
    tablet_data = {}
    if tablet_wanted:
        with stock_firmware.stock(release.shell) as reader:
            # The boot menu's touch firmware: uefi_recipe.rebuild() takes another one than the recipe's, or none.
            tablet_data = {name: stock_firmware.find(reader, name) for name in tablet_wanted}
    unique_remote = {}
    for row in rows:
        if not row[0].startswith(tablet_prefix):
            unique_remote.setdefault(row[1], row)
    base_progress = progress if progress is not None else Progress(
        getattr(release, 'progress', None), 'download', sum(size for *_, size in unique_remote.values()))
    track = _LockedProgress(base_progress)

    def fetch_remote(row):
        url, digest, size = row
        if release.published:
            url = release.published + url.removeprefix('https://raw.githubusercontent.com')
        path = cache / digest
        if path.is_file() and transfer.digest(path) == digest:
            if track.add(size) is False:
                raise InterruptedError('download interrupted')
            return
        transfer.get(url, path, track, digest)

    def missing(rows, at_once):
        """The ROWS that did not arrive, and why the last one did not."""
        lost, why = [], None
        with ThreadPoolExecutor(at_once) as pool:
            for row, future in [(row, pool.submit(fetch_remote, row)) for row in rows]:
                try:
                    future.result()
                except InterruptedError:
                    pool.shutdown(cancel_futures=True)
                    raise
                except (OSError, ValueError) as error:   # not reached, or other bytes than the pinned ones
                    lost.append(row)
                    why = error
        return lost, why

    if unique_remote:   # some 175 small files: one lost connection among them must not end an installation (W-469)
        lost, why = missing(unique_remote.values(), 8)
        if lost:
            print(f'{len(lost)} of {len(unique_remote)} files did not arrive, asking once more one by one: {why}', flush=True)
            lost, why = missing(lost, 1)
        if lost:
            raise OSError(f'{len(lost)} of {len(unique_remote)} files did not arrive; what is here stays, try again or use another network or a '
                          f'proxy: {why}') from why

    result = []
    for url, digest, size in rows:
        if url.startswith(tablet_prefix):
            result.append(tablet_data.get(url.removeprefix(tablet_prefix)))
        else:
            result.append((cache / digest).read_bytes())
    return result


def unpacked(release, cache, work):
    """The release's archives, checked, unpacked into WORK/build, and its UEFI made whole."""
    output = work / 'build'
    shutil.rmtree(output, ignore_errors=True)
    output.mkdir(parents=True)
    unpack = tool(PREBUILT.relative_to(REPO))['unpack']
    for role in ROLES:
        release.status(role)
        unpack(cache, output, (role,))
    release.status('uefi')
    release_files.uefi(output / 'setup', Path(release.programs) / 'lzma-encode', lambda rows: published(release, cache / 'uefi', rows))
    if (cache / 'uefi').is_dir():
        shutil.copytree(cache / 'uefi', Path(release.out) / KEPT_MODULES, dirs_exist_ok=True)
    return output


def check_firmware(shell):
    """Android's files that macOS has no picture without, looked for before anything is written."""
    board = tool('tooling/build/board.py')
    names = [row['file'] for group in board['GROUPS'].values() for row in group.get('firmware', [])
             if Path(row['file']).name not in stock_firmware.OPTIONAL]
    with stock_firmware.stock(shell) as reader:
        stock_firmware.collect(reader, stock_firmware.installed_set(reader), names)


def archives(release, cache, fetched, status=None):
    """The release's prebuilt archives in CACHE, by this environment's list. When its page has another build of them, which that list turns
    away, all of them go by the page's list instead: one build's kernel, kexts and setup belong together."""
    try:
        return transfer.prebuilt(release.source, release.sums, cache, release.names, fetched, status)
    except ValueError:
        want, listed = parse_sha256sums(Path(release.sums).read_text()), network.release_sums(f'{release.source}/')
        other = [name for name in release.names if listed.get(name) != want.get(name)]
        if not other or not all(name in listed for name in release.names):
            raise
        note('archives-other-build', files='+'.join(other))
        release.sums = release.out / 'release-sums'
        release.sums.parent.mkdir(parents=True, exist_ok=True)
        release.sums.write_text(''.join(f'{listed[name]}  {name}\n' for name in release.names))
        return transfer.prebuilt(release.source, release.sums, cache, release.names, fetched, status)


def link_collection(link, output, inputs, board, env, status):
    """kc-build.py writes one unbuffered completion line per native kext. Never expose its log on the wire."""
    log = output / 'collection/kernelcollection.log'
    # Only descriptors with objects are linked. Codeless extensions contribute no log line.
    try:
        total = sum('objects' in json.loads(board['descriptor'](name).read_text()) for name in board['MODULES'])
    except (OSError, ValueError, TypeError):
        total = None   # an unreadable count must never prevent the linker from running
    status('link', 0, total)
    reported = 0
    with ThreadPoolExecutor(1) as pool:
        job = pool.submit(link, output, inputs, REPO, output / 'kernel/kernel.macho', dict.fromkeys(board['GROUPS'], 'release\nprebuilt'), env)
        while True:
            finished, _ = wait([job], timeout=0.25)
            try:
                count = log.read_bytes().count(b': linked, header at ')
            except OSError:   # the linker creates the log after it stages and checks the inputs
                count = 0
            if count > reported:
                reported = count
                status('link', count, total)
            if finished:
                return job.result()


def collection(output, kernelcache, reader, known, status):
    """The kernel collection of the prebuilt kernel and drivers with Apple's, the vendor images its drivers embed filled in."""
    status('base')
    support = tool('tooling/build/support/collection.py')
    base, inputs = output / 'base-kernelcache.bin', output / 'inputs'
    pin = json.loads(macos_release.PINS.read_text())['kernelcache']['sha256']
    subprocess.run([sys.executable, REPO / 'tooling/k273/decompress-kernelcache.py', kernelcache, base, '--sha256', pin], check=True,
                   stdout=subprocess.DEVNULL)
    board = support['board']()
    names = [row['file'] for group in board['GROUPS'].values() for row in group.get('firmware', [])]
    status('firmware')
    firmware = {**dict.fromkeys(names, stock_firmware.ABSENT), **stock_firmware.collect(reader, known, names)}
    for count, (name, data) in enumerate(firmware.items(), 1):
        path = inputs / 'firmware' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        status('firmware', count, len(firmware))
    os.environ['PIANO_FWSET'] = known['short_name']   # firmware.py checks the images against this set
    # The link also lists its symbols for a developer, with llvm-nm, which the environment does not carry.
    env = dict(os.environ, K273_KC=str(base), PYTHONDONTWRITEBYTECODE='1', LLVM_NM='true')
    link_collection(support['link'], output, inputs, board, env, status)
    return output / 'collection/kernelcollection.bin'


def menu_keyboard(output, out):
    """The start menu's copy of the controller image collection() read from this tablet's Android, or None where Android has none: the
    menu then has the volume keys and touch. It is not one of the version's ESP files, which an installation cannot do without."""
    source = output / 'inputs/firmware' / COVER
    if not source.is_file() or source.read_bytes() == stock_firmware.ABSENT:
        return None
    return shutil.copyfile(source, out / 'menu-keyboard.bin')


def driver_files(kc, reader, known, tree):
    """The files the drivers read from the ESP at run time, those the collection's pins name. A pin of one unit's own data has no digest
    a release could know: that file stays what the ESP has. When this tablet's verified known-set binary differs from the build host's
    pin (for example os4 vs os3 PianoVideo/vpu35_4v.mbn), rewrite the collection's PianoFw1 pin to match."""
    kc = Path(kc)
    raw_kc = kc.read_bytes()
    pins = run_time_firmware.pins_in(raw_kc)
    by_path = {pin['path']: pin for pin in pins if not pin['private']}
    wanted = {path: pin['sha256'] for path, pin in by_path.items()}
    updates = {}
    for name, data in stock_firmware.collect(reader, known, (), wanted).items():
        path = tree / run_time_firmware.ESP_DIR / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        sha = hashlib.sha256(data).hexdigest()
        pin = by_path[name]
        if (len(data), sha) != (pin['size'], pin['sha256']):
            updates[name] = (len(data), sha)
    if updates:
        kc.write_bytes(run_time_firmware.repin_kc(raw_kc, updates))


def apple_trust(images):
    """Apple's three trust caches of this macOS as one bundle."""
    trust = imported('make_trust', 'tooling/k273/make-trust.py')
    parts = [trust.im4p_module(images[name]) for name in TRUST_CACHES]
    starts, at = [], 4 + 4 * len(parts)
    for part in parts:
        starts.append(at)
        at += len(part)
    return struct.pack(f'<{len(parts) + 1}I', len(parts), *starts) + b''.join(parts)


def programs(release, output, work):
    """This repository's programs of the release: (their files, the records of their code)."""
    files = userland_seed.read(output / 'setup' / userland_seed.PACKAGE)
    folder, stream = work / 'programs', work / 'programs.bin'
    shutil.rmtree(folder, ignore_errors=True)
    userland_seed.unpack(files, folder)
    with stream.open('wb') as out:
        subprocess.run([Path(release.programs) / 'macho-inventory', folder], check=True, stdout=out)
    return files, trust_gate.inventory_records(stream)


def kernel_arguments(window, known):
    """The shipped arguments. boot_tree adds which version runs and which package of programs goes with it (piano-update.sh)."""
    args = [*boot.arguments(window)]
    if known['short_name'] != 'os3':
        args.append('piano-fwset=' + known['short_name'])
    return args


def boot_tree(release, output, work, record, seed, roots, apple, kernelcache, before=(), adopted=None):
    """The ESP files of this version in OUT/esp for the system disk RECORD (tooling/persist/volumes), whose code is ROOTS. BEFORE: the
    records of the programs that run until macOS has installed this version's. ADOPTED (adopted.System): a macOS a computer installed, in
    place of RECORD and ROOTS. Returns (the files, {ESP path: file}, the result)."""
    tree = release.out / 'esp'
    shutil.rmtree(tree, ignore_errors=True)
    setup = output / 'setup'
    release.status('programs')
    files, records = programs(release, output, work)
    with stock_firmware.stock(release.shell) as reader:
        known = stock_firmware.installed_set(reader)
        kc = collection(output, kernelcache, reader, known, release.status)
        release.status('drivers')
        driver_files(kc, reader, known, tree)
    release.status('payload')
    apply = setup / userland_seed.APPLY
    if adopted:
        trust = adopted.trust(apple, [*records, *before])
    else:
        trust = trust_gate.make_trust([*roots, *records, *before], apple)
    parts = {'.trustcache': trust}
    # One name for one set of contents: what differs between two builds of a version gets a folder of its own.
    mark = userland_seed.digest(b''.join(userland_seed.digest(data).encode() for data in
                                         (kc.read_bytes(), trust, (setup / 'kernel.adt').read_bytes(), apply.read_bytes())))[:8]
    version = f'{release.version}-{mark}'
    folder = f'{menu_config.PAYLOADS}/v-{version}'
    own = adopted.arguments if adopted else kernel_arguments(Window(**record['store']), known)
    # First: kern.bootargs, where macOS's piano-update reads them, ends after 1023 bytes.
    shipped = ['piano-version=' + version, 'piano-userland=' + userland_seed.digest(apply.read_bytes()), *own]
    menu, line = release.menu(folder, ' '.join(shipped))
    keep = adopted.added if adopted else ()
    words, tail = boot_args.fit(line.split(), menu_config.MACOS, extra_tail_keys=keep)
    shipped, _ = boot_args.fit(shipped, menu_config.MACOS, extra_tail_keys=keep)   # the line a menu nobody changed has
    template = (setup / 'kernel.adt').read_bytes()
    adt = (device_tree.with_release(adopted.adt, template) if adopted else
           device_tree.personalise(template, release.identity, release.hw_serial, record['boot']))
    if tail:
        adt = boot_args.with_set(adt, menu_config.MACOS, tail)
    parts['.adt'] = adt
    place = tree / folder
    place.mkdir(parents=True)
    # Both firmware readers use this fixed ESP path, outside the versioned payload.
    shutil.copyfile(Path(__file__).with_name('boot-logo.pblg'), tree / 'EFI/UniXNU/boot-logo.bin')
    kernel = place / menu_config.KERNEL
    shutil.copyfile(kc, kernel)
    for suffix, data in parts.items():
        kernel.with_name(kernel.name + suffix).write_bytes(data)
    shutil.copyfile(seed, place / menu_config.SEED)
    (place / 'VERSION').write_text(json.dumps(macos_release.version_record(
        release.version, roots, record['store']['pages'] * PAGE if record else 0, ' '.join(shipped)), sort_keys=True) + '\n')
    (place / 'userland-inventory.json').write_text(json.dumps(dict(records=records)) + '\n')
    (tree / menu_config.MENU).write_bytes(menu(' '.join(words)))
    if not adopted:
        scan = tree / SCAN
        scan.mkdir(parents=True)
        (scan / 'root-inventory.json').write_text(json.dumps(dict(records=roots)) + '\n')
        (scan / 'apple.trustcache').write_bytes(apple)
    outputs = {}
    for role in ('selector', 'uefi'):
        outputs[role] = shutil.copyfile(setup / BOOT_PARTS[role], release.out / BOOT_PARTS[role])
    result = dict(esp=tree, folder=folder, version=version, files=outputs, menu_keyboard=menu_keyboard(output, release.out), userland=dict(
        stage=userland_seed.stage(files), package=shutil.copyfile(setup / userland_seed.PACKAGE, release.out / userland_seed.PACKAGE),
        apply=shutil.copyfile(apply, release.out / userland_seed.APPLY)))
    return result


def esp_files(tree):
    """{ESP path: file} of TREE, the menu last."""
    paths = sorted(p for p in tree.rglob('*') if p.is_file())
    found = {path.relative_to(tree).as_posix(): path for path in paths}
    return {**{rel: path for rel, path in found.items() if rel != menu_config.MENU}, menu_config.MENU: found[menu_config.MENU]}


class Making:
    """One assembly: what direct.py calls while it makes the system disk. SETTINGS (account_seed.load) and the release's programs go into
    a new Data volume; None makes Apple's alone, for a system that goes beside an installed one and leaves its Data volume there."""

    def __init__(self, release, settings=None):
        self.release, self.settings, self.recipe = release, settings, {}
        if settings is not None:
            self.recipe.update(user=settings.get('user', ''), templates=account_seed.user_templates(settings))
        self.source, self.pins = transfer.apple_members(macos_release.build())
        self.kept = release.out / 'kept'   # what outlives the scratch filesystem
        self.kept.mkdir(parents=True, exist_ok=True)
        self.result = None

    def fetch(self, directory):
        """direct.py: every file from the network."""
        release = self.release
        fetched = transfer.started(release.progress, self.pins.values(), release.source, release.names, release.archive_sizes)
        self.cache = directory / 'prebuilt'
        archives(release, self.cache, fetched, release.status)
        prefetch_uefi(release, self.cache, fetched)
        self.images, self.encrypted = transfer.apple_images(self.source, self.pins, directory / 'apple', fetched, release.mirror, release.status)

    def members(self, directory, disk, offset, room):
        """direct.py make_system: what fetch() got, Apple's system image decrypted straight into its place."""
        release, images = self.release, self.images

        def report(step, done, total):
            release.status('decrypt', done, total, 'bytes')

        written = Progress(report, 'assemble', sum(member['plain_bytes'] for member, *_ in self.encrypted))
        for member, archive, key, plain in self.encrypted:
            if plain:   # its archive stays too: were the image found wrong, it would have to be downloaded again
                decrypt(self.source, member, archive, key, plain, 0, written, kept=plain.is_file())
            else:
                if member['plain_bytes'] > room:
                    raise ValueError(f'{member["plain"]} does not fit the new system disk')
                decrypt(self.source, member, archive, key, disk, offset, written)
        self.output = until_right('kernel', lambda: unpacked(release, self.cache, self.kept), contents)
        self.apple = until_right('trust caches', lambda: apple_trust(images), bytes)
        self.kernelcache = self.kept / 'kernelcache'
        memory_check.copied(images['KernelCache'], self.kernelcache)
        if self.settings is not None:
            release.status('overlay')
            self.recipe['overlay'] = until_right('Data', lambda: self.overlay(directory, disk, offset), overlay_contents)
        release.status('volumes')
        return images

    def overlay(self, directory, disk, offset):
        release = self.release
        tools, archive = apfs_vm.Local(directory, release.module, release.programs), directory / 'originals.tar'
        with archive.open('wb') as out:
            out.truncate(account_seed.ORIGINALS_SIZE)
        apfs_vm.job(tools, 'originals', account_seed.originals_script(), [(disk, False), (archive, True)],
                    directory / 'originals.log', ranges={0: (offset, self.pins['OS']['plain_bytes'])})
        overlay = directory / 'overlay.tar'
        overlay.unlink(missing_ok=True)
        account_seed.overlay(overlay, self.settings, archive)
        userland_seed.add(overlay, userland_seed.read(self.output / 'setup' / userland_seed.PACKAGE))
        return overlay

    def prepare(self, tools, disk, record, seed):
        """direct.py, with the volumes made and checked: their code scanned, and the boot files that trust it."""
        self.release.status('inventory')
        stream = self.kept / 'inventory.bin'

        def scan():
            build_volumes.inventory(tools, disk, record, Path(self.release.programs) / 'macho-inventory', stream)
            return trust_gate.inventory_records(stream)
        roots = until_right('inventory', scan, lambda roots: transfer.digest(stream))
        stream.unlink()
        self.result = until_right('kernel', lambda: boot_tree(self.release, self.output, self.kept, record, seed, roots, self.apple,
                                                              self.kernelcache, self.before), boot_contents)
        return esp_files(self.result['esp'])

    before = ()
    copied_bytes = 0

    def clearing(self, done, total):
        self.release.status('clear', done, total, 'bytes')

    def copied(self, pages):
        """Only pages actually written to the replacement system count."""
        self.copied_bytes += pages * PAGE
        self.release.status('relocate', self.copied_bytes, None, 'bytes')

    def done(self):
        shutil.rmtree(self.kept)
        return self.result


def contents(*paths):
    """{file: its SHA-256} of PATHS and of what is in the folders among them."""
    return {str(file): transfer.digest(file) for path in paths for file in (sorted(path.rglob('*')) if path.is_dir() else [path])
            if file.is_file()}


def overlay_contents(overlay):
    """What is in the tar OVERLAY, but for the account's records and identifier, which are new in each (account_seed.files)."""
    with tarfile.open(overlay) as tar:
        return [(re.sub(r'[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}', '', entry.name), entry.mode, entry.linkname, hashlib.sha256(tar.extractfile(entry).read()).digest() if entry.isfile() else None)
                for entry in tar if '/dslocal/' not in entry.name]


def boot_contents(result):
    """Those of boot_tree(), but for the device tree: each has random numbers of its own."""
    found = contents(result['esp'], *result['files'].values(), result['userland']['package'], result['userland']['apply'])
    return {name: digest for name, digest in found.items() if not name.endswith('.adt')}


def decrypt(source, member, archive, key, target, offset, progress, kept=False):
    """An Apple Encrypted Archive member into TARGET at OFFSET (a file, or the system disk itself), where KEPT may have it from before. Where
    the archive reads wrong, it is read again, or fetched again from SOURCE, there alone; where TARGET does, it is written again there."""
    reported, fetch = 0, transfer._fetch_inputs()

    def report(done, total):
        nonlocal reported
        progress.add(done - reported)
        reported = done

    def differs(at, found, right):
        print(f'WRITTEN {member["plain"]} {at}: wrong; from the storage {fetch["difference"](found, right)}', flush=True)

    size = transfer.apple_aea.decrypt(
        archive, target, key, offset=offset, progress=report, workers=min(4, os.cpu_count() or 1),
        reread=functools.partial(fetch['reread'], source, member, archive.parent), differs=differs, kept=kept)
    if size != member['plain_bytes']:
        raise ValueError(f'{member["plain"]}: {size} bytes, pinned {member["plain_bytes"]}')


def assemble(device, window, recipe, downloads, release):
    """Download Apple's files and the prebuilt archives and make the system disk in WINDOW (store_window) of the partition DEVICE. RECIPE:
    the file with the account's settings. DOWNLOADS: an empty directory where the scratch filesystem is mounted. Returns the ESP's
    files in OUT/esp (EFI/UniXNU/scan/disk.json too), the parts of boot_a and the programs."""
    making = Making(release, account_seed.load(recipe))
    release.status('scratch')
    record = direct.assemble(device, window, downloads, macos_release.build(), release.module, release.programs,
                             making.members, making.recipe, making.prepare, making.clearing, making.fetch)
    (making.result['esp'] / SCAN / 'disk.json').write_text(json.dumps(record, indent=2) + '\n')
    return making.done()


def assemble_beside(device, window, downloads, release, esp, installed):
    """This version's macOS beside the one installed in WINDOW, then in its place: the disk's checkpoint and the ESP's files change
    together (tooling/persist/volumes/installation.py), and the Data volume stays. ESP: the mounted ESP; INSTALLED: the folder there that
    the installed system starts from. Returns what assemble() does."""
    making = Making(release)
    making.before = program_records(esp, installed)
    release.status('scratch')
    direct.assemble_beside(device, window, downloads, macos_release.build(), release.module, release.programs,
                           making.members, making.recipe, making.prepare, esp, making.copied, making.clearing, making.fetch)
    return making.done()


def program_records(esp, folder):
    """The code of the programs the installed version brought: they run until macOS has put the new ones in place."""
    path = Path(esp) / folder / 'userland-inventory.json'
    return json.loads(path.read_text())['records'] if path.is_file() else []


def update_bytes(archive_sizes=None):
    """Same-system update, before the network is up. ZIP compression is known only once its directory arrives."""
    _, members = transfer.apple_members(macos_release.build())
    archives = tool(PREBUILT.relative_to(REPO))['ARCHIVE_NAMES']
    return transfer.download_bytes([members['KernelCache']], None, [archives[r] for r in ROLES], archive_sizes)


def update(esp, installed, downloads, release):
    """An update that keeps macOS: only Apple's kernel collection and the prebuilt archives are downloaded, into DOWNLOADS (memory); the
    trust cache is the installed system's scan with the new programs. The system disk is neither mounted nor read. ESP: the mounted
    ESP, read only here. A macOS a computer installed has no scan: Apple's trust caches are downloaded too and tell whether it is this
    version's macOS (adopted.py). Returns what assemble() does."""
    esp, downloads = Path(esp), Path(downloads)
    release.status('archives')
    source, members = transfer.apple_members(macos_release.build())
    kernelcache = members['KernelCache']
    system = None if (esp / SCAN / 'disk.json').is_file() else adopted.System.read(esp, installed)
    if system:
        system.require_pool_only()
    caches = [members[name] for name in TRUST_CACHES] if system else []
    fetched = transfer.started(release.progress, [kernelcache, *caches], release.source, release.names, release.archive_sizes)
    cache, work = downloads / 'prebuilt', downloads / 'work'
    shutil.rmtree(work, ignore_errors=True)
    try:
        if system:   # first: nothing else is of use when it is another macOS
            apple = apple_trust({name: transfer.download_member(source, members[name], downloads, fetched, release.mirror) for name in TRUST_CACHES})
            system.trust(apple, ())
        archives(release, cache, fetched)
        prefetch_uefi(release, cache, fetched)
        release.status('apple')
        archive = transfer.download_member(source, kernelcache, downloads, fetched, release.mirror)
        output = until_right('kernel', lambda: unpacked(release, cache, work), contents)
        if system:
            # Its Data store is bound to this seed.
            return until_right('kernel', lambda: boot_tree(release, output, work, None, esp / installed / menu_config.SEED, (), apple,
                                                           archive, adopted=system), boot_contents)
        record = json.loads((esp / SCAN / 'disk.json').read_text())
        roots = json.loads((esp / SCAN / 'root-inventory.json').read_text())['records']
        seed = work / 'seed.img'
        system_disk.empty_seed(seed, record['store']['pages'] * PAGE)
        result = until_right('kernel', lambda: boot_tree(release, output, work, record, seed, roots, (esp / SCAN / 'apple.trustcache').read_bytes(),
                                                         archive, program_records(esp, installed)), boot_contents)
        shutil.rmtree(result['esp'] / SCAN)   # the system stays, and so does what was recorded of it
        return result
    finally:
        shutil.rmtree(work, ignore_errors=True)
