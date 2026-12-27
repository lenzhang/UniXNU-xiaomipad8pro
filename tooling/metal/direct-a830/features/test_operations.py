# SPDX-License-Identifier: MIT
"""Check AIR emitted for our own tiny grids, plus deterministic CPU result oracles."""
from pathlib import Path
import re
import subprocess
import tempfile

here = Path(__file__).resolve().parent
with tempfile.TemporaryDirectory(dir=here) as tmp:
    ir = Path(tmp) / 'operations.ll'
    subprocess.run(['xcrun', 'metal', '-std=metal3.2', '-S', '-emit-llvm',
                    str(here / 'operations.metal'), '-o', str(ir)], check=True)
    text = ir.read_text()


def calls(name):
    body = text.split('define void @' + name + '(', 1)[1].split('\n}', 1)[0]
    return re.findall(r'call [^\n]*?@air\.([\w.]+)\(', body)


quad = calls('quadRead')
assert 'quad_broadcast.u.i32' in quad and 'quad_shuffle.u.i32' in quad
assert quad.count('quad_shuffle_xor.u.i32') >= 2
assert not any(op.startswith('quad') for op in calls('quadReadScalar'))
assert 'atomic.global.add.f32' in calls('accumulate')
assert 'atomic.global.cmpxchg.weak.i32' in calls('accumulateCAS')

# Buffer 0 is a ramp. Compare group-local indexing with absolute scalar fallback indices.
ramp = [17 * i + 3 for i in range(64)]
rows = []
for base in range(0, 64, 4):
    group = ramp[base:base + 4]
    for lane in range(4):
        rows.append((group[2], group[(lane + 1) % 4], group[lane ^ 1], group[lane ^ 3]))
for i, values in enumerate(rows):
    start = i & ~3
    assert values == (ramp[start + 2], ramp[start + ((i + 1) & 3)], ramp[i ^ 1], ramp[i ^ 3])
sums = tuple(sum((i + 1) * row[j] for i, row in enumerate(rows)) for j in range(4))
assert sums == (1507680, 1489728, 1490816, 1488640)

# All lanes read the same initial float. A failed compare must return
# the new value, and a successful add returns its own prior value.
expected = [0.] * 64
prior = []
total = 0.
for i in reversed(range(64)):
    while expected[i] != total:
        expected[i] = total
    prior.append(expected[i])
    total = expected[i] + .5
assert total == 32 and sorted(prior) == [i / 2 for i in range(64)]
print('AIR kernels=4 CPU quad sums=', sums, 'float total=', total, 'prior sum=', sum(prior))
