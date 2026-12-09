#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds vdec-probe (public AVFoundation/VideoToolbox API only) and self-tests it on the build host:
# H.264 decodes; VP9 decodes with the AllowAlternateDecoderSelection spec key and is refused with
# -12906 without it (the A/B that pins the client-side VideoToolbox gate, REA-vp9-8k-vt-12906).
# Same flags and output name as the configs/userland.toml unit. No target access.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
O=${1:-$D/out/native-tools/vdec-probe}
mkdir -p "$(dirname "$O")"
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -fobjc-arc \
  "$D/tooling/native/vdec-probe.m" -framework Foundation -framework AVFoundation -framework CoreMedia \
  -framework CoreVideo -framework VideoToolbox -o "$O"
if command -v ffmpeg >/dev/null; then
  T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
  ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc2=size=640x360:rate=30 -t 1 -c:v libx264 -pix_fmt yuv420p "$T/h264.mp4"
  "$O" "$T/h264.mp4" | tee /dev/stderr | grep -Eq 'codec avc1 .* frames 30 errors 0'
  if ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc2=size=640x360:rate=30 -t 1 -c:v libvpx-vp9 -deadline realtime \
       -cpu-used 8 -pix_fmt yuv420p "$T/vp9.mp4" 2>/dev/null; then
    "$O" "$T/vp9.mp4" | tee /dev/stderr | grep -Eq 'codec vp09 .* alt-key 1 .* frames 30 errors 0'
    { "$O" "$T/vp9.mp4" --no-alt-key || true; } | tee /dev/stderr | grep -q 'VDEC FAIL create .* alt-key 0 status -12906' ||
      { echo 'vdec-probe: VP9 without the spec key was not refused with -12906 (gate moved?)' >&2; exit 1; }
  else
    echo 'vdec-probe: ffmpeg without libvpx, VP9 self-test skipped' >&2
  fi
else
  echo 'vdec-probe: no ffmpeg, self-test skipped' >&2
fi
codesign -dvvv "$O" 2>&1 | grep -E '^CDHash='
printf 'Built %s\n' "$O"
