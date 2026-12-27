#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The USB network interface's statistics: PianoUsbNet.cpp itself, compiled over UsbNetKpi.h's kernel."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
package = tests.parent
source = (package / 'PianoUsbNet.cpp').read_text(encoding='utf-8')
with TemporaryDirectory(prefix='usbnet-stats-') as temp:
    kernel = Path(temp, 'kernel')
    for name in re.findall(r'^#include <(?!stdint)([^>]+)>', source, re.M):
        header = kernel / name
        header.parent.mkdir(parents=True, exist_ok=True)
        header.write_text('#include "UsbNetKpi.h"\n')
    # PianoUsbNet.cpp names the queue's functions by their Mach-O symbols; ELF's have one underscore less.
    names = [] if sys.platform == 'darwin' else [f'-Wl,--defsym,{name}={name[1:]}' for name in re.findall(r'__asm\("(_\w+)"\)', source)]
    binary = Path(temp, 'usbnet_stats_host')
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=undefined', '-I', str(kernel), '-I', str(package), '-I', str(tests),
                    str(tests / 'usbnet_stats_host.cpp'), str(package / 'UsbIdentity.cpp'), *names, '-o', str(binary)], check=True)
    for capability in ('skywalk', 'legacy'):
        subprocess.run([str(binary), capability], check=True, timeout=60)
