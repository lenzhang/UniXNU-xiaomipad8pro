#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU-piano contributors. All rights reserved.
# Builds piano-vm for the tablet's macOS, signed ad hoc: build.sh OUT. Its host tests first (tests/run.sh); on the tablet it runs as root.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:?output directory}
mkdir -p "$out"
"$here/tests/run.sh" "$out/host-tests"
"${CC:-cc}" -arch arm64 -mmacosx-version-min=26.0 -std=c11 -O2 -Wall -Wextra -Werror -I "$here" -I "$root/package/PianoGunyah" \
  "$here/piano-vm.c" -framework CoreFoundation -framework IOKit -framework vmnet -o "$out/piano-vm"
codesign --force --sign - "$out/piano-vm"
