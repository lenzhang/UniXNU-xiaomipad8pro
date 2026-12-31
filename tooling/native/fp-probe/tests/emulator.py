# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""A stock trusted app's code in an emulator (unicorn), for our own messages to be checked against: a joined image is laid out and
relocated, and every function it imports is answered here. Nothing of the image is changed or printed."""
import struct

from unicorn import Uc, UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM
from unicorn import arm64_const as reg

STUBS, STACK, HEAP, DATA, END = 0x10000000, 0x20000000, 0x30000000, 0x40000000, 0x1ff00000
STUB_ROOM = 0x100000
REGS = [getattr(reg, f'UC_ARM64_REG_X{n}') for n in range(8)]


class App:
    def __init__(self, image, room=0x1000000, stack=0x800000, heap=0x8000000, data=0x1000000):
        self.calls, self.sent, self.names, self.heap, self.stack, self.clock = [], [], [], HEAP, STACK + stack - 0x1000, 1000
        self.hooks = {}   # name of an import: function(x0..x7) -> result
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.ctl_set_cpu_model(reg.UC_CPU_ARM64_MAX)
        for base, size in ((0, room), (STUBS, STUB_ROOM), (STACK, stack), (HEAP, heap), (DATA, data), (END, 0x1000)):
            uc.mem_map(base, size)
        offset, = struct.unpack_from('<Q', image, 32)
        count, = struct.unpack_from('<H', image, 56)
        dynamic = {}
        for i in range(count):
            kind, _, at, address, _, size, _, _ = struct.unpack_from('<2I6Q', image, offset + 56 * i)
            if kind == 1:
                uc.mem_write(address, image[at:at + size])
            elif kind == 2:
                dynamic = dict(struct.iter_unpack('<QQ', image[at:at + size]))
        for table, size in ((7, 8), (23, 2)):   # DT_RELA, DT_JMPREL
            for at in range(dynamic.get(table, 0), dynamic.get(table, 0) + dynamic.get(size, 0), 24):
                place, info, addend = struct.unpack('<QQq', uc.mem_read(at, 24))
                symbol = info >> 32
                value = addend
                if symbol:
                    name, _, _, section, address, _ = struct.unpack('<IBBHQQ', uc.mem_read(dynamic[6] + 24 * symbol, 24))
                    value += address if section else self.stub(self.text(dynamic[5] + name))
                uc.mem_write(place, struct.pack('<Q', value & (1 << 64) - 1))
        uc.hook_add(UC_HOOK_CODE, self.imported, begin=STUBS, end=STUBS + STUB_ROOM - 1)

    def read(self, at, size):
        return bytes(self.uc.mem_read(at, size))

    def text(self, at, size=256):
        return self.read(at, size).split(b'\0')[0].decode('latin1')

    def stub(self, name):
        if name not in self.names:
            self.names.append(name)
            self.uc.mem_write(STUBS + 16 * self.names.index(name), bytes.fromhex('c0035fd6'))   # ret
        return STUBS + 16 * self.names.index(name)

    def answer_instead(self, address, value=0):
        """The function at ADDRESS returns VALUE at once: for a check that needs a real reader's secrets."""
        def skip(uc, *_):
            uc.reg_write(REGS[0], value)
            uc.reg_write(reg.UC_ARM64_REG_PC, uc.reg_read(reg.UC_ARM64_REG_LR))
        self.uc.hook_add(UC_HOOK_CODE, skip, begin=address, end=address)

    def room(self, size):
        at, self.heap = self.heap, self.heap + (size + 31 & ~15)
        return at

    def imported(self, uc, address, size, _):
        name = self.names[(address - STUBS) // 16]
        x = [uc.reg_read(r) for r in REGS]
        self.calls.append(name)
        result = 0
        if name in self.hooks:
            result = self.hooks[name](*x)
        elif name in ('malloc', 'qsee_malloc', 'qsee_zalloc'):
            result = self.room(x[0])
        elif name == 'calloc':
            result = self.room(x[0] * x[1])
        elif name in ('realloc', 'qsee_realloc'):
            result = self.room(x[1])
            if x[0]:
                uc.mem_write(result, self.read(x[0], x[1]))
        elif name == 'memset':
            uc.mem_write(x[0], bytes([x[1] & 255]) * x[2])
            result = x[0]
        elif name in ('memcpy', 'memmove'):
            uc.mem_write(x[0], self.read(x[1], x[2]))
            result = x[0]
        elif name in ('memscpy', 'memsmove'):
            result = min(x[1], x[3])
            uc.mem_write(x[0], self.read(x[2], result))
        elif name == 'strlen':
            result = len(self.text(x[0], 4096))
        elif name in ('strcmp', 'strncmp', 'memcmp'):
            a, b = (self.read(p, x[2]) if name == 'memcmp' else self.text(p)[:x[2] if name == 'strncmp' else None] for p in x[:2])
            result = (a > b) - (a < b)
        elif name == 'qsee_get_uptime':
            self.clock += 1
            result = self.clock
        uc.reg_write(REGS[0], result & (1 << 64) - 1)

    def transfer(self, at):
        """A qsee_spi_transaction_info: address and length."""
        return struct.unpack('<QI', self.read(at, 12))

    def call(self, address, *args, count=50_000_000):
        for r, value in zip(REGS, args):
            self.uc.reg_write(r, value)
        self.uc.reg_write(reg.UC_ARM64_REG_SP, self.stack)
        self.uc.reg_write(reg.UC_ARM64_REG_LR, END)
        self.uc.emu_start(address, END, count=count)
        assert self.uc.reg_read(reg.UC_ARM64_REG_PC) == END, 'the function did not return'
        return self.uc.reg_read(REGS[0])
