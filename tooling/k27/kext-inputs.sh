# SPDX-License-Identifier: GPL-2.0-or-later
# shellcheck shell=bash
# Variables are read by the calling wrappers.
# shellcheck disable=SC2034
# Compatibility for out-of-tree callers of the original helper.
. "$D/tooling/k27/k27-sdk-env.sh"
K27_KEXT_TREE=${K27_RECIPE_DIR:-${PIANO_K27_TREE:-}}
