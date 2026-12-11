#!/usr/bin/env python3
"""Exercise generated Bash stage guards using a scratch stage transition."""
import hashlib
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile
import unittest

BIND = runpy.run_path(str(Path(__file__).with_name('derive-step36p16-installers.py')))['bind_stage_pins']
LIVE_SUM = 'ddffb0e189ffc3f18673cb22081b3db2e5f52d6a161bc0d61155d0898b32551b'
OLD_TEMPLATE_LIVE = 'a' * 64
NEW_STAGE = b'new stage fixture\n'
EXPECTED = hashlib.sha256(NEW_STAGE).hexdigest()


def wrapper_fixture(pad):
    indent = '    ' if pad == 'pad2' else ''
    return f'''#!/bin/bash
set -euo pipefail
{indent}[[ $LIVE_SUM == {OLD_TEMPLATE_LIVE} ]] || {{
{indent}    echo "STOP: unexpected pre-install {pad} userland SHA256SUMS $LIVE_SUM" >&2
{indent}    exit 1
{indent}}}
EXPECTED_STAGE_SUM={LIVE_SUM}
remote_command "if [[ \\$(/usr/bin/shasum -a 256 \\"\\$STAGE/SHA256SUMS\\" | /usr/bin/cut -d \\" \\" -f 1) == \\"$EXPECTED_STAGE_SUM\\" ]] &&
    grep -q '^--live done: ok$' \\"\\$STAGE/log\\"; then
    exit 0
fi
exit 2"
'''


class StageTransition(unittest.TestCase):
    def run_wrapper(self, script, live_sum, installed_stage):
        with tempfile.TemporaryDirectory() as directory:
            stage = Path(directory)
            env = {**os.environ, 'LIVE_SUM': live_sum, 'STAGE': directory}
            # Simulate the apply step after the generated guard and execute the
            # actual post-apply Bash command against the new checksum list.
            script = script.replace('remote_command "',
                'touch "$STAGE/install-called"\nremote_command "')
            runner = f'''remote_command() {{
    printf '%s' {installed_stage.decode().strip()!r} > "$STAGE/SHA256SUMS"
    printf '\\n' >> "$STAGE/SHA256SUMS"
    printf '%s\\n' '--live done: ok' > "$STAGE/log"
    /bin/bash -c "$1"
}}
{script}'''
            result = subprocess.run(['/bin/bash', '-c', runner], env=env, text=True,
                                    capture_output=True, timeout=10)
            return result, (stage / 'install-called').exists()

    def test_live_to_new(self):
        for pad in ('pad1', 'pad2'):
            with self.subTest(pad=pad):
                script = BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED)
                self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
                self.assertIn(f'EXPECTED_STAGE_SUM={EXPECTED}\n', script)
                for live, installed, rc, applied in (
                    (LIVE_SUM, NEW_STAGE, 0, True),
                    (EXPECTED, NEW_STAGE, 1, False),
                    ('b' * 64, NEW_STAGE, 1, False),
                    (LIVE_SUM, b'stale stage\n', 2, True),
                ):
                    with self.subTest(live=live, installed=installed):
                        result, called = self.run_wrapper(script, live, installed)
                        self.assertEqual(result.returncode, rc, result.stderr)
                        self.assertEqual(called, applied)

    def test_rebind_generated_wrapper(self):
        wrapper = BIND(wrapper_fixture('pad1'), LIVE_SUM, EXPECTED)
        wrapper = BIND(wrapper, EXPECTED, 'c' * 64)
        self.assertEqual(len(re.findall(r'^LIVE_SUMS=', wrapper, re.MULTILINE)), 1)
        self.assertIn(f'LIVE_SUMS={EXPECTED}\n', wrapper)
        self.assertIn(f'EXPECTED_STAGE_SUM={"c" * 64}\n', wrapper)


if __name__ == '__main__':
    unittest.main()
