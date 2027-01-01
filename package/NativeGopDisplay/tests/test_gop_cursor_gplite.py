#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""IOMFBSupportsGPLite against host IOKit doubles: published with the pointer plane and one composed layer, absent without the plane."""
from pathlib import Path
import os
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / 'NativeGopDisplay.cpp').read_text()
# the same driver bodies as test_gop_initial_start.py (the fixture's frame-info test references the rest of them)
methods = ['static void publishPanelSizes(', 'bool NativeGopDisplay::start(', 'bool NativeGopDisplay::start_hardware(', 'IOReturn NativeGopDisplay::last_client_close(',
           'uint32_t NativeGopDisplay::chosenTimingID(',
           'bool NativeGopDisplay::createDisplayAttributes(', 'void NativeGopDisplay::withdrawCursorPlane(', 'IOReturn NativeGopDisplay::publishInitialMode(',
           'IOReturn NativeGopDisplay::set_notify_tag_mask_gated(', 'IOReturn NativeGopDisplay::supported_frame_info(',
           'bool NativeGopDisplay::finfo_support_io_shared_queue(', 'IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(',
           'void NativeGopDisplay::completeDisplaySwap_gated(', 'void NativeGopDisplay::flushSwapInfo_gated(',
           'IOReturn NativeGopDisplay::notify_swap_done_gated(',
           'IOReturn NativeGopDisplay::do_swap_info_notify_gated(']
main = r'''
int main()
{
  testGpliteFollowsLayers();
  std::puts("NativeGopDisplay cursor GPLite: published once beside one composed layer before registration, absent from six "
            "displays without a pointer plane, taken back by the flip-mode fallback, refused with the layer count; key order passed");
}
'''
with tempfile.TemporaryDirectory() as temp:
    bodies = []
    for method in methods:
        start = driver.index(method)
        end = driver.index('\n}', start) + 2
        bodies.append(driver[start:end])
    source = Path(temp) / 'cursor_gplite.cpp'
    source.write_text('#define GOP_FIXTURE_NO_MAIN\n#include "initial_start_fixture.h"\n' + '\n'.join(bodies) + main)
    binary = source.with_suffix('')
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', tests,
                    source, '-o', binary], check=True)
    subprocess.run([binary], check=True)
