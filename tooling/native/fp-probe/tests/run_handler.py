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

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.dont_write_bytecode = True
import emulator  # noqa: E402

HEADER = Path(__file__).resolve().parents[1] / 'fp_message.h'
INIT, HANDLER = 0x4910, 0x49d0
DATA = emulator.DATA
CHIP = bytes.fromhex('05050201')
# All that the chip-id command may use: the bus, its chip select, memory, the log and time.
ALLOWED = {'qsee_spi_open', 'qsee_spi_close', 'qsee_spi_full_duplex', 'qsee_tlmm_get_gpio_id', 'qsee_tlmm_config_gpio_id',
           'qsee_tlmm_select_gpio_id_mode', 'qsee_tlmm_gpio_id_out', 'qsee_tlmm_release_gpio_id', 'qsee_realloc', 'qsee_free',
           'qsee_malloc', 'qsee_log', 'qsee_printf', 'qsee_get_uptime', 'qsee_spin'}


class App(emulator.App):
    def __init__(self, image, fail=None):
        super().__init__(image)
        self.hooks['qsee_spi_full_duplex'] = self.spi
        if fail:
            self.hooks[fail] = lambda *_: 1
        self.call(INIT)

    def spi(self, bus, _config, out, back, *_):
        (at, length), (there, room) = self.transfer(out), self.transfer(back)
        sent = self.read(at, length)
        self.sent.append((bus & 0xffffffff, sent))
        self.uc.mem_write(there, (b'\0' + CHIP + bytes(room))[:room] if sent[0] == 0xf1 else bytes(room))
        return 0

    def command(self, request, length=None):
        """The answer buffer: it starts as the request, as with mfp-daemon and fp-probe."""
        self.calls.clear()
        self.uc.mem_write(DATA, request)
        self.uc.mem_write(DATA + 0x1000, request + b'\xaa' * 64)
        self.call(HANDLER, DATA, len(request) if length is None else length, DATA + 0x1000)
        assert self.read(DATA, len(request)) == request
        assert self.read(DATA + 0x1000 + len(request), 64) == b'\xaa' * 64, 'written past the answer'
        return self.read(DATA + 0x1000, len(request))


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
