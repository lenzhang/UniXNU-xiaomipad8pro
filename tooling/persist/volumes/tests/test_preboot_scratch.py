# SPDX-License-Identifier: BSD-2-Clause-Patent
"""launchd's environment must outlive the mounts made between the cache mount and execve."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[4]


class Scratch(unittest.TestCase):
    def test_environment_is_clear_of_the_addon_mounts(self):
        text = (ROOT / 'patches/k27-full-volume/0001-preboot-mounts-before-launchd.patch').read_text()
        block = text[text.index('+	if (native_owner_preboot) {'):text.index('+		*envp = ')]
        cache = re.search(r'\*cache = "(.*?)"', block)[1]
        string = int(re.search(r'vector\[2\] = \{scratch \+ (0x\w+)', block)[1], 16)
        vector = int(re.search(r'copyout\(vector, scratch \+ (0x\w+)', block)[1], 16)
        self.assertEqual(vector, int(re.search(r'\*envp = scratch \+ (0x\w+)', text[text.index('+	if (native_owner_preboot) {'):])[1], 16))
        ours = set(range(string, string + len(cache) + 1)) | set(range(vector, vector + 16))
        self.assertEqual(len(ours), len(cache) + 17)
        null_off = int(re.search(r'null_open = \{\.path = scratch \+ (0x\w+)', block)[1], 16)
        self.assertFalse(ours & set(range(null_off, null_off + len('/dev/null') + 1)))
        self.assertIn('open_nocancel(p, &null_open, &opened)', block)
        self.assertIn('if (opened >= 2) break;', block)
        # native_gpu_addon_mount writes the type at +0, the path at +0x20 and the source at +0x100. The extensions view
        # at 0x400 is in the owner source, the later ones in 0074's text.
        addon, = (ROOT / 'patches/k27').glob('0074-*.patch')
        mounts = [0x400] + [int(m, 16) for m in re.findall(r'native_gpu_addon_mount\(p, scratch, (0x\w+)', addon.read_text())]
        # 0074's two into the OS cryptex come after the first two: mount() has read its arguments when it returns, so a place is used again
        self.assertEqual(sorted(mounts), [0x400, 0x400, 0x600, 0x600, 0xa00])
        for at in mounts:
            self.assertFalse(ours & set(range(at, at + 0x200)), hex(at))


if __name__ == '__main__':
    unittest.main()
