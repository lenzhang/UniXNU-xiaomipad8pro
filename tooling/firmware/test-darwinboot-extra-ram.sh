#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of firmware/patches/darwinboot/0006 (the boot-probed unified memory plan): apply the complete series at unixnu.lock's
# DarwinBoot pin, then run its L2 window test, the production MemoryPlan C test (the allocation and its L1 fallback included),
# the hand-off clean-list test (the window minus the holes minus Used, 20000 random tables), the production ADT parser test,
# the production MemoryPlanAllocate test (the panel's lines in order over a firmware that refuses a run), the four-SKU and adversarial-map fixtures, and the unchanged kernel/ramdisk parsers. Without a checkout,
# run the checkout-independent C and fixture tests directly from patch 0006.
#   DARWINBOOT=<checkout> tooling/firmware/test-darwinboot-extra-ram.sh   (optional default checkout; explicit checkout must contain the pin)
set -euo pipefail
unset "${!GIT_@}"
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
# the reader keeps the two words for its diagnostic record (EXTRA_WHY_NO_ROLE): Gctl = READ(..); Gsts = READ(..); ExtraRamUsbRole(Gctl, Gsts)
role += re.findall(r'Gctl = INHERITED_DMA_READ\(EXTRA_DWC3_PAGE \+ (0x[0-9a-f]+)\); Gsts = INHERITED_DMA_READ\(EXTRA_DWC3_PAGE \+ (0x[0-9a-f]+)\);\n\s*switch \(ExtraRamUsbRole\(Gctl, Gsts\)\)', text)
assert role, 'no ExtraRamUsbRole read found in 0006'
for gctl, gsts in role:
    assert 0xc000 + int(gctl, 16) == want['GCTL'] and 0xc000 + int(gsts, 16) == want['GSTS'], (gctl, gsts, want)
t = re.search(r'#define GSTS\s+\(EXTRA_DWC3_PAGE \+ (0x[0-9a-f]+)\)', text)
assert t and 0xc000 + int(t.group(1), 16) == want['GSTS'], 'Test/inherited-dma.c GSTS define'
for name, off in (('DCTL', '0x704'), ('DSTS', '0x70c')):
    assert 0xc000 + int(off, 16) == want[name] and ('EXTRA_DWC3_PAGE + %s' % off) in text, name
print('PASS: 0006 DWC3 offsets = Dwc3Regs.h (GCTL/GSTS %d reads, DCTL, DSTS)' % len(role))
PY
# The PIL adoption (0006): the ADSP-state read is the survey's own read (package/PianoPower/PianoAdsp.cpp: kSmem, kAoss, kRscDrv,
# kRemotePid, the items), so the constants pin to it; it never writes and never touches the TCSR mutex (allocation only).
# Ownership: the modem span and the pil-tail have one owner. On an FD with 0006 it is the VM (the plan's outside runs behind the
# three gates); the 0005 extra-RAM publisher that listed them as the video / DSP arena ("modem", "pil-tail" rows of its allow
# table) is removed by 0006 and nothing else in the series publishes a record there. An FD without 0006 has no plan to adopt.
python3 -I - "$D" <<'PY'
import re, sys, pathlib
d = pathlib.Path(sys.argv[1])
pa = (d / 'package/PianoPower/PianoAdsp.cpp').read_text()
patch = ''.join(f.read_text() for f in (d / 'firmware/patches/darwinboot').glob('0006-*.patch'))
added = ''.join(l[1:] for l in patch.splitlines(True) if l.startswith('+') and not l.startswith('+++'))
removed = ''.join(l[1:] for l in patch.splitlines(True) if l.startswith('-') and not l.startswith('---'))
def cpp(name):
    m = re.search(r'\b%s\s*=\s*(0x[0-9a-fA-F]+|\d+)' % name, pa)
    assert m, name
    return int(m.group(1), 0)
def hdr(name):
    m = re.search(r'#define %s\s+(0x[0-9a-fA-F]+|\d+)' % name, added)
    assert m, name
    return int(m.group(1), 0)
pins = (('ADSP_SMEM', 'kSmem'), ('ADSP_SMEM_SIZE', 'kSmemSize'), ('ADSP_AOSS', 'kAoss'), ('ADSP_RSC_DRV', 'kRscDrv'),
        ('ADSP_REMOTE_PID', 'kRemotePid'), ('ADSP_ITEM_IN', 'kItemIn'), ('ADSP_ITEM_OUT', 'kItemOut'),
        ('ADSP_ITEM_GLINK_DESC', 'kItemGlinkDesc'), ('ADSP_ITEM_GLINK_TX', 'kItemGlinkTx'), ('ADSP_ITEM_GLINK_RX', 'kItemGlinkRx'))
for h, c in pins:
    assert hdr(h) == cpp(c), (h, hex(hdr(h)), c, hex(cpp(c)))
# AdspState.h: reads only. Its code (comments stripped) has no write hook, no wait and no TCSR mutex address.
m = re.search(r'diff --git a/DarwinBootPkg/Driver/AdspState.h b/DarwinBootPkg/Driver/AdspState.h\n(.*?)(?=\ndiff --git |\Z)', patch, re.S)
assert m, 'AdspState.h is not in 0006'
code = re.sub(r'//[^\n]*', '', ''.join(l[1:] for l in m.group(1).splitlines(True) if l.startswith('+') and not l.startswith('+++')))
assert 'INHERITED_DMA_WRITE' not in code and 'PAUSE' not in code, 'the ADSP read must not write or wait'
assert '0x1f4' not in code and 'mutex' not in code.lower(), 'the TCSR mutex is never touched'
# One owner of the PIL spans: no extra-RAM publisher survives 0006.
assert '"modem"' in removed and '"pil-tail"' in removed, '0006 no longer removes the 0005 modem / pil-tail allow rows'
assert not re.search(r'DarwinExtraRam|DARWIN_EXTRA', added), '0006 adds an extra-RAM publisher'
assert not any('piano-extra-ram' in l and '//' not in l and 'assert' not in l for l in added.splitlines()), '0006 reads or writes piano-extra-ram'
assert 'MEMORY_PLAN_PIL_MODEM_BASE      0x89e00000ULL' in added and 'MEMORY_PLAN_PIL_TAIL_END        0xa3400000ULL' in added
print('PASS: 0006 ADSP read constants = PianoAdsp.cpp (%d), reads only, no TCSR mutex; no extra-RAM publisher over the PIL spans' % len(pins))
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
  git apply --include=DarwinBootPkg/Driver/MemoryPlan.h --include=DarwinBootPkg/Driver/InheritedDma.h --include=DarwinBootPkg/Driver/AdspState.h \
    --include=Test/memory-plan.c --include=Test/inherited-dma.c --include=Test/inherited-dma-why.c --include=Test/clean-runs.c --include=Test/adsp-state.c \
    "$D"/firmware/patches/darwinboot/0006-*.patch
  git apply --include=DarwinBootPkg/Driver/MemoryPlan.h --include=Test/fastrpc-dma.c \
    "$D"/firmware/patches/darwinboot/0009-*.patch
fi
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/fastrpc-dma.c -o fastrpc-dma
./fastrpc-dma
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/memory-plan.c -o memory-plan
# Real reserved-memory bytes, not a vendor blob: stock vendor_boot_a sha256 99ef425b..., FDT offset 0x1b85400 (actual
# totalsize 515284), and the step3 UniXNU image sha256 5d3bc3f1..., FDT offset 0x3010c0. The minimised fixtures keep the root
# cells and every reserved-memory child; only the source's zeroed ABL-filled /memory reg becomes a 2 GiB host-test grant.
./memory-plan "$D/tooling/adt/fixtures"
# The hand-off clean list (MemoryPlanCleanRuns): the L0 window minus the firmware-owned holes minus Used, never a hole.
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/clean-runs.c -o clean-runs
./clean-runs
# The inherited-DMA reader (InheritedDma.h) over the states of the 2026-12-08 review: HWCG idle, a stop only requested.
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/inherited-dma.c -o inherited-dma
./inherited-dma
echo "PASS: inherited DMA (a page enters the VM only after its owner is proven stopped)"
# Its diagnostic record (/chosen/piano-inherited-dma-why): every gate that answers -1 and every stop verdict names itself, the
# encoded words k27 0144 decodes, and the reads, writes and pauses the same with and without the record.
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/inherited-dma-why.c -o inherited-dma-why
./inherited-dma-why | grep -v '^PASS: [a-z_]*$'
# The ADSP-state reader (AdspState.h): gate (b) of the PIL adoption, over the SMEM / AOSS / RSC states, and the finalize it feeds.
cc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined Test/adsp-state.c -o adsp-state
./adsp-state
python3 -I "$D/tooling/adt/test-memory-plan.py"
if [ "$have_checkout" = 0 ]; then
  echo "RESULT PASS (checkout-independent MemoryPlan tests)"
  exit 0
fi
python3 -I Test/test-memory-plan-adt.py
if grep -q MemoryPlanFellBack DarwinBootPkg/Driver/DarwinBoot.c; then
  python3 -I Test/test-memory-plan-allocate.py
fi
python3 -I Test/test-kernel-parser.py
python3 -I Test/test-packed-ramdisk.py
python3 -I "$D/tooling/adt/test-adt-memory-plan.py"
python3 -I "$D/tooling/adt/test-check-memory-plan.py"
echo "RESULT PASS"
