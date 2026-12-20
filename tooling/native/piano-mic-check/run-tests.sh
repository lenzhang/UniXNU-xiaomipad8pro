#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
make -C "$(dirname "$0")" test OUT="$out"
