# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/tablet.py (the
# installer environment on the ESP) and boot/menu/config.py (installer_directory, set_installer).
# Changed: a base of the installer of its own. The menu entry is the one the picker's Tools page starts (maint-linux) and carries the kernel
# command line, since this board's UniXNU has no args_file. The files it started before are the updater's maintenance system: they stay.
"""The installation environment the boot menu starts, on the ESP: this release's, fetched before an assembly, or a newer one in its
place ("update-installer"). environment.Environment is a base of the installer on the tablet (tablet.TabletInstaller), which has the
disk (esp, put, put_bytes, path, channel, fb), the battery check, the events and the transfers (assembly: transfer.py's names)."""
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import tomllib

from transfer import digest

DIR = 'EFI/UniXNU/Installer'
KEEP = (DIR + '/backup', DIR + '/work')   # beside the environments: the backup of the original system, a stopped installation's work
MENU = 'EFI/UniXNU/unixnu.toml'
# The installer environment the boot menu entry starts, in a directory of its own (env_directory).
ENV = ('Image', 'initramfs.img', 'piano.dtb', 'cmdline')
INSTALLER = 'maint-linux'   # firmware/bootmenu/piano_tools_logic.c piano_tools_classify_entry_id()
ENTRY = dict(path='Image', initrd='initramfs.img', dtb='piano.dtb')


def need(condition, message):
    if not condition:
        raise ValueError(message)


def env_directory(version, cmdline):
    """The ESP directory of the installer environment of VERSION whose kernel command line is CMDLINE. The initramfs digest there
    covers the kernel and device tree too, so another build of the same version gets a directory of its own."""
    return f'{DIR}/{version}-{re.search(r"(?:^|\s)piano[.]initrd_sha256=([0-9a-f]{64})(?!\S)", cmdline)[1][:8]}'


def installer_directory(text):
    """The ESP directory of the installer environment that unixnu.toml's "Install and update" starts, or None."""
    entry = next((e for e in tomllib.loads(text).get('entry', []) if e.get('id') == INSTALLER), None)
    return entry and str(PurePosixPath('/EFI/UniXNU', entry['path']).parent).lstrip('/')   # relative to UniXNU's or absolute


def set_installer(text, directory, cmdline):
    """unixnu.toml with "Install and update", added when it has none, starting the environment in DIRECTORY on the ESP with CMDLINE."""
    folder = PurePosixPath(directory).relative_to('EFI/UniXNU')
    want = dict(id=INSTALLER, title='Install and update', type='linux', **{key: f'{folder}/{name}' for key, name in ENTRY.items()},
                args=cmdline.strip())
    lines = {key: f'{key} = {json.dumps(value)}\n' for key, value in want.items()}
    blocks = re.split(r'^(?=[ \t]*\[)', text, flags=re.M)
    at = next((i for i, block in enumerate(blocks) if re.search(rf"""^\s*id\s*=\s*["']{INSTALLER}["']""", block, re.M)), None)
    if at is None:
        blocks.append('\n[[entry]]\n' + ''.join(lines.values()))
    else:   # the user's comments in it stay
        for key, line in lines.items():
            found = re.compile(rf'^[ \t]*{key}[ \t]*=.*\n?', re.M)
            blocks[at] = found.sub(lambda match: line, blocks[at]) if found.search(blocks[at]) else \
                blocks[at].replace(lines['id'], lines['id'] + line)   # the id's line is written first
    updated = ''.join(blocks)
    others = lambda menu: [e for e in menu['entry'] if e['id'] != INSTALLER]  # noqa: E731
    old, new = tomllib.loads(text), tomllib.loads(updated)
    if [e for e in new['entry'] if e['id'] == INSTALLER] != [want] or others(new) != others(old) or \
            dict(new, entry=0) != dict(old, entry=0):
        raise ValueError('Could not change the installer entry in place in unixnu.toml')
    return updated


class Environment:
    env_bytes = 0   # what fetch_env downloaded, for the step's count
    environment = None   # (directory, command line) of the environment the menu starts, for write_menu()

    def own_env(self):
        own = json.loads(self.path('/etc/piano-installer.json').read_text())
        return own, env_directory(own['version'], self.path('/proc/cmdline').read_text())

    def fetch_env(self, table):
        """This release's installer environment on the ESP, started by the boot menu. It is fetched before the assembly, so that
        nothing after 13 GiB of downloads needs the network, and not when the ESP holds it."""
        self.events.status('environment')
        own, directory = self.own_env()
        with self.esp(write=True, table=table) as root:
            if self.channel.run(f'if piano-self-image {shlex.quote(str(root / directory))}; then echo present; fi') == 'present':
                self.start_env(root, directory)
            else:
                self.download_env(root, own['version'], own['url'])

    def download_env(self, root, version, url, sha256=None):
        """VERSION's installer.img from URL, put on the ESP for the boot menu: this release's, or, with its SHA256, another's."""
        self.events.status('image')
        module, staged, image = self.assembly(), self.work / 'installer-env', root / DIR / 'installer.img'
        image.parent.mkdir(parents=True, exist_ok=True)

        def arrived(name, done, total):
            self.env_bytes = done
            # A standalone update has just this image. Otherwise the combined total comes with assembly.
            if not sha256:
                self.events.status('image', done, total, 'bytes')
            return self.events.transferred(name, done, total if sha256 else None)

        def check(part):
            if sha256:
                need(digest(part) == sha256, f'{url}: SHA-256 {digest(part)}, expected {sha256}')
            self.channel.run(f'piano-self-image {shlex.quote(str(staged))} --from {shlex.quote(str(part))}' + (' --any' if sha256 else ''))
        check.verified = True
        check.sha256 = sha256
        size = int(self.fb.variable('partition-size:boot_a'), 16)   # installer.img is sealed to it
        part = image.with_name(image.name + '.part')
        self.need_room(root, [size - part.stat().st_size if part.is_file() else size])
        module['download'](url, image, module['Progress'](arrived, 'download', size), check)
        image.unlink()
        self.start_env(root, env_directory(version, (staged / 'cmdline').read_text()), staged)

    def start_env(self, root, directory, staged=None):
        """Have the boot menu start the installer environment in DIRECTORY, written there first when it comes from STAGED. The
        whole environment is on the disk and read back before the menu, one file, names it in one rename; the one before goes
        after that. So the menu starts a whole one wherever this stops."""
        menu, args = root / MENU, ((staged or root / directory) / 'cmdline').read_text().strip()
        text = menu.read_text() if menu.is_file() else None   # write_menu() makes a fresh ESP's
        used = text and installer_directory(text)
        self.drop_envs(root, used, None if staged else directory)
        if staged:
            self.need_room(root, [(staged / name).stat().st_size for name in ENV])
            self.events.status('env_files', 0, len(ENV))
            for count, name in enumerate(ENV, 1):
                self.put(root, f'{directory}/{name}', staged / name)
                self.events.status('env_files', count, len(ENV))
            self.channel.run('sync')
        if used != directory and text is not None:
            self.events.status('menu')
            self.put_bytes(root, MENU, set_installer(text, directory, args).encode())
            self.channel.run('sync')
        self.drop_envs(root, directory)
        self.environment = directory, args

    @staticmethod
    def need_room(root, sizes):
        """Stop before anything is written when files of SIZES do not fit on the ESP beside what it holds."""
        disk = os.statvfs(root)
        blocks = 2 + sum(-(-size // disk.f_frsize) for size in sizes)   # and their directory and the new menu
        need(blocks <= disk.f_bavail, f'The new installation environment takes {blocks * disk.f_frsize >> 20} MiB on the EFI volume, which '
             f'has {disk.f_bavail * disk.f_frsize >> 20} MiB free; the one there stays as it is')

    @staticmethod
    def drop_envs(root, *kept):
        """Remove the installer environments in directories of their own on the ESP, whole or not, but KEPT."""
        for path in sorted((root / DIR).iterdir()):
            if path.is_dir() and path.relative_to(root).as_posix() not in (*KEEP, *kept):
                shutil.rmtree(path)

    def update_installer(self):
        """Another release's installer environment in the place of this one, and the next start in the boot menu. The one-time
        requests name the systems and the menu, not an entry of the menu."""
        self.events.step('check')
        self.events.status('power')
        self.check_power()
        self.events.step('download')
        module, release, sums = self.assembly(), self.target_release, self.work / 'PREBUILT-SHA256SUMS'
        progress = module['Progress'](self.events.transferred, 'download', 0)
        module['download'](release['sums_url'], sums, progress, lambda part: None)
        sha256 = module['parse_sha256sums'](sums.read_text()).get('installer.img')
        need(sha256, 'PREBUILT-SHA256SUMS lists no installer.img')
        with self.esp(write=True) as root:
            self.download_env(root, release['version'], release['image_url'], sha256)
            self.events.status('finish')
        self.channel.run('installer-device set-next-boot menu')
        print(f'Installer environment updated to {release["version"]}.', flush=True)

    def transferred(self, name, done, total):
        """The assembly's progress, its download counted on from fetch_env's."""
        before = self.env_bytes if name == 'download' else 0
        return self.events.transferred(name, done + before, total + before if total is not None else None)
