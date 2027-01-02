#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Headless companion to run-app-host.sh. No GUI, properties service or camera.
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d .app-window.XXXXXX)
trap 'if [[ -f "$work/window" ]]; then unlink "$work/window"; fi; rmdir "$work"' EXIT
flags=(-arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -fobjc-arc)
xcrun --sdk macosx clang "${flags[@]}" -fsyntax-only ../PianoCameraApp.m
xcrun --sdk macosx clang "${flags[@]}" app_window_host.m ../PianoPreview.m -framework Foundation -framework AppKit -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework CoreImage -framework CoreGraphics -framework QuartzCore -framework IOKit -o "$work/window"
"$work/window"
