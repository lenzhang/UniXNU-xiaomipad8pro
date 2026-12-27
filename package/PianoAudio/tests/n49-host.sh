#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
p=${1:-"$here/.."}
build=$(mktemp -d "${TMPDIR:-$PWD}/n49.XXXXXXXX")
trap 'rm -r -- "$build"' EXIT
flags=(-Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I"$p" -I"$build")
sed -n '/^OSArray \*PianoAudioDevice::controls() const {/,/^}/p' "$p/PianoAudioDevice.cpp" > "$build/controls.inc"
c++ -std=c++20 "${flags[@]}" "$here/n49_source.cpp" -o "$build/source"
"$build/source"
