#!/usr/bin/env python3
"""Prepare a Step 3.6.77 KC workspace from the audited Step 65 templates.

Default mode is a read-only dry run. --prepare copies templates; it never builds.
"""
import argparse
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

REQUIRED = ('95fc7208a', '74b397a38', 'cdd6f93b2', '56fbdb15c')
BASE = 'aebedae00eb3093a6ba00936b54726bf1d7369c5'
OLD_BASE = '2869da8eded177a769f9eddbc9c779477b2be1db'
OLD_WORK = 'kc-cursor-1217'
NEW_WORK = 'kc-video-camera-1219'
ALLOWED = (
    'package/NativeGopDisplay/', 'package/PianoDpu/', 'package/include/',
    'package/*/tests/', 'tooling/k27/tests/', 'tooling/k27/test-',
    'tooling/k27/args-governed-defaults.txt', 'tooling/k273/tests/', 'tooling/k273/test-',
)


def git(repo, *args, output=False):
    return subprocess.run(['git', '-C', str(repo), *args], check=True, text=True,
                          capture_output=output).stdout.strip() if output else None


def resolve(repo, arg):
    tip = git(repo, 'rev-parse', '--verify', f'{arg}^{{commit}}', output=True)
    if not re.fullmatch(r'[0-9a-f]{40}', tip):
        raise SystemExit('TIP does not resolve to one commit')
    for fix in REQUIRED:
        if subprocess.run(['git', '-C', str(repo), 'merge-base', '--is-ancestor', fix, tip]).returncode:
            raise SystemExit(f'{tip}: required fix {fix} is not an ancestor')
    return tip


def check_diff(repo, tip):
    paths = git(repo, 'diff', '--name-only', BASE, tip, '--',
                'package', 'patches', 'configs', 'tooling/k27', 'tooling/k273', output=True).splitlines()
    bad = []
    for path in paths:
        ok = any(fnmatch.fnmatchcase(path, pattern) if '*' in pattern else
                 path.startswith(pattern) if pattern.endswith(('/', 'test-')) else path == pattern
                 for pattern in ALLOWED)
        if not ok:
            bad.append(path)
    if bad:
        raise SystemExit('KC-relevant paths outside the Step 77 allowlist: ' + ', '.join(bad))
    governed = git(repo, 'show', f'{tip}:tooling/k27/args-governed-defaults.txt', output=True)
    rows = [line for line in governed.splitlines() if line.startswith('piano-dpu-yuv|')]
    if len(rows) != 2 or any(not line.startswith('piano-dpu-yuv|A|0|') for line in rows):
        raise SystemExit('TIP does not carry exactly two governed piano-dpu-yuv A/0 rows')
    return paths


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def transformed(text, work_name=NEW_WORK, template_name=str(Path.home() / 'scratch' / OLD_WORK)):
    text = text.replace(template_name, work_name).replace(OLD_WORK, NEW_WORK)
    text = text.replace('s36p65', 's36p77').replace('Step 3.6.65', 'Step 3.6.77')
    text = text.replace('cursor-swap', 'video-camera').replace(OLD_BASE, BASE)
    text = text.replace('Steps 3.6.54 and 3.6.56', 'Steps 3.6.54, 3.6.56 and 3.6.65')
    old = 'package/NativeGopDisplay/*|package/PianoDpu/*|package/include/*|\\'
    new = 'package/NativeGopDisplay/*|package/PianoDpu/*|package/include/*|tooling/k27/args-governed-defaults.txt|\\'
    if old in text:
        text = text.replace(old, new)
    return text


def main():
    scratch = Path(os.environ.get('PIANO_SCRATCH', str(Path.home() / 'scratch')))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tip', help='integrated Step 76 + video + camera commit')
    parser.add_argument('--repo', type=Path, default=Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano')
    parser.add_argument('--work', type=Path, default=scratch / NEW_WORK)
    parser.add_argument('--template', type=Path, default=scratch / OLD_WORK)
    parser.add_argument('--prepare', action='store_true', help='copy and transform templates (still no build)')
    args = parser.parse_args()
    tip = resolve(args.repo.resolve(), args.tip)
    paths = check_diff(args.repo.resolve(), tip)
    template = args.template.resolve()
    work = args.work.resolve()
    required = [template / 'final.sh', template / 'run.sh', template / 'K-beta1.macho',
                template / 'K-beta1.origin', template / 'K-beta1.macho.sha256', template / 'private-expected.sha256']
    if not all(path.is_file() for path in required) or not (template / 'tools').is_dir():
        raise SystemExit(f'incomplete Step 65 template: {template}')
    if sha(template / 'K-beta1.macho') != '1140cdb505f24fb1c130fbd8f07bceb05d5da3122245e8aa38055c7bf3031b97':
        raise SystemExit('the beta1 standalone kernel differs from the audited Step 65 input')
    tools = sorted(path for path in (template / 'tools').iterdir() if path.is_file() and path.suffix in ('.py', '.sh'))
    if not args.prepare:
        print(f'DRY KC77 TIP={tip} work={work} template={template} tools={len(tools)} KC-relevant-files={len(paths)}')
        return
    if work.exists():
        raise SystemExit(f'workspace already exists (choose a new --work): {work}')
    (work / 'tools').mkdir(parents=True)
    for source in [template / 'final.sh', template / 'run.sh', *tools]:
        data = source.read_bytes()
        try:
            text = transformed(data.decode(), str(work), str(template))
        except UnicodeDecodeError:
            raise SystemExit(f'unexpected binary template: {source}') from None
        if 'kc-cursor-1217' in text or 's36p65' in text:
            raise SystemExit(f'stale Step 65 path in generated {source.name}')
        dest = work / ('tools' if source.parent.name == 'tools' else '') / source.name
        dest.write_text(text)
        dest.chmod(source.stat().st_mode & 0o777)
    for name in ('K-beta1.macho', 'K-beta1.origin', 'K-beta1.macho.sha256', 'private-expected.sha256'):
        shutil.copy2(template / name, work / name)
    (work / 'logs').mkdir()
    record = {'format': 1, 'release': 'Step 3.6.77', 'source_commit': tip,
              'template': str(template), 'workspace': str(work), 'kc_relevant_files': paths,
              'standalone_kernel_sha256': sha(work / 'K-beta1.macho'), 'prepared_only': True}
    (work / 'PREPARED.json').write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
    print(f'PREPARED KC77 {work} at {tip}; next: bash {work / "final.sh"} {tip}')


if __name__ == '__main__':
    main()
