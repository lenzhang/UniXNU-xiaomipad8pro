#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""run_gfpia.py GFPIA HAL LIBRARY: does the stock app take the messages of gf_message.h, in the order fp-gfpia sends them?

GFPIA is the joined image, HAL odm's libgf_hal.so (its two models), LIBRARY gf_lib.c compiled: the functions fp-gfpia itself uses. The
app's own command handler runs in an emulator (unicorn) with a reader made up here, a table of registers. Two of its OTP checks answer
"good" at once, because a made-up reader has no OTP, and its sleep does not wait. The addresses belong to the build the digest names."""
import ctypes
import hashlib
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent)]
sys.dont_write_bytecode = True
import emulator  # noqa: E402
import gfpia_on_tablet  # noqa: E402

HEADER = HERE.parent / 'gf_message.h'
INIT, HANDLER, SHUTDOWN = 0x4e3a0, 0x4e410, 0x4e730
OTP_CHECKS, SLEEP = (0x37110, 0x39ba0), 0x50bd0
DATA = emulator.DATA
MESSAGE = DATA + 0x100000
NORMAL, TEST = 1, 3
IRQ_STATUS, POLL = 0x126, 0x60


class Request(ctypes.Structure):
    _fields_ = [('bytes', ctypes.c_uint8 * 0x80)]


class Config(ctypes.Structure):
    _fields_ = [('chip', ctypes.c_uint32), ('series', ctypes.c_uint32), ('token_checked', ctypes.c_bool), ('palm', ctypes.c_bool),
                ('asp', ctypes.c_bool), ('asp_kind', ctypes.c_uint8), ('update', ctypes.c_uint8)]


class Irq(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint32) for name in ('bits', 'operation', 'step')] + \
               [(name, ctypes.c_int32) for name in ('quality', 'area', 'sensor_valid')]


def library(path):
    lib = ctypes.CDLL(path)
    lib.frame.restype, lib.frame.argtypes = Request, [ctypes.c_char_p] + [ctypes.c_uint32] * 4 + [ctypes.c_uint64]
    lib.config.restype, lib.irq_answer.restype, lib.room.restype = Config, Irq, ctypes.c_size_t
    lib.init.argtypes = [ctypes.c_char_p, ctypes.c_bool]
    lib.room.argtypes = [ctypes.c_size_t]
    return lib


class App(emulator.App):
    def __init__(self, image, lib):
        super().__init__(image)
        self.lib, self.count, self.at, self.files = lib, 0, 0, []
        self.registers = {0: 0x0505, 2: 0x0201, 0x1a: 0x1000}
        self.hooks.update(qsee_spi_full_duplex=self.exchange, qsee_spi_write=self.write, open=self.open,
                          qsee_get_random_bytes=self.random)
        for address in (*OTP_CHECKS, SLEEP):
            self.answer_instead(address)
        assert self.call(INIT) == 0

    def open(self, name, *_):
        self.files.append(self.text(name))
        return -1

    def random(self, at, size, *_):
        self.uc.mem_write(at, b'\x11' * size)
        return size

    def write(self, bus, _config, out, *_):
        assert bus == 4
        at, length = self.transfer(out)
        data = self.read(at, length)
        if data[0] == 0xf0:   # address, then length and data if it writes
            self.at = data[1] << 8 | data[2]
            for i in range(5, length - 1, 2):
                self.registers[self.at + i - 5] = data[i] << 8 | data[i + 1]
        return 0

    def exchange(self, bus, _config, _out, back, *_):
        assert bus == 4
        at, length = self.transfer(back)
        words = b''.join(struct.pack('>H', 1 if self.at == POLL else self.registers.get(self.at + i, 0)) for i in range(0, length, 2))
        self.uc.mem_write(at, (b'\0' + words)[:length])
        return 0

    def send(self, target, command, message, length):
        """As send_message() in fp-gfpia.c, with QTEE's part: the buffer's address in the request. MESSAGE becomes the answer."""
        self.count += 1
        request = bytearray(self.lib.frame(message, target, command, length, self.count, 12345).bytes)
        struct.pack_into('<I', request, 0, MESSAGE)
        room = self.lib.room(length)
        self.uc.mem_write(DATA, bytes(request) + bytes(0x40) + b'\xaa' * 64)
        self.uc.mem_write(MESSAGE, message.raw[:length] + bytes(room - length) + b'\xaa' * 64)
        self.files.clear()
        assert self.call(HANDLER, DATA, 0x80, DATA + 0x80, 0x40) == 0
        assert self.read(MESSAGE + room, 64) == self.read(DATA + 0xc0, 64) == b'\xaa' * 64, 'written past the answer'
        ctypes.memmove(message, self.read(MESSAGE, length), length)
        result, transport = struct.unpack('<iI', self.read(DATA + 0x80, 8))
        return result or transport


def main():
    image, hal = (Path(p).read_bytes() for p in sys.argv[1:3])
    for data in (image, hal):
        assert hashlib.sha256(data).hexdigest() in HEADER.read_text(), 'another build: these addresses are not its'
    lib = library(sys.argv[3])
    models = [gfpia_on_tablet.symbol(hal, *wanted) for wanted in gfpia_on_tablet.MODELS.values()]
    app, m = App(image, lib), ctypes.create_string_buffer(0x7d014)

    def must(name, target, command, length, want=0):
        got = app.send(target, command, m, length)
        assert got == want, (name, got)
        print(f'ok {name}: {got}' + (f'; asks for {", ".join(sorted(set(app.files)))}' if app.files else ''))

    lib.detect(m, 4)
    must('DETECT', NORMAL, 0x3e8, 0x280)
    config = lib.config(m)
    assert (config.chip, config.series) == (0x31, 5) and config.asp_kind == 0
    assert config.token_checked and config.asp and config.palm
    print('ok the configuration: chip 0x31, series 5, both models, and a token for enrolment')
    lib.init(m, False)
    must('INIT', NORMAL, 0x3e9, 0x168)
    assert m.raw[0x165] == 2
    for kind, data in enumerate(models):
        for part in range(3):
            lib.model_part(m, kind, data, part)
            must(f'model {kind} part {part}', NORMAL, 0x459, 0x7d014)
    ctypes.memset(m, 0, 0x74)
    must('INIT_FINISHED', NORMAL, 0x3ed, 0x74)
    lib.update_config(m, config.update)
    must('UPDATE_CONFIG', NORMAL, 0x455, 0xc0)

    # The sensor test comes first: it opens the app's test mode.
    ctypes.memset(m, 0, 0x70)
    must('sensor test', TEST, 0x421, 0x70)
    assert m.raw[0] == 0 and struct.unpack_from('<I', m.raw, 0x6c)[0] == 1
    ctypes.memset(m, 0, 0x6c)
    must('performance test', TEST, 0x406, 0x6c)
    app.registers[IRQ_STATUS] = 2   # a finger is there
    lib.irq(m)
    must('interrupt, finger down', NORMAL, 0x3f8, 0xd134)
    answer = lib.irq_answer(m)
    assert (answer.bits, answer.operation, answer.step) == (2, 0x1d, 2), (answer.bits, answer.operation, answer.step)
    print('ok it says: finger down, operation performance test, next step: the image')
    must('the same message again: it reads an image, and this one has a wrong checksum', NORMAL, 0x3f8, 0xd134, want=1026)
    ctypes.memset(m, 0, 0x70)
    must('cancel', NORMAL, 0x3f1, 0x70)
    ctypes.memset(m, 0, 0x70)
    must('test cancel', TEST, 0x42a, 0x70)
    ctypes.memset(m, 0, 0x6c)
    must('close', NORMAL, 0x3ea, 0x6c)
    assert app.call(SHUTDOWN) == 0
    print('ok shutdown')


main()
