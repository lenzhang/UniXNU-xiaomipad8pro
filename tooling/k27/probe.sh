# SPDX-License-Identifier: GPL-2.0-or-later
# shellcheck shell=bash
# Build probes: questions whose answer picks what is compiled, linked, staged or checked. Source this file (bash).
#
# A probe has three outcomes: yes, no (a positive proof of absence: the tool ran and the thing is not there) and "could not decide"
# (tool missing, error exit, empty or unknown answer, unreadable input). The third ends the build here with the probe's name, the
# command and its stderr: it never picks a branch (ledger W-206: a crashed probe linked a kext's fallback object).
# Call these in the script's own shell, never inside $( ) or a pipe: exit would leave only the subshell.

probe_failed() {   # NAME REASON
  echo "Error: build probe \"$1\" could not decide: $2" >&2
  exit 1
}

# probe_output VAR NAME COMMAND...: VAR = the command's output. Exit 0 and some output, or the build ends.
probe_output() {
  local _probe_var=$1 _probe_name=$2 _probe_out _probe_status=0
  shift 2
  _probe_out=$("$@") || _probe_status=$?
  [ "$_probe_status" = 0 ] || probe_failed "$_probe_name" "exit status $_probe_status (its stderr is above) from: $*"
  [ -n "$_probe_out" ] || probe_failed "$_probe_name" "no output from: $*"
  printf -v "$_probe_var" '%s' "$_probe_out"
}

# probe_answer VAR NAME 'WORD|WORD' COMMAND...: as probe_output, and the output is one of the words.
probe_answer() {
  local _probe_words=$3 _probe_got
  local _probe_target=$1 _probe_title=$2
  shift 3
  probe_output _probe_got "$_probe_title" "$@"
  case "$_probe_got:|$_probe_words|" in
    *"|"*":|"*) ;;   # not one word
    *"|$_probe_got|"*) printf -v "$_probe_target" '%s' "$_probe_got"; return 0 ;;
  esac
  probe_failed "$_probe_title" "answer \"$_probe_got\" is none of $_probe_words, from: $*"
}

# probe_match NAME COMMAND...: for tools that answer with their exit status, 0 yes and 1 no (grep, git apply --check); any other
# status ends the build. Not for python3: an uncaught exception is exit 1 too. The stderr is shown only when it could not decide.
probe_match() {
  local _probe_name=$1 _probe_err _probe_status=0
  shift
  { _probe_err=$("$@" 2>&1 >&3 3>&-) || _probe_status=$?; } 3>&1
  case $_probe_status in 0|1) return "$_probe_status" ;; esac
  if [ -n "$_probe_err" ]; then printf '%s\n' "$_probe_err" >&2; fi
  probe_failed "$_probe_name" "exit status $_probe_status from: $*"
}

# probe_copy NAME COPY ORIGINAL [SED]: COPY without its three provenance lines, its declared edits undone by the SED script, is
# ORIGINAL without its first line. 0 the same, 1 it has drifted; a side that cannot be read, or has nothing to compare, ends the
# build (diff <(...) <(...) sees neither: two failed readers are two equal, empty inputs).
probe_copy() {
  local _probe_copy _probe_original
  _probe_copy=$(set -o pipefail; tail -n +4 "$2" | sed "${4:-}" && echo .) || probe_failed "$1" "cannot read $2 (tail | sed)"
  _probe_original=$(tail -n +2 "$3" && echo .) || probe_failed "$1" "cannot read $3 (tail)"
  if [ "$_probe_copy" = . ] || [ "$_probe_original" = . ]; then probe_failed "$1" "nothing to compare in $2 or $3"; fi
  [ "$_probe_copy" = "$_probe_original" ]
}

# probe_input NAME FILE: the probe's input is a readable file, or the build ends. PIANO_PROBE_INPUTS=none is the caller's statement
# that it has no kernel, collection or DT and that nothing links these objects (check-kext-imports.py --collection): a missing
# input then answers 1 and the caller skips the probe, in as many words.
probe_input() {
  if [ -f "$2" ] && [ -r "$2" ]; then return 0; fi
  if [ "${PIANO_PROBE_INPUTS:-}" = none ]; then
    echo "build probe \"$1\" skipped: no ${2:-input} (PIANO_PROBE_INPUTS=none: these objects are for checks, not for a collection)" >&2
    return 1
  fi
  probe_failed "$1" "cannot read ${2:-its input, no file is named}"
}
