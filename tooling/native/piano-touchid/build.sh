#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# build.sh OUT (relative to the repository, where it is called): OUT/bin/piano-biometrickitd, built whole
set -euo pipefail
exec make -B -C "$(dirname "$0")" BUILD="../../../$1" daemon
