#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise 0175's writer before and after the trace topic, without a kernel build."""
from pathlib import Path
import re
import subprocess
import tempfile

here = Path(__file__).resolve().parent
patches = here.parents[2] / 'patches/k27'
source = 'osfmk/console/serial_console.c'
base = (patches / '0175-k27-piano-panic-record.patch').read_text()
diff = base.split('+++ b/' + source + '\n')[1].split('diff --git')[0]
lines = []
for chunk in re.split(r'^@@ ', diff, flags=re.M)[1:]:
    start = int(re.search(r'\+(\d+),', chunk)[1])
    lines.extend(['\n'] * (start - 1 - len(lines)))
    lines.extend(line[1:] for line in chunk.splitlines(True)[1:] if line.startswith(('+', ' ')))

with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    src = work / source
    src.parent.mkdir(parents=True)
    src.write_text(''.join(lines))

    def exercise(flags=()):
        text = src.read_text()
        start = text.index('static volatile uint64_t *piano_panic_area;')
        end = text.index('/* The panic log, when its text is complete.', start)
        (work / 'writer.inc').write_text(text[start:end])
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', *flags, '-I', work,
                        here / 'test_piano_trace.c', '-o', work / 'test'], check=True, cwd=work)
        return subprocess.run([work / 'test'], capture_output=True, text=True, cwd=work)

    old = exercise()
    if old.returncode != 1 or 'lock owner mismatch <-' not in old.stderr:
        raise SystemExit('expected missing calls on 0175: ' + old.stderr)
    print('0175 alone: missing callers reproduced')
    topic = patches / '0196-k27-piano-panic-trace.patch'
    subprocess.run(['patch', '-p1', '-F', '0', '-i', topic], cwd=work, check=True)
    for flags in (['-O2'], ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
        result = exercise(flags)
        if result.returncode:
            raise SystemExit(result.stderr)
        print(result.stdout.strip())
