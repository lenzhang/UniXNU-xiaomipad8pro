# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A macOS that a computer installed (tooling/persist, tooling/pipeline), for an update that keeps it. Its ESP has no record of the
volumes or of their code, and its volumes need not be laid out as the installer's are. What starts it now is on the ESP, and an update
keeps that: the kernel arguments, the device tree with this tablet's identity, the seed its Data store is bound to and the code it
trusts. Apple's trust caches among the latter tell which macOS it is."""
from dataclasses import dataclass
import hashlib
from pathlib import Path
import struct
import sys
import uuid

from board import REPO
from layout import Refusal
import menu_config

for folder in ('tooling/linux-build', 'tooling/adt'):
    sys.path.insert(0, str(REPO / folder))
import boot_args  # noqa: E402
import trust_gate  # noqa: E402

MODULES = 40    # the kernel loads no more trust caches than this
OF_A_VERSION = ('piano-version', 'piano-userland', boot_args.PROP)    # arguments the new version sets
OLD_WEBKIT_EXEC_ENV = 'exec-env=com.apple.WebKit.WebContent:GIGACAGE_ENABLED=no'
WEBKIT_EXEC_ENV = ('exec-env=com.apple.WebKit.WebContent:GIGACAGE_ENABLED=no;'
                   'com.apple.WebKit.WebContent.EnhancedSecurity:GIGACAGE_ENABLED=no;'
                   'com.apple.WebKit.WebContent.CaptivePortal:GIGACAGE_ENABLED=no')
NON_POOL_REFUSAL = (
    '检测到旧版 v0.2.x 分卷安装（缺少 native-ufs-pool-only=1，直接更新会触发内核恐慌，未写入任何数据）：'
    '请返回并选择“重装 macOS”，这会保留 Android/Ubuntu/Windows 和共享卷并升级为单池布局。 / '
    'Old v0.2.x non-pool install (no native-ufs-pool-only=1): choose "Reinstall macOS" '
    '(keeps Android/Ubuntu/Windows/Shared).'
)


@dataclass
class System:
    adt: bytes
    trusted: bytes
    line: str

    @classmethod
    def read(cls, esp, folder):
        """The system that starts from FOLDER of the mounted ESP."""
        entry = menu_config.parse(menu_config.adopt((Path(esp) / menu_config.MENU).read_text()))[menu_config.MACOS]
        kernel = Path(esp) / folder / menu_config.KERNEL
        return cls(*(kernel.with_name(kernel.name + suffix).read_bytes() for suffix in ('.adt', '.trustcache')), entry.get('args', ''))

    @property
    def arguments(self):
        """The arguments it starts with: those of its menu entry (LINE) and the ones its device tree adds."""
        text, status = boot_args.merged(self.line, self.adt)
        if status not in ('appended', 'none'):
            raise ValueError(f'the installed device tree has no arguments for the boot menu\'s entry ({status})')
        args = [WEBKIT_EXEC_ENV if word == OLD_WEBKIT_EXEC_ENV else word
                for word in text.split() if boot_args.name_of(word) not in OF_A_VERSION]
        names = {boot_args.name_of(word) for word in args}
        for key, value in (('piano-cpuidle', '0'), ('piano-cpuidle-pd', '0')):
            if key not in names:
                args.append(f'{key}={value}')
        return args

    @property
    def uses_pool_only(self):
        return any(word == 'native-ufs-pool-only=1' for word in self.arguments)

    def require_pool_only(self):
        if not self.uses_pool_only:
            raise Refusal(NON_POOL_REFUSAL, 'old-macos-store')

    @property
    def added(self):
        """The names of the arguments that are in its device tree: the line of the boot menu has no room for them all."""
        return {boot_args.name_of(word) for word in boot_args.sets(self.adt).get(boot_args.prop_name(menu_config.MACOS), '').split()}

    def trust(self, apple, records):
        """The code it trusts and that of RECORDS. APPLE: the trust caches of this version's macOS, all of which it must have."""
        self.require_pool_only()
        modules, theirs = trust_gate.modules(self.trusted), trust_gate.modules(apple)
        for module in modules:
            trust_gate.check_module(module)
        if not all(module in modules for module in theirs):
            raise ValueError('已安装的 macOS 与这个版本带的不同，而且是用电脑装的（macOS 未改动）：请用电脑更新，或选择“重装 macOS”（会清空它） / '
                             'The installed macOS is not the one this version carries, and a computer installed it: update it from there, '
                             'or choose reinstall-macos, which erases it. macOS was not changed')
        signed, _ = trust_gate.signable_records(list(records))
        if unsigned := [r['path'] for r in signed if not r['cdhash']]:
            raise ValueError('Unsigned Mach-O files: ' + ', '.join(unsigned))
        have = trust_gate.trusted(self.trusted)
        entries = {(r['cdhash'], r['hash_type']) for r in signed} - have
        if not entries:
            return self.trusted
        new = {bytes.fromhex(code) + bytes([kind, 0, 0, 0]) for code, kind in entries}
        if len(modules) >= MODULES:
            # The first one is ours (tooling/userland/stage.py add_trust): it takes the new code too.
            first = modules.pop(0)
            if first in theirs:
                raise ValueError(f'The installed trust cache is full: {MODULES} modules, none of them this repository\'s')
            new |= {first[at:at + 24] for at in range(24, len(first), 24)}
        raw = b''.join(sorted(new))
        name = uuid.uuid5(uuid.NAMESPACE_URL, 'unixnu-piano:' + hashlib.sha256(raw).hexdigest())
        modules.insert(0, struct.pack('<I16sI', 2, name.bytes, len(new)) + raw)
        starts, at = [], 4 + 4 * len(modules)
        for module in modules:
            starts.append(at)
            at += len(module)
        return struct.pack(f'<{len(modules) + 1}I', len(modules), *starts) + b''.join(modules)
