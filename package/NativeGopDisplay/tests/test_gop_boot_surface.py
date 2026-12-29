#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Source wiring of the boot displayed surface (W-257): layer 0 before the first swap."""
from pathlib import Path

driver = (Path(__file__).resolve().parent.parent / 'NativeGopDisplay.cpp').read_text()

def method(signature):
    start = driver.index(signature)
    return driver[start:driver.index('\n}', start) + 2]

# The family hooks: WindowServer's first displayed-surface query gets the boot surface on layer 0.
assert 'IOReturn create_default_fb_surface() override;' in driver
assert 'IOReturn get_displayed_surface(task *, unsigned int *, unsigned int) override;' in driver
assert 'IOSurface *ioSurfaceRootCreateSurface(void *, task *, OSDictionary *)' in driver
assert 'IOReturn ioSurfaceCopyPortNameForSurfaceInTask(void *, task *, IOSurface *, uint32_t *)' in driver

query = method('IOReturn NativeGopDisplay::get_displayed_surface(task *target, unsigned int *port, unsigned int layer)')
assert 'layer == 0' in query
# The first swap releases the surface on the work loop: the query touches it only there.
assert 'fModeWorkLoop->runAction(' in query and '->bootDisplayedSurface_gated(' in query
assert 'fSwapTimeline->' not in query and 'ioSurface' not in query
getter = method('bool NativeGopDisplay::bootDisplayedSurface_gated(task *target, unsigned int *port, IOReturn *result)')
assert 'createBootSurface()' in getter
assert 'captureBootDisplayedSurface(' in getter
assert 'armBootDisplayedLayer(surface)' in getter
assert 'ioSurfaceCopyPortNameForSurfaceInTask(root, target, surface, port)' in getter
# After the first real swap the boot surface is never recreated.
assert getter.index('state.bootHandoff.started || fModeClosing') < getter.index('createBootSurface()')

boot = method('IOSurface *NativeGopDisplay::createBootSurface()')
assert 'createBgraSurface(fVideo.v_width, fVideo.v_height, fVideo.v_width * 4)' in boot
create = method('IOSurface *NativeGopDisplay::createBgraSurface(')
assert 'kIOMFBDefaultSurface' not in create
for key in ('"IOSurfaceWidth"', '"IOSurfaceHeight"', '"IOSurfaceBytesPerElement"', '"IOSurfaceBytesPerRow"',
            '"IOSurfaceAllocSize"', '"IOSurfacePixelFormat"'):
    assert key in create
assert 'gopcompose::kFormatBGRA' in create
assert 'at<IOSurface *>(this, kIOMFBDefaultSurface) = surface;' in boot

copy = method('bool NativeGopDisplay::copyBootFramebufferToSurface(IOSurface *surface)')
assert 'width != fVideo.v_width || height != fVideo.v_height' in copy
assert 'copyBytes = width * 4' in copy
assert 'fScanout + y * fVideo.v_rowBytes' in copy

arm = method('void NativeGopDisplay::armBootDisplayedLayer(IOSurface *surface)')
assert 'at<IOSurface *>(this, kIOMFBDisplayedSurfaces)' in arm
assert 'displayed = surface;' in arm

retire = method('void NativeGopDisplay::retireBootDisplayedSurface()')
assert retire.index('displayed = nullptr;') < retire.index('->release();')

# The first ready, non-dropped swap retires the borrowed layer before the family layer handoff; dropped swaps do not.
drain = method('NativeGopDisplay::SwapDrain __attribute__((noinline)) NativeGopDisplay::drainSwaps_gated(uint64_t pacedPeriod)')
retire_at = drain.index('state.bootHandoff.beginSwap(true, dropReasons)')
program_at = drain.index('program_hardware_gated(cursorPositionOnly);')
assert retire_at < program_at
assert 'retireBootDisplayedSurface();' in drain[retire_at:program_at]

stop = method('void NativeGopDisplay::stop(IOService *provider)')
assert stop.index('retireBootDisplayedSurface();') < stop.index('IOMobileFramebufferLegacy::stop(provider);')
print('ok: boot displayed surface wiring (W-257)')
