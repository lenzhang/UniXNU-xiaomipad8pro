#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the Mac: pen-strokes.sh with the program of pictures.c inside, as one file for the tablet, on standard output.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); work=$(mktemp -d); trap 'rm -r "${work:?}"' EXIT
xcrun clang -arch arm64 -mmacosx-version-min=26.0 -Os -Wall -Wextra -Werror "$here/pictures.c" \
    -framework CoreGraphics -framework CoreFoundation -framework ImageIO -o "$work/pictures"
strip "$work/pictures"; codesign -s - -f "$work/pictures" 2> /dev/null
text=$(gzip -9nc "$work/pictures" | base64 | tr -d '\n')
sed "s|^pictures_b64=''|pictures_b64='$text'|" "$here/pen-strokes.sh"
