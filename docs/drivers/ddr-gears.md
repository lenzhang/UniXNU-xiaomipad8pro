# DDR gears: a tablet whose memory fails at one of them

One 24 GB tablet loses single writes of 64 bytes in our maintenance Linux, about one in each GB at the worst, at other places each time
(report eeeddc1f, W-532). This page has what Android does against that and we do not.

## What Android does (read in the binaries and files of OS4.0.5.0.XPYCNXM and OS3.0.303)

| Part | What it does |
| --- | --- |
| `/vendor/etc/init/ddr_freq.rc` | `/vendor/bin/ddr_freq --w /data/mqsas/cloud` when `persist.sys.stability.ddr_freq_enable` becomes 1, `--s` when it becomes 0: Xiaomi's stability service can switch it for one tablet. |
| partition `mem` (LUN 0, entry 30, 4 MiB) | holds the text `ddr_freq=` and 8 characters: one gear in kHz. |
| ABL | reads the first 4096 bytes of `mem` and hands the number on as `/memory`, property `dis_ddr_freq` (u64, 0 without the text). |
| `qcom-dcvs.ko` | takes the gear of that number out of `ddr-freq-table` (`ddr_freq:%llu have been remove`); the gears are 547, 1353, 1555, 1708, 2092, 2736, 3187, 3686, 4224 and 4761 MHz. |
| `/vendor/etc/init/ddr_training.rc` | on request, writes zeros over the partition `ddr` (LUN 3, entry 3), which makes XBL train the DDR again at the next start. ABL has a test of it for the factory (`ddr_retraining`). |
| `bwmon`, `memlat` | raise the DDR with the load. The top gear is used for the time a load needs it. |

The top gear of the firmware (`xbl_config`) is 4761.6 MHz, the same as Android's.

## What we do

* **Maintenance Linux** holds every interconnect vote at the maximum until every consumer in the device tree has a driver
  (`icc_sync_state`; `CONFIG_FW_DEVLINK_SYNC_STATE_TIMEOUT` is off). That is never so here, and the DDR stays at the top gear. Since W-532 the
  installer reads `mem` at the start of a run and keeps away from the gear named there. When data comes out wrong it tests the free memory,
  asks for one gear less, and for another one while the test still finds wrong lines
  (`tooling/linux-build/memory_check.py`; the always-on processor takes `{class: ddr, res: fixed, val: MHZ}` through
  `/sys/kernel/debug/qcom_aoss/ddr_frequency_mhz`, until the next start). `/sys/kernel/debug/qcom_stats/ddr_stats` says which gear really ran.
* **macOS** votes up to 4761 MHz under load (`Sm8750ClusterMemoryKbps`, the GPU's bus table) and does not know `dis_ddr_freq`: **open**. On a
  tablet with the mark it uses the gear that Android avoids.

The LLCC is set up as in Android: all 32 rows of `sun_data` in Xiaomi's `llcc-qcom.ko` and of Linux's `sm8750_data` are the same. Linux has no
driver for its ECC errors (`CONFIG_EDAC_QCOM` is off); the installer's log has the counters after each test.

Not proved: that this tablet carries the mark, or that a lower gear cures it. The log of its next run says both.
