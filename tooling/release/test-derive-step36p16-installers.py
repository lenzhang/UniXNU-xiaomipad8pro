#!/usr/bin/env python3
"""Exercise generated Bash stage guards using a scratch stage transition."""
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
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
STEP25_SUM = 'b957c7956518affef6cf9649a050aeac4ed377d5ad514f8dbe3c23774fe14c2f'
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
        self.assertIn('24: 23, 25: 23', compose)
        self.assertIn('24: 24, 25: 25', compose)
        self.assertIn('24: 23, 25: 23', derive)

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
        self.assertEqual({step: prior for step, prior in table.items() if step <= 25},
                         {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23})
        self.assertNotIn(24, set(table.values()))
        self.assertIn('alternate_step = INSTALLED_PREDECESSOR.get(step)',
                      (Path(__file__).parent / 'derive-step36p16-installers.py').read_text())

    def test_step26_live_predecessors(self):
        # Both units run Step 3.6.25 + Path B (installed.json names esp-s36p25-{pad1,pad2}-k407eba08-pathb.img and the
        # live stage sums read back b957c795...): Step 3.6.26 admits that stage beside Step 3.6.15's and refuses the
        # Step 3.6.23 one.
        self.check_live_predecessors(25, STEP25_SUM, STEP23_SUM)

    def test_step26_pins_the_installed_stage(self):
        for pad in ('pad1', 'pad2'):
            script = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED, (25, STEP25_SUM)),
                                        pad, 15, 25)
            self.assertIn(f'LIVE_SUMS_25={STEP25_SUM}\n', script)
            self.assertIn('Boot Step 3.6.15 or Step 3.6.25 first', script)
            self.assertIn('[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_25" ]]', script)
            self.assertNotIn('LIVE_SUMS_23=', script)

    def test_step26_follows_the_installed_step_3_6_25(self):
        table = GENERATOR['INSTALLED_PREDECESSOR']
        self.assertEqual(table[26], 25)
        self.assertEqual(table[66], 65)
        self.assertEqual(table[67], 66)
        self.assertEqual(table[68], 67)
        self.assertEqual(table[69], 68)
        self.assertEqual(table[70], 69)
        self.assertEqual(table[71], 70)
        self.assertEqual(table[72], 71)
        self.assertEqual(table[73], 72)
        self.assertEqual(table[74], 73)
        self.assertEqual(table[75], 74)
        self.assertEqual(table[76], 75)
        self.assertEqual(table[77], 76)
        self.assertEqual(table[78], 77)
        self.assertEqual(table[79], 78)
        self.assertEqual(table[80], 79)
        self.assertEqual(table[81], 80)
        self.assertEqual(table[82], 81)
        self.assertEqual(table[83], 82)
        self.assertEqual(table[84], 83)
        self.assertEqual(table[85], 84)
        self.assertEqual(table[86], 85)
        self.assertEqual(table[87], 86)
        self.assertEqual(table[88], 87)
        self.assertEqual(table[89], 88)
        self.assertEqual(table[90], 89)
        self.assertEqual(table[91], 90)
        self.assertEqual(table[92], 91)
        # Step 3.6.27 (pad1) follows the installed Step 3.6.26, Step 3.6.28 the installed Step 3.6.27, Step 3.6.30 (pad2) the
        # installed Step 3.6.29(b), Step 3.6.31 (pad2) the installed Step 3.6.30, Step 3.6.32 (pad2) the installed Step 3.6.31, Step 3.6.33 (pad2) the installed Step 3.6.32, Step 3.6.34 the installed Step 3.6.33, Step 3.6.35 the installed Step 3.6.34, Step 3.6.36 the installed Step 3.6.35, Step 3.6.37 the installed Step 3.6.36, Step 3.6.38 (pad1's re-roll) the installed Step 3.6.37, Step 3.6.39 (pad1's re-roll) the installed Step 3.6.38, Step 3.6.40 (pad1's re-roll) the installed Step 3.6.39, Step 3.6.41 (pad1's re-roll) Step 3.6.40, Step 3.6.42 (both units) the installed Step 3.6.41; nothing follows it yet.
        self.assertEqual((table[27], table[28], table[29], table[30], table[31], table[32], table[33], table[34], table[35], table[36], table[37], table[38], table[39], table[40], table[41], table[42], table[43], table[44], table[45], table[46], table[47], table[48], table[49]), (26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 46, 48))
        self.assertNotIn(49, set(table.values()))
        self.assertEqual(GENERATOR['FORWARD_BOOT_STEP'], 26)
        compose = (Path(__file__).parent / 'compose-step36p16.py').read_text()
        self.assertIn(f"'25': '{STEP25_SUM}'", compose)
        self.assertIn('25: 23, 26: 25, 27: 26, 28: 27, 29: 28, 30: 29, 31: 30, 32: 31, 33: 32, 34: 33, 35: 34, 36: 35, 37: 36, 38: 37, 39: 38, 40: 39, 41: 40, 42: 41, 43: 42, 44: 43, 45: 44, 46: 45, 47: 46, 48: 46, 49: 48, 50: 48, 51: 50, 52: 50, 53: 51, 54: 52, 55: 54, 56: 54, 57: 54, 58: 54, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 64, 66: 65, 67: 66, 68: 67, 69: 68, 70: 69, 71: 70, 72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76, 78: 77, 79: 78, 80: 79, 81: 80, 82: 81, 83: 82, 84: 83, 85: 84, 86: 85, 87: 86, 88: 87, 89: 88, 90: 89, 91: 90, 92: 91}', compose)
        self.assertIn('25: 25, 26: 26, 27: 27, 28: 28, 29: 29, 30: 30, 31: 31, 32: 32, 33: 33, 34: 33, 35: 35, 36: 36, 37: 36, 38: 36, 39: 36, 40: 36, 41: 36, 42: 36, 43: 43, 44: 44, 45: 44, 46: 44, 47: 47, 48: 48, 49: 49, 50: 49, 51: 49, 52: 49, 53: 49, 54: 54, 55: 54, 56: 56, 57: 54, 58: 56, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 65, 66: 65, 67: 65, 68: 65, 69: 65, 70: 65, 71: 65, 72: 65, 73: 65, 74: 65, 75: 65, 76: 65, 77: 65, 78: 78, 79: 78, 80: 78, 81: 78, 82: 78, 83: 78, 84: 78, 85: 78, 86: 78, 87: 78, 88: 78, 89: 78, 90: 78, 91: 78, 92: 78}.get(args.step, 17)', compose)


# The CHECK_ESP block of install-s36p15.sh as rename() and the KC-and-trust rewrite leave it for Step 3.6.26 (the
# digests are fixtures).
ROOT = 'EFI/UniXNU/Payloads/k273/kernel.macho'
OLD_MENUS = {'pad1': 'a657fc532c3ea9b31aa29169edbc197c918c6c107b478e580186aefa9584fdb4',
             'pad2': 'f9c314b74d73a92fe23a8dd0a8a08a4ad53c7fdb105e880766b367c2d84732ab'}
NEW_MENUS = {'pad1': '1' * 64, 'pad2': '2' * 64}
KC, TRUST, UUID = 'c' * 64, 'd' * 64, '00000000-1111-2222-3333-444444444444'
CHECK_FIXTURE = ("""    python3 - "$set/esp.json" "$(jget "$I/pins.json" kernel uuid)" <<'CHECK_ESP' >/dev/null 2>&1 """
                 """&& item OK "ESP delta" "Step 3.6.26 KC and trust over the pinned Step 3.6.15 ESP" """
                 """|| item BAD "ESP delta" "unexpected payloads"\n""" + f"""import json, sys
record = json.load(open(sys.argv[1]))
root = "{ROOT}"
assert record["step36"]["replaced"] == [root, root + ".trustcache"]
assert record["step36"]["timeout"] == 0
assert record["step36"]["display_arg"] == "piano-dpu-dyn-refresh=1"
assert record["files"]["EFI/UniXNU/unixnu.toml"] == {OLD_MENUS!r}[record["pad"]]
assert record["files"][root] == "{KC}"
assert record["files"][root + ".trustcache"] == "{TRUST}"
assert record["kc"]["kernel"]["uuid"] == sys.argv[2]
CHECK_ESP
""")


def check_esp(body):
    """The Python of BODY's CHECK_ESP heredoc."""
    return re.search(r"<<'CHECK_ESP'[^\n]*\n(.*?)\nCHECK_ESP\n", body, re.DOTALL)[1]


def esp_record(pad, menu, replaced=None):
    return {'pad': pad, 'step36': {'replaced': replaced or sorted([ROOT, ROOT + '.adt', ROOT + '.trustcache',
                                                                   'EFI/UniXNU/unixnu.toml']),
                                   'timeout': 3, 'display_arg': 'piano-dpu-dyn-refresh=1'},
            'files': {'EFI/UniXNU/unixnu.toml': menu, ROOT: KC, ROOT + '.trustcache': TRUST},
            'kc': {'kernel': {'uuid': UUID}}}


class ParkUptimeGate(unittest.TestCase):
    """From Step 3.6.36 the park reset waits for an installed uptime >= 120 s (experiment E, 2026-12-15)."""

    def test_gate_precedes_the_park_once(self):
        gate = GENERATOR['gate_park_uptime']
        for pad in ('pad1', 'pad2'):
            with self.subTest(pad=pad):
                wrapper = REQUIRE_LIVE_STAGE(BIND(wrapper_fixture(pad), LIVE_SUM, EXPECTED), pad, 15)
                gated = gate(wrapper, pad)
                line = f'/tmp/installed-uptime-gate.sh /tmp/pssh.sh {pad}\n'
                self.assertEqual(gated.count(line), 1)
                self.assertLess(gated.index(line), gated.index(f"/tmp/pssh.sh {pad} '/bin/sync' || true"))
                self.assertLess(gated.index(line), gated.index('    park\n'))
                self.assertEqual(gate(gated, pad), gated)
                # the gated wrapper still installs from a live predecessor (the gate itself a no-op here)
                result, called, _ = StageTransition.run_wrapper(
                    self, gated.replace('/tmp/installed-uptime-gate.sh', 'true'), LIVE_SUM, NEW_STAGE)
                self.assertEqual((result.returncode, called), (0, True), result.stderr)
        self.assertEqual(GENERATOR['UPTIME_GATE_STEP'], 36)


class BoottimeParse(unittest.TestCase):
    """From Step 3.6.36 the derived scripts' settle loops parse kern.boottime's '{ sec = N,' (the greedy form took usec)."""

    LOOP = ('    up=$(/tmp/pssh.sh pad1 \'echo $(( $(date +%s) - $(sysctl -n kern.boottime | sed -E "s/.*sec = ([0-9]+).*/\\1/") ))\' '
            '2>/dev/null || echo 0)\n')

    def test_the_fixed_loop_reads_sec(self):
        fixed = GENERATOR['fix_boottime_parse'](self.LOOP)
        self.assertNotIn(GENERATOR['GREEDY_BOOTTIME'], fixed)
        self.assertEqual(fixed.count(GENERATOR['BOOTTIME']), 1)
        sed = re.search(r'sed -E "([^"]+)"', fixed)[1]
        for usec in ('123456', '99999999999'):
            with self.subTest(usec=usec):
                line = f'{{ sec = 1797280150, usec = {usec} }} Tue Dec 15 04:29:10 2026\n'
                out = subprocess.run(['/usr/bin/sed', '-E', sed], input=line, capture_output=True, text=True, check=True)
                self.assertEqual(out.stdout.strip(), '1797280150')
        greedy = subprocess.run(['/usr/bin/sed', '-E', re.search(r'sed -E "([^"]+)"', self.LOOP)[1]],
                                input='{ sec = 1797280150, usec = 123456 } x\n', capture_output=True, text=True)
        self.assertEqual(greedy.stdout.strip(), '123456')   # the bug this replaces
        self.assertEqual(GENERATOR['fix_boottime_parse'](fixed), fixed)


class ForwardBootCheck(unittest.TestCase):
    """Step 3.6.26's installer ESP check: the four replaced payloads and the menu digests the composer pinned."""

    def run_check(self, code, record):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'esp.json'
            path.write_text(json.dumps(record))
            return subprocess.run([sys.executable, '-I', '-c', code, str(path), UUID], capture_output=True).returncode

    def bound(self):
        pins = {'pads': {pad: {'menu_sha256': menu} for pad, menu in NEW_MENUS.items()}}
        return GENERATOR['bind_forward_boot'](CHECK_FIXTURE, pins, 26, 15)

    def test_the_block(self):
        body = self.bound()
        self.assertIn('"ESP delta" "Step 3.6.26 KC, trust, Path B ADT and menu over the pinned Step 3.6.15 ESP"', body)
        self.assertIn('assert record["step36"]["replaced"] == sorted([root, root + ".adt", root + ".trustcache", '
                      '"EFI/UniXNU/unixnu.toml"])', body)
        self.assertIn('assert record["step36"]["timeout"] == 3', body)
        self.assertIn(f'assert record["files"]["EFI/UniXNU/unixnu.toml"] == {NEW_MENUS!r}[record["pad"]]', body)
        for menu in OLD_MENUS.values():
            self.assertNotIn(menu, body)
        code = check_esp(body)
        for pad in ('pad1', 'pad2'):
            with self.subTest(pad=pad):
                self.assertEqual(self.run_check(code, esp_record(pad, NEW_MENUS[pad])), 0)
                # The Step 3.6.15 menu, the other unit's menu and the two-payload delta are refused.
                self.assertNotEqual(self.run_check(code, esp_record(pad, OLD_MENUS[pad])), 0)
                other = NEW_MENUS['pad2' if pad == 'pad1' else 'pad1']
                self.assertNotEqual(self.run_check(code, esp_record(pad, other)), 0)
                self.assertNotEqual(self.run_check(code, esp_record(pad, NEW_MENUS[pad], [ROOT, ROOT + '.trustcache'])),
                                    0)
                self.assertNotEqual(self.run_check(code, esp_record(
                    pad, NEW_MENUS[pad], [ROOT, ROOT + '.adt', ROOT + '.trustcache'])), 0)
        # The Step 3.6.15 block itself refuses the Step 3.6.26 record: the two releases' checks differ.
        self.assertNotEqual(self.run_check(check_esp(CHECK_FIXTURE), esp_record('pad1', NEW_MENUS['pad1'])), 0)

    def test_a_template_without_the_lines_is_refused(self):
        pins = {'pads': {pad: {'menu_sha256': menu} for pad, menu in NEW_MENUS.items()}}
        for line in ('assert record["step36"]["replaced"]', 'assert record["step36"]["timeout"]',
                     'assert record["files"]["EFI/UniXNU/unixnu.toml"]'):
            with self.subTest(line=line), self.assertRaises(AssertionError):
                GENERATOR['bind_forward_boot'](re.sub(re.escape(line) + '.*\n', '', CHECK_FIXTURE), pins, 26, 15)


# The host's real Step 3.6.15 kit and its install wrappers, named by the environment (the test is skipped without
# them): PIANO_RELEASE_STEP15_KIT (the sealed out/step36p15) and PIANO_RELEASE_WRAPPERS (the directory of
# run-pad{1,2}-s36p15-install.sh).
STEP15_KIT = Path(os.environ.get('PIANO_RELEASE_STEP15_KIT', '/nonexistent'))
OLD_WRAPPERS = Path(os.environ.get('PIANO_RELEASE_WRAPPERS', '/nonexistent'))


@unittest.skipUnless((STEP15_KIT / 'inst-s36p15/install-s36p15.sh').is_file() and all(
    (OLD_WRAPPERS / f'run-{pad}-s36p15-install.sh').is_file() for pad in ('pad1', 'pad2')),
    'PIANO_RELEASE_STEP15_KIT and PIANO_RELEASE_WRAPPERS name the real kit')
class RealStep26Derivation(unittest.TestCase):
    """The derivation on the real Step 3.6.15 installer for a Step 3.6.26 kit whose pins are fixtures."""

    def test_derive(self):
        prior = json.loads((STEP15_KIT / 'inst-s36p15/pins.json').read_text())
        pins = json.loads(json.dumps(prior))
        pins.update(archive_sha256='a1' * 32, apply_sha256='a2' * 32, trust_sha256=TRUST,
                    stage_sums_sha256='a3' * 32, kc_sha256=KC, kc_26c60_sha256='a4' * 32, checks_sha256='a5' * 32,
                    kernel={'sha256': 'a6' * 32, 'uuid': UUID}, kernel_26c60={'sha256': 'a7' * 32, 'uuid': 'X'},
                    predecessor_stage_sums_sha256=prior['stage_sums_sha256'],
                    live_predecessors={'15': prior['stage_sums_sha256'], '25': STEP25_SUM})
        for pad, entry in pins['pads'].items():
            entry.update(menu_sha256=NEW_MENUS[pad],
                         rollback={'image': f'esp-s36p15-{pad}-kf7267aa9.img', 'sha256': prior['pads'][pad]['new']},
                         rollback_boot={'boot_a': f'boot-piano-selector-s36p15-v12-{pad}-signed.img',
                                        'esp': f'esp-s36p15-{pad}-kf7267aa9.img',
                                        'sha256': prior['pads'][pad]['signed_boot']['sha256']},
                         live_esps={'15': {'image': f'esp-s36p15-{pad}-kf7267aa9.img',
                                           'sha256': prior['pads'][pad]['new']},
                                    '25': {'image': f'esp-s36p25-{pad}-k407eba08-pathb.img',
                                           'sha256': pad[-1] * 64}})
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            (out / 'inst-s36p26').mkdir()
            (out / 'inst-s36p26/pins.json').write_text(json.dumps(pins))
            derive = Path(__file__).with_name('derive-step36p16-installers.py')
            result = subprocess.run([sys.executable, '-B', str(derive), STEP15_KIT, out, OLD_WRAPPERS, '--step', '26'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            body = (out / 'inst-s36p26/install-s36p26.sh').read_text()
            wrappers = {pad: (out / f'scripts/run-{pad}-s36p26-install.sh').read_text() for pad in ('pad1', 'pad2')}
        self.assertIn('Step 3.6.26 KC, trust, Path B ADT and menu over the pinned Step 3.6.15 ESP', body)
        self.assertIn(f'LIVE_SUMS_25={STEP25_SUM}', body)
        for pad in ('pad1', 'pad2'):
            self.assertIn(f'LEDGER_IMG_25=esp-s36p25-{pad}-k407eba08-pathb.img; LEDGER_SHA_25={pad[-1] * 64}', body)
            self.assertIn(f'LIVE_SUMS_25={STEP25_SUM}\n', wrappers[pad])
            self.assertIn('Boot Step 3.6.15 or Step 3.6.25 first', wrappers[pad])
        self.assertNotIn('3.6.23', body)
        code = check_esp(body)
        checker = ForwardBootCheck()
        for pad in ('pad1', 'pad2'):
            self.assertEqual(checker.run_check(code, esp_record(pad, NEW_MENUS[pad])), 0, code)
            self.assertNotEqual(checker.run_check(code, esp_record(pad, OLD_MENUS[pad])), 0)
            self.assertNotEqual(checker.run_check(code, esp_record(pad, NEW_MENUS[pad], [ROOT, ROOT + '.trustcache'])),
                                0)


class UnitScope(unittest.TestCase):
    """Step 3.6.27 (pad1): the launcher refuses other units, --with-selector swaps the boot_a image, the wrapper removes
    PianoMicNS after the userland apply."""
    SELECTOR = {'signed': {'image': 'cand-signed.img', 'sha256': 'a' * 64, 'bytes': 100663296},
                'unsigned': {'image': 'cand.img', 'sha256': 'b' * 64}}
    LAUNCHER = """PAD=${1:?pad1|pad2}; ACTION=${2:?check|install|userland|verify|rollback}
case $PAD in
  pad1) BOOT_SHA=old;;
esac
BOOT=boot-piano-selector-s36p27-v12-$PAD-signed.img
"""
    WRAPPER = """#!/bin/bash
KIT=$O3/inst-s36p27
case "${1:---run}:$#" in
    --check:1) exec /bin/bash "$KIT/chain-s36p27-pad1.sh" --check ;;
    --run:0|--run:1) ;;
    *) printf 'Usage: %s [--check | --run]\\n' "$0" >&2; exit 64 ;;
esac
/tmp/pssh.sh pad1 "sudo -S -p '' /bin/bash -c '
apply
'" < "$SECRET" | tee "$RUN_DIR/userland-apply.log"
reboot
echo "== $(date '+%F %T %Z') PAD1 STEP 3.6.27 DISK INSTALL + VERIFY PASS: $RUN_DIR =="
"""

    def launcher(self, selector=True):
        pins = {'pads': {'pad1': {'selector_v2': self.SELECTOR} if selector else {}}}
        return GENERATOR['bind_unit_scope'](self.LAUNCHER, pins, 27)

    def run_launcher(self, body, pad, flag):
        script = body + 'echo "BOOT=$BOOT BOOT_SHA=$BOOT_SHA"\n'
        return subprocess.run(['/bin/bash', '-c', script, 'x', pad, 'check'], capture_output=True, text=True,
                              env={**os.environ, 'PIANO_WITH_SELECTOR': flag})

    def test_launcher(self):
        body = self.launcher()
        self.assertIn('BOOT=cand-signed.img', self.run_launcher(body, 'pad1', '1').stdout)
        self.assertIn('BOOT=boot-piano-selector-s36p27-v12-pad1-signed.img BOOT_SHA=old',
                      self.run_launcher(body, 'pad1', '0').stdout)
        other = self.run_launcher(body, 'pad2', '0')
        self.assertEqual(other.returncode, 2)
        self.assertIn('a kit for pad1 only', other.stderr)
        none = self.run_launcher(self.launcher(selector=False), 'pad1', '1')
        self.assertEqual(none.returncode, 2)
        self.assertIn('no candidate selector', none.stderr)

    def test_step28_installed_selector(self):
        # Step 3.6.28: the selector pad1 runs is the boot_a of every check (the boot-a step writes back the same bytes).
        actions = ('  --new-backup abl-check maint-boot map backup boot-a esp-final check maint-exit abl-final reboot\n'
                   '  --new-backup maint-boot map backup boot-a esp-final check maint-exit\n  rollback boot-a\n')
        pins = {'pads': {'pad1': {'selector_v2': dict(self.SELECTOR, installed=True)}}}
        body = GENERATOR['bind_unit_scope'](self.LAUNCHER + actions, pins, 28)
        self.assertIn('BOOT=cand-signed.img', self.run_launcher(body.replace(actions, ''), 'pad1', '0').stdout)
        self.assertEqual(body.count(' map backup boot-a esp-final '), 2)
        with self.assertRaises(AssertionError):
            GENERATOR['bind_unit_scope'](self.LAUNCHER + actions, {'pads': {'pad1': {'selector_v2': self.SELECTOR}}}, 28)
        wrapper = GENERATOR['bind_wrapper_scope'](self.WRAPPER, 'pad1', 's36p28', 28)
        self.assertNotIn('--with-selector', wrapper)
        self.assertIn('case "${1:---run}:$#" in', wrapper)

    def test_wrapper(self):
        wrapper = GENERATOR['bind_wrapper_scope'](self.WRAPPER, 'pad1', 's36p27', 27)
        subprocess.run(['/bin/bash', '-n', '-c', wrapper], check=True)
        self.assertIn('--with-selector) WITH_SELECTOR=1 ;;', wrapper)
        self.assertIn('export PIANO_WITH_SELECTOR=$WITH_SELECTOR', wrapper)
        self.assertNotIn('case "${1:---run}:$#" in', wrapper)
        removal = wrapper.index('D=/Library/Audio/Plug-Ins/HAL/PianoMicNS.driver')
        self.assertLess(wrapper.index('userland-apply.log'), removal)
        self.assertLess(removal, wrapper.index('\nreboot\n'))
        self.assertLess(wrapper.index("test ! -e /Library/Audio/Plug-Ins/HAL/PianoMicNS.driver'"),
                        wrapper.index('DISK INSTALL + VERIFY PASS'))


class BootLogoBinding(unittest.TestCase):
    """From the loader step on the launcher checks the forward ESP's boot logo against the composer's pin of its unit, takes
    the kit's firmware volume, and its boot-a step says that it changes the unit's boot_a."""

    STEP = GENERATOR.get('BOOT_LOGO_STEP', 0)
    PATH = GENERATOR.get('BOOT_LOGO_PATH', 'EFI/UniXNU/boot-logo.bin')
    LOGOS = {'pad1': 'e' * 64, 'pad2': 'f' * 64}

    def pins(self, pads=('pad1', 'pad2')):
        return {'pads': {pad: {'menu_sha256': NEW_MENUS[pad],
                              'boot_logo': {'path': self.PATH, 'sha256': self.LOGOS[pad]},
                              'selector_v2': dict(UnitScope.SELECTOR, installed=True)} for pad in pads}}

    def forward(self, pins):
        return GENERATOR['bind_forward_boot'](CHECK_FIXTURE, pins, 26, 15)

    def bound(self, step=None, pins=None):
        pins = pins or self.pins()
        return GENERATOR['bind_boot_logo'](self.forward(pins), pins, self.STEP if step is None else step)

    def run_check(self, code, record):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'esp.json'
            path.write_text(json.dumps(record))
            return subprocess.run([sys.executable, '-I', '-c', code, str(path), UUID], capture_output=True).returncode

    def logo_record(self, pad, logo=None, file_logo=None):
        record = esp_record(pad, NEW_MENUS[pad])
        record['boot_logo'] = {'path': self.PATH, 'sha256': logo or self.LOGOS[pad]}
        record['files'][self.PATH] = file_logo or logo or self.LOGOS[pad]
        return record

    def test_the_block(self):
        self.assertGreaterEqual(self.STEP, GENERATOR['SELECTOR_INSTALLED_STEP'])
        body = self.bound()
        self.assertIn('"ESP delta" "Step 3.6.26 KC, trust, Path B ADT, menu and boot logo over the pinned Step 3.6.15 ESP"', body)
        code = check_esp(body)
        self.assertIn('assert record["boot_logo"]["path"] == "EFI/UniXNU/boot-logo.bin"', code)
        self.assertIn('assert record["files"]["EFI/UniXNU/boot-logo.bin"] == record["boot_logo"]["sha256"]', code)
        self.assertIn("assert record[\"boot_logo\"][\"sha256\"] == {'pad1': '" + self.LOGOS['pad1'] + "', 'pad2': '"
                      + self.LOGOS['pad2'] + "'}[record[\"pad\"]]", code)
        for pad in ('pad1', 'pad2'):
            with self.subTest(pad=pad):
                self.assertEqual(self.run_check(code, self.logo_record(pad)), 0, code)
                other = self.LOGOS['pad2' if pad == 'pad1' else 'pad1']
                # The other unit's logo, a file that is not the pinned logo, a record without the logo: refused.
                self.assertNotEqual(self.run_check(code, self.logo_record(pad, logo=other)), 0)
                self.assertNotEqual(self.run_check(code, self.logo_record(pad, file_logo=other)), 0)
                self.assertNotEqual(self.run_check(code, esp_record(pad, NEW_MENUS[pad])), 0)
        # The Step 3.6.26 block itself takes a loader kit's record (it does not look): the two releases' checks differ.
        self.assertEqual(self.run_check(check_esp(self.forward(self.pins())), self.logo_record('pad1')), 0)

    def test_before_the_loader_step_nothing_changes(self):
        pins = self.pins()
        self.assertEqual(GENERATOR['bind_boot_logo'](self.forward(pins), pins, self.STEP - 1), self.forward(pins))
        self.assertEqual(GENERATOR['bind_boot_logo'](CHECK_FIXTURE, {'pads': {'pad1': {}}}, self.STEP - 1), CHECK_FIXTURE)

    def test_a_kit_without_a_pinned_logo_per_unit_is_refused(self):
        for pins in ({'pads': {'pad1': {'menu_sha256': NEW_MENUS['pad1']}}},
                     {'pads': {'pad1': {'menu_sha256': NEW_MENUS['pad1'],
                                        'boot_logo': {'path': 'EFI/UniXNU/other.bin', 'sha256': self.LOGOS['pad1']}}}},
                     {'pads': {'pad1': {'menu_sha256': NEW_MENUS['pad1'],
                                        'boot_logo': {'path': self.PATH, 'sha256': 'short'}}}}):
            with self.subTest(pins=pins):
                with self.assertRaisesRegex(AssertionError, 'no boot logo pinned'):
                    GENERATOR['bind_boot_logo'](self.forward(pins), pins, self.STEP)

    def test_a_template_without_the_anchors_is_refused(self):
        for anchor in ('assert record["kc"]["kernel"]["uuid"]', 'KC, trust, Path B ADT and menu over the pinned'):
            with self.subTest(anchor=anchor), self.assertRaises(AssertionError):
                GENERATOR['bind_boot_logo'](self.forward(self.pins()).replace(anchor, 'gone'), self.pins(), self.STEP)

    def test_the_boot_a_step_says_it_changes_the_boot_a(self):
        pins = {'pads': {'pad1': {'selector_v2': dict(UnitScope.SELECTOR, installed=True)}}}
        same = GENERATOR['bind_unit_scope'](UnitScope.LAUNCHER, pins, 28)
        loader = GENERATOR['bind_unit_scope'](UnitScope.LAUNCHER, pins, self.STEP)
        self.assertIn("writes back the same bytes", same)
        self.assertIn("is the loader this kit registers", loader)
        self.assertIn("the session's `rollback boot-a`", loader)
        self.assertNotIn('writes back the same bytes', loader)
        self.assertEqual(loader.count('BOOT=cand-signed.img'), same.count('BOOT=cand-signed.img'))

    def test_the_firmware_volume_digest_follows_the_kit(self):
        base, loader = 'a' * 64, 'b' * 64
        launcher = f'FD=$I/fd/fd-s36p15.fd; FD_SHA={base}\n  item OK "signed image registered" "fd {base[:8]}"\n'
        bound = GENERATOR['bind_firmware_volume'](launcher, {'fd_sha256': base}, {'fd_sha256': loader})
        self.assertEqual(bound, f'FD=$I/fd/fd-s36p15.fd; FD_SHA={loader}\n  item OK "signed image registered" "fd {loader[:8]}"\n')
        self.assertEqual(GENERATOR['bind_firmware_volume'](launcher, {'fd_sha256': base}, {'fd_sha256': base}), launcher)
        # A base kit whose pins name no FD, a launcher without its digest, a malformed digest: refused, never left stale.
        for prior, pins, body in (({}, {'fd_sha256': loader}, launcher),
                                  ({'fd_sha256': base}, {'fd_sha256': loader}, 'no digest here'),
                                  ({'fd_sha256': base}, {'fd_sha256': 'short'}, launcher)):
            with self.subTest(prior=prior, pins=pins, body=body), self.assertRaises(AssertionError):
                GENERATOR['bind_firmware_volume'](body, prior, pins)


if __name__ == '__main__':
    unittest.main()
