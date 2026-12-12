#!/usr/bin/env python3
"""Exercise generated Bash stage guards using a scratch stage transition."""
import hashlib
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile
from textwrap import indent
import unittest

GENERATOR = runpy.run_path(str(Path(__file__).with_name('derive-step36p16-installers.py')))
BIND = GENERATOR['bind_stage_pins']
REQUIRE_LIVE_STAGE = GENERATOR['require_live_stage']
LIVE_SUM = 'ddffb0e189ffc3f18673cb22081b3db2e5f52d6a161bc0d61155d0898b32551b'
STEP18_SUM = 'b9c4b09f4833fe8b43d58cfaa73b3d38f303dc3c63e6891b29e33cd85b1cec74'
STEP19_SUM = '226ff3cd101bd33e4a38305630fe7575c95eaa61677870371b727c321c66d40d'
STEP20_SUM = '156f39e4acbc398919eef3ec9f6384280ea927089079361a2b6c7a0f87331a65'
STEP21_SUM = '580201c82e6d084964b6410d9d74bf8edc1eeea22cc1ae579dce475d0f316b7f'
STEP22_SUM = '14614bcb7f89bfa23ee651972819d5083bc8e42987e374aeed03f5d90981b35a'
STEP23_SUM = '826b6b0a7504fc139b84f33d8fec8a494795b602e2235bd84b92f64ea47d7618'
OLD_TEMPLATE_LIVE = 'a' * 64
NEW_STAGE = b'new stage fixture\n'
EXPECTED = hashlib.sha256(NEW_STAGE).hexdigest()


def wrapper_fixture(pad):
    verify = f'''LIVE_UUID=$(/tmp/pssh.sh {pad} 'sysctl -n kern.uuid')
LIVE_SUM=$(/tmp/pssh.sh {pad} 'shasum -a 256 /private/var/piano/userland/SHA256SUMS' | awk '{{print $1}}')
echo "pre-install {pad}: kern.uuid=$LIVE_UUID stage_sums=$LIVE_SUM"
[[ $LIVE_SUM == {OLD_TEMPLATE_LIVE} ]] || {{
    echo "STOP: unexpected pre-install {pad} userland SHA256SUMS $LIVE_SUM" >&2
    exit 1
}}
'''
    sync = f"/tmp/pssh.sh {pad} '/bin/sync' || true\n"
    abl = 'in_abl() { fixture_in_abl; }\n'
    if pad == 'pad2':
        preflight = abl + 'if ! in_abl; then\n' + indent(verify + sync, '    ') + '''    park
else
    echo "pre-install pad2: already parked"
fi
'''
    else:
        preflight = verify + sync + abl + 'if ! in_abl; then\n    park\nfi\n'
    return f'''#!/bin/bash
set -euo pipefail
{preflight}maintenance_install
EXPECTED_STAGE_SUM={LIVE_SUM}
remote_command "if [[ \\$(/usr/bin/shasum -a 256 \\"\\$STAGE/SHA256SUMS\\" | /usr/bin/cut -d \\" \\" -f 1) == \\"$EXPECTED_STAGE_SUM\\" ]] &&
    grep -q '^--live done: ok$' \\"\\$STAGE/log\\"; then
    exit 0
fi
exit 2"
'''


class StageTransition(unittest.TestCase):
    def run_wrapper(self, script, live_sum, installed_stage, already_abl=False):
        with tempfile.TemporaryDirectory() as directory:
            stage = Path(directory)
            env = {**os.environ, 'FIXTURE_LIVE_SUM': live_sum, 'STAGE': directory,
                   'FIXTURE_ABL': str(int(already_abl))}
            script = script.replace('/tmp/pssh.sh', 'read_device')
            runner = f'''fixture_in_abl() {{ [[ $FIXTURE_ABL == 1 ]]; }}
read_device() {{
    if [[ $2 == /bin/sync ]]; then return 0; fi
    touch "$STAGE/read-called"
    [[ -n $FIXTURE_LIVE_SUM ]] || return 1
    printf '%s  SHA256SUMS\n' "$FIXTURE_LIVE_SUM"
}}
park() {{ FIXTURE_ABL=1; }}
maintenance_install() {{
    [[ $FIXTURE_ABL == 1 ]] || return 1
    touch "$STAGE/install-called"
}}
remote_command() {{
    printf '%s' {installed_stage.decode().strip()!r} > "$STAGE/SHA256SUMS"
    printf '\\n' >> "$STAGE/SHA256SUMS"
    printf '%s\\n' '--live done: ok' > "$STAGE/log"
    /bin/bash -c "$1"
}}
{script}'''
            result = subprocess.run(['/bin/bash', '-c', runner], env=env, text=True,
                                    capture_output=True, timeout=10)
            return result, (stage / 'install-called').exists(), (stage / 'read-called').exists()

    def generated(self, pad):
        return REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED), pad, 15)

    def test_live_to_new(self):
        for pad in ('pad1', 'pad2'):
            with self.subTest(pad=pad):
                script = self.generated(pad)
                self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
                self.assertIn(f'EXPECTED_STAGE_SUM={EXPECTED}\n', script)
                for live, installed, rc, applied in (
                    (LIVE_SUM, NEW_STAGE, 0, True),
                    (EXPECTED, NEW_STAGE, 1, False),
                    ('b' * 64, NEW_STAGE, 1, False),
                    ('', NEW_STAGE, 1, False),
                    (LIVE_SUM, b'stale stage\n', 2, True),
                ):
                    with self.subTest(live=live, installed=installed):
                        result, called, readback = self.run_wrapper(script, live, installed)
                        self.assertEqual(result.returncode, rc, result.stderr)
                        self.assertEqual(called, applied)
                        self.assertTrue(readback)

    def test_already_abl_refuses_unread_stage_before_maintenance(self):
        for pad in ('pad1', 'pad2'):
            with self.subTest(pad=pad):
                result, called, readback = self.run_wrapper(self.generated(pad), '', NEW_STAGE, already_abl=True)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(f'{pad} is already in ABL. Boot Step 3.6.15 first', result.stderr)
                self.assertFalse(called)
                self.assertFalse(readback)

    def test_rebind_generated_wrapper(self):
        wrapper = BIND(wrapper_fixture('pad1'), LIVE_SUM, EXPECTED)
        wrapper = BIND(wrapper, EXPECTED, 'c' * 64)
        self.assertEqual(len(re.findall(r'^LIVE_SUMS=', wrapper, re.MULTILINE)), 1)
        self.assertIn(f'LIVE_SUMS={EXPECTED}\n', wrapper)
        self.assertIn(f'EXPECTED_STAGE_SUM={"c" * 64}\n', wrapper)

    def check_live_predecessors(self, alternate_step, checksum, pruned_stage):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (alternate_step, checksum)),
                                        pad, 15, alternate_step)
            self.assertIn(f'LIVE_SUMS_{alternate_step}={checksum}\n', script)
            self.assertIn(f'Boot Step 3.6.15 or Step 3.6.{alternate_step} first', script)
            cases = (
                (LIVE_SUM, NEW_STAGE, False, 0, True, True),
                (checksum, NEW_STAGE, False, 0, True, True),
                (pruned_stage, NEW_STAGE, False, 1, False, True),
                (EXPECTED, NEW_STAGE, False, 1, False, True),
                ('', NEW_STAGE, False, 1, False, True),
                (f'{LIVE_SUM}\n{checksum}', NEW_STAGE, False, 1, False, True),
                (LIVE_SUM, NEW_STAGE, True, 1, False, False),
                (checksum, NEW_STAGE, True, 1, False, False),
                (checksum, b'stale stage\n', False, 2, True, True),
            )
            for live, installed, abl, rc, applied, readback in cases:
                with self.subTest(pad=pad, live=live, abl=abl, installed=installed):
                    result, called, read = self.run_wrapper(script, live, installed, abl)
                    self.assertEqual(result.returncode, rc, result.stderr)
                    self.assertEqual(called, applied)
                    self.assertEqual(read, readback)

    def test_step19_live_predecessors(self):
        self.check_live_predecessors(18, STEP18_SUM, STEP19_SUM)

    def test_step20_live_predecessors(self):
        self.check_live_predecessors(19, STEP19_SUM, STEP18_SUM)

    def test_step21_live_predecessors(self):
        # Step 3.6.19 is no longer admissible: both units were installed on Step 3.6.20.
        self.check_live_predecessors(20, STEP20_SUM, STEP19_SUM)

    def test_step21_pins_the_installed_stage(self):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (20, STEP20_SUM)),
                                        pad, 15, 20)
            self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
            self.assertIn(f'LIVE_SUMS_20={STEP20_SUM}\n', script)
            self.assertIn('Boot Step 3.6.15 or Step 3.6.20 first', script)
            self.assertIn('[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_20" ]]', script)

    def test_step22_live_predecessors(self):
        # Step 3.6.20 is no longer admissible: both units were installed on Step 3.6.21.
        self.check_live_predecessors(21, STEP21_SUM, STEP20_SUM)

    def test_step22_pins_the_installed_stage(self):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (21, STEP21_SUM)),
                                        pad, 15, 21)
            self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
            self.assertIn(f'LIVE_SUMS_21={STEP21_SUM}\n', script)
            self.assertIn('Boot Step 3.6.15 or Step 3.6.21 first', script)
            self.assertIn('[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_21" ]]', script)
            self.assertNotIn('LIVE_SUMS_20=', script)

    def test_step23_live_predecessors(self):
        # Step 3.6.21 is no longer admissible: both units were installed on Step 3.6.22 (installed.json names
        # esp-s36p22-{pad1,pad2}-k8097ba65.img and pad2's live stage read back 14614bcb...).
        self.check_live_predecessors(22, STEP22_SUM, STEP21_SUM)

    def test_step23_pins_the_installed_stage(self):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (22, STEP22_SUM)),
                                        pad, 15, 22)
            self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
            self.assertIn(f'LIVE_SUMS_22={STEP22_SUM}\n', script)
            self.assertIn('Boot Step 3.6.15 or Step 3.6.22 first', script)
            self.assertIn('[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_22" ]]', script)
            self.assertNotIn('LIVE_SUMS_21=', script)

    def test_step23_composer_and_derivation_admit_step22(self):
        release = Path(__file__).parent
        compose = (release / 'compose-step36p16.py').read_text()
        derive = (release / 'derive-step36p16-installers.py').read_text()
        self.assertIn(f"'22': '{STEP22_SUM}'", compose)
        # The installed-predecessor entry of each table: Step 3.6.23 follows Step 3.6.22.
        self.assertIn('23: 22', compose)
        self.assertIn('23: 23', compose)
        self.assertIn('23: 22', derive)

    def test_step24_live_predecessors(self):
        # Step 3.6.22 is no longer admissible: both units were installed on Step 3.6.23 (installed.json names
        # esp-s36p23-{pad1,pad2}-k5bac90d8.img and the Step 3.6.23 live stage sums read back 826b6b0a...).
        self.check_live_predecessors(23, STEP23_SUM, STEP22_SUM)

    def test_step24_pins_the_installed_stage(self):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (23, STEP23_SUM)),
                                        pad, 15, 23)
            self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
            self.assertIn(f'LIVE_SUMS_23={STEP23_SUM}\n', script)
            self.assertIn('Boot Step 3.6.15 or Step 3.6.23 first', script)
            self.assertIn('[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_23" ]]', script)
            self.assertNotIn('LIVE_SUMS_22=', script)

    def test_step24_composer_and_derivation_admit_step23(self):
        release = Path(__file__).parent
        compose = (release / 'compose-step36p16.py').read_text()
        derive = (release / 'derive-step36p16-installers.py').read_text()
        self.assertIn(f"'23': '{STEP23_SUM}'", compose)
        # Step 3.6.24 follows the installed Step 3.6.23; the Step 3.6.25 entry extends the same table.
        self.assertIn('24: 23, 25: 23}', compose)
        self.assertIn('24: 24, 25: 25}.get(args.step, 17)', compose)
        self.assertIn('24: 23, 25: 23}', derive)

    def test_step25_live_predecessors(self):
        # Step 3.6.24 was held at NO-GO and never installed: both units are still on Step 3.6.23 (installed.json
        # names esp-s36p23-{pad1,pad2}-k5bac90d8.img and the Step 3.6.23 live stage sums read back 826b6b0a...), so
        # Step 3.6.25 admits the Step 3.6.23 live stage as Step 3.6.24 does. Step 3.6.22 is refused.
        self.check_live_predecessors(23, STEP23_SUM, STEP22_SUM)

    def test_step25_pins_the_installed_stage(self):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (23, STEP23_SUM)),
                                        pad, 15, 23)
            self.assertIn(f'LIVE_SUMS={LIVE_SUM}\n', script)
            self.assertIn(f'LIVE_SUMS_23={STEP23_SUM}\n', script)
            self.assertIn('Boot Step 3.6.15 or Step 3.6.23 first', script)
            self.assertIn('[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_23" ]]', script)
            self.assertNotIn('LIVE_SUMS_24=', script)

    def test_step25_follows_the_installed_step_not_the_preceding_one(self):
        # The derivation reads the installed predecessor of a release step from one table. Step 3.6.25 follows the
        # installed Step 3.6.23 (never-installed Step 3.6.24 has no live stage to verify), and no step follows 3.6.24
        # or 3.6.25.
        table = GENERATOR['INSTALLED_PREDECESSOR']
        self.assertEqual(table, {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23})
        self.assertNotIn(24, set(table.values()))
        self.assertNotIn(25, set(table.values()))
        self.assertNotIn(26, table)
        self.assertIn('alternate_step = INSTALLED_PREDECESSOR.get(step)',
                      (Path(__file__).parent / 'derive-step36p16-installers.py').read_text())


if __name__ == '__main__':
    unittest.main()
