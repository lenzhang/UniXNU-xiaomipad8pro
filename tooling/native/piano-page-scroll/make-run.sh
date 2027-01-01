#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the Mac: page-scroll.sh with the program of scene.c inside, as one file for the tablet, on standard output.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); work=$(mktemp -d); trap 'rm -r "${work:?}"' EXIT
xcrun clang -arch arm64 -mmacosx-version-min=26.0 -Os -Wall -Wextra -Werror "$here/scene.c" -framework ApplicationServices -o "$work/scene"
strip "$work/scene"; codesign -s - -f "$work/scene" 2> /dev/null
text=$(gzip -9nc "$work/scene" | base64 | tr -d '\n')
sed "s|^scene_b64=''|scene_b64='$text'|" "$here/page-scroll.sh"
