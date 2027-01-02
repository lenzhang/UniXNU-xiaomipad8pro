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
    'IOReturn PianoTouch::numbersFrom(OSData *data)',
    'void PianoTouch::takeNumbers(MatrixConfig &mc)',
    'void PianoTouch::publishPen()',
    'bool PianoTouch::liveContact() const',
    'void PianoTouch::contacts(uint64_t now)',
    'void PianoTouch::touches(uint64_t now)',
    'bool PianoTouch::switchTouchModeLocked(uint32_t nextMode, const char *why)',
    'void PianoTouch::publishTouchMode()',
    'int PianoTouch::setTouchMode(uint32_t mode, const char *why)',
    'void PianoTouch::lockChanged(bool locked)',
    'void PianoTouch::lost(uint64_t now)',
    'void PianoTouch::cancelTouches(uint64_t now)',
    'void PianoTouch::penLink(bool connected, unsigned kind)',
    'void PianoTouch::penReport(const uint8_t *data, size_t bytes)',
    'void PianoTouch::penCalibrate()',
    'void PianoTouch::penStep()',
    'void PianoTouch::penStatus(char *out, size_t size)',
    'void PianoTouch::penFrame(const uint8_t *packet, uint64_t now)',
    'void PianoTouch::penHere(uint64_t now, bool was)',
    'void PianoTouch::penPass(uint64_t now)',
    'void PianoTouch::penGone()',
    'void PianoTouch::penRestart()',
    'bool PianoTouch::touchAccepting() const',
    'void PianoTouch::endInjected(uint64_t now)',
    'void PianoTouch::quiesce()',
    'bool PianoTouch::restore(const MatrixConfig &mc)',
    'FrameResult PianoTouch::frame(uint32_t readUs)',
    'void PianoTouch::playInject(const MatrixConfig &mc)',
)


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    path = Path(sys.argv[1])
    sources = [path.read_text()]
    worker = path.with_name('TouchWorker.inc')
    if worker.exists():
        sources.append(worker.read_text())
    out = []
    for head in HEADS:
        found = [s for s in sources if any(line == head for line in s.split('\n'))]
        if len(found) != 1:
            raise SystemExit(f'pen_delivery_sources: "{head}" is in {len(found)} of the touch sources, expected exactly 1')
        out.append(function(found[0], head))
    Path(sys.argv[2]).write_text('\n'.join(out))


if __name__ == '__main__':
    main()
