#!/usr/bin/env python3
"""Bind the established install chain and host drivers to a successor kit."""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import subprocess

REPO = Path(__file__).resolve().parents[2]
# {release step: installed predecessor step}: the step whose live stage the wrappers accept beside Step 3.6.15's and
# whose ESP records the installer ledger check admits. Step 3.6.24 was held at NO-GO and never installed, so Step 3.6.25
# follows the installed Step 3.6.23 as Step 3.6.24 does, not the step before it. Step 3.6.26 follows the installed
# Step 3.6.25 (the Path B ESPs its pins name); Step 3.6.27 the installed Step 3.6.26.
INSTALLED_PREDECESSOR = {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23, 26: 25, 27: 26, 28: 27, 29: 28, 30: 29, 31: 30, 32: 31, 33: 32, 34: 33, 35: 34, 36: 35, 37: 36, 38: 37, 39: 38, 40: 39, 41: 40, 42: 41, 43: 42, 44: 43, 45: 44, 46: 45, 47: 46, 48: 46, 49: 48, 50: 48, 51: 50, 52: 50, 53: 51, 54: 52, 55: 54, 56: 54, 57: 54, 58: 54, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 64, 66: 65, 67: 66, 68: 67, 69: 68, 70: 69, 71: 70, 72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76, 78: 77, 79: 78, 80: 79, 81: 80, 82: 81, 83: 82, 84: 83, 85: 84, 86: 85, 87: 86, 88: 87, 89: 88, 90: 89, 91: 90, 92: 91}
# From Step 3.6.26 on the forward ESP replaces its ADT and boot menu as well (compose-step36p16.py FORWARD_BOOT_STEP):
# the installer's ESP check takes the four replaced payloads and the menu digests the composer pinned per unit.
FORWARD_BOOT_STEP = 26
MENU = 'EFI/UniXNU/unixnu.toml'
# From Step 3.6.27 on (compose-step36p16.py INSTALLED_ROLLBACK_STEP): a kit may be for some units only (its pins name them; the
# launcher refuses the others), a unit may carry a registered candidate selector that the wrapper's --with-selector writes to
# boot_a in the install's maintenance session (default: the unit's current signed boot_a, as before), and the wrapper removes
# the PianoMicNS HAL plug-in the release no longer stages (its receipt rows are retired by the userland apply; the bundle
# directory is then deleted and its absence read back).
UNIT_SCOPE_STEP = 27
# Harness rule 2026-12-15 (kernel lane experiment E, its private notes): a RAM boot started 8-15 s after
# the installed system came up fails, even with the installed kernel. From Step 3.6.36 the wrapper waits until the installed uptime
# is >= 120 s before its park reset into the maintenance RAM boot (/tmp/installed-uptime-gate.sh, the shared harness helper).
UPTIME_GATE_STEP = 36
UPTIME_GATE = '/tmp/installed-uptime-gate.sh'
# The settle loops' kern.boottime parse ('{ sec = 1797280150, usec = 123456 } ...'): a greedy 's/.*sec = N.*/' takes usec,
# so every 'uptime >= 120 s' wait built on it passed at once (harness agent, 2026-12-15). From Step 3.6.36 the derived
# installer, chain and wrapper parse '{ sec = N,' only.
GREEDY_BOOTTIME = 's/.*sec = ([0-9]+).*/\\1/'
BOOTTIME = 's/.*\\{ sec = ([0-9]+),.*/\\1/'
# From Step 3.6.28 on (compose-step36p16.py SELECTOR_INSTALLED_STEP) a unit's registered selector is the boot_a it runs: the
# launcher takes it as BOOT unconditionally, so the install's boot-a step writes back the same bytes (backup, write, whole-partition
# read-back: the maintenance session's pair rule needs boot_a known before esp-final, and a dry run knows it only from that step);
# the wrapper has no --with-selector.
SELECTOR_INSTALLED_STEP = 28
# From the loader step on (compose-step36p16.py BOOT_LOGO_STEP, named by the same register script) the kit ships the loader
# boot_a with its logo: the launcher checks the boot logo of the forward ESP against the composer's pin, binds the kit's
# firmware volume (the loader's, not the base kit's) and says that the boot-a step changes the unit's boot_a.
BOOT_LOGO_STEP = 79
BOOT_LOGO_PATH = 'EFI/UniXNU/boot-logo.bin'
MICNS = '/Library/Audio/Plug-Ins/HAL/PianoMicNS.driver'


def replace_once(text, pattern, value):
    result, count = re.subn(pattern, lambda _: value, text, count=1, flags=re.MULTILINE)
    assert count == 1, pattern
    return result


def rename(text, previous, step):
    return text.replace(f'3.6.{previous}', f'3.6.{step}').replace(f's36p{previous}', f's36p{step}')


def bind_forward_boot(body, pins, step, previous):
    """The CHECK_ESP block of a release whose forward ESP carries its own ADT and menu."""
    body = replace_once(body, r'^assert record\["step36"\]\["replaced"\] == \[root, root \+ "\.trustcache"\]$',
                        'assert record["step36"]["replaced"] == sorted([root, root + ".adt", root + ".trustcache", '
                        f'"{MENU}"])')
    body = replace_once(body, r'^assert record\["step36"\]\["timeout"\] == (?:0|3)$',
                        'assert record["step36"]["timeout"] == 3')
    menus = {pad: pins['pads'][pad]['menu_sha256'] for pad in sorted(pins['pads'])}
    body = replace_once(body, r'^assert record\["files"\]\["EFI/UniXNU/unixnu\.toml"\] == '
                        r'\{[^\n]*\}\[record\["pad"\]\]$',
                        f'assert record["files"]["{MENU}"] == {menus!r}[record["pad"]]')
    return replace_once(body, rf'Step 3\.6\.{step} KC and trust over the pinned Step 3\.6\.{previous} ESP',
                        f'Step 3.6.{step} KC, trust, Path B ADT and menu over the pinned Step 3.6.{previous} ESP')


def bind_boot_logo(body, pins, step):
    """The CHECK_ESP block of a loader kit: the forward ESP's boot logo is the one the composer pinned for the unit, and the
    file on the ESP is that logo. Nothing turns it off, so a kit of the loader step without a pin per unit is refused."""
    if step < BOOT_LOGO_STEP:
        return body
    logos = {}
    for pad, entry in pins['pads'].items():
        logo = entry.get('boot_logo')
        if (not isinstance(logo, dict) or logo.get('path') != BOOT_LOGO_PATH
                or not re.fullmatch(r'[0-9a-f]{64}', logo.get('sha256') or '')):
            raise AssertionError(f'{pad}: no boot logo pinned (compose pins pads.<pad>.boot_logo from the loader step on)')
        logos[pad] = logo['sha256']
    pinned = ', '.join(f'{pad!r}: {checksum!r}' for pad, checksum in sorted(logos.items()))
    body = replace_once(body, r'^assert record\["kc"\]\["kernel"\]\["uuid"\] == sys\.argv\[2\]$',
                        'assert record["kc"]["kernel"]["uuid"] == sys.argv[2]\n'
                        f'assert record["boot_logo"]["path"] == "{BOOT_LOGO_PATH}"\n'
                        f'assert record["boot_logo"]["sha256"] == {{{pinned}}}[record["pad"]]\n'
                        f'assert record["files"]["{BOOT_LOGO_PATH}"] == record["boot_logo"]["sha256"]')
    return replace_once(body, 'KC, trust, Path B ADT and menu over the pinned',
                        'KC, trust, Path B ADT, menu and boot logo over the pinned')


def bind_firmware_volume(body, prior, pins):
    """The launcher's FD digest (FD_SHA, and the one its signed-image check names) follows the kit's firmware volume when that
    is not the base kit's: the loader's, from the loader step on (compose --firmware-volume)."""
    old, new = prior.get('fd_sha256'), pins.get('fd_sha256')
    if new in (None, old):
        return body
    assert re.fullmatch(r'[0-9a-f]{64}', new) and old and old in body, 'the launcher has no FD digest'
    return body.replace(old, new).replace(old[:8], new[:8])


def bind_stage_pins(wrapper, live_sum, expected_sum, alternate_stage=None):
    wrapper = replace_once(wrapper, r'\[\[ \$LIVE_SUM == (?:[0-9a-f]{64}|"\$LIVE_SUMS") \]\]',
                           '[[ $LIVE_SUM == "$LIVE_SUMS" ]]')
    wrapper = replace_once(wrapper, r'^EXPECTED_STAGE_SUM=[0-9a-f]{64}$',
                           f'EXPECTED_STAGE_SUM={expected_sum}')
    live_pins = f'LIVE_SUMS={live_sum}'
    if alternate_stage:
        step, checksum = alternate_stage
        live_pins += f'\nLIVE_SUMS_{step}={checksum}'
    if re.search(r'^LIVE_SUMS=', wrapper, flags=re.MULTILINE):
        return replace_once(wrapper, r'^LIVE_SUMS=[0-9a-f]{64}$', live_pins)
    return replace_once(wrapper, r'^set -euo pipefail$',
                        f'set -euo pipefail\n{live_pins}')


def require_live_stage(wrapper, pad, previous, alternate_step=None):
    abl = re.search(r'^in_abl\(\) .*$', wrapper, re.MULTILINE)[0]
    wrapper = replace_once(wrapper, re.escape(abl) + r'\n', '')
    if pad == 'pad2':
        # The original pad2 template makes the entire preflight conditional.
        # Move its ABL check down to the transition, after live verification.
        wrapper = replace_once(wrapper, r'^if ! in_abl; then\n(?=    LIVE_UUID=)', '')
        wrapper = replace_once(wrapper, r'^ +(/tmp/pssh\.sh pad2 .*?/bin/sync.*)\n',
                               "/tmp/pssh.sh pad2 '/bin/sync' || true\nif ! in_abl; then\n")
        wrapper = replace_once(wrapper, r'^else\n    echo "pre-install pad2: already parked[^\n]*\n', '')
    match = '[[ $LIVE_SUM == "$LIVE_SUMS" ]]'
    stage = f'Step 3.6.{previous}'
    if alternate_step:
        match = f'[[ $LIVE_SUM == "$LIVE_SUMS" || $LIVE_SUM == "$LIVE_SUMS_{alternate_step}" ]]'
        stage += f' or Step 3.6.{alternate_step}'
    return replace_once(wrapper, r'^ *LIVE_UUID=.*\n *LIVE_SUM=.*\n *echo "pre-install .*\n'
                        r' *\[\[ \$LIVE_SUM == "\$LIVE_SUMS" \]\] \|\| \{\n'
                        r' *echo "STOP: unexpected pre-install .*\n *exit 1\n *\}',
                        f'''{abl}
if in_abl; then
    echo "STOP: {pad} is already in ABL. Boot {stage} first so its live stage can be verified." >&2
    exit 1
fi
if ! LIVE_SUM=$(/tmp/pssh.sh {pad} 'shasum -a 256 /private/var/piano/userland/SHA256SUMS' | awk '{{print $1}}'); then
    echo "STOP: cannot read the live stage from {pad}. Boot {stage} first." >&2
    exit 1
fi
echo "pre-install {pad}: stage_sums=$LIVE_SUM"
{match} || {{
    echo "STOP: unexpected pre-install {pad} userland SHA256SUMS $LIVE_SUM. Boot {stage} first." >&2
    exit 1
}}''')


def bind_rollback_pair(body):
    """The launcher compares the kit with the unit's own ledger, images and records before anything is switched (W-259), and accepts
    a kept image record that describes the same image from another build folder."""
    body = replace_once(body, r'^stage_in\(\) \{.*\n', '''STAGE_PY=$S/tooling/userland/stage.py
rollback_pair() {   # rollback_pair [LIVE_SUM]: the kit returns the unit to the pair it runs now (reads only)
  python3 -I "$STAGE_PY" --check-rollback "$I" --unit "$PAD" --store "$PERSIST" ${1:+--live-sums "$1"}
}

stage_in() {   # copy the staged records and images into the unit's persist dir; an existing image must be byte-identical, a record the same image's
''')
    body = replace_once(body, r'cmp -s "\$P/\$f" "\$PERSIST/\$f" \|\| \{ echo',
                        'cmp -s "$P/$f" "$PERSIST/$f" ||\n'
                        '        { [[ $f == *.json ]] && python3 -I "$STAGE_PY" --same-record "$P/$f" "$PERSIST/$f"; } || { echo')
    body = replace_once(body, r'^            PERSIST=\$rehearsal\n', '            rollback_pair\n            PERSIST=$rehearsal\n')
    return replace_once(body, r'^  rejudge\)', '  pair)     rollback_pair "${4:-}";;\n  rejudge)')


def check_pair_before_park(wrapper, pad, release):
    """The wrapper runs the launcher's pair check with the stage it has just read, before the tablet leaves its system."""
    stop = re.search(rf'^    echo "STOP: unexpected pre-install {pad} [^\n]*\n    exit 1\n\}}\n', wrapper, re.MULTILINE)
    assert stop, 'the wrapper does not compare the live stage'
    return replace_once(wrapper, re.escape(stop[0]), stop[0] +
                        f'/bin/bash "$KIT/install-{release}.sh" {pad} pair "" "$LIVE_SUM"\n')


def fix_boottime_parse(text):
    """TEXT with every greedy kern.boottime parse replaced by the '{ sec = N,' one."""
    return text.replace(GREEDY_BOOTTIME, BOOTTIME)


def gate_park_uptime(wrapper, pad):
    """The installed uptime gate right before the park sync and reset (once: a wrapper derived from a gated one keeps its gate)."""
    if UPTIME_GATE in wrapper:
        return wrapper
    return replace_once(wrapper, rf"^/tmp/pssh\.sh {pad} '/bin/sync' \|\| true\n",
                        '# installed uptime >= 120 s before the park reset into the maintenance RAM boot (experiment E, 2026-12-15)\n'
                        f'{UPTIME_GATE} /tmp/pssh.sh {pad}\n'
                        f"/tmp/pssh.sh {pad} '/bin/sync' || true\n")


def bind_recovery(body, pins, alternate_step):
    image = f'LEDGER_IMG_{alternate_step}'
    checksum = f'LEDGER_SHA_{alternate_step}'
    for pad, entry in pins['pads'].items():
        live = entry['live_esps'][str(alternate_step)]
        pair = rf'(^  {pad}\).*?^        LEDGER_IMG=[^\n]+)'
        body, count = re.subn(pair,
                             rf'\1\n        {image}={live["image"]}; {checksum}={live["sha256"]}',
                             body, flags=re.MULTILINE | re.DOTALL)
        assert count == 1
    body = replace_once(body, r'^    \[\[ \$got == "\$LEDGER_IMG \$LEDGER_SHA" \]\][^\n]+',
                        f'''    if [[ $got == "$LEDGER_IMG $LEDGER_SHA" || $got == "${image} ${checksum}" ]]; then
      item OK "ledger names a supported installed ESP" "$got"
    else
      item BAD "ledger names a supported installed ESP" "installed.json says '$got'"
    fi''')
    body = replace_once(body, r'^  file_is "rollback ESP record"[^\n]+',
                        '  file_is "rollback ESP record" "$P/$ROLL_ESP.json"\n'
                        f'  file_is "Step 3.6.{alternate_step} predecessor ESP" "$P/${image}" "${checksum}"\n'
                        f'  file_is "Step 3.6.{alternate_step} predecessor ESP record" "$P/${{{image}%.img}}.json"')
    body = replace_once(body, r'"\$ROLL_ESP\.json" "\$ROLL_BOOT"\)',
                        f'"$ROLL_ESP.json" "$ROLL_BOOT" "${image}" "${{{image}%.img}}.json")')
    body = replace_once(body, r'"\$\{MS\[@\]\}" rollback esp-final',
                        '"${MS[@]}" --rollback-esp "$ROLL_ESP.img" "$LEDGER_SHA" rollback esp-final')
    return body


def bind_unit_scope(body, pins, step):
    """The launcher of a kit for some units: refuse the others, and take the candidate selector on PIANO_WITH_SELECTOR=1."""
    pads = sorted(pins['pads'])
    line = re.search(r'^PAD=\$\{1:\?pad1\|pad2\}; ACTION=.*$', body, re.MULTILINE)[0]
    body = replace_once(body, '^' + re.escape(line) + '$', line + f'''
case $PAD in {"|".join(pads)}) ;; *) echo "Step 3.6.{step} is a kit for {" and ".join(pads)} only, not $PAD" >&2; exit 2;; esac''')
    selectors = {pad: entry['selector_v2'] for pad, entry in pins['pads'].items() if entry.get('selector_v2')}
    rows = ''.join(f'''
    {pad}) BOOT={s["signed"]["image"]}; BOOT_SHA={s["signed"]["sha256"]}
          UNSIGNED={s["unsigned"]["image"]}; UNSIGNED_SHA={s["unsigned"]["sha256"]};;''' for pad, s in sorted(selectors.items()))
    boot = re.search(r'^BOOT=boot-piano-selector-s36p\d+-v12-\$PAD-signed\.img$', body, re.MULTILINE)[0]
    if step >= SELECTOR_INSTALLED_STEP and not selectors:
        return body   # a unit that never took a selector (pad2 on Step 3.6.26): boot_a keeps its inherited signed image
    if step >= SELECTOR_INSTALLED_STEP:
        assert set(selectors) == set(pads) and all(s.get('installed') for s in selectors.values()), 'no installed selector'
        if step < BOOT_LOGO_STEP:
            note = ('# The unit runs its registered selector (written by Step 3.6.27 --with-selector): every boot_a check reads it, '
                    'and the\n# install\'s boot-a step writes back the same bytes.')
        else:
            note = ('# The unit\'s boot_a is the loader this kit registers (the forward and the rollback boot_a): every boot_a check '
                    'reads it.\n# The install\'s boot-a step writes it over the image the unit runs, once the maintenance session has '
                    'backed that\n# up; the kit\'s rollback action returns to it (the session\'s `rollback boot-a`).')
        body = replace_once(body, '^' + re.escape(boot) + '$', boot + f'''
{note}
case $PAD in{rows}
esac''')
        return body
    return replace_once(body, '^' + re.escape(boot) + '$', boot + f'''
# --with-selector (the wrapper passes PIANO_WITH_SELECTOR=1): the install's maintenance session writes the unit's registered
# candidate selector to boot_a (backup first, whole-partition read-back) instead of its current signed boot_a; every boot_a
# check of the preflight then reads the candidate. Default (0): boot_a keeps the bytes the unit runs.
if [[ ${{PIANO_WITH_SELECTOR:-0}} == 1 ]]; then
  case $PAD in{rows}
    *) echo "--with-selector: no candidate selector is registered for $PAD in this kit" >&2; exit 2;;
  esac
  echo "boot_a: candidate selector $BOOT (${{BOOT_SHA:0:16}}), --with-selector"
fi''')


def bind_wrapper_scope(wrapper, pad, release, step):
    """The wrapper's --with-selector flag (Step 3.6.27 only) and the PianoMicNS removal after the userland apply."""
    block = re.search(r'^case "\$\{1:---run\}:\$#" in\n(?:.*\n)*?^esac\n', wrapper, re.MULTILINE)
    assert block, 'the wrapper has no argument block'
    if step < SELECTOR_INSTALLED_STEP:
        wrapper = with_selector_flag(wrapper, block, pad, release)
    applied = '\'" < "$SECRET" | tee "$RUN_DIR/userland-apply.log"\n'
    assert wrapper.count(applied) == 1, 'the wrapper has no userland apply'
    wrapper = wrapper.replace(applied, applied + f'''
# From Step 3.6.27 on the PianoMicNS HAL plug-in is not staged: the apply above retired its receipt rows; the bundle directory
# goes too, and its absence is read back (the reboot below restarts coreaudiod without it).
/tmp/pssh.sh {pad} "sudo -S -p '' /bin/bash -c '
set -euo pipefail
D={MICNS}
if [[ -e \\$D || -L \\$D ]]; then /bin/rm -rf -- \\"\\$D\\"; echo \\"removed \\$D\\"; else echo \\"\\$D was absent\\"; fi
test ! -e \\"\\$D\\"
'" < "$SECRET" | tee "$RUN_DIR/pianomicns-remove.log"
''')
    final = re.search(r'^echo "== \$\(date \'\+%F %T %Z\'\) [^\n]*DISK INSTALL \+ VERIFY PASS: \$RUN_DIR =="$', wrapper, re.MULTILINE)
    assert final, 'the wrapper has no final PASS line'
    return wrapper[:final.start()] + f'''if /tmp/pssh.sh {pad} 'test ! -e {MICNS}'; then echo "PianoMicNS.driver absent on the installed system"
else echo "WARN: {MICNS} is present after the install ($RUN_DIR/pianomicns-remove.log)"; fi
''' + wrapper[final.start():]


def with_selector_flag(wrapper, block, pad, release):
    """Step 3.6.27: the wrapper's --with-selector flag (PIANO_WITH_SELECTOR=1 for the launcher)."""
    return wrapper[:block.start()] + f'''MODE=--run; WITH_SELECTOR=0
for arg in "$@"; do
    case $arg in
        --check|--run) MODE=$arg ;;
        --with-selector) WITH_SELECTOR=1 ;;
        *) printf 'Usage: %s [--check | --run] [--with-selector]\\n' "$0" >&2; exit 64 ;;
    esac
done
# --with-selector: boot_a also gets the registered candidate selector (default off: boot_a keeps the unit's current image).
export PIANO_WITH_SELECTOR=$WITH_SELECTOR
[[ $MODE != --check ]] || exec /bin/bash "$KIT/chain-{release}-{pad}.sh" --check
''' + wrapper[block.end():]


# VERIFY_WAIVER_HOOK (12-16): a regress1 that fails only on the unit's adjudicated known rows (tooling/regress/
# known-verify-waivers.tsv, checked by verify-waivers.py) does not fail the verify; any other failing row still does.
REGRESS1_LINE = ' > "$LOGD/regress1.out" 2>&1) || rc=1'
REGRESS1_WAIVED = (' > "$LOGD/regress1.out" 2>&1) || (cd "$S" && python3 tooling/regress/verify-waivers.py "$PAD" '
                   '"$LOGD/regress1.out") || rc=1')


def with_verify_waivers(body):
    return body.replace(REGRESS1_LINE, REGRESS1_WAIVED)


def shell_write(path, text):
    # The historical templates use literal /tmp paths as edit anchors. Bind the
    # resulting commands only after the version-specific transformations.
    if tools := os.environ.get('PIANO_INSTALL_TOOLS'):
        for helper in (UPTIME_GATE, '/tmp/pssh.sh'):
            text = text.replace(helper, shlex.quote(str(Path(tools) / Path(helper).name)))
    path.write_text(text)
    subprocess.run(['/bin/bash', '-n', path], check=True)
    path.chmod(0o700)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('predecessor', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('old_wrappers', type=Path)
    parser.add_argument('--previous-step', type=int, default=15)
    parser.add_argument('--step', type=int, default=16)
    args = parser.parse_args()
    previous, step = args.previous_step, args.step
    old_release, release = f's36p{previous}', f's36p{step}'
    old_kit = args.predecessor / f'inst-{old_release}'
    out = args.out.resolve()
    kit = out / f'inst-{release}'
    prior = json.loads((old_kit / 'pins.json').read_text())
    pins = json.loads((kit / 'pins.json').read_text())
    freeze = subprocess.check_output(['git', '-C', REPO, 'rev-parse', 'HEAD'], text=True).strip()
    (kit / 'FREEZE').write_text(freeze + '\n')
    body = rename((old_kit / f'install-{old_release}.sh').read_text(), previous, step)
    body = bind_firmware_volume(body, prior, pins)
    body = replace_once(body, r'^FREEZE=[0-9a-f]{40}$', f'FREEZE={freeze}')
    for name in ('archive_sha256', 'apply_sha256', 'trust_sha256', 'stage_sums_sha256', 'kc_sha256'):
        body = body.replace(prior[name], pins[name]).replace(prior[name][:8], pins[name][:8])
    body = body.replace(prior['kernel']['sha256'], pins['kernel']['sha256'])
    if 'kc_26c60_sha256' in pins:
        body = body.replace(prior['kc_26c60_sha256'], pins['kc_26c60_sha256']).replace(prior['kc_26c60_sha256'][:8], pins['kc_26c60_sha256'][:8])
        body = body.replace(prior['kernel_26c60']['sha256'], pins['kernel_26c60']['sha256'])
    else:
        body = replace_once(body, r'^  file_is "26C60 standalone kernel" [^\n]+\n  file_is "26C60 kernel collection" [^\n]+$',
                            '  item OK "26C60 lane" "omitted (beta1-only KC kit)"')
    live_sum = pins['predecessor_stage_sums_sha256']
    assert live_sum == prior['stage_sums_sha256']
    alternate_step = INSTALLED_PREDECESSOR.get(step)
    if pins.get('live_predecessors'):   # the kit's own (compose --predecessor-step), else the table's
        alternate_step = int(next(key for key in pins['live_predecessors'] if key != '15'))
    alternate_stage = None
    if alternate_step:
        assert previous == 15 and live_sum == pins['live_predecessors']['15']
        other_live_sum = pins['live_predecessors'][str(alternate_step)]
        # From Step 3.6.28 on a release may carry its predecessor's userland byte for byte (a kernel-collection-only step):
        # the installed stage is then the release's own and the apply re-runs it unchanged.
        assert other_live_sum != live_sum and (other_live_sum != pins['stage_sums_sha256'] or step >= SELECTOR_INSTALLED_STEP)
        alternate_stage = (alternate_step, other_live_sum)
    live_pins = f'LIVE_SUMS={live_sum}'
    if alternate_stage:
        live_pins += f'; LIVE_SUMS_{alternate_step}={other_live_sum}'
    body, count = re.subn(r'LIVE_SUMS=[0-9a-f]{64}[^\n]*',
                         live_pins, body)
    assert count == len(prior['pads'])
    payloads = 'trust' if step == 16 else 'KC and trust'
    body = replace_once(body, r'Step 3\.6\.\d+ (?:KC and )?trust over the pinned Step 3\.6\.\d+ ESP',
                        f'Step 3.6.{step} {payloads} over the pinned Step 3.6.{previous} ESP')
    if step == 16:
        body = body.replace('== [root, root + ".trustcache"]', '== [root + ".trustcache"]')
    else:
        body = body.replace('== [root + ".trustcache"]', '== [root, root + ".trustcache"]')
    if step >= FORWARD_BOOT_STEP:
        body = bind_forward_boot(body, pins, step, previous)
    body = bind_boot_logo(body, pins, step)
    checks = pins["checks_sha256"]
    body = re.sub(r'tooling/regress/run-regress\.py "\$PAD"(?! --checks)',
                  'tooling/regress/run-regress.py "$PAD" --checks "$I/checks.tsv"', body)
    body = with_verify_waivers(body)
    preflight = '  local set=$I/esp/$PAD/$TAG esp_sha'
    checks_line = '  file_is "packaged regression checks" "$I/checks.tsv"'
    if checks_line in body:
        body = replace_once(body, re.escape(checks_line) + r' [0-9a-f]{64}$', f'{checks_line} {checks}')
    else:
        body = body.replace(preflight, f'{checks_line} {checks}\n' + preflight)

    for pad, entry in pins['pads'].items():
        previous_pad = prior['pads'][pad]
        substitutions = (
            (previous_pad['rollback']['image'], entry['rollback']['image']),
            (Path(previous_pad['rollback']['image']).stem, Path(entry['rollback']['image']).stem),
            (previous_pad['rollback']['sha256'], entry['rollback']['sha256']),
            (previous_pad['rollback_boot']['boot_a'], entry['rollback_boot']['boot_a']),
            (previous_pad['rollback_boot']['sha256'], entry['rollback_boot']['sha256']),
        )
        for old, new in substitutions:
            assert old in body, old
            body = body.replace(old, new)
    if alternate_step:
        body = bind_recovery(body, pins, alternate_step)
        body = body.replace('${LIVE_SUMS:0:16}', '${LIVE_SUMS:0:16}' + f' or ${{LIVE_SUMS_{alternate_step}:0:16}}')
    if step >= UNIT_SCOPE_STEP:
        body = bind_unit_scope(body, pins, step)
    if step >= UPTIME_GATE_STEP:
        body = fix_boottime_parse(body)
    if step >= 92:
        # W-170: the boot record is named with the ESP's tag (compose-step36p16.py), as the ESP image is.
        assert f'boot-v12-{release}.json' in body, 'the installer names no boot record'
        body = body.replace(f'boot-v12-{release}.json', f'boot-v12-{release}-{pins["tag"]}.json')
    body = bind_rollback_pair(body)
    shell_write(kit / f'install-{release}.sh', body)

    wrapper_dir = out / 'scripts'
    wrapper_dir.mkdir(exist_ok=True)
    for pad in pins['pads']:
        chain = rename((old_kit / f'chain-{old_release}-{pad}.sh').read_text(), previous, step)
        if step >= UPTIME_GATE_STEP:
            chain = fix_boottime_parse(chain)
        shell_write(kit / f'chain-{release}-{pad}.sh', chain)
        wrapper = rename((args.old_wrappers / f'run-{pad}-{old_release}-install.sh').read_text(), previous, step)
        wrapper = replace_once(wrapper, r'^O3=.*$', f'O3={shlex.quote(str(out))}')
        wrapper = bind_stage_pins(wrapper, live_sum, pins['stage_sums_sha256'], alternate_stage)
        wrapper = wrapper.replace(prior['kernel']['uuid'], pins['kernel']['uuid'])
        # Remove a previously generated argument/host-only preamble, if any.
        wrapper = re.sub(r'^case "\$\{1:---run\}:\$#" in\n.*?^\[\[ \$\{PIANO_TEST_NO_REAL_DEVICE:-0\}[^\n]+\n',
                         '', wrapper, count=1, flags=re.MULTILINE | re.DOTALL)
        wrapper = replace_once(wrapper, r'^KIT=.*$', f'''KIT=$O3/inst-{release}
case "${{1:---run}}:$#" in
    --check:1) exec /bin/bash "$KIT/chain-{release}-{pad}.sh" --check ;;
    --run:0|--run:1) ;;
    *) printf 'Usage: %s [--check | --run]\\n' "$0" >&2; exit 64 ;;
esac
[[ ${{PIANO_TEST_NO_REAL_DEVICE:-0}} != 1 ]] || {{ echo 'Host-only mode is active.' >&2; exit 1; }}''')
        wrapper = require_live_stage(wrapper, pad, previous, alternate_step)
        wrapper = check_pair_before_park(wrapper, pad, release)
        if step >= UPTIME_GATE_STEP:
            wrapper = fix_boottime_parse(gate_park_uptime(wrapper, pad))
        if step >= UNIT_SCOPE_STEP:
            wrapper = bind_wrapper_scope(wrapper, pad, release, step)
        shell_write(wrapper_dir / f'run-{pad}-{release}-install.sh', wrapper)


if __name__ == '__main__':
    main()
