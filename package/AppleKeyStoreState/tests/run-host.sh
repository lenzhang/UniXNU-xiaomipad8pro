#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The driver's state, SecureToken and reference keys, checked by macOS's Security.framework.
set -euo pipefail
if [ "$(uname -s)" != Darwin ]; then echo "SKIP AppleKeyStoreState host tests (they need macOS's Security.framework)"; exit 0; fi
cd "$(dirname "$0")"
for t in test_closed_boundary test_lifecycle test_securetoken test_refkeys; do python3 -I "$t.py"; done
