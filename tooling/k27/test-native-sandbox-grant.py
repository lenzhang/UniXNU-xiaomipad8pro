#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only test of k27 0078's NativeSandboxGrantProcess comma-list matching policy."""
import ctypes
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / 'patches/k27/0078-k27-native-sandbox-grant-list.patch'
WIFI_HDR = ROOT / 'package/PianoWifi/WifiApple80211.h'
ADRENO_HDR = ROOT / 'package/PianoA830/adreno830/NativeAdrenoPublish.h'


def extract_added_file(patch_path: Path, target: str) -> str:
    lines = patch_path.read_text(encoding='utf-8').splitlines()
    marker = f'diff --git a/{target} b/{target}'
    try:
        start = lines.index(marker) + 1
    except ValueError as exc:
        raise AssertionError(f'{marker} not found in {patch_path}') from exc
    while start < len(lines) and not lines[start].startswith('@@ '):
        start += 1
    start += 1
    collected = []
    for line in lines[start:]:
        if line.startswith('diff --git '):
            break
        if line.startswith('+'):
            collected.append(line[1:])
    return '\n'.join(collected) + '\n'


def parse_cpp_string_constant(text: str, name: str) -> str:
    match = re.search(rf'\b{re.escape(name)}\s*\[\]\s*=\s*(.*?);', text, re.S)
    if not match:
        raise AssertionError(f'string constant {name} not found')
    parts = re.findall(r'"((?:\\.|[^"\\])*)"', match.group(1))
    if not parts:
        raise AssertionError(f'no string literals found for {name}')
    return ''.join(parts)


class NativeSandboxGrantPolicyTests(unittest.TestCase):
    def test_0078_patch_wiring_and_grant_policy(self):
        patch_text = PATCH.read_text(encoding='utf-8')
        self.assertIn('diff --git a/iokit/Kernel/IOUserClient.cpp b/iokit/Kernel/IOUserClient.cpp', patch_text)
        self.assertIn('+#include "native_sandbox_grant_policy.h"', patch_text)
        self.assertIn('+\treturn native_sandbox_grant_match(process->getCStringNoCopy(), name);', patch_text)

        policy_header = extract_added_file(PATCH, 'iokit/Kernel/native_sandbox_grant_policy.h')
        wifi_text = WIFI_HDR.read_text(encoding='utf-8')
        adreno_text = ADRENO_HDR.read_text(encoding='utf-8').split('#else', 1)[0]

        wifi_single = parse_cpp_string_constant(wifi_text, 'kGrantSingleProcess')
        wifi_multi = parse_cpp_string_constant(wifi_text, 'kGrantMultiProcess')
        adreno_macos = parse_cpp_string_constant(adreno_text, 'NativeAdrenoSandboxGrantList')

        cc = os.environ.get('CC', 'cc')
        with tempfile.TemporaryDirectory(prefix='grant-policy-') as tmp:
            work = Path(tmp)
            (work / 'native_sandbox_grant_policy.h').write_text(policy_header, encoding='utf-8')
            wrapper = work / 'wrapper.c'
            wrapper.write_text(
                '#include "native_sandbox_grant_policy.h"\n'
                'int grant_match(const char *grant_list, const char *proc_name) {\n'
                '    return native_sandbox_grant_match(grant_list, proc_name) ? 1 : 0;\n'
                '}\n',
                encoding='utf-8',
            )
            so_path = work / 'libgrant.so'
            subprocess.run(
                [cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fPIC', '-shared',
                 '-I', str(work), str(wrapper), '-o', str(so_path)],
                check=True,
            )
            lib = ctypes.CDLL(str(so_path))
            lib.grant_match.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
            lib.grant_match.restype = ctypes.c_int

            def matches(grant_list, proc_name):
                g = None if grant_list is None else grant_list.encode('utf-8')
                p = None if proc_name is None else proc_name.encode('utf-8')
                return bool(lib.grant_match(g, p))

            # Single-process property preserves exact match semantics.
            self.assertEqual(wifi_single, 'airportd')
            self.assertTrue(matches(wifi_single, 'airportd'))
            for bad in ('airport', 'airportd2', 'sharingd', '', None):
                self.assertFalse(matches(wifi_single, bad))
            self.assertTrue(matches('WindowServer', 'WindowServer'))
            self.assertFalse(matches('WindowServer', 'WindowServer2'))

            # Opt-in PianoWifi multi-process list (0x400), including names with spaces and 16-char names.
            for proc in wifi_multi.split(','):
                self.assertLessEqual(len(proc), 16, f'{proc!r} unexpectedly truncated in host table')
                self.assertTrue(matches(wifi_multi, proc), proc)
            for nope in ('Settings', 'System', 'airport', 'airpor', '', None):
                self.assertFalse(matches(wifi_multi, nope), nope)

            # Adreno macOS grant list exercises >=16-char entries against 16-char proc_selfname().
            self.assertTrue(matches(adreno_macos, 'WindowServer'))
            self.assertTrue(matches(adreno_macos, 'ControlCenter'))
            self.assertTrue(matches(adreno_macos, 'com.apple.WebKit'))   # 16-char truncation of com.apple.WebKit.GPU
            self.assertTrue(matches(adreno_macos, 'iconservicesagen'))   # 16-char truncation of iconservicesagent
            self.assertFalse(matches(adreno_macos, 'iconservicesage'))
            self.assertFalse(matches(adreno_macos, 'iconservicesagent'))  # proc_selfname never returns >16 chars

            # Arbitrary >16-char truncation & comma edge cases.
            self.assertTrue(matches('SomeLongDaemonNameExtra', 'SomeLongDaemonNa'))
            self.assertFalse(matches('SomeLongDaemonNameExtra', 'SomeLongDaemonN'))
            self.assertFalse(matches('SomeLongDaemonNameExtra', 'SomeLongDaemonNam'))
            self.assertTrue(matches(',airportd,,sharingd,', 'sharingd'))
            self.assertFalse(matches('', 'airportd'))
            self.assertFalse(matches(',', 'airportd'))
            self.assertFalse(matches(',,,', 'airportd'))
            self.assertFalse(matches(None, 'airportd'))


if __name__ == '__main__':
    unittest.main()
