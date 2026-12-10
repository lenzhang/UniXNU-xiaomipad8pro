#!/bin/sh
# Host dispatcher entry point. --check only opens local regular files.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec python3 "$here/qualify_nvram_pathb.py" "$@"
