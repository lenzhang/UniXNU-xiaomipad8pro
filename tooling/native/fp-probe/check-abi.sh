#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# check-abi.sh IMAGE MODULE.ko STRUCT... : the structures MODULE uses, as its debug data has them, against the BTF inside the uncompressed
# kernel IMAGE, and its imports against the names that kernel exports. Needs python3, pahole (dwarves), nm.
set -eu
image=$1 module=$2 work=$(mktemp -d)
shift 2
trap 'rm -rf "$work"' EXIT
nm -u "$module" | awk '{print $2}' >"$work/imports"
bad=0
python3 -I - "$image" "$work/vmlinux.btf" "$work/imports" <<'P' || bad=1
import array, struct, sys
data = open(sys.argv[1], 'rb').read()
best, at = b'', -1
while (at := data.find(b'\x9f\xeb\x01\x00\x18\x00\x00\x00', at + 1)) >= 0:   # struct btf_header: magic, version, flags, hdr_len
    type_off, type_len, str_off, str_len = struct.unpack_from('<4I', data, at + 8)
    if type_off == 0 and str_off == type_len and len(best) < 24 + str_off + str_len <= len(data) - at:
        best = data[at:at + 24 + str_off + str_len]
if len(best) < 1 << 20:
    sys.exit('no kernel BTF in the image')
open(sys.argv[2], 'wb').write(best)
# An export table entry points at its name by a distance from itself (PREL32), and the uncompressed image is laid out as in memory. The
# linker keeps a name that ends another one only as that one's tail, so a tail counts too if an entry points at it.
places = {}
for name in open(sys.argv[3]).read().split():
    at = -1
    while (at := data.find(name.encode() + b'\0', at + 1)) >= 0:
        places[at] = name
words = array.array('i')
words.frombytes(data[:len(data) // 4 * 4])
found = {places[4 * i + word] for i, word in enumerate(words) if 4 * i + word in places}
missing = sorted(set(places.values()) - found | set(open(sys.argv[3]).read().split()) - set(places.values()))
print('ABI   exports:', 'missing ' + ' '.join(missing) if missing else 'all there')
sys.exit(bool(missing))
P
# Offsets, sizes, names and types; pahole prints alignment attributes for DWARF only.
layout() { sed -E 's@/\* (XXX|---|size|sum|padding|paddings|last|forced|bit|member|cache).*@@; s/[[:space:]]+/ /g; s/ __attribute__\(\(__aligned__\([0-9]+\)\)\)//g' | grep -E '/\* +[0-9]+' || :; }
for s in "$@"; do
  pahole -F btf -C "$s" "$work/vmlinux.btf" 2>/dev/null | layout >"$work/k"
  pahole -F dwarf -C "$s" "$module" 2>/dev/null | layout >"$work/m"
  if [ ! -s "$work/k" ] || [ ! -s "$work/m" ]; then echo "ABI   struct $s: not found ($(wc -l <"$work/k") kernel, $(wc -l <"$work/m") module lines)"; bad=1
  elif cmp -s "$work/k" "$work/m"; then echo "ABI   struct $s: same, $(wc -l <"$work/k") members"
  else echo "ABI   struct $s DIFFERS:"; diff "$work/k" "$work/m" | head -20; bad=1; fi
done
exit $bad
