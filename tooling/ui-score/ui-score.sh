#!/bin/bash
# SPDX-License-Identifier: MIT
# ui-score.sh: the desktop UI usability scorecard (usage: ui-score.py --help). Thin wrapper over ui-score.py.
#   ui-score.sh run --pad pad2 --out DIR [...]    (hold /tmp/pad2.lock around it)
#   ui-score.sh score DIR | mac-reference --out DIR | test
here=$(cd "$(dirname "$0")" && pwd)
if [ "${1:-}" = test ]; then exec python3 -m unittest discover -s "$here/tests" -v; fi
exec python3 "$here/ui-score.py" "$@"
