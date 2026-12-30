#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec python3 -B "$HERE/test_piano_esp_fat.py" "$@"
