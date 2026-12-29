#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Share the RAM boot, live staging and Step 3.6.12 restoration with the Geekbench runner.
set -euo pipefail
export PIANO_S36P15_LANE=cdsp
exec /bin/bash "$(dirname "$0")/qualify-pad2-s36p15-gb71-sg.sh" "$@"
