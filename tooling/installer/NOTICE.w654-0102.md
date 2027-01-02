# W-654: fixes of yzddmr6/onepluspad-2pro-macos after v1.0.0, adapted

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. BSD-2-Clause-Patent (LICENSE.maintenance-1228), and GPL-2.0-only where a
file's header says so.

| Piano paths | Upstream revision | What was taken |
|---|---|---|
| `gpt_write.py`, `device` (`write-table`), `tests/test_gpt_write.py` | `6609bc54`, `cbbc5e1e` (`tools/installer/gpt_write.py`, `boot/installer/device`, `tests/installer/test_gpt_write.py`) | The partition table's copies are written and flushed one after the other and name each other. Ours asks the kernel for its partitions before and after (`tablet.py`), and puts the old table back the same way |
