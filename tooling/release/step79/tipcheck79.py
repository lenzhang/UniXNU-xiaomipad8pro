#!/usr/bin/env python3
"""Step 3.6.79 TIP content gate (copy of tipcheck78.py; the 78 video/camera fixes must stay in 79) (replaces the draft's fixed-SHA ancestry checks).

The two fixes may reach the integrated TIP by merge or by cherry-pick, so a SHA
ancestry test refuses valid tips. This checks what the tree at TIP contains:
  video : kPianoDpuYuvDefault == 0 and both governed piano-dpu-yuv rows at A|0
  camera: the extension publishes the device manufacturer and Back=1/Front=2
Usage: tipcheck79.py [--repo REPO] [--video] [--camera] TIP   (default: both)
Prints the resolved 40-character commit on success.
"""
import argparse
from pathlib import Path
import re
import subprocess

DEFAULT_REPO = Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano'


def show(repo, tip, path):
    return subprocess.run(['git', '-C', str(repo), 'show', f'{tip}:{path}'], check=True, text=True,
                          capture_output=True).stdout


def resolve(repo, arg):
    tip = subprocess.run(['git', '-C', str(repo), 'rev-parse', '--verify', f'{arg}^{{commit}}'], check=True,
                         text=True, capture_output=True).stdout.strip()
    if not re.fullmatch(r'[0-9a-f]{40}', tip):
        raise SystemExit('TIP does not resolve to one commit')
    return tip


def check_video(repo, tip):
    header = show(repo, tip, 'package/PianoDpu/PianoDpuFlipClient.h')
    if not re.search(r'constexpr uint32_t kPianoDpuYuvDefault = 0;', header):
        raise SystemExit(f'{tip}: kPianoDpuYuvDefault is not 0 (video fix 95fc7208a missing)')
    rows = [line for line in show(repo, tip, 'tooling/k27/args-governed-defaults.txt').splitlines()
            if line.startswith('piano-dpu-yuv|')]
    if len(rows) != 2 or any(not line.startswith('piano-dpu-yuv|A|0|') for line in rows):
        raise SystemExit(f'{tip}: TIP does not carry exactly two governed piano-dpu-yuv A/0 rows')


def check_camera(repo, tip):
    source = show(repo, tip, 'tooling/camera/extension/PianoCameraExtension.m')
    if 'forProperty:CMIOExtensionPropertyDeviceManufacturer' not in source:
        raise SystemExit(f'{tip}: the camera extension does not publish a manufacturer (cdd6f93b2 missing)')
    if '_sensor == kPianoCameraFront ? 2 : 1' not in source:
        raise SystemExit(f'{tip}: the camera stream positions are not Back=1/Front=2 (56fbdb15c missing)')


def check(repo, arg, video=True, camera=True):
    tip = resolve(repo, arg)
    if video:
        check_video(repo, tip)
    if camera:
        check_camera(repo, tip)
    return tip


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tip')
    parser.add_argument('--repo', type=Path, default=DEFAULT_REPO)
    parser.add_argument('--video', action='store_true')
    parser.add_argument('--camera', action='store_true')
    args = parser.parse_args()
    both = not (args.video or args.camera)
    print(check(args.repo.resolve(), args.tip, video=both or args.video, camera=both or args.camera))


if __name__ == '__main__':
    main()
