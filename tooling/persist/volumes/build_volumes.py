# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Piano system disk from the verified IPSW members and the desktop owner's Data seed."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import sys
import tempfile

from . import packed_ramdisk, system_disk
from .apfs_vm import HERE, Failed, Local, job, q, volume_job

sys.path.append(str(HERE.parents[1] / 'linux-build'))
from apple_aea import forget_pages  # noqa: E402
import memory_check  # noqa: E402

UUID = {'Data': '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6', 'Preboot': '0BAB6062-B9B4-4F63-BA6D-B774C1509568',
        'VM': '94D9A681-30FD-4E05-A25B-CCC880E223F4', 'xART': 'BEAD0774-B5B1-4340-AA3E-281CFF2E0EF1',
        'Hardware': '309C890D-A9BD-4465-9741-9826BB6C3C70', 'iSCPreboot': '8A7B9546-1F9B-402A-BB56-19ABF4557660'}
VOLUME = {'System': 0, 'Data': 1, 'Preboot': 2, 'VM': 3}   # the main container's volumes, by the Linux driver's vol=

# File data is copied decompressed. APFS compression and link representation
# stay with the source inode; policy flags and ordinary Apple xattrs travel.
ARCHIVE_OPTIONS = """export TAR_OPTIONS='--xattrs --xattrs-include=trusted.apfs.archive_flags --xattrs-include=osx.* --xattrs-exclude=osx.com.apple.decmpfs --xattrs-exclude=osx.com.apple.fs.symlink --xattrs-exclude=osx.com.apple.fs.firmlink --xattrs-exclude=osx.com.apple.ResourceFork'
"""


@contextmanager
def seed_image(seed, tmp):
    """Piano ESP seeds are raw or DBRDISK1. Expose the same APFS bytes to the read-only mount."""
    if not seed:
        yield None
        return
    with open(seed, 'rb') as src:
        if src.read(8) != b'DBRDISK1':
            yield seed
            return
    logical, extents = packed_ramdisk.regions(Path(seed).read_bytes())
    if not extents:  # the installer seed describes only the capacity
        yield None
        return
    with tempfile.TemporaryDirectory(dir=tmp) as folder:
        raw = Path(folder) / 'seed.apfs'
        with raw.open('xb') as dst:
            dst.truncate(logical)
            for start, data in extents:
                dst.seek(start)
                dst.write(data)
        yield raw


def stage_data(tools, container, os_image, tmp, recipe):
    """Use Piano's prepared Data APFS volume or the setup owner's tar over Apple's template."""
    work = tmp.parent
    inputs = {'os': (os_image, 'apfs') if os_image else (VOLUME['System'], 'volume')}
    if recipe.get('overlay'):
        inputs['overlay'] = recipe['overlay'], 'file'
    env = {'SEED_USER': recipe.get('user', ''), 'SEED_TEMPLATES': ' '.join(recipe.get('templates', []))}
    script = ARCHIVE_OPTIONS + (HERE / 'data-template.sh').read_text()
    for path, source in (('usr/local/libexec/piano-data-template', 'follow-template.sh'),
                         ('Library/LaunchDaemons/org.unixnu.piano.data-template.plist', 'data-template.plist')):
        script += f"mkdir -p {Path(path).parent}\ncat > {path} <<'PIANO_EOF'\n{(HERE/source).read_text()}PIANO_EOF\n"
    script += 'chmod 755 usr/local/libexec/piano-data-template\n'
    with seed_image(recipe.get('data_seed'), tmp) as seed:
        if seed:
            inputs['seed'] = seed, 'apfs'
        volume_job(tools, 'Data', container, VOLUME['Data'], script, work/'Data.log', inputs=inputs, env=env)
    verify = '''if test -n "${overlay:-}"; then /usr/bin/tar -df "$overlay"; fi
test -d private/var/db/dslocal/nodes/Default/users
ls -ld Library/Apple Users Volumes private/var
'''
    volume_job(tools, 'Data-verify', container, VOLUME['Data'], verify, work/'Data-verify.log',
               inputs={k: v for k, v in inputs.items() if k == 'overlay'}, writable=False)


def unreliable(name):
    """What the user is told when NAME, written from a download that was right, does not come back as it was."""
    memory_check.suspect()
    return (f'这台平板的内存或存储返回了错误的数据（{name}）：写入后读出来不一样。已下载的都保留：点“重试”会重新写入，不会重新下载。 / '
            f"This tablet's memory or storage returned wrong data ({name}): it reads back differently from what was written. "
            'The downloads are kept: Try again writes it again and does not download it again')


def cryptexes(tools, container, system_cryptex, app_cryptex):
    """The cryptexes' files into Preboot; then each file there is compared with the cryptex's, both read from the storage."""
    script = ARCHIVE_OPTIONS + (HERE / 'system-cryptex.sh').read_text()
    inputs = {'App': (app_cryptex, 'apfs'), 'OS': (system_cryptex, 'apfs')}
    volume_job(tools, 'cryptex', container, VOLUME['Preboot'], script, tools.work.parent/'cryptex.log', inputs=inputs)
    with open(container[0], 'rb') as disk:
        os.fsync(disk.fileno())   # goes down through every loop device; what is not written yet would stay in memory
        forget_pages(disk.fileno())
    # Four at a time: Apple's files are compressed, and one processor takes most of a minute to unpack them.
    verify = 'cd Cryptexes\nfind . -type f -print0 | xargs -0 -P 4 -I{} /bin/busybox cmp {} /in/{}\n'
    log = tools.work.parent/'cryptex-verify.log'
    try:
        volume_job(tools, 'cryptex-verify', container, VOLUME['Preboot'], verify, log, inputs=inputs, writable=False)
    except Failed as error:
        first = re.search(r'\./(.*?) /in/.*', log.read_text(errors='replace'))   # "./PATH /in/./PATH differ: char N, line N"
        if not first:
            raise
        print(f'CRYPTEX {first[0]}', flush=True)
        raise ValueError(unreliable(Path(first[1]).name)) from error


def check(tools, disk, layout, work=None):
    """The pinned apfsck over both containers of the disk, in the guest (each container is a window of the disk)."""
    work = work or tools.work.parent
    apfsck = tools.apfsck()
    script = ''.join(f'status=0; {q(apfsck)} {device} || status=$?; echo "apfsck {name}: $status"\n'
                     for device, name in (('/dev/vda', 'isc'), ('/dev/vdb', 'main')))
    windows = {i: (layout[name]['offset'], layout[name]['size']) for i, name in enumerate(('isc', 'main'))}
    text = job(tools, 'apfsck', script, [(disk, False), (disk, False)], work/'apfsck.log', ranges=windows,
               binaries={str(apfsck): apfsck})
    if re.findall(r'apfsck (isc|main): (\d+)', text) != [('isc', '0'), ('main', '0')]:
        raise RuntimeError(f'apfsck found errors in the system disk (log {work / "apfsck.log"})')


def system(tools, disk, size, image, recipe, tmp=None, grown=None):
    """The system disk DISK of SIZE bytes. On a disk written in place (system_disk.assemble), image('OS') is None (Apple's
    container is in place), GROWN the bytes its main container has until system_disk.finish, and TMP a scratch directory; the
    check then waits for finish()."""
    tmp = tmp or disk.parent
    layout = system_disk.assemble(image('OS'), disk, size, UUID, tools.mkapfs(), grown, tmp)
    container = (disk, layout['main']['offset'], grown or layout['main']['size'])
    cryptexes(tools, container, image('Cryptex1,SystemOS'), image('Cryptex1,AppOS'))
    stage_data(tools, container, image('OS'), tmp, recipe)
    if grown:
        return layout
    check(tools, disk, layout)
    layout = system_disk.volumes(disk, tools.mkapfs())
    for name, container in layout.items():
        for v in container['volumes']:
            print(f"{name} volume {v['index']} {v['name']!r} role {v['role']:#x} uuid {v['uuid']} group {v['group']} "
                  f"features {v['features']:#x}")
    return layout


def boot_properties(layout):
    """Derive the ADT identities from the final checkpoint, including after an OS upgrade."""
    main = {v['index']: v for v in layout['main']['volumes']}
    system, data, preboot = (main[VOLUME[name]] for name in ('System', 'Data', 'Preboot'))
    if system['group'] != data['group'] or data['group'] != data['uuid']:
        raise ValueError('System and Data have different boot groups')
    return {'root_match_volume_uuid': system['uuid'], 'boot-uuid': data['group'],
            'owner-preboot-uuid': preboot['uuid']}


def bundle(tools, window, images, recipe, output):
    """Produce the installer pair, inventory source, empty seed and ADT input together."""
    output = Path(output)
    logical = window.pages * system_disk.PAGE
    with tempfile.TemporaryDirectory(dir=output) as folder:
        tmp = Path(folder)
        disk = tmp / 'disk.img'
        record = system(tools, disk, logical, images.__getitem__, recipe)
        record['boot'] = boot_properties(record)
        record['store'] = vars(window)
        pages, present, digest = system_disk.store_image(disk, tmp/'store.sparse', window.size, window.bound_lba)
        system_disk.store_header_image(tmp/'header.sparse', window.size, pages, present, window.bound_lba)
        system_disk.empty_seed(tmp/'scratch-disk.img', logical)
        record['header_bitmap_sha256'] = digest
        (tmp/'disk.json').write_text(json.dumps(record, indent=2) + '\n')
        (output / 'root-code.json').unlink(missing_ok=True)
        for name in ('disk.img', 'scratch-disk.img', 'store.sparse', 'header.sparse', 'disk.json'):
            (tmp/name).chmod(0o600)
            (tmp/name).replace(output/name)
    return record


def inventory(tools, disk, layout, scanner, stream):
    """Keep Piano's MACHINV1 input paths, scanning both cryptexes and the final Data overlay."""
    main = layout['main']
    script = """set -eu
mkdir -p /image/SystemOS /image/OS /image/Data
mount -t apfs -o ro,vol=2 /dev/vda /image/SystemOS
mount -t apfs -o ro,vol=0 /dev/vda /image/OS
mount -t apfs -o ro,vol=1 /dev/vda /image/Data
/macho_inventory /image/SystemOS /image/OS /image/Data > /dev/vdb
sync
"""
    if isinstance(tools, Local):
        script = script.replace('/macho_inventory', q(Path(scanner).resolve()))
    with open(stream, 'wb') as out:
        out.truncate(256 * system_disk.MIB)  # tooling/linux-build/apfs_vm.py plan_inventory
    return job(tools, 'inventory', script, [(disk, False), (stream, True)], tools.work.parent/'inventory.log',
               ranges={0: (main['offset'], main['size'])}, binaries={'/macho_inventory': scanner})
