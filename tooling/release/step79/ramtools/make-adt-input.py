#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Path B ADT of an installed ESP with the empty /chosen/memory-map GpuAddon slot the RAM addon needs
(tooling/persist/firmware.py adt_with_slot: the same edit build-ram-images.py makes when only firmware is carried).
Nothing else in the ADT changes: every /chosen property is compared byte for byte."""
import hashlib, importlib.util, sys
from pathlib import Path
spec = importlib.util.spec_from_file_location('fw', Path(__file__).resolve().parents[3] / 'tooling/persist/firmware.py')
fw = importlib.util.module_from_spec(spec); spec.loader.exec_module(fw)
spec = importlib.util.spec_from_file_location('ba', Path(__file__).resolve().parents[3] / 'tooling/adt/boot_args.py')
ba = importlib.util.module_from_spec(spec); spec.loader.exec_module(ba)
src, dst, want = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
raw = src.read_bytes()
assert hashlib.sha256(raw).hexdigest() == want, 'not the Path B ADT'
assert not fw.adt_slot(raw), 'the ESP ADT already has a GpuAddon slot'
out = fw.adt_with_slot(raw)
assert fw.adt_slot(out)
a, b = ba.load(raw), ba.load(out)   # load() proves each ADT parses and writes back byte for byte
ca, cb = ba.chosen(a), ba.chosen(b)
assert ca[0] == cb[0], '/chosen properties changed'
def names(node):
    return next((p for p in node[0] if p[0] == 'name'), None)
mma = next(c for c in ca[1] if names(c)[2].rstrip(b'\0') == b'memory-map')
mmb = next(c for c in cb[1] if names(c)[2].rstrip(b'\0') == b'memory-map')
assert [p for p in mmb[0] if p[0] != 'GpuAddon'] == mma[0] and mmb[1] == mma[1], 'memory-map changed beyond the slot'
others_a = [c for c in ca[1] if c is not mma]
others_b = [c for c in cb[1] if c is not mmb]
assert others_a == others_b, 'other /chosen children changed'
assert [c for c in a[1] if c is not ca] == [c for c in b[1] if c is not cb], 'other nodes changed'
dst.parent.mkdir(parents=True, exist_ok=True)
dst.write_bytes(out)
print('source', len(raw), hashlib.sha256(raw).hexdigest())
print('output', len(out), hashlib.sha256(out).hexdigest(), dst)
print('slot property', next(p for p in mmb[0] if p[0] == 'GpuAddon')[:3])
