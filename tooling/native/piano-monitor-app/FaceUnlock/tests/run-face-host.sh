#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Piano Monitor's face unlock section on this host, against piano-unlockd's real face service with a fake camera.
# run-face-host.sh [DIR]   DIR: also write pictures of the pages there
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
monitor=$(cd "$here/../.." && pwd)
unlock="$monitor/../piano-unlock"
# A password or a picture must not get into a log, an argument or a file: this code names none of the ways to put one there.
if grep -nE '\b(NSLog|os_log|print|Logger|Process|posix_spawn|write\(to:)\b' "$monitor/FaceUnlock/"*.swift; then
  echo "FaceUnlock/ logs, starts a program or writes a file" >&2; exit 1
fi
work=$(mktemp -d /tmp/piano-face.XXXXXXXX)   # short: a socket's path has 103 bytes
server=
trap '[ -z "$server" ] || kill "$server" 2>/dev/null || true; rm -rf "$work"' EXIT
export CLANG_MODULE_CACHE_PATH="$work/clang" SWIFT_MODULECACHE_PATH="$work/swift"
flags=(-std=c++17 -O1 -Wall -Wextra -Werror "-I$unlock")
xcrun clang++ "${flags[@]}" "$unlock/Face/tests/fake_facecam.cpp" -o "$work/fake_facecam" & helper=$!
xcrun clang++ "${flags[@]}" "$here/face_server.cpp" -o "$work/face_server" & service=$!
xcrun swiftc -j 2 -target arm64-apple-macos26.0 -enable-bare-slash-regex -parse-as-library \
  "$monitor/Panel/"{PianoControlCenterCore,PianoSettingsParts}.swift "$monitor/FaceUnlock/"{PianoFaceClient,PianoFaceView}.swift "$here/face_tests.swift" \
  -framework AppKit -framework IOKit -o "$work/face_tests"
wait "$helper"
wait "$service"
"$work/face_server" "$work/socket" "$work" > "$work/server.log" &
server=$!
disown "$server"
for _ in $(seq 100); do [ -S "$work/socket" ] && break; sleep 0.05; done
"$work/face_tests" "$work/socket" "$work" "$@"
