#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""run_handler.py FPAPP REQUEST: does the stock handler read our request the way fp_message.h says, and answer where we look?

Runs tz_app_init and tz_app_cmd_handler of a joined fpapp image in an emulator (unicorn), with a reader made up here behind
qsee_spi_*. Nothing of the image is patched or printed; only the addresses below belong to that build, which its digest names."""
import hashlib
from pathlib import Path
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM
from unicorn import arm64_const as reg

HEADER = Path(__file__).resolve().parents[1] / 'fp_message.h'
INIT, HANDLER = 0x4910, 0x49d0
STUBS, STACK, HEAP, DATA, END = 0x100000, 0x200000, 0x300000, 0x400000, 0x1ff000
REGS = [getattr(reg, f'UC_ARM64_REG_X{n}') for n in range(8)]
CHIP = bytes.fromhex('05050201')
# All that the chip-id command may use: the bus, its chip select, memory, the log and time.
ALLOWED = {'qsee_spi_open', 'qsee_spi_close', 'qsee_spi_full_duplex', 'qsee_tlmm_get_gpio_id', 'qsee_tlmm_config_gpio_id',
           'qsee_tlmm_select_gpio_id_mode', 'qsee_tlmm_gpio_id_out', 'qsee_tlmm_release_gpio_id', 'qsee_realloc', 'qsee_free',
           'qsee_malloc', 'qsee_log', 'qsee_printf', 'qsee_get_uptime', 'qsee_spin'}


class App:
    def __init__(self, image, fail=None):
        self.fail, self.calls, self.sent, self.heap, self.names = fail, [], [], HEAP, []
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        uc.ctl_set_cpu_model(reg.UC_CPU_ARM64_MAX)
        uc.mem_map(0, 0x20000)
        for base in (STUBS, STACK, HEAP, DATA):
            uc.mem_map(base, 0x10000)
        uc.mem_map(END, 0x1000)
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
        uc.hook_add(UC_HOOK_CODE, self.imported, begin=STUBS, end=STUBS + 0xffff)
        self.call(INIT)

    def text(self, at):
        return bytes(self.uc.mem_read(at, 64)).split(b'\0')[0].decode()

    def stub(self, name):
        if name not in self.names:
            self.names.append(name)
            self.uc.mem_write(STUBS + 16 * self.names.index(name), bytes.fromhex('c0035fd6'))   # ret
        return STUBS + 16 * self.names.index(name)

    def imported(self, uc, address, size, _):
        name = self.names[(address - STUBS) // 16]
        x = [uc.reg_read(r) for r in REGS]
        self.calls.append(name)
        result = 1 if name == self.fail else 0
        if name in ('qsee_realloc', 'qsee_malloc'):
            result = self.heap
            self.heap += (x[1 if name == 'qsee_realloc' else 0] + 31) & ~15
        elif name == 'qsee_spi_full_duplex' and not result:
            out, length = struct.unpack('<QI', uc.mem_read(x[2], 12))
            back, room = struct.unpack('<QI', uc.mem_read(x[3], 12))
            sent = bytes(uc.mem_read(out, length))
            self.sent.append((x[0] & 0xffffffff, sent))
            uc.mem_write(back, (b'\0' + CHIP + bytes(room))[:room] if sent[0] == 0xf1 else bytes(room))
        uc.reg_write(reg.UC_ARM64_REG_X0, result)

    def call(self, address, *args):
        for r, value in zip(REGS, args):
            self.uc.reg_write(r, value)
        self.uc.reg_write(reg.UC_ARM64_REG_SP, STACK + 0xf000)
        self.uc.reg_write(reg.UC_ARM64_REG_LR, END)
        self.uc.emu_start(address, END, count=2_000_000)
        assert self.uc.reg_read(reg.UC_ARM64_REG_PC) == END, 'the function did not return'

    def command(self, request, length=None):
        """The answer buffer: it starts as the request, as with mfp-daemon and fp-probe."""
        self.calls.clear()
        self.uc.mem_write(DATA, request)
        self.uc.mem_write(DATA + 0x1000, request + b'\xaa' * 64)
        self.call(HANDLER, DATA, len(request) if length is None else length, DATA + 0x1000)
        assert bytes(self.uc.mem_read(DATA, len(request))) == request
        assert bytes(self.uc.mem_read(DATA + 0x1000 + len(request), 64)) == b'\xaa' * 64, 'written past the answer'
        return bytes(self.uc.mem_read(DATA + 0x1000, len(request)))


def main():
    image, request = (Path(p).read_bytes() for p in sys.argv[1:3])
    assert hashlib.sha256(image).hexdigest() in HEADER.read_text(), 'another build of fpapp: these addresses are not its'

    app = App(image)
    answer = app.command(request)
    assert struct.unpack_from('<Q', answer, 0x18)[0] == 0x05050201 and struct.unpack_from('<I', answer, 0x20)[0] == 1
    assert answer[:0x18] == request[:0x18] and answer[0x24:] == request[0x24:]
    assert [(bus, sent[0], len(sent)) for bus, sent in app.sent] == [(4, 0xf0, 5), (4, 0xf1, 5)], app.sent
    assert set(app.calls) <= ALLOWED, set(app.calls) - ALLOWED
    assert app.calls.count('qsee_spi_open') == app.calls.count('qsee_spi_close') == 1
    print('ok the stock handler: id at +0x18, status at +0x20; SPI 4, sent', ', '.join(s.hex() for _, s in app.sent))
    print('ok it used only', ', '.join(sorted(set(app.calls))))

    assert app.command(request) == answer   # and again, in the same session
    for call in ('qsee_spi_open', 'qsee_spi_full_duplex'):
        assert App(image, fail=call).command(request) == request, call
        print(f'ok {call} fails: the answer stays the request, status 0')
    short = App(image)
    assert short.command(request, 0x37) == request and 'qsee_spi_open' not in short.calls
    print('ok 55 bytes are refused before the bus is opened')


main()
