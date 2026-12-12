#!/bin/sh
# Host dispatcher entry point. --check and --self-test use local files only.
# Operator arguments pass through unchanged, including --provision --init-unformatted-tail.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "$#" -eq 1 ] && [ "$1" = --self-test ]; then
    exec python3 "$here/test-qualify-nvram-pathb.py"
fi
exec python3 "$here/qualify_nvram_pathb.py" "$@"
