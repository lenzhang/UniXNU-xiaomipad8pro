#!/bin/bash
# SPDX-License-Identifier: MIT
# The c179 build copies its Direct inputs from beside relink-plugin.sh.
# Assemble the adaptive variant in a fresh, disposable build directory.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
if [ "$#" -ne 1 ]; then
    echo "usage: $0 NEW-BUILD-DIRECTORY" >&2
    exit 2
fi
mkdir "$1"
dest=$(cd "$1" && pwd)
c179="$dest/tooling/metal/c179"
mkdir -p "$c179"
cp -R "$root/tooling/metal/c179/direct" "$c179/"
cp "$root/tooling/metal/c179/relink-plugin.sh" "$c179/"
for path in package tooling/k27 tooling/kernel tooling/metal/{turnip-a830,direct-a830,nam-ssbo-range,check-bundle-paths.py}; do
    ln -s "$root/$path" "$dest/$path"
done
cp "$here"/*.inc "$c179/direct/"
for patch in "$here"/*.patch; do
    /usr/bin/patch -s -f -F 0 -V never -r /dev/null -d "$c179/direct" -p1 < "$patch"
done
