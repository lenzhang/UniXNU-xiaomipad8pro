# SPDX-License-Identifier: GPL-2.0-or-later
# shellcheck shell=bash
# Where the heavy steps run. PIANO_COMPUTE=build (the job queues set it): on the build machine, through tooling/pipeline/remote.
# Unset or mac: here. Source with D set to the repository root.
#
# elsewhere SCRIPT ARGS...: 1 when the caller runs the step itself. With build it runs "bash SCRIPT ARGS" there and answers 0, or ends
# the caller with the step's exit code.
elsewhere() {
  case ${PIANO_COMPUTE:-mac} in
    mac) return 1 ;;
    build) ;;
    *) echo "PIANO_COMPUTE is build or mac, not $PIANO_COMPUTE" >&2; exit 2 ;;
  esac
  local script=$1
  shift
  case $script in /*) ;; *) script=$PWD/$script ;; esac
  # The kext SDK stays here and these steps do not read it: its paths would keep them here.
  (unset ${!PIANO_K27_@} ${!K27_@}; exec "$D/tooling/pipeline/remote" run --tree "$D" -- bash "$script" "$@") || exit
}

# host_tests_here SCRIPT ARGS...: for a kext builder. 0: run the host tests now. 1: they passed on the build machine, which ran
# "SCRIPT --host-tests". host_tests_done, after them, ends that run: the kext itself needs the SDK.
host_tests_here() {
  HOST_TESTS_ONLY=0
  if [ "${2:-}" = --host-tests ]; then HOST_TESTS_ONLY=1; return 0; fi
  ! elsewhere "$1" --host-tests
}
host_tests_done() {
  if [ "$HOST_TESTS_ONLY" = 1 ]; then exit 0; fi
}
