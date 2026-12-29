# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Grade the video-arena-kva read-back row (tooling/regress/checks.tsv) with the read-back suite's own grader, against the
arena lines the pads printed and the forms the row must refuse. No tablet: the row itself is what runs there."""
import importlib.util
from pathlib import Path

root = Path(__file__).resolve().parents[3]
spec = importlib.util.spec_from_file_location('run_regress', root / 'tooling/regress/run-regress.py')
regress = importlib.util.module_from_spec(spec)
spec.loader.exec_module(regress)
checks = root / 'tooling/regress/checks.tsv'
row = next(check for check in regress.load_checks(checks) if check.id == 'video-arena-kva')
assert 'log show' in row.command and row.owner_free, 'the row reads the boot log unattended'

PREFIX = '2026-12-11 18:49:19.464 Df kernel.development[0:55cf] (PianoVideo) PianoVideo: '
# As the two pads printed them on 2026-12-11: pad2's Step 3.6.18 boot (decode beside the VT encoder) and pad1's
# direct 4K decoder. The host's own form is the one arenaAlloc was read from.
PAD2 = PREFIX + ('session arena reused bytes 322961408 pages 78848 pa-runs 21530 alloc-us 63270 '
                 'kernel-va-bytes 100270080 views 8')
PAD1 = PREFIX + ('session arena allocated bytes 505987072 pages 123532 pa-runs 12491 alloc-us 169503 '
                 'kernel-va-bytes 28311552 views 4')
HOST = PREFIX + ('session arena allocated bytes 717225984 pages 175104 pa-runs 175104 alloc-us 183442 '
                 'kernel-va-bytes 14155776 views 4')
REFUSED = PREFIX + 'session arena allocation refused bytes 717225984'

healthy = {
    'the VT encoder on pad2 (views 8)': PAD2,
    'the direct decoder on pad1 (views 4)': PAD1,
    "the host's form (views 4)": HOST,
    'decode and encode on one boot': PAD1 + '\n' + PAD2,
    # 4096x2160 10-bit HEVC: the largest 8-view layout the VT stage admits.
    'the largest encoder layout admitted': PREFIX + ('session arena reused bytes 400000000 pages 97656 pa-runs 1 '
                                                     'alloc-us 1 kernel-va-bytes 160432128 views 8'),
}
# A fresh idle cold boot (pad1 batches B/C/D): the aerial extension is up but has decoded nothing yet, so the boot has no
# session arena line. Both pads classify it the same way: nothing to count, SKIP (no per-unit waiver).
idle = {
    'an idle boot with no arena line': '',
    'an idle boot whose log show prints its filter header': ('Filtering the log data using "eventMessage CONTAINS '
                                                            '"PianoVideo: session arena ""\nTimestamp               '
                                                            'Ty Process[PID:TID]\n'),
}
broken = {
    "the row's first guess, views 2": HOST.replace('views 4', 'views 2'),
    'views leaked across a reused arena': PAD1 + '\n' + PAD2.replace('views 8', 'views 12'),
    'a view dropped': PAD2.replace('views 8', 'views 7'),
    'the third concurrent 4K arena refused': HOST.replace(' kernel-va-bytes 14155776 views 4', '') + '\n' + REFUSED,
    'the old form with no kernel-va-bytes at all': PREFIX + 'session arena allocated bytes 717225984 pages 175104 '
                                                              'pa-runs 175104 alloc-us 183442',
    'a refusal alone (no arena line)': REFUSED,
    'a refusal beside a healthy line': PAD2 + '\n' + REFUSED,
    'the arena itself held in kernel VA': PAD2.replace('kernel-va-bytes 100270080', 'kernel-va-bytes 322961408'),
    'four views over 32 MiB': HOST.replace('kernel-va-bytes 14155776', 'kernel-va-bytes 33000000'),
}
for name, text in healthy.items():
    status, detail = regress.grade(row, text, 0)
    assert status == 'PASS', (name, status, detail)
for name, text in idle.items():
    status, detail = regress.grade(row, text, 0)
    assert status == 'SKIP', (name, status, detail)
for name, text in broken.items():
    status, detail = regress.grade(row, text, 0)
    assert status == 'FAIL', (name, status, detail)
# The count clause names what it saw when no healthy line is there, as the regress table quotes it.
assert "'n >= 1' is false" in regress.grade(row, broken['the third concurrent 4K arena refused'], 0)[1]
assert "'n >= 1' is false" in regress.grade(row, broken['a refusal alone (no arena line)'], 0)[1]
assert 'kernel-va-bytes 14155776 views 4' in row.known_positive
assert 'CONTAINS "PianoVideo: session arena "' in row.command, 'reused lines are judged too'
assert [clause.kind for clause in row.rule] == ['skip unless', 'count', 'nore', 'nore', 'nore', 'nore'], row.expected
print(f'arena row PASS: views 4 and views 8 accepted ({len(healthy)} prints), {len(idle)} idle boots skipped, {len(broken)} refused')
