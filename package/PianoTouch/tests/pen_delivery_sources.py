#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Take the pen's path out of PianoTouch.cpp for tests/pen_delivery_host.cpp.

    pen_delivery_sources.py PIANO_TOUCH_CPP OUT

OUT gets each function's own text, from its head line to its closing brace, so that the host test compiles what the kext compiles (the
whole source needs the kernel's headers). A head that is not in the source exactly once, or a body that does not close, fails.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'include/tests'))
from hid_delivery_sources import function  # noqa: E402

HEADS = (
    'IOReturn PianoPenService::setSystemProperties(OSDictionary *properties)',
    'void PianoPenService::post(const stylus::PenEvent &pen)',
    'IOService *PianoPenReports::probe(IOService *provider, SInt32 *score)',
    'bool PianoPenReports::start(IOService *provider)',
    'bool PianoPenReports::didTerminate(IOService *provider, IOOptionBits options, bool *defer)',
    'void PianoPenReports::report(OSObject *, AbsoluteTime, IOMemoryDescriptor *report, IOHIDReportType type, UInt32, void *)',
    'bool PianoTouch::startScanning()',
    'IOReturn PianoTouch::setProperties(OSObject *properties)',
    'void PianoTouch::contacts(uint64_t now)',
    'void PianoTouch::touches(uint64_t now)',
    'void PianoTouch::lost(uint64_t now)',
    'void PianoTouch::cancelTouches(uint64_t now)',
    'void PianoTouch::penLink(bool connected)',
    'void PianoTouch::penReport(const uint8_t *data, size_t bytes)',
    'void PianoTouch::penStep()',
    'void PianoTouch::penFrame(const uint8_t *packet, uint64_t now)',
    'void PianoTouch::penHere(uint64_t now, bool was)',
    'void PianoTouch::penPass(uint64_t now)',
    'void PianoTouch::penGone()',
    'void PianoTouch::penRestart()',
    'bool PianoTouch::touchAccepting() const',
    'void PianoTouch::endInjected(uint64_t now)',
    'bool PianoTouch::restart(const MatrixConfig &mc, bool forceDownload)',
    'void PianoTouch::powerStep(PowerStep s, const MatrixConfig &mc, uint64_t now)',
    'FrameResult PianoTouch::frame(uint32_t readUs)',
    'void PianoTouch::playInject(const MatrixConfig &mc)',
)


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    source = Path(sys.argv[1]).read_text()
    Path(sys.argv[2]).write_text('\n'.join(function(source, head) for head in HEADS))


if __name__ == '__main__':
    main()
