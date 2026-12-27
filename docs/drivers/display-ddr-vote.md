# Internal display DDR vote

The 120 Hz panel-on baseline in the Step 84 capture is a host request of 6,671,875 kB/s at GPU DDR table index 5. The fix targets the DDR request for Piano’s linear scanout. The matching Linux reference is the Piano firmware framebuffer OPP.

| Consumer | Linux reference function and constants | Piano before the change |
| --- | --- | --- |
| Internal 3200 × 2136 XRGB framebuffer | `sm8750-xiaomi-piano.dts` `framebuffer_opp_table` uses one `mdp0-mem` path. Average is the active frame (4 B/pixel) times refresh. Peak is the active line fetch during the line time, `width × vtotal × 4 × Hz × 120 / 100`, using `_dpu_plane_calc_bw` and `_dpu_core_perf_calc_bw` for the timing and 20% margin. SM8750’s 35-line prefill fits into the 104 + 2 lines of vertical back porch and sync. At 120 Hz the OPP requests 3,280,896 average and 4,257,792 peak kB/s. | `adreno830_board_idle_config` and `A830IdleScanoutLevel` used active pixels at 120 Hz times 2000‰. The 6,561,792 kB/s requirement was rounded up to index 5 (6,671,875), then programmed as equal X and Y via `Sm8750RpmhHostDdrRequest`. The ordinary lit path held the same floor at any refresh. |
| GPU slumber / active power levels | Stock DT `qcom,gpu-pwrlevels-2` supplies `bus-min / bus-freq / bus-max` on the same `qcom,bus-table-ddr`. The GMU table takes the nominal bus index for an active OPP and has a no-vote row. | `A830Votes` builds the HFI table using `Sm8750RpmhGmuBwRequest`. The host follow takes the acknowledged OPP’s selected bandwidth and the display floor by maximum. It carries a separate CPU fallback when CPU ICC is unavailable. |
| CPU | Stock DT `qcom,memlat` maps cluster requests onto memory and LLCC rates. `qcom,bwmon4` monitors LLCC traffic and `qcom,llcc-ddr-vote` pairs LLCC and DDR gears. The public `icc-bwmon` driver uses the measured bandwidth to select an OPP (`dev_pm_opp_find_bw_ceil` / `dev_pm_opp_find_bw_floor`). The SM8750 CPU path’s OPPs are peak-only. | `PianoCpuIcc.cpp` votes the memlat rate of each cluster’s clock (thermal.md, “The clusters’ memory vote”). Without that vote `A830FollowNeedOf` can instead raise the host floor to index 8 at the CPU threshold (default 2400 MHz) and to the configured top 800 MHz above it. |
| Shared fabric | `qcom_icc_aggregate` in `icc-rpmh.c` sums client averages and takes the largest client peak at a node. `bcm_aggregate` in `bcm-voter.c` normalizes average by bus width × channel count and peak by bus width, then scales by command-db width and unit. SH0 (LLCC) is 4 × 16 bytes and MC0 (EBI) is 4 × 4 bytes in `sm8750.c`. | `Sm8750Rpmh` composes the CPU/ADSP overlays as sum-X and max-Y over the host base word. The other hosts’ sum enters the host word (`Sm8750RpmhHostDisplayDdr`). |

| Bin 2 GPU frequency (MHz) | Stock DT min / nominal / max index | Nominal kB/s |
| --- | --- | ---: |
| 160, 222 | 2 / 2 / 2 | 2,136,718 |
| 342 | 2 / 3 / 3 | 5,285,156 |
| 389, 443, 525 | 2 / 4 / 6 | 6,074,218 |
| 607, 660 | 4 / 6 / 8 | 8,171,875 |
| 734 | 6 / 8 / 10 | 12,449,218 |
| 832, 900 | 7 / 10 / 10 | 16,500,000 |
| 967, 1050, 1100 | 11 / 11 / 11 | 18,597,656 |

The native Linux KMS path calls its margin-adjusted fetch **average** and sets its peak to the SM8750 catalog’s 800,000 kB/s `min_dram_ib`. The matching firmware-framebuffer OPP puts that same fetch calculation into **peak** and counts active-frame bytes for the average. Piano’s 60 Hz mode uses a 4620-line vertical total with the same line rate as 120 Hz (2310 lines). The OPP rule gives 1,640,448 average and 4,257,792 peak kB/s at 60 Hz.

Commit `9f69e4d6e` introduced the 2000‰ headroom when adding idle GPU votes. Its message describes “twice the … scanout” as a conservative choice above Linux’s display votes and cites no underrun, flicker, or fault that it cured. The later 144 Hz underrun during mode qualification is documented in [Piano DPU M3 bandwidth at 144 Hz](dpu-m3-bandwidth.md). That path now has its own MM0 and timing transition sequencing.

The archive `visible-1220/s4/step0/bench/C84-thermal.txt` has 23 recorded samples. S1–S22 show the host at 18,597,656 kB/s, index 11, with `reason=gpu`; S23 shows 6,671,875 kB/s, index 5, with `reason=display`. CPU ICC was ready throughout. The pre-benchmark `static-reads.txt` shows 8,171,875 kB/s, index 6, at GPU level 9. These are software requests. The capture lacks the CPU overlay’s applied request and a hardware DDR frequency measurement.

## Driver behavior and readback

PianoDpu sends its current rate to PianoA830 before a faster timing or a restart. It updates the request after a verified down-switch or rollback, and withdraws it after both internal INTF engines stop. Its inherited boot timing is 120 Hz. The existing backlight-only blanking path keeps fetching pixels and retains the vote. The panel sleep path clears its contribution when fetch stops, including during system suspend. PreSleep removes the GPU’s host base when GPU suspend runs. On resume, PianoA830 restores the GPU base and PianoDpu restores the display request for the first fetch. The CPU and ADSP overlays, the needs of storage, WLAN and the codec, and the GMU’s own firmware vote remain independent of the display’s lifetime.

Since 2026-12-27 every master states an average and a peak. X is the sum of the averages of the display, storage, PCIe (the Wi-Fi link), video and the GPU’s work, Y the largest peak. The needs of the display, storage, PCIe and video are summed by `Sm8750BandwidthVotes.h` (averages add up, the highest peak counts), storage states a peak alone, and the GPU’s peak is the bus level its GMU votes, which the host no longer repeats. The CPU overlay continues to contribute zero X and its own Y, and the clusters’ memory vote follows their clocks through PianoThermal (`thermal.md`). A higher need is sent at once, the GPU’s lower one after 64 ms, and a write that did not complete is sent again after at most 200 ms (`ddr_retry=1` until then). `machdep.piano_gpu_idle_votes_state` reports the display pair as `display_avg_kbps` and `display_peak_kbps`, the whole average as `avg_kbps` and the GPU’s part of it as `gpu_avg_kbps`. `ddr_kbps` is the host peak before the CPU and ADSP overlays. `ddr_level` is the first GPU table index that can cover that peak, a diagnostic for the software request.

| Internal mode | Display average (kB/s) | Display peak (kB/s) | Host peak index with other requests zero |
| --- | ---: | ---: | ---: |
| 120 Hz | 3,280,896 | 4,257,792 | 3 |
| 60 Hz | 1,640,448 | 4,257,792 | 3 |
| 144 Hz | 3,937,075 | 5,109,350 | 3 |
| Fetch stopped | 0 | 0 | 0 (BCM keepalive) |

For the attended check, record the host state and `machdep.piano_cpufreq_state` together while the lit desktop is quiet. On the 120 Hz mode expect `ddr_level=3 ddr_kbps=4257792 display_avg_kbps=3280896 display_peak_kbps=4257792` when the remaining host consumers are at or below the display peak. At 60 Hz expect the same peak and index with `display_avg_kbps=1640448`. Confirm that both display fields reach zero on panel stop and come back on wake.

Before and after the C84 GPU benchmark, blur animation, and video run, capture `machdep.piano_dpu_snapshot` when available, `machdep.piano_dpu_present_timing`, GPU/SoC state and fault logs. Require zero increases in INTF underruns, display and GPU faults, and latch timeouts. Match brightness, refresh, battery state and workload for before/after idle readings. Compare steady die temperature and signed `AppleSmartBattery.InstantAmperage` while unplugged. Capture the actual DDR frequency when the hardware exposes it.
