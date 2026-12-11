#!/usr/bin/env python3
"""Bind the established install chain and host drivers to the Step 3.6.16 kit."""
import argparse
import json
from pathlib import Path
import re
import shlex
import subprocess

REPO = Path(__file__).resolve().parents[2]


def replace_once(text, pattern, value):
    result, count = re.subn(pattern, lambda _: value, text, count=1, flags=re.MULTILINE)
    assert count == 1, pattern
    return result


def rename(text):
    return text.replace('3.6.15', '3.6.16').replace('s36p15', 's36p16')


def shell_write(path, text):
    path.write_text(text)
    subprocess.run(['/bin/bash', '-n', path], check=True)
    path.chmod(0o700)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('predecessor', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('old_wrappers', type=Path)
    args = parser.parse_args()
    old_kit = args.predecessor / 'inst-s36p15'
    out = args.out.resolve()
    kit = out / 'inst-s36p16'
    prior = json.loads((old_kit / 'pins.json').read_text())
    pins = json.loads((kit / 'pins.json').read_text())
    freeze = subprocess.check_output(['git', '-C', REPO, 'rev-parse', 'HEAD'], text=True).strip()
    (kit / 'FREEZE').write_text(freeze + '\n')
    body = rename((old_kit / 'install-s36p15.sh').read_text())
    body = replace_once(body, r'^FREEZE=[0-9a-f]{40}$', f'FREEZE={freeze}')
    for name in ('archive_sha256', 'apply_sha256', 'trust_sha256', 'stage_sums_sha256'):
        body = body.replace(prior[name], pins[name]).replace(prior[name][:8], pins[name][:8])
    body = body.replace(prior['predecessor_stage_sums_sha256'], pins['predecessor_stage_sums_sha256'])
    body = body.replace('installed Step 3.6.12 live stage', 'installed Step 3.6.15 live stage')
    body = body.replace('Step 3.6.16 KC and trust over the pinned Step 3.6.12 ESP',
                        'Step 3.6.16 trust over the pinned Step 3.6.15 ESP')
    body = body.replace('== [root, root + ".trustcache"]', '== [root + ".trustcache"]')
    body = body.replace('tooling/regress/run-regress.py "$PAD"',
                        'tooling/regress/run-regress.py "$PAD" --checks "$I/checks.tsv"')
    preflight = '  local set=$I/esp/$PAD/$TAG esp_sha'
    body = body.replace(preflight, f'  file_is "packaged regression checks" "$I/checks.tsv" {pins["checks_sha256"]}\n' + preflight)

    for pad, entry in pins['pads'].items():
        previous = prior['pads'][pad]
        substitutions = (
            (previous['rollback']['image'], entry['rollback']['image']),
            (Path(previous['rollback']['image']).stem, Path(entry['rollback']['image']).stem),
            (previous['rollback']['sha256'], entry['rollback']['sha256']),
            (previous['rollback_boot']['boot_a'], entry['rollback_boot']['boot_a']),
            (previous['rollback_boot']['sha256'], entry['rollback_boot']['sha256']),
        )
        for old, new in substitutions:
            assert old in body, old
            body = body.replace(old, new)
    shell_write(kit / 'install-s36p16.sh', body)

    wrapper_dir = out / 'scripts'
    wrapper_dir.mkdir(exist_ok=True)
    for pad in pins['pads']:
        chain = rename((old_kit / f'chain-s36p15-{pad}.sh').read_text())
        shell_write(kit / f'chain-s36p16-{pad}.sh', chain)
        wrapper = rename((args.old_wrappers / f'run-{pad}-s36p15-install.sh').read_text())
        wrapper = replace_once(wrapper, r'^O3=.*$', f'O3={shlex.quote(str(out))}')
        wrapper = wrapper.replace(prior['predecessor_stage_sums_sha256'], pins['predecessor_stage_sums_sha256'])
        wrapper = wrapper.replace(prior['stage_sums_sha256'], pins['stage_sums_sha256'])
        wrapper = replace_once(wrapper, r'^KIT=.*$', f'''KIT=$O3/inst-s36p16
case "${{1:---run}}:$#" in
    --check:1) exec /bin/bash "$KIT/chain-s36p16-{pad}.sh" --check ;;
    --run:0|--run:1) ;;
    *) printf 'Usage: %s [--check | --run]\\n' "$0" >&2; exit 64 ;;
esac
[[ ${{PIANO_TEST_NO_REAL_DEVICE:-0}} != 1 ]] || {{ echo 'Host-only mode is active.' >&2; exit 1; }}''')
        if pad == 'pad2':
            wrapper = replace_once(wrapper, r'^    echo "pre-install pad2: already parked.*$',
                                   '    echo "pre-install pad2: already parked in ABL. The host preflight verifies the installed ESP ledger."')
        shell_write(wrapper_dir / f'run-{pad}-s36p16-install.sh', wrapper)


if __name__ == '__main__':
    main()
