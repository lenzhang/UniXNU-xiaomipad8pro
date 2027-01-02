#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Execute GOP startup and frame-info retirement against host IOKit doubles."""
from pathlib import Path
import os
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / 'NativeGopDisplay.cpp').read_text()
methods = ['static void publishPanelSizes(', 'bool NativeGopDisplay::start(', 'bool NativeGopDisplay::start_hardware(', 'IOReturn NativeGopDisplay::last_client_close(',
           'uint32_t NativeGopDisplay::chosenTimingID(', 'IOReturn NativeGopDisplay::get_block(',
           'bool NativeGopDisplay::createDisplayAttributes(', 'void NativeGopDisplay::withdrawCursorPlane(', 'IOReturn NativeGopDisplay::publishInitialMode(',
           'IOReturn NativeGopDisplay::set_digital_out_mode(', 'IOReturn NativeGopDisplay::setDpMode(', 'IOReturn NativeGopDisplay::refuseDpMode(',
           'void NativeGopDisplay::setDpGeometry(', 'IOReturn NativeGopDisplay::setDynamicMode(',
           'IOReturn NativeGopDisplay::applyDynamicMode(', 'IOReturn NativeGopDisplay::restoreDynamicMode(',
           'IOReturn NativeGopDisplay::set_notify_tag_mask_gated(', 'IOReturn NativeGopDisplay::supported_frame_info(',
           'bool NativeGopDisplay::finfo_support_io_shared_queue(', 'IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(',
           'void NativeGopDisplay::completeDisplaySwap_gated(', 'void NativeGopDisplay::flushSwapInfo_gated(',
           'IOReturn NativeGopDisplay::notify_swap_done_gated(',
           'IOReturn NativeGopDisplay::do_swap_info_notify_gated(']
# The host fixture invokes restoreDynamicMode at the same point as the real
# wake completion. Guard that production wiring: after the DPU idle-rate
# restore, before power publication and the backlight.
job_done = driver.index('void NativeGopDisplay::jobDoneAction(')
wake = driver.index('if (wake) {', job_done)
idle_restore = driver.index('display->dpuIdleDisplay(true);', wake)
mode_restore = driver.index('display->restoreDynamicMode()', wake)
power_publish = driver.index('display->publishDisplayPower(true);', wake)
backlight = driver.index('display->backlightCallout(true);', wake)
assert idle_restore < mode_restore < power_publish < backlight
with tempfile.TemporaryDirectory() as temp:
    bodies = []
    for method in methods:
        start = driver.index(method)
        end = driver.index('\n}', start) + 2
        bodies.append(driver[start:end])
    source = Path(temp) / 'startup.cpp'
    source.write_text('#include "initial_start_fixture.h"\n' + '\n'.join(bodies))
    binary = source.with_suffix('')
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', tests,
                    source, '-o', binary], check=True)
    subprocess.run([binary], check=True)
