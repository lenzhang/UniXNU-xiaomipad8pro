#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Dump the ir3 ISA of one graphics stage compiled through the engine's real
# graphics path: gfx_translate_stage_air (pinned metal2vulkan AIR -> SPIR-V,
# neutral single-sample profile) -> gfx_compile_native_stage (chip
# 0x44050001) -> ir3. Prints Mesa's ir3_shader_disasm output plus the variant
# stats lines to stdout; redirect to a file to save the dump.
#
# usage: gfx-isa-dump.sh INPUT STAGE [ENTRY]
#   INPUT  an AIR module (.air), an MTLB metallib, or a universal (fat)
#          metallib such as QuartzCore's default.metallib - the AIR slice is
#          extracted first, as the frontend's airSliceOfMetallib does.
#   STAGE  vertex | fragment (a vertex dump includes the binning variant too)
#   ENTRY  function name; optional when the library has exactly one function
#          for the stage.
#
# The binary is located in the engine host build (out/direct-a830/arm64 by
# default; set DIRECT_A830_BUILD=<build-dir> for another configuration).
set -euo pipefail

if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
   echo "usage: $0 <input.air|input.metallib> <vertex|fragment> [entry]" >&2
   exit 2
fi

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
out="$root/out/direct-a830"

binary=
for candidate in "${DIRECT_A830_BUILD:-$out/arm64}" "$out/arm64" "$out/arm64e"; do
   path="$candidate/src/piano-direct-a830/piano-direct-gfx-isa-dump"
   if [ -x "$path" ]; then
      binary="$path"
      break
   fi
done
if [ -z "$binary" ]; then
   echo "no piano-direct-gfx-isa-dump under $out; build it with" >&2
   echo "  DIRECT_A830_ARCH=arm64 bash tooling/metal/direct-a830/build.sh --test" >&2
   exit 1
fi

exec "$binary" "$@"
