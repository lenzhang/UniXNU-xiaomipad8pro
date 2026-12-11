#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

CDPATH='' cd -- "$(dirname -- "$0")/../../.."
# shellcheck source=scripts/ci/host-test-jobs.sh
source scripts/ci/host-test-jobs.sh
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-camera-host.XXXXXX")
trap 'rm -r -- "$build_dir"' EXIT

# The parser self-test uses synthetic tables, so it can run alongside validation of the checked-in tables.
check_camera_tables() {
  if [[ $1 == parser_self_test ]]; then
    python3 tooling/camera/sensor-tables.py --self-test
  else
    python3 tooling/camera/sensor-tables.py check data/camera
  fi
}
run_host_jobs "$build_dir" check_camera_tables parser_self_test manifest
python3 tooling/camera/sensor-tables.py header data/camera "$build_dir/CameraTables.h"

# Run every camera host executable. Sanitizers are the default for CI.
flags=(-std=c++20 -O1 -g -Wall -Wextra -Werror -pthread)
case "${1:-sanitized}" in
  sanitized) flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all) ;;
  plain) ;;
  *) echo "usage: $0 [plain|sanitized]" >&2; exit 2 ;;
esac
for source in package/PianoCamera/tests/*_host.cpp; do
  name=$(basename "$source" .cpp)
  "${CXX:-c++}" "${flags[@]}" -I package/PianoCamera -I package/PianoPower -I package/PianoKeyboard \
    -I package/include -I "$build_dir" "$source" -o "$build_dir/$name"
  PIANO_CAMERA_MANIFEST=data/camera/MANIFEST "$build_dir/$name"
done
