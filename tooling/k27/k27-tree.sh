# SPDX-License-Identifier: GPL-2.0-or-later
# shellcheck shell=bash
# Source only when a caller explicitly selects the deprecated tree override.
if [ ! -d "${PIANO_K27_TREE:-}" ]; then
  echo 'No kext SDK, K27_RECIPE_DIR or valid PIANO_K27_TREE. Run python3 tooling/k27/prepare-kext-sdk.py --tree PATH or set PIANO_K27_SDK.' >&2
  exit 1
fi
export PIANO_K27_TREE
