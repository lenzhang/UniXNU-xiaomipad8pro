#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The owner's desktop, cover and keep-awake choices (piano-desktop-ux, piano-power-settings, piano-keepawake) on mock preference stores and
# power events: a missing choice, an explicit one, a store of another release, the charger, the cover, a debug session. The programs run
# with mock_iokit.c in place of IOKit and never start launchd jobs: nothing on this Mac is read or changed outside a scratch directory.
#   run-desktop4-host.sh [TREE]   TREE: another checkout whose programs are tested instead (one before 2026-12-27 fails: that is what was wrong)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "${1:-$here/../..}" && pwd)
native=$tree/tooling/native
out=$(mktemp -d "${TMPDIR:-/tmp}/desktop4.XXXXXX")
trap 'rm -rf "$out"' EXIT
cc=(xcrun clang -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all "-I$here")
base=()
[ -e "$native/piano-keepawake/DebugSession.h" ] || base=(-DDESKTOP4_BASE)
failed=0
part() {   # part NAME PROGRAM ARG...
  echo "== $1"
  shift
  "$@" || failed=1
}
mkdir -p "$out/awake/private/var/db" "$out/awake/private/var/piano" "$out/settings"

"${cc[@]}" ${base[@]+"${base[@]}"} -std=gnu11 "-I$native/piano-keepawake" "$here/keepawake_host.c" "$here/mock_iokit.c" \
  -framework CoreFoundation -o "$out/keepawake"
part 'piano-keepawake' "$out/keepawake" "$out/awake"
if [ ${#base[@]} = 0 ]; then
  "${cc[@]}" -std=gnu11 "-I$native/piano-keepawake" "$here/debug_session_host.c" -o "$out/session"
  part 'the debug session' "$out/session"
fi
"${cc[@]}" ${base[@]+"${base[@]}"} -DPIANO_PS_HOST_TEST "-I$native/piano-power-settings" "$here/power_settings_host.c" "$here/mock_iokit.c" \
  -framework CoreFoundation -o "$out/power-settings"
part 'piano-power-settings' "$out/power-settings" "$out/settings"
"${cc[@]}" -x c++ -std=c++20 "-I$native/piano-power-settings" "-I$tree/package/PianoPolicy" "$here/cover_host.cpp" -o "$out/cover"
part 'the cover, from the choice to the request' "$out/cover"
part 'piano-desktop-ux' python3 -B "$here/desktop_ux_host.py" "$tree/tooling/userland/piano-desktop-ux.sh"
if otool -L "$out/keepawake" "$out/power-settings" | grep -q IOKit; then
  echo 'FAIL: a test program is linked against IOKit'
  failed=1
fi
[ "$failed" = 0 ] && echo 'desktop4: ok' || { echo 'desktop4: FAILED'; exit 1; }
