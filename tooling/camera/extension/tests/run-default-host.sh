#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d "${TMPDIR:-/tmp}/piano-camera-default.XXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -g \
  -Wall -Wextra -Werror -Wno-unused-parameter -fobjc-arc -fsanitize=address,undefined -fno-sanitize-recover=all \
  camera_default_host.m -o "$work/camera-default-host" -framework Foundation -framework AVFoundation
"$work/camera-default-host"
# The same policy against this Mac's own AVFoundation, over stand-in cameras and an in-memory preference store.
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -g \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function -Wno-multichar -fobjc-arc \
  camera_choice_host.m -o "$work/camera-choice-host" -framework Foundation -framework AVFoundation -framework AppKit \
  -framework CoreImage -framework CoreMedia -framework CoreVideo -framework CoreGraphics -framework QuartzCore -framework IOKit
"$work/camera-choice-host"
# Compile the production entry point too; this never runs its app preference writer.
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror \
  -fobjc-arc ../camera-default.m -o "$work/piano-camera-default" -framework Foundation -framework AVFoundation
# PianoHelper runs it as an Aqua task (docs/startup-jobs.md).
grep -A1 -F '{ .scope = AQUA, .label = "com.unixnu.piano-camera-default",' ../../../userland/startup-jobs/tasks.h |
  grep -qF '"/usr/local/bin/piano-camera-default", "--apply", NULL'
