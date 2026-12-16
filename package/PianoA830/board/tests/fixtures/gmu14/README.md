# GMU 14 replay fixtures

Each file contains the captured guard records within 70 seconds before and
20 seconds after the first maximum logged zone peak. S43 and S44 are Pad 1.
S46 is Pad 2 with the copper modification. The temperatures are in deci-C
unless a different unit is given.

Columns in order

1. Emit time in microseconds since boot, and guard sequence number.
2. Raw hottest zone at the emit, logged EMA, and maximum across the window's
   eight per-zone peaks.
3. Acknowledged level, and external thermal ceiling (14 when absent).
4. Virtual skin, its validity flag, and XO temperature.
5. Board round, board period in milliseconds, MSM and quiet in milli-C,
   and the two board sample times in microseconds.

Use `test_gpu_gmu14_replay` from `board/tests` for the reduced fixtures, or pass
the output directory from `extract_gmu14_traces.py <capture-root> <output-dir>`
to replay the full captures. The capture root is `20261215-direct-first`.
