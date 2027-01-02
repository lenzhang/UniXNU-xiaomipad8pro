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

`qcom_dcvs_update_votes` takes the largest request of all its clients and the **first gear of the table that is not lower**, or the last of the
table when all are lower (fast path at `+0x164` to `+0x194`, slow path at `+0x590` to `+0x5cc` of the stock `vendor_boot` module). So with a gear
in the middle taken out its requests get the next **higher** one, and with the top gear taken out the next **lower** one. Exactly one gear is
taken out. No other kernel module of the stock images reads `dis_ddr_freq`: the GPU's votes (KGSL) do not go through this table, and Android does
not limit them.

The top gear of the firmware (`xbl_config`) is 4761.6 MHz, the same as Android's.

## What we do

* **Maintenance Linux** lets no DRAM vote fall below the one that the bootloader left, until every consumer in the device tree has a driver
  (`icc_sync_state`; `CONFIG_FW_DEVLINK_SYNC_STATE_TIMEOUT` is off), which is never so here. It reads that vote back at its start
  (`qcom_icc_bcm_get_bw`, `qcom_icc_get_bw`, used for the node `ebi`), so the DDR need not run at the top gear: one tablet stayed at 3187 MHz
  (GitHub issue #56). Since W-532 the installer reads `mem` at the start of a run and keeps away from the gear named there. When data comes out
  wrong it tests the free memory, asks for one gear less than the one that ran, and for another one while the test still finds wrong lines, never
  for a faster one (`tooling/linux-build/memory_check.py`; the always-on processor takes `{class: ddr, res: fixed, val: MHZ}` through
  `/sys/kernel/debug/qcom_aoss/ddr_frequency_mhz`, until the next start). What was asked for cannot be read back;
  `/sys/kernel/debug/qcom_stats/ddr_stats` counts the time at each gear, and the installer takes the one that grows.
* **The installer itself can be what the wrong data hits**: a page table, a pointer or an instruction. Linux then ends it with SIGILL, SIGBUS or
  SIGSEGV, codes 132, 135 and 139 (GitHub issue #56). When it starts again after one of these it asks for one gear less at once, says so, and each
  run counts as one with wrong data. That happens once for each such end, so the third one at the latest is at 2092 MHz. There it stays at that gear,
  says that the memory cannot run any slower and has to be repaired if it stops again, and waits for the user, who may still go on. Killed for
  want of memory (137) says nothing about the DDR.
* **macOS** keeps its own votes away from it since W-540, and the always-on processor leaves the faster gears out for everybody since W-613, see
  below. Host-tested only.

The LLCC is set up as in Android: all 32 rows of `sun_data` in Xiaomi's `llcc-qcom.ko` and of Linux's `sm8750_data` are the same. Linux has no
driver for its ECC errors (`CONFIG_EDAC_QCOM` is off); the installer's log has the counters after each test.

## From kB/s to a gear

A vote for the DRAM is three words to the always-on processor: the BCMs SH0 (the LLCC), MC0 (the DRAM) and ACV (an enable mask, no rate). MC0
has two fields of 14 bits, the average `x = kB/s x width / 16 x 1000 / unit` (4 channels of 4 bytes) and the peak `y = kB/s x width / 4 x
1000 / unit` (Linux `bcm-voter.c` `bcm_aggregate`, `sm8750.c` `ebi`). Measured on the tablets (`mc0_width_unit_y` in
`machdep.piano_cpufreq_state`): width 16, unit 4800000, so `y = kB/s / 1200`. The command DB gives both numbers; the driver does not assume them.

The always-on processor adds up `x` and takes the largest `y` **over all voters**, and runs the lowest gear that covers both (from Linux's
comments and Android's use; not measured). One gear is asked for in two ways:

| Gear | `y` at 4000 kB/s for each MHz (`commit_icc_freq`, our CPU clusters) | `y` at 4000/1.024 (`qcom,bus-table-ddr` of the GPU) |
| --- | --- | --- |
| 4761 | 15870 | 15498 |
| 4224 | 14080 | 13750 |
| 3686 | 12286 | 11998 |
| 3187 | 10623 | 10374 |

## How macOS keeps away from a gear (W-540)

**The installer** writes up to two words into the `args` of macOS's entry in the boot menu (`EFI/UniXNU/unixnu.toml`), as the choice
`piano-island=1` stands there (`menu_config.ddr_gears`):

| Word | From | Effect |
| --- | --- | --- |
| `piano-ddr-skip=MHZ` | Android's mark in `mem` | this one gear is left out, as in Android: the next higher one, for the top gear the next lower one |
| `piano-ddr-max=MHZ` | the gear at which the memory test of the installation settled (where no gear was right, the one with the fewest wrong lines), or the one it went to after an end by wrong data; not for the top one | every gear above is left out |

Without a mark and without wrong data there is no word, and the menu is the same byte for byte. An installation that keeps the ESP and an update
keep the words of an earlier run; a new mark replaces the old one, and of two limits the lower one stays. They stay on the line and never move
into the device tree, where the next update would not find them (`tooling/adt/boot_args.py` `KEEP`). A mark that names no gear of the table is
ignored with one line in the installer's log, and the kernel ignores such a number too.

**An installation that is not finished** leaves the gear its memory test settled at on the ESP, in MHz in `EFI/UniXNU/Installer/ddr-gear.txt`
beside the state and the log (`tablet.py` `GEAR`). The next run reads it before it begins, asks for that gear at once and hands it on to macOS,
also when no data goes wrong any more (`memory_check.begin`). Without the file nothing changes; a number that is no gear of the table is ignored
with one line in the log. It is removed when an installation or update is finished: macOS's own entry has the limit then. It is not among the
kept downloads, as their filesystem is mounted only while macOS is assembled, and made anew when its check finds a fault. The file is written
with the log: right after the test, or, where the ESP may not be mounted then (it holds downloads of its own), when the run ends with an error.

**The drivers**: every voter tells the one RPMh engine before its first vote (`package/include/PianoDdrGears.h`), and the engine changes the
word for MC0 in the two places where it makes one (`Sm8750Rpmh.c` `ddr_word`):

* the word of the application processor, after all its parts are merged: the CPU clusters, the DRAM lease (`piano_dram_hold_ms`), the GPU
  driver's host vote with the display, storage, Wi-Fi and video, the CDSP's sessions and the ADSP's start, which both ask for all there is;
* the GMU's table of bus levels, which the GPU votes by itself. Its level 11 then has the word of 4224 MHz.

While a gear is left out the word has one number only, the larger of average and peak, as its peak. Averages of several voters that each fit could
otherwise add up to the gear that is left out. SH0 and ACV stay as they were. The GMU gets no average of its own (AB) either.

`machdep.piano_cpufreq_state` has `ddr_skip_mhz=` and `ddr_max_mhz=`, the limits in effect (0: none); a problem report carries it and
`kern.bootargs`. The fields `want_kBps`, `applied_kBps` and `mc0_width_unit_y` there are what the clusters ask for, before the limit. The kernel log
has one line, `PianoThermal: DDR gears left out: ...`, when a word is on the line. `piano-dpu-clkread=1` ([dpu-clkread.md](dpu-clkread.md)) reads
the MC0 word that was really sent.

These are limits on our own words only. Two things they do not reach: the other processors, which have words of their own (the modem, the ADSP's,
the CDSP's and the SoCCP's firmware), of which the always-on processor takes the largest; and the time before our first vote.

## The limit of the always-on processor itself (W-613)

GitHub issue #58: at 3187 MHz that tablet reads 1286 wrong lines in 12 rounds of 20 GiB, at 2092 MHz none in 680 GiB (issue #56, held with the
Linux message below). Its macOS started with `piano-ddr-max=2092` and ended twice, after 32 and 35 s, in two functions that follow pointers in
page tables and in the list of free pages.

**Before our first vote** the DRAM runs at the gear that the boot firmware voted for. XBL starts it at 2092 MHz (`ddr_boot_freq` in `xbl_config`
of OS3.0.303); a later stage asks for more, as the maintenance Linux ran at 3187 MHz on that tablet without asking for it. So the kernel, the
trust caches, the page tables and the record of each page of memory were written at the gear that loses writes, and our drivers voted for less
only after that, within the first 2 s of the kernel. That this is what ended macOS there is likely, not proved.

**What the always-on processor takes** (the handler in `aop.mbn`, `{class: ddr, res: R, val: MHZ}`; OS3.0.303, and the same instructions in
OS4.0.4, 4.0.5 and 4.0.6):

| `R` | What it does |
| --- | --- |
| `capped` | switches every gear above MHZ off in its own table, **whoever votes**; below it the DRAM goes up and down as before |
| `fixed` | the same, and MHZ is the lowest gear too: what Linux's `ddr_frequency_mhz` sends. The DRAM never goes slower, which costs battery |
| `floor` | only the lowest gear |

MHZ means the slowest gear that is not below it. Each of these messages (and `pair`, a fourth one) takes back the one before, `val: 0` takes the
limit back altogether, and nothing else in that firmware does: it holds through a sleep, until the SoC is reset. Every other message of class `ddr`
leaves it alone: `action: freqsync` adds up the times, `res: drvs_ddr_votes` writes down the votes, and an unknown one does nothing. The handlers of
OS3.0.303 and OS4.0.5, run on a computer with a limit set, wrote to no gear for any of the three.

That a limit beats a higher vote was measured on the tablet of #58 with `fixed`, under Linux's standing vote for 3187 MHz; `capped` goes through the
same lines of the firmware, but no tablet has run it yet.

**DarwinBoot** sends `capped` with the number of `piano-ddr-max` as soon as it knows the line, before it opens the kernel's file
([PianoDdrHold.h](../../firmware/memory/PianoDdrHold.h), [0019](../../firmware/patches/darwinboot/0019-DarwinBoot-the-DRAM-stays-below-a-tablets-bad-gear.patch)).
Without that word it maps, reads and sends nothing. No start fails for it: when nobody answers, `DARWINBOOT: DDR limited to ...` in the
firmware's log has the error, and macOS starts as before. What ran before it, XBL, UEFI and the boot menu, was still loaded at the faster gear.

The drivers' own limit stays: `piano-ddr-skip` takes out one gear in the middle, which the always-on processor has no message for, and the same few
lines keep our votes right when the message was not taken.

**Reading it**: `sudo sysctl -n machdep.piano_ddr_gears` (PianoPower, `DdrStats.h`) has the time at each gear since the start, in the last fifth of a
second too (`now_ms`), and the vote of every processor; voter 2 is macOS. It asks the always-on processor only when it is read. With a limit no gear
above it may have a `now_ms`; their `total_ms` is from before DarwinBoot.

Not proved: that this tablet carries the mark, or that a lower gear cures it. The log of its next run says both.
