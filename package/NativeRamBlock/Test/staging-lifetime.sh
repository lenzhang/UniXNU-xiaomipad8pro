#!/bin/bash
# The Data disk's staging memory through the whole driver (staging-lifetime.cpp), with the address and undefined-behaviour sanitizers.
#   package/NativeRamBlock/Test/staging-lifetime.sh [BUILD-DIR]
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd)
if [ $# -gt 0 ]; then B=$1; mkdir -p "$B"; else B=$(mktemp -d "${TMPDIR:-/tmp}/native-ram-staging.XXXXXX"); trap 'rm -rf "$B"' EXIT; fi
# Every <...> header of the driver is HostKernel.h here.
sed -n 's/^#include <\(.*\)>.*/\1/p' "$T/../NativeRamBlock.cpp" | grep -v '^std' | while read -r header; do
  mkdir -p "$B/include/$(dirname "$header")"
  echo '#include "HostKernel.h"' > "$B/include/$header"
done
clang++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -UNDEBUG -Wall -Wextra -Wno-unused-parameter \
  -Wno-unused-function -Wno-unused-private-field -Wno-invalid-offsetof -Wno-tautological-pointer-compare -Wno-pointer-bool-conversion \
  -I "$B/include" -I "$T" -I "$T/.." -pthread -o "$B/staging-lifetime" "$T/staging-lifetime.cpp"
ASAN_OPTIONS=detect_leaks=0 "$B/staging-lifetime"
