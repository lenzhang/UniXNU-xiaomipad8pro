#!/bin/bash
# SPDX-License-Identifier: MIT
# build.sh DAWN-SOURCE DAWN-BUILD REPLAY
# Links replay.mm with the Dawn that recipes/suites.sh built for dawn_end2end_tests, so both test the same revision.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd) source=${1:?DAWN-SOURCE} build=${2:?DAWN-BUILD} out=${3:?REPLAY}
# The libraries and frameworks are those of Dawn's own test binary.
libraries=()
while read -r word; do
  case $word in
    -framework) ;;
    [A-Z]*) libraries+=(-framework "$word") ;;
    -l*) libraries+=("$word") ;;
    *.a) case $word in *gtest* | *gmock* | *glfw* | *test_* | *crash_handler*) ;; *) libraries+=("$build/$word") ;; esac ;;
  esac
done < <(grep -m1 -A40 '^build dawn_end2end_tests:' "$build/build.ninja" | sed -n 's/^ *LINK_LIBRARIES = //p' | tr -s ' ' '\n')
[ ${#libraries[@]} -gt 0 ] || { echo "no link line of dawn_end2end_tests in $build/build.ninja" >&2; exit 1; }
xcrun clang++ -std=c++20 -fobjc-arc -O1 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-designated-field-initializers \
  -isystem "$build/gen/include" -isystem "$source/include" "$here/replay.mm" "${libraries[@]}" -framework Foundation -o "$out"
