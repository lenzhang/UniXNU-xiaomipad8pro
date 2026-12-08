#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of firmware/patches/darwinboot/0006 (the boot-probed unified memory plan): apply the complete series at unixnu.lock's
# DarwinBoot pin, then run its L2 window test, the production MemoryPlan C test (the allocation and its L1 fallback included),
# the hand-off clean-list test (the window minus the holes minus Used, 20000 random tables), the production ADT parser test,
# the production MemoryPlanAllocate test (the panel's lines in order over a firmware that refuses a run), the four-SKU and adversarial-map fixtures, and the unchanged kernel/ramdisk parsers. Without a checkout,
# run the checkout-independent C and fixture tests directly from patch 0006.
#   DARWINBOOT=<checkout> tooling/firmware/test-darwinboot-extra-ram.sh   (optional default checkout; explicit checkout must contain the pin)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
R=${UNIXNU_RESEARCH:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research}
SRC=${DARWINBOOT:-$R/DarwinBoot}
PIN=$(python3 - "$D/unixnu.lock" <<'PY'
import sys
try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib
with open(sys.argv[1], encoding='utf-8') as lock:
    print(tomllib.loads(lock.read())['pin']['DarwinBoot']['commit'])
PY
)
have_checkout=0
if git -C "$SRC" cat-file -e "$PIN^{commit}" 2>/dev/null; then
  have_checkout=1
elif [ -n "${DARWINBOOT:-}" ]; then
  echo "FAIL: DARWINBOOT checkout does not contain $PIN" >&2
  exit 1
fi
# The DWC3 global/device register offsets 0006 reads are the driver's own (package/PianoDwc3/Dwc3Regs.h; Linux dwc3 core.h):
# 0006 once read GSTS at 0xc10c (GRXTHRCFG), so CURMOD was never seen and the host role always answered -1.
python3 -I - "$D" <<'PY'
import re, sys, pathlib
d = pathlib.Path(sys.argv[1])
regs = (d / 'package/PianoDwc3/Dwc3Regs.h').read_text()
want = {n: int(v, 16) for n, v in re.findall(r'\b(GCTL|GSTS|DCTL|DSTS)\s*=\s*(0x[0-9a-fA-F]+)', regs)}
assert set(want) == {'GCTL', 'GSTS', 'DCTL', 'DSTS'}, want
patch = (d / 'firmware/patches/darwinboot').glob('0006-*.patch')
text = ''.join(l[1:] for f in patch for l in f.read_text().splitlines(True) if l.startswith('+'))
role = re.findall(r'ExtraRamUsbRole\(INHERITED_DMA_READ\(EXTRA_DWC3_PAGE \+ (0x[0-9a-f]+)\), INHERITED_DMA_READ\(EXTRA_DWC3_PAGE \+ (0x[0-9a-f]+)\)\)', text)
assert role, 'no ExtraRamUsbRole read found in 0006'
for gctl, gsts in role:
    assert 0xc000 + int(gctl, 16) == want['GCTL'] and 0xc000 + int(gsts, 16) == want['GSTS'], (gctl, gsts, want)
t = re.search(r'#define GSTS\s+\(EXTRA_DWC3_PAGE \+ (0x[0-9a-f]+)\)', text)
assert t and 0xc000 + int(t.group(1), 16) == want['GSTS'], 'Test/inherited-dma.c GSTS define'
for name, off in (('DCTL', '0x704'), ('DSTS', '0x70c')):
    assert 0xc000 + int(off, 16) == want[name] and ('EXTRA_DWC3_PAGE + %s' % off) in text, name
print('PASS: 0006 DWC3 offsets = Dwc3Regs.h (GCTL/GSTS %d reads, DCTL, DSTS)' % len(role))
PY
W=$(mktemp -d "${TMPDIR:-/tmp}/darwinboot-memory-plan.XXXXXX")
trap 'rm -rf -- "$W"' EXIT
if [ "$have_checkout" = 1 ]; then
  git -C "$SRC" archive "$PIN" | tar -x -C "$W"
  cd "$W"
  for p in "$D"/firmware/patches/darwinboot/0*.patch; do
    patch -f -s -p1 < "$p" || { echo "FAIL: $p does not apply"; exit 1; }
  done
  cc -O2 -Wall -Wextra -Werror Test/window-size.c -o window-size
  ./window-size
  echo "PASS: window-size (the L2 fallback parser and fit)"
else
  cd "$W"
  git apply --include=DarwinBootPkg/Driver/MemoryPlan.h --include=DarwinBootPkg/Driver/InheritedDma.h \
    --include=Test/memory-plan.c --include=Test/inherited-dma.c --include=Test/clean-runs.c \
    "$D"/firmware/patches/darwinboot/0006-*.patch
fi
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/memory-plan.c -o memory-plan
./memory-plan
# The hand-off clean list (MemoryPlanCleanRuns): the L0 window minus the firmware-owned holes minus Used, never a hole.
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/clean-runs.c -o clean-runs
./clean-runs
# The inherited-DMA reader (InheritedDma.h) over the states of the 2026-12-08 review: HWCG idle, a stop only requested.
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/inherited-dma.c -o inherited-dma
./inherited-dma
echo "PASS: inherited DMA (a page enters the VM only after its owner is proven stopped)"
python3 -I "$D/tooling/adt/test-memory-plan.py"
if [ "$have_checkout" = 0 ]; then
  echo "RESULT PASS (checkout-independent MemoryPlan tests)"
  exit 0
fi
python3 -I Test/test-memory-plan-adt.py
python3 -I Test/test-memory-plan-allocate.py
python3 -I Test/test-kernel-parser.py
python3 -I Test/test-packed-ramdisk.py
python3 -I "$D/tooling/adt/test-adt-memory-plan.py"
python3 -I "$D/tooling/adt/test-check-memory-plan.py"
echo "RESULT PASS"
