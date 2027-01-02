# Thermal and CPU frequency: TSENS, protection, SCMI performance: PianoThermal

## Daily status (2026-11-27)

- **Installed v13.1y12u.** High Power is the daily default. The Android-aligned CPU and GPU frequency curves and thermal
  limits were verified on installed v13.1y12l on November 26, with the GPU table up to 1100 MHz. The v13.1y12u install and reboot
  verified the 80/75% charge hold and Charge Pump OFF (`CPControl=2`, no `machdep.piano_power_cp_arm`).
  [Daily install](../results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [November 26 install results](../results-2026-11-26.md#install)
- **Board temperatures.** PianoThermal supplies PianoPower with readings from **11 PMIC ADC thermistors**, including battery,
  charger and connector temperatures. All 11 channels were verified on the tablet by November 13.
  [Hardware backlog, B6](../BACKLOG-hardware.md#2-backlog-b1b15)
- **Energy Modes.** Low Power, Automatic and High Power set via `pmset` reached the power and thermal policy on installed
  v13.1y12l on November 26. The recorded v13.1y12u 5 V check exercised High Power → Low Power → High Power. The System
  Settings picker still needs live verification on both power sources.
  [5 V charging and Low Power results](../results-2026-11-27.md#live-5-v-usb-c-charging-and-low-power-check) · [Hardware backlog, B5](../BACKLOG-hardware.md#2-backlog-b1b15)

## Sensor faults

- A CPU cluster needs a fresh, plausible TSENS reading from every zone in its cooling map. A missing zone selects the
  cluster's slowest level. The normal recovery timer starts when the complete set reads below the release threshold.
  Only new TSENS polls advance the CPU ladder. Wake restarts the cooldown dwell and the critical confirmation interval.
  At `piano-thermal=2`, incomplete TSENS coverage holds the configured passive GPU ceiling even when the remaining zones
  read cool. A fault alone never triggers critical shutdown.
- ADC sample age includes time spent suspended. The charging API and CPU skin policy retain their three-period freshness
  window, and the GPU APIs retain two periods. Only fresh, plausible, enabled channels count. Virtual skin requires all
  inputs except when a fresh GPIO readback confirms the DSP owns the charger channel. The charger conversion requires
  matching high-impedance readbacks before and after it. ADC publishes each completed round ahead of diagnostic output.
- With CPU skin protection enabled, a fault uses the lowest existing skin steps, 748.8 and 1017.6 MHz, across Energy Modes.
  CPU bursts and launch/input boosts require a valid skin reading. The GPU skin guard caps at 734 MHz or its previous
  lower limit during a skin or XO fault, including a docked/mobile table change. The full-OPP guard refreshes the ADC
  validity masks on every guard round. A legacy macOS GPU thermal policy also holds its existing lower cap during an
  incomplete TSENS poll.

## B5 Energy Mode verification

PianoPower publishes `ExternalConnected` through `IOPMPowerSource`. powerd owns the selected Energy Mode per source and posts
`com.apple.system.lowpowermode` and `com.apple.system.highpowermode`. The policy agent checks that the two flags are stable
across consecutive reads and commits them together through `machdep.piano_policy_energy`. PianoPolicy sends
`piano-thermal-profile` to PianoThermal and writes GPU ceiling slot 1 in PianoA830.
IOPMrootDomain carries system power notifications. The selected mode reaches the drivers through the agent.
[Energy Mode plumbing](../policy.md#12-energy-mode-the-applesmc-stand-in-step-e1-2026-11-22) · [System power contract](../power.md) · [CPU and GPU ceilings](gpu-dvfs-thermal.md#energy-mode-transitions-and-the-budget-actually-enforced)

The expected readback below applies on AC and battery with the daily profile rule (`piano-policy-profile=2`) and full CPU OPP table.

| System Settings | `pmset` `powermode` | LPM / HPM | CPU profile and scene | GPU slot 1 |
| --- | ---: | --- | --- | --- |
| Low Power | 1 | 1 / 0 | 1, Power Saver with the normal skin table | 342 MHz |
| Automatic | 0 | 0 / 0 | 2, Balanced with the normal skin table | Cleared |
| High Power | 2 | 0 / 1 | 3, nolimits skin scene | Cleared |

- The CPU host tests cover all six directed transitions on both sources at cool, warm, hot and stale skin inputs. Low Power and
  Automatic share normal-scene hysteresis. The High Power table monitors its 51/50 °C band even while another scene is selected.
  A latched High Power skin step blocks boosts until its clear threshold. Mode changes also preserve the separate 95/87 °C die
  ladder. Low Power wins when both mode flags are set.
  [Thermal host tests](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp)
- The GPU host tests cross both power sources with both the docked and mobile skin tables. Entering High Power preserves GPU
  hysteresis and the lower stale-ADC cap. A 160 MHz PianoThermal slot wins over the 342 MHz Low Power slot. Clearing the passive
  slot leaves the Low Power slot or the GPU skin guard in force, according to the selected mode.
  [GPU host tests](../../package/PianoA830/board/tests/test_gpu_dvfs_thermal.cpp)
- The battery mapping fixture checks source reporting on dock and undock with positive, idle and negative pack current. The mock
  picker verifies active `pmset -g` reporting, both saved `pmset -g custom` preferences, the notification and driver readbacks,
  thermal ceiling precedence, and preference restoration through the unattended workflow.
  [Power source host tests](../../package/PianoPower/tests/battery_host.cpp) · [Picker host tests](../../tooling/native/piano-gui-checks/tests/test_energy_picker.py)

### B5/B6 host audit (2026-11-28)

- Separate flag writes and reads could expose an intermediate Energy Mode. Malformed notification values could also be
  interpreted as Automatic, and a transient read or write failure could leave the driver stale. The agent checks the two
  values, retries failed synchronization, and reconciles after subscribing and on source changes. The individual sysctls
  remain available for diagnostics and older builds. PianoPolicy atomically claims the retained power-source and keyboard
  service pointers when publication callbacks overlap. The daily setting stays High Power. The `pmset` defaults job manages
  sleep and display timers, with powerd retaining both saved Energy Mode preferences. [Power mode contract](../policy.md#12-energy-mode-the-applesmc-stand-in-step-e1-2026-11-22)
- The CPU driver previously reset skin hysteresis on a scene change and could use a cached cool poll to release a die step.
  Scene histories now persist, and a firmware level readback above the effective cap triggers a corrective request. Repeated
  SCMI refusals back off ordinary changes for one second after 20 consecutive refusals or a transport failure. A successful
  level request clears the streak. Both clusters' ceiling requests have priority during recovery, including an unacknowledged
  increase that could have taken effect. Boot-boost thermal steps and report-mode restoration use the current ceiling. A
  confirmed shutdown requests both CPU minima before halting. The full table samples battery capacity when it takes effect,
  on wake, and when the measured source changes with the Android-reference ceiling armed. Bursts can expire or close at the
  skin threshold between load decisions. The first post-wake CPU load sample starts a new window.
  [Thermal regression fixture](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp)
- GPU votes can see a switchover between the external slot and an internal guard cap. HFI and wake read both limits together,
  and a critical park requested before DCVS startup remains in force after startup. Legacy TSENS faults and stale full-OPP
  ADC inputs keep conservative caps. A vote timestamp that precedes a concurrently published heartbeat does not falsely expire
  the newer heartbeat, and each guard round releases its IOKit matching dictionary. The 160 MHz passive slot beats the 342 MHz
  Low Power slot when active, and clearing either slot preserves the other votes and the internal guard.
  [GPU regression fixture](../../package/PianoA830/board/tests/test_gpu_dvfs_thermal.cpp)
- The charging policy now accepts the PMIC ADC's full plausible range of −40–125 °C. Previously a valid battery sample
  at 90 °C or higher could be discarded while a cool pack gauge still counted. The battery NTC's hot, cold, current and
  warm-float limits require a fresh NTC release. Connector and charger holds also apply to charge-pump admission and exit. Shutdown
  preserves charging thermal stops and caps during the 5 V handoff. The existing 80/75% hold and daily Charge Pump OFF setting
  still apply. The buck retains its existing lower-current fallback when an
  optional board sensor is unavailable. [Charging regression fixture](../../package/PianoPower/tests/policy_host.cpp)
- Critical confirmation still requires at least two fresh readings spanning 1 s at or above the configured threshold.
  An unobserved interval longer than the greater of 100 ms and twice the fast poll period restarts confirmation. The
  critical-state GPU park and CPU minimum requests precede the optional halt. The GPU park remains latched for the boot.
  For log-only operation, a complete fresh TSENS set below the clear point is required for state recovery.

The host matrices exercised 6,750 CPU cases and 864 GPU cases with ASan, UBSan and compiler warnings treated as errors.
The CPU fixture includes a simultaneous mode change, critical confirmation and ADC/TSENS timeout on each power source.
The host arm64e kexts linked against the macOS 27.3 collection, with no unresolved imports or driver vtable mismatches.
[CPU matrix](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp) · [GPU matrix](../../package/PianoA830/board/tests/test_gpu_dvfs_thermal.cpp)

### Unattended and hands-on checks

1. Record `pmset -g batt`, `pmset -g`, and both saved modes from `pmset -g custom`. Confirm the daily charge hold is 80/75%
   and Charge Pump is OFF. Keep the power source steady for each pass, including on AC when the battery is idle or discharging.
2. For the command-line pass, use `sudo pmset -c powermode <mode>` on AC or `sudo pmset -b powermode <mode>` on battery.
   Check the readbacks below after each change. For the unattended GUI pass, use the opt-in `gui-energy-picker` action with
   the installed desktop and Accessibility prerequisites. It checks propagation within 15 seconds, then checks fresh readbacks
   after restoring both saved preferences. [Unattended picker procedure](../tools/gui-checks.md#battery-energy-mode-picker)
3. For the hands-on pass, open **System Settings → Battery**, open the picker for the active source and select **Low Power**,
   **Automatic** and **High Power**, starting with a mode other than the current one. Verify `pmset -g` under `Currently in use`,
   that only the active source's saved preference changes, and that both `notifyutil -g` mode states and the matching
   `machdep.piano_policy_lpm` / `machdep.piano_policy_hpm` values match the table. Check `machdep.piano_cpufreq_state` for the
   CPU profile and compare the written slot in `machdep.piano_policy` with the cap in `machdep.piano_gpu_state`. A lower thermal
   cap is valid in every mode.
4. Restore and verify the original preferences on AC and battery, quit System Settings, and repeat on the other source. Record
   the picker result for each source. The host audit leaves the installed picker result pending.

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time.

Status: code, 2026-11-11. `package/PianoThermal` is built, host-tested (`thermal_host: all passed`; the sensor map checked against
the DT: 47 sensors) and linked into the native KC (kernel 0059: `com.unixnu.driver.PianoThermal: linked, ... 374 pointers`, none
from outside this repository), inert without `piano-thermal` / `piano-cpufreq`; **`piano-thermal=1 piano-cpufreq=3` ran on the
tablet 2026-11-12 in the thermal probes `ram-pol-observe` and `ram-pol-suspend` (§8 item 8)**; the level 2 protection steps and the
sleep hooks have not run. Template: `README.md`. B6, the eleven
PMIC board thermistors (battery, charger, connectors, skin, ...) and `piano_thermal_board_temps()` for charging safety: §12
(`piano-thermal-adc=1`, host-tested, linked; **ran on the tablet 2026-11-12**, §12.10; all 11 channels by 2026-11-13, [results-2026-11-13.md](../results-2026-11-13.md)). 2026-11-11 (host-tested, linked, not run): PianoPolicy's
`"piano-thermal-profile"` (§5, `docs/policy.md` §5.2) and the power-tree join for system sleep (§5, `docs/power.md` §4).
2026-11-11 (host-tested, linked, not run): the TSENS upper/lower threshold interrupts behind `piano-thermal-irq=1` (§13; default
off; native SPI delivery under Gunyah unproven, the batched test §13.8 settles it). 2026-12-01 (K11 audit rank 8): the path is
**default on** — on unless `piano-thermal-irq=0` (§13); it ran on the tablets with a fixed window (85 / 70 C). 2026-12-23: a window
per sensor from its own consumers' trips, no thermal timer at rest but a 5 s sweep, the load as an event of the scheduler (§13; host
tests only so far).


### 1. Purpose and gate

The native system had no temperature readout and no CPU frequency control. The GPU login screen already reached 57 C (PianoA830's own
reading; its DCVS holds 160 MHz from 70 C), the tablet is used daily in a charging stand, and the battery drains fast. PianoThermal
gives (a) the SoC's temperatures on the console and in the IORegistry, (b) a conservative protection policy, (c) the CPU clusters'
performance level over SCMI, a fixed "battery" level for an A/B test against the battery current, and a load-based governor with
Ubuntu's power-profile caps. Gates daily use and any session long enough to heat the SoC (plan R4); battery life (open question 1).

### 2. Hardware facts

Sources: DT = `out/inputs/piano-boot.dtb` (Ubuntu's running DT); UH = `docs/ubuntu-history/device.md` §2.6, §2.7, §3.4; TSV2 = Linux
`drivers/thermal/qcom/tsens-v2.c`, CPUCP = Linux `drivers/mailbox/qcom-cpucp-mbox.c` (Ubuntu's tree; GPL, as the specification
only); SCMI = Arm DEN0056; A830 = Adreno830 `Sm8750Tsens` (13T, SM8750); K90 = the REDMI K90 XNU port's `annibale_cpufreq.c`
(SM8750); pins in `package/PianoThermal/UPSTREAM`.

| Item | Value | Source | State |
|---|---|---|---|
| TSENS | four `qcom,sm8750-tsens` / `qcom,tsens-v2`: TM `0xc228000`/`0xc229000`/`0xc22a000`/`0xc22b000`, SROT `0xc222000`..`0xc225000` (0x1000 each), 15/7/16/9 sensors, IRQs "uplow" SPI 771-774 / "critical" SPI 484-487 (level high, the GIC; uplow when the path is live — on unless `piano-thermal-irq=0` (§13); critical never) | DT | verified (`check-tsens-irq.py`) |
| Sensor map | tsens0: aoss0, cpu-0-{0..5}-{0,1} (1..12), cpuss-0-{0,1}; tsens1: aoss1, cpu-1-{0,1}-{0,1} (1..4), cpuss-1-{0,1}; tsens2: aoss2, gpuss0-7 (1..8), modem0-3, camera0-1, video; tsens3: aoss3, nsphvx0-2, nsphmx0-3, ddr. Cooling maps: cpu-0-* → cpu0's policy, cpu-1-* → cpu6's, gpuss* → the GPU | DT thermal-zones | verified (`check-thermal-map.py`) |
| Stock trips | the nine CPU hotspots (cpu-0-0-0, cpu-0-2-\*, cpu-0-4-\*, cpu-1-\*) passive 105 C / 5 C (polling 10 ms while passive), the seven others cpu-0-* 118 C / 8 C; hot 120, critical 125; gpuss* passive 105, critical 125; others hot 120, critical 125; PMIC temp-alarms passive 95, hot 115 | DT, UH | verified |
| Stock Android trips | stock DT (android-ref `05-live.dtb`, GKI 6.6, step_wise): the same nine CPU zones and gpuss0-7 **95 C passive** (CPU 8 C, GPU 5 C hysteresis, 4 ms passive polling) bound to the cluster cpufreq / GPU cooling devices over all states; the 105 C (thermal-HAL) and 135 C (thermal-engine) nodes have no kernel cooling binding; 118 C / 8 C core pause on the seven others, 120 C / 10 C pause, 125 C hot | stock DT | read from the archived DTB (smooth-1220 round 7) |
| Heating | one prime-core load: a zone 34.5 → 91 C in 0.26 s (~200 C/s); stock (4.32 GHz) holds these zones at a median 102.4 C, never above 105.5 C | UH | measured on Ubuntu |
| Readout | TM_Sn_STATUS `0xa0+4n`: [11:0] signed deci-C, VALID bit 21 (MIN..MAX status 16-20); thresholds `0x20+4n` (lower [11:0], upper [23:12]), critical `0x60+4n`; TRDY `0xe4`; SROT HW_VER `0x0`, CTRL `0x4` (EN bit 0, SENSOR_EN [18:3], temperature format bit 21) | TSV2 | status word verified on SM8750 (A830, K90); SROT/thresholds inferred |
| Access | Ubuntu's tsens driver reads both ranges at EL1 under the same Gunyah stage 2 | DT, UH | inferred |
| Board NTCs | 11 `generic-adc-thermal` sensors on the PMK8550 ADC5 gen3 (xo, msm, flash, wifi, display, backlight, conn2, battery, conn, quiet, charger1), monitoring only on Ubuntu | DT, UH | verified; read by B6 with `piano-thermal-adc=1` (§12: a conversion is a write to the ADC's SDAM) |
| CPU clusters | cpu0-5 (MPIDR Aff1 0..5, `E`), cpu6-7 (Aff2 1, `P`); `power-domains` "perf" = SCMI perf domain 0 / 1; no `qcom,cpufreq-hw` node, no CPU OPP table (the levels come from the firmware) | DT, `dts/piano.dts` | verified |
| SCMI | `arm,scmi`, `protocol@13` (perf); `mboxes` CPUCP channel 0 (tx), 2 (rx); `shmem` `0x17b4e000` + `0x200` (tx), `+0x200` (rx) | DT | verified |
| CPUCP mailbox | `qcom,sm8750-cpucp-mbox`: reg 0 rx `0x16430000`, reg 1 tx `0x17830000`; doorbell = tx + `0x100 + 8*ch + 4` = `0x17830104` (any value); rx slot i = `0x100 + 8*i`, read only (18.12) | DT, CPUCP | verified (source); hardware-verified on K90 |
| SCMI fast channel | the CPUCP's `DESCRIBE_FASTCHANNEL` names the LEVEL_SET channel at `0x17842040` (perf domain 0) / `0x17842144` (domain 1) on pad1, a 4 KiB DCVS page (`0x17842000`+`0x1000`) that no DT of this SoC names and Linux `arm_scmi` maps unconditionally; PianoThermal maps a described channel or doorbell only inside the SCMI SRAM, the CPUCP tx range, or exactly that page, and stays on the mailbox `LEVEL_SET` for anything else | CPUCP (pad1 2026-12-08), Linux `drivers/firmware/arm_scmi/driver.c` | addresses seen on pad1 (the `fast-channel refused` lines); **needs-boot**: `cpufreq: domain N: SCMI fast-channel active` |
| Levels | K90: perf 4.0 with level indexing, "NCC0" 16 levels 384-3532.8 MHz, "NCC1" 16 levels 1017.6-4320 MHz, sustained 4089.6 MHz (above it: boost); Ubuntu's minima 384 / 1017.6 MHz | K90, UH | **needs-boot** on piano (`piano-cpufreq=1` logs them and the level the boot stages left) |
| Profiles | Ubuntu (schedutil): Power Saver cpu0-5 ≤ 1785.6, cpu6-7 ≤ 1958.4 MHz, GPU ≤ 342; Balanced 3532.8 / 4089.6 MHz (boost off), GPU ≤ 1100; Performance 3532.8 / 4320 (boost) | UH | verified (Ubuntu, on the device) |
| Votes | none: TSENS is always-on; SCMI perf is the CPUCP's; PianoThermal takes no GCC/RPMh lock | | verified (code) |

### 3. Ubuntu as the specification

`tsens-v2.c` + `tsens.c` (`get_temp_tsens_valid`: VALID retry, `tsens_hw_to_mC`: sign-extend 12 bits, x100 for v2), the zones'
step_wise governor (one cooling step per polling interval at/over the trip, back under trip - hysteresis); `qcom-spmi-adc5-gen3.c`
+ `qcom-vadc-common.c` for the NTCs (B6, §12: the conversion protocol and the codes; the curve is derived, not taken);
`scmi-cpufreq.c`, `arm_scmi/perf.c` and `shmem.c` for the perf domains (DESCRIBE_LEVELS paging, level indexing, polled transfers,
levels above sustained = boost); `qcom-cpucp-mbox.c` for the doorbell; TuneD profiles for the caps (§2).

### 4. UniXNU template to build on

No UniXNU kext reads TSENS or drives SCMI for piano. Taken (facts, no code): A830's status decode (PianoA830 uses it for the GPU
sensors), K90's SCMI addresses and polled transport on the same SoC, UniXNU-sheng `CpuFreqProbe.cpp`'s mode ladder and governor
shape (SM8550 EPSS: not piano's registers). PianoThermal is new code (GPL-2.0-or-later), portable parts host-tested: `Tsens.h`
(map, decode, poll), `Policy.h` (state machine), `Cluster.h` (a cluster against its trips), `Scmi.h` (transport, perf codec),
`Governor.h` (fixed/governor/thermal limit).

### 5. IOKit family / ABI

`PianoThermal : IOService` on `IOPlatformExpertDevice` (personality in `tooling/k27/kext/PianoThermal.json`), one kernel thread.
Properties: `TemperaturesDeciC` (dict: cpu0/cpu1/gpu/nsp hottest), `SensorsDeciC` (data: int16 [4][16], -32768 = no reading),
`ThermalState`, `PeakDeciC`, `CpuFreq` (cluster0/1 MHz), `piano-thermal`, `piano-cpufreq`. GPU: on an incomplete TSENS poll, or a
passive trip of a zone that is neither cpu-* nor gpuss-*, `callPlatformFunction("piano-gpu-ceiling", khz)` on PianoA830's registered
service (reversible, cleared below passive; no link dependency; §10.5, in PianoA830 since 2026-11-11); a CPU-zone trip steps only its
cluster's ladder (below), a gpuss trip is guarded by PianoA830's own stepped path, and at critical or without a reversible ceiling PianoA830's exported
`adreno830_dcvs_park()` (lowest level and bus for the rest of the boot); `adreno830_thermal_state()` (read). All are no-ops while
PianoA830 is inert. The GPU's own caps stay PianoA830's (its default 342 MHz = Power Saver's GPU maximum). Not used, on purpose: IOPMrootDomain's `kIOPMOverTemp` (an emergency *sleep*: no sleep natively),
`systemPowerEventOccurred(kIOPMThermalLevelWarningKey)` (the root domain's thermal warning, which makes it prefer sleep and treat full
wake as unsustainable), `shutdownSystem()` (kIOReturnUnsupported in k27); macOS thermal pressure is a userspace notification: no
clean KPI. The shutdown is the kernel's own halt path `reboot_kernel(RB_HALT)`: processes signalled, disks synced and unmounted,
IOKit's shutdown notifications (IOPMrootDomain `handlePlatformHaltRestart`), PSCI SYSTEM_OFF (k27 0053).
CPU load: XNU's per-processor active time from `processor_info(cpu_to_processor(i), PROCESSOR_CPU_LOAD_INFO)` (recount with USER and
SYSTEM independently truncated to 1/hz s ticks, NICE zero on k27; `cpu_ticks[USER] + [SYSTEM] + [NICE]`, times 1e9/hz),
busy = (active - PianoThermal's own time on that core, at least 0, at most the wall time) / wall, the busiest core per cluster
(`Governor.h` `busyPermilleActive`, `CoreLoad`; since
2026-11-12: the thread's polls, SCMI waits and load reads are timed and left out, the window that holds the per-core clock measurement
makes no decision, and a tick without a busy figure is no decision instead of a 0 % one). Since 2026-12-10 the idle ticks are not read:
`wall - idle` read 96-100 % busy on near-idle cores at the display-on desktop, so under High Power's ceiling (the table top) the
down-step (3 low ticks) never fired and both clusters sat at 3532 / 4320 MHz (about 2.5-3 W). Nor is active / (sum of the ticks) used: it
inflates where idle undercounts. A counter that goes backwards, a zero or backwards wall clock, or a rebase gives no figure (-1).
At the 5 ms performance poll, `CoreLoad` averages the deltas over a trailing >=50 ms window. A trailing >=30 ms window at >=80 %
takes precedence for a sustained heavy burst. With 10 ms ticks, a pair of USER and SYSTEM increments contributes at most 666 permille
to the short window and 400 permille to the 50 ms average. The aggregate lets the 100 ms down hold accumulate through paired ticks at
light load. The launch / input boost floors apply on every 5 ms poll, including one with no load decision (`thermal_host.cpp`
`testQuantized5msPolling` and `testIndependentActiveTicks`).
Power source: the `IOPMPowerSource`'s `ExternalConnected` (PianoPower with `piano-power-ps=1`), unknown = battery caps. When the
sensors are read, and what wakes the thread: §13.3 and §13.4. The idle states (PSCI cpuidle) are another driver's: not touched.
**Suspend hooks** (for the suspend driver; docs/power.md's contract when it lands): `int piano_thermal_suspend_prepare(void)` masks
every sensor's lower-threshold interrupt (`TM_UPPER_LOWER_INT_MASK` 0x10 bits 0..n-1, clears pulsed 1→0 at 0x0c; Linux
08e750858038) and, while PianoThermal does not service the uplow interrupt itself, the upper ones (bits 16..) too; critical
untouched; returns the controllers masked, -1 if already prepared. `void piano_thermal_suspend_finish(void)` restores the masks
found. Also as `callPlatformFunction("piano-thermal-suspend-prepare", int *result)` / `"-finish"` on the PianoThermal service. They
map the controllers themselves (work without `piano-thermal`) and are the kext's only TSENS writes.
**System sleep** (2026-11-11; `docs/power.md` §4, `Governor.h` SleepPlan, host-tested): PianoThermal is in the power tree
(`pianopower::join` in `start`). `setPowerState(off)` parks the thread at the top of a poll (no SCMI request, no TSENS read in
flight; the clusters stay at their level, nothing to power), and with `piano-thermal-sleep-mask=1` calls
`piano_thermal_suspend_prepare()`; `on` calls `piano_thermal_suspend_finish()` for what that off masked (not when another caller
had prepared first) and runs the thread again: the first zone update is at once, the power source is read again at the next CPU
tick. Default `piano-thermal-sleep-mask=0`: the threshold interrupts are left as found, since no TSENS interrupt is taken natively
(its SPI has no handler and stays disabled at the GIC); the contract's rule is "masked when interrupts are used". The ADC thread
(§12) is not parked (a conversion in flight at the freeze is a read error after the wake, §12.5). Lines: `system sleep: in the power
tree (0): the thread parks while suspended`, `[Ns] sleep: the thread is parked (no SCMI, no TSENS); threshold interrupts as they
are (piano-thermal-sleep-mask=0)`, `[Ns] wake N: polling again`. With `piano-thermal-irq=1` the interrupts are used, so a sleep
masks as with `piano-thermal-sleep-mask=1`, and while that path is live the hooks mask only the lower ones (Linux's rule, §13.6).
**The power profile** (2026-11-11; `docs/policy.md` §5.2, `Governor.h` Profile, host-tested): `callPlatformFunction(
"piano-thermal-profile", false, (void *)(uintptr_t)mode, ...)` on this service, any thread: 0 the caps by the power source (as
before), 1 Power Saver whatever the source (the `-bat0/-bat1` ceilings), 2 Balanced whatever the source (`-ac0/-ac1`), 3 High
Power (§14, 2026-11-22); else
`kIOReturnBadArgument`, and `kIOReturnUnsupported` without CPU frequency control (`piano-cpufreq` < 2). An atomic the governor reads
every tick: the power source it hands `Governor::tick` / `enforce` becomes battery for 1, external for 2 (a lower ceiling applies at
once); the fixed level (mode 2) has no power caps and ignores it. One line per change (`[Ns] cpufreq: profile Power Saver
(PianoPolicy)`), the property `piano-thermal-profile` (0/1/2, with `piano-cpufreq` >= 2), and the 30 s report names it (`ceiling
1785 MHz (on power; profile Power Saver)`).
**Board thermistors** (B6, §12, `piano-thermal-adc`): a second kernel thread `piano-thermal-adc`; properties
`BoardTemperaturesDeciC` (dict: batt, charger, conn, conn2, msm, quiet, xo, wifi, display, backlight, flash; working channels only),
`BoardAdc` (dict: each channel `ok` / `no reading yet` / `off: <why>`), `BoardAdcState` (`off`, `starting`, `running`,
`stopped: <why>`), `piano-thermal-adc`; for charging safety `int piano_thermal_board_temps(struct piano_board_temps *)`
(`package/include/PianoBoardTemps.h`) and `callPlatformFunction("piano-thermal-board-temps", struct piano_board_temps *)` (§12.7).

### 6. Boot args

| Argument | Default | Effect |
|---|---|---|
| `piano-thermal=N` | 0 | 0 off (probe declines, nothing mapped); 1 readout: loads only; 2 readout + protection |
| `piano-thermal-shutdown=1` | 0 | at level 2's critical state: halt (`reboot_kernel(RB_HALT)`); 0 logs only |
| `piano-thermal-warm=<C>` / `-margin=<C>` | 85 / 10 | warm (a log line); the margin drives the CPU ladder's cut (125 - margin, `-cut` below); the policy halts at the stock critical (125, margin 0 since 2026-12-16), held 1 s |
| `piano-thermal-log-s` / `-delay` | 30 / 0 | report period; start delay (s) |
| `piano-thermal-fast-ms` | 5 | the sweep while a polled trip is reached or a cluster is thermally limited (§13.4); also the thermal limit's step |
| `piano-thermal-gpu-mhz` | 160 | the reversible GPU ceiling at passive (when PianoA830 offers it) |
| `piano-thermal-clock=N` / `-srot=0` | 0 / 1 | Clock measurement is available on request via `machdep.piano_cpufreq_measure`. Explicit `piano-thermal-clock=1` adds a per-core sweep to lit reports and `=2` includes dark reports. `-srot=0` skips SROT reads. |
| `piano-cpufreq=N` | 0 | 1 report (SCMI messages, nothing set); 2 fixed level; 3 governor. Implies `piano-thermal=1` |
| `piano-cpufreq-cap=<MHz>`, `-cap0`, `-cap1` | 1785 / 1958 (Power Saver) | mode 2: each cluster at the fastest level ≤ cap (and ≤ sustained); mode 3: a hard ceiling when given. A cap admits its whole MHz (1785 admits 1785.6) |
| `piano-cpufreq-bat0/1`, `-ac0/1` | 1785/1958, 3532/4089 | mode 3 ceilings on battery or power unknown (Power Saver) / on external power (Balanced) |
| `piano-cpufreq-hispeed0/1`, `-min0/1` | 1500/4320, 0 | Mode 3 requests hispeed when the busiest core reaches 90% busy. Power and thermal ceilings still apply. `piano-cpufreq-hispeed1=1800` restores the earlier c1 ramp. |
| `piano-cpufreq-tick-ms` | 100 | mode 3 load decision period (20..1000) |
| `piano-cpufreq-boost=S` | 0 | (2026-11-14, `docs/boot-time.md` §11) the boot boost: every cluster that allows LEVEL_SET at its sustained level (3532.8 / 4089.6 MHz) from the start until S s of uptime (0..3600), the cluster thermal limit (`piano-cpufreq-hot`, 90 C) on top in every mode, then the mode's own level; implies `piano-cpufreq=1` (whose clusters then go back to the level the boot stages left: ~2.0 / ~1.0 GHz on 2026-11-14's boots). Ran on the tablet 2026-11-15 (probe ufs5): the clocks were the boot-time lever, but the 120-s boost peaked 97.3 C against the 92 C line (the cluster limit's ladder traded levels against an all-core ramp and its release let the peaks re-climb), so the boost now carries its own back-off (`-step` / `-end` below). Lines: `cpufreq: boot boost: ...` and `cpufreq: boot boost back-off: ...` at the start, `domain N: boot boost at M MHz (uptime T ms)`, `domain N: boost: capped at N C: M MHz` per step, `boost: N C ends the boot boost (the thermal back-off, ...)`, `domain N: boot boost over at S s of uptime / at N C: ...`. Host test `thermal_host` testBoost |
| `piano-cpufreq-boost-cap=<MHz>` | 0 | the boost no faster than that (both clusters) |
| `piano-cpufreq-boost-step=<C>` / `-end=<C>` | 88 / 90 | (2026-11-15, ufs5r3) the boost's own thermal back-off, absolute C on the hottest CPU sensor of both clusters (Cluster.h `cpuHottest`): at `-step` the boost's own cap steps one level down per `piano-thermal-fast-ms` — never up again in that boot, unlike the cluster limit, which releases — and at `-end` the boost is over at once (every domain takes its boost-over transition on that poll). `-step=0`: the end alone. Host test `thermal_host` testBoost |
| `piano-cpufreq-hot` / `-release` / `-cut` | knob table: 95 in every power state, the stock Android die trip and the highest value accepted / 87 (stock 8 °C hysteresis) / 125 - margin | Cluster thermal limit at every `piano-thermal` level. Explicit trips from 40 to 95 °C apply to both clusters; a higher one is taken as 95. `piano-cpufreq-hot=0` keeps the compiled row; no value selects a zone's own passive trip (105 or 118 °C). See §15 for full OPP. |
| `piano-thermal-adc=N` | 0 | B6 (§12): 0 off (no SPMI access); 1 the eleven board thermistors on the PMIC ADC (writes: the ADC SDAM's conversion bytes); 2 the same with each round's raw codes. Implies `piano-thermal=1` |
| `piano-thermal-adc-s` | `-log-s` (30) | the ADC round period, 5..3600 s (the first round right after the start survey, after `-delay`) |
| `piano-thermal-sleep-mask=1` | 0 | a system sleep also masks the threshold interrupts (the suspend hooks, §5); 0: the thread is parked only |
| `piano-thermal-irq=0` | 1 (the interrupts; 0: a guard sweep every 100 ms) | §13: the TSENS upper/lower threshold interrupts (SPI 771-774): a proof on each controller at the first poll, then a window per sensor; any failure, repeated misses or a stormy interrupt: off for the boot, the guard sweeps run on. Needs `piano-thermal` ≥ 1 (or an argument that implies it); a system sleep then masks as with `-sleep-mask=1` |
| `piano-thermal-irq-poll-ms` | 1000 | the sweep at rest, 250..1000: shorter only; 0 is 1000, it cannot be longer or switched off (§13.7) |
| `piano-thermal-irq-test=N` / `-test-s` | 0 / 120 | the synthetic test (§13.8): per controller the hottest sensor's upper threshold N tenths of a degree above its reading (1..200), for that many seconds (10..600), then its window back |

### 7. Kernel archive / component

Native kext `com.unixnu.driver.PianoThermal`, listed in `configs/k27-native-kexts.txt` after PianoA830 (named as a library: its GPU
hooks). Build: `tooling/k27/build-native-piano-thermal.sh` (host tests, the DT map check when `out/inputs/piano-boot.dtb` and dtc
exist, objects, import check); `build-native-image.sh` maps it. Breadcrumbs: `piano_thermal_state`, `piano_thermal_hottest_deci`.
B6 adds `tests/adc_host.cpp` and the ADC map check (`tooling/k27/check-adc-map.py`) to that script and `PianoThermalAdc.cpp` as the
kext's second object; it exports `piano_thermal_board_temps`. The uplow interrupt (§13) adds `package/common/tests/run.sh`,
`tests/uplow_host.cpp` and the interrupt table check (`tooling/k27/check-tsens-irq.py`) to that script and `PianoThermalIrq.cpp` as
the third object (it imports `armcpu_spi_attach` / `armcpu_spi_count` from the kernel).

### 8. Hardware test plan

All RAM boots with the cable, owner present. Every level is off by default, so a bad image is fixed by its arguments.

1. **Level 1** (read only):
   `PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1" tooling/k27/build-native-image.sh`
   then `tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img`. Expected (numbers are examples):
   ```
   PianoThermal: start: piano-thermal=1 piano-cpufreq=0 shutdown=0 log every 30 s, warm 85 C, ladder margin 10 C, ...
   PianoThermal: level 1: readout only: loads, nothing written
   PianoThermal: halt thresholds: cpu0 125.0 C cpu1 125.0 C gpu 125.0 C nsp 125.0 C (stock critical, margin 0); shutdown=0
   PianoThermal: tsens0 cpu0 @0xc228000: version 2.x.y (0x...), ctrl 0x...: enabled, 15 sensors enabled (DT 15, matches), result temperature
   PianoThermal: tsens0 cpu0: TM int-en 0x..., up/low status 0x0, critical status 0x0, trdy 0x1; hardware thresholds: critical ..., upper ...
   PianoThermal: scmi: tx channel @0x17b4e000 (read only): status 0x1 (free), flags 0x0, length ..., last header 0x...
   PianoThermal: running: the sensors at each threshold interrupt, every 5 ms while a polled trip is reached, 100 ms while a core or the GPU works or an interrupt path is not proven (50 ms while any trip is reached), else every 5000 ms; a report every 30 s
   PianoThermal: [0s] cpu0 41.2 C (s7 cpu-0-3-0), cpu1 43.0 C (s3 cpu-1-1-0), gpu 45.1 C (s4 gpuss3), nsp 39.8 C (s8 ddr); peak 43.0 C (cpu1 s3); state normal
   PianoThermal: [0s] reads: 1 polls, 47 loads, 0 without VALID, 0 implausible, 0 stale stand-ins
   PianoThermal: [0s] clock (dependent adds, MHz): cpu0/0 1017 ... cpu6/1 4320 cpu7/1 4320
   PianoThermal: [30s] ... ; a830 52.0 C          (once PianoA830's DCVS runs)
   ```
   Pass: four controllers enabled with the DT's sensor counts, plausible readings that rise with load, a830's value close to the
   gpu line. The clock line answers "did the boot stages leave the prime cores fast?" without any message.
2. **piano-cpufreq=1** (report): the same command with `piano-thermal=1 piano-cpufreq=1`. Expected: `cpufreq: SCMI performance
   protocol 4.0, 2 domains`, per domain `"NCC0"... 16 levels (MHz): ...` and `at boot N MHz (level i of 16[, at or above sustained:
   the boot stages left it fast])`, every 30 s `cpufreq d0 NCC0: now N MHz (boot N MHz); ...` and `scmi: N messages, 0 failed`.
3. **A/B for the battery** (on battery, screen on, idle desktop, 15 min each; PianoPower's `[30s] battery: ... mA` is the measure):
   ```sh
   PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1" tooling/k27/build-native-image.sh
   for m in "report:piano-cpufreq=1" "saver:piano-cpufreq=2" "gov:piano-cpufreq=3"; do
     PIANO_RESET_AFTER=900 PIANO_EXTRA_ARGS="piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-power=1 piano-thermal=2 ${m#*:}" \
       python3 tooling/bootimg/build-ram-images.py --fd out/fd/piano-uefi-A-bundled.fd --fd-name A-bundled --kc out/k27/kc-k27-native.bin \
       --trust out/turnip-a830/stage/kernel.macho.trustcache --seed out/turnip-a830/stage/scratch-data.img --adt out/adt/piano-k27.adt \
       --utc "$(date +%s)" --out "out/ram-cpufreq/${m%%:*}"
   done
   ```
   Expected in `saver`: `cpufreq: domain 0: fixed at the fastest level <= 1785 MHz (and <= sustained): 1785 MHz; thermal limit: stock
   trips ...` (domain 1: 1958), the 30 s lines `now 1785 MHz`; in `gov`: `governor every 100 ms ...`, `power source: on battery` (or
   `power unknown (battery caps)`), residency mostly at the slowest level when idle (`384 MHz 9x%`). Compare the mean battery
   current of the three sessions; a lower cap (`piano-cpufreq-cap=1000`) is a fourth point.
4. **Level 2** (protection) once level 1 shows sane readings: `piano-thermal=2`. Nothing visible below 85 C. Lines: `state normal ->
   warm: ...`, `[30s] sweeps: N at an interrupt, N on a reached trip, N guard, N at rest; ...`,
   `PASSIVE: ...` (the GPU capped at 160 MHz only on an incomplete poll or a trip of a zone that is neither cpu-* nor gpuss-*;
   a CPU-zone or gpuss trip logs no ceiling line), `critical threshold met ...`,
   `CRITICAL: ... NOT shutting down (log only)`. `piano-thermal-shutdown=1` only after a session showed no wild readings.
5. **System sleep and the suspend hooks** (with the suspend driver's first s2idle test, `docs/power.md` §6 S1): each suspend
   `[Ns] sleep: the thread is parked (no SCMI, no TSENS); ...` and after the wake `[Ns] wake N: polling again`, the 30 s lines
   continuing. With `piano-thermal-sleep-mask=1` also `suspend prepare: lower and upper threshold interrupts masked on 4 controllers:
   tsens0 0x...->0x7fff7fff tsens1 ...->0x7f007f ...`, after the wake `suspend finish: ... back on 4 controllers`. A sleep that
   still ends at once with these lines points at another wake source; fewer than 4 controllers: a mapping failed.
5a. **The profile** (`docs/policy.md` §9 P4, PianoPolicy at level 2 with `piano-cpufreq=3`): on power `sysctl -w
   machdep.piano_policy_lpm=1` → `cpufreq: profile Power Saver (PianoPolicy)` and the next 30 s lines `ceiling 1785 MHz (on power;
   profile Power Saver)` (cluster 1: 1958); `=0` → `cpufreq: profile by the power source (PianoPolicy)`, `ceiling 2400 MHz (on
   power)` (the policy images cap the governor at 2400 / 2438 MHz since 2026-11-12, item 8; uncapped it reads 3532).
6. **Board thermistors** (B6): one RAM boot with `piano-thermal=1 piano-thermal-adc=1` (and `piano-power=1` for the gauges'
   temperature to compare); the procedure, the expected lines and what failures mean: §12.8.
7. **The uplow interrupt** (`piano-thermal-irq=1`): two RAM boots, the synthetic test and the governor; §13.8.
8. **The governor at an idle login window** (P9 of 2026-11-12). Found: `ram-pol-observe` and `ram-pol-suspend` (`piano-cpufreq=3`,
   `piano-thermal=1`, the Mac's cable, so Balanced's 3532 / 4089 MHz ceiling) held cluster 0 at `now 3532 MHz ... 99%`, `busy avg
   94-96% max 100%` for the whole 15 minutes, cpu0 102-103 C, peak 105.8 C, the stock 105 C trip the only limit, and the packs at
   -620 to -987 mA on the cable (`logs/usb-console/20261112-025216`, `-030826`). Cause (**verified** against `ram-pm-idle1` and
   fast1's profile, `power.md` §1.2): real load. PerfPowerServices spins a core in every boot, and the governor's busy figure is
   the busiest core of the cluster, so one spinning thread anywhere on cluster 0 reads ~100 % at any clock and pins the cluster at
   its ceiling (schedutil does the same). The governor's own work was not the cause: a 10 ms poll is 47 device loads (tens of µs,
   **inferred**; the report now prints the measured `own work N us/s`), well under 1 % of one core against a 94-99 % reading, and
   the clock measurement runs once in 30 s; but the 10 ms tier ran for as long as the clock was above 2.5 GHz, 100 wakeups a second. Changed
   (host-tested, `thermal_host`): the 90 C ceiling at every level (one level down per 10 ms from 90 C, up per second under 85 C;
   never above the stock trip), the own time left out of busy and the clock-measurement window dropped, the fast-clock rule fast
   only from 70 C (100 ms below), and the policy images no longer run the governor uncapped (`build-policy-test-images.sh`: the
   fixed Power Saver level, the governor only for P4/P7 and capped at 2400 / 2438 MHz). The test: `ram-p9-gov` (`power.md` §6.5:
   the governor with the spinners off, `piano-power-ps=1` on the cable as in pol-observe) should show cluster 0 near the bottom of its table (`384 MHz` mostly, `busy avg` a few %),
   `own work` under a few ms/s, `polling: ... clock N ms` only while above 2.5 GHz, and with a real load the 90 C ceiling's lines
   (`thermal limit N MHz (N limited polls ...)`) before any sensor passes 92 C; a hotter reading than that is a failure (report
   the polling line: the tier was not fast).

Failure meanings: `NOT MAPPED` (no mapping: nothing read from that controller); `NOT ENABLED` / `DIFFERS` (the boot stages left
TSENS off or partly configured: readings will lack VALID); `ADC CODES` (result format is codes: the decode is wrong); many `without
VALID` or `implausible` (stale controller); `NO READING ... protection is blind` (no usable sensor for 5 s); `scmi: ... status 0x0
(BUSY)` at level 1 (a message left in flight: `piano-cpufreq` will time out); `cpufreq: SCMI performance protocol: no answer (-100
channel never free | -101 no answer)` (the CPUCP does not serve the channel natively: nothing changed); `level ... refused` (the
firmware's own limits; after 20 the domain is left alone); a hang right after `running:` (a core that never takes the bound
thread of the clock measurement: boot with `piano-thermal-clock=0`).

### 9. Fallback

Without the arguments nothing is mapped. The hardware's own protection stays: TSENS critical thresholds (logged at level 1) and the
CPUCP's limits management; PianoA830's own GPU rule (160 MHz from 70 C) is independent of this kext. Without `piano-cpufreq` the
clusters stay at the level the boot stages left (open question 1).

### 10. Open questions

1. Which levels did the boot stages leave? (`piano-cpufreq=1`; NCC1 at 4.32 GHz would be a battery drain modes 2/3 remove.)
2. Does the CPUCP serve SCMI natively under Gunyah at EL1 as on K90? (`piano-cpufreq=1`.)
3. Are the TSENS hardware thresholds (critical / upper) programmed by the boot stages? (level 1's threshold line.)
4. **The upper-threshold interrupt**: implemented 2026-11-11 (§13); Gunyah delivers SPI 771-774 (measured on the tablet, 2026-12-23:
   47 sensors armed on 4 controllers, 0 misses).
5. **PianoA830: a reversible DCVS ceiling** (implemented 2026-11-11 as proposed, host-tested in `test_a830idle`; the board logs
   `PianoA830: gpu ceiling N MHz (...)` and `gpu ceiling cleared`, the first 8 changes then every 10th, 100th, ...; a ceiling set
   before S10 applies when the DCVS starts). Behaviour without a caller:
   identical (the ceiling is 0 = none).
   - `A830Dcvs.h`, under `ADRENO830_MACOS`, marked "UniXNU-piano": `extern "C" void adreno830_dcvs_set_ceiling(uint32_t khz);`
     (0 clears; lock-free, any thread) and in `A830Dcvs`: `uint32_t externalKhz_ = 0;` (atomic), `uint8_t externalCeiling_ = 0;`,
     `void setExternalCeiling(uint32_t khz)` (store, then `env_.wake(env_.context)`).
   - `A830Dcvs.cpp`: in `serviceTick`, next to the park block: load `externalKhz_`; the wanted level is
     `khz ? max(levelAtMost(khz), 1) : 0`; when it differs from `externalCeiling_`, store it and `updateWakeTargets()`. In `ceiling()`:
     `c = min8(knobCeiling_, thermalCeiling_); if (externalCeiling_) c = min8(c, externalCeiling_);` (the vote path already clamps
     to `ceiling()`, so the next window drops at once). Optionally an `A830ThermalExternal` flag in `adreno830_thermal_state` and an
     "X" on the DCVS row.
   - `board/PianoA830.cpp` `callPlatformFunction`: `"piano-gpu-ceiling"` with `param1 = (void *)(uintptr_t)khz` →
     `adreno830_dcvs_set_ceiling(khz)`, `kIOReturnSuccess` (needs `registerService`, done at `piano-gpu=2`).
   - `UPSTREAM`: the two files' new sha256 and the change's line. PianoThermal needs no change: it already asks for it (falls back
     to the park while the answer is kIOReturnUnsupported) and clears it below passive.
6. The PMIC NTCs: B6, §12 (`piano-thermal-adc=1`; its own open questions in §12.9). The PMICs' temp-alarm stages (their
   temp-alarm@a00 peripherals) are still unread.
7. Does `reboot_kernel(RB_HALT)` power the tablet off natively (PSCI SYSTEM_OFF under Gunyah)? (one deliberate test, owner present.)
8. Is quantized active accounting enough for the governor, or does it need recount's mach-time counters (a k27 helper)? (the `gov` session's
   residency and the touch feel.) 2026-11-12: the 94-99 % readings of P9 were not this (§8 item 8: a real spinner). On 2026-12-10 busy
   came from the active ticks (§ CPU load). The 50 ms average and 30 ms heavy-burst path handle paired USER and SYSTEM ticks in the
   host regression. Real-hardware residency and touch feel remain to be checked.

### 11. Licence note

New code, GPL-2.0-or-later (`package/PianoThermal/LICENSE`). Linux (GPL) and the K90 port (APSL) were read for facts only; no code
was copied. The SCMI layouts are from Arm's public specification. B6 (§12): Linux's ADC5 gen3, VADC-common, SDAM, pinctrl-spmi-gpio
and PMIC-arbiter sources were read as the specification only; the thermistor curve is computed from the part's three published
parameters (§12.3), and Linux's resistance table is neither copied nor stored (`check-ntc-curve.py` reads it from a Linux tree at
run time to compare). §13: Linux's `tsens.c` / `tsens-v2.c` (the interrupt fields, the enable/disable sequences, the violation bits,
the trip clamp, the suspend rule) were read as the specification only; no code was copied.

### 12. B6: the board thermistors (PMIC ADC5 gen3)

Status: code, 2026-11-11. `Ntc.h`, `AdcChannels.h`, `PmicAdc.h`, `BoardTemps.h` (portable), `PianoThermalAdc.cpp` (the kernel
side, the kext's second object) and `package/include/PianoBoardTemps.h` (the API); host-tested (`adc_host: all passed`), the map
checked against the DT (`check-adc-map: 11 channels, 4 thermistor pins, the arbiter EE and the SDAMs match the DT`), linked into the
native KC (kernel 0059: `com.unixnu.driver.PianoThermal: linked, ... 435 pointers`, 17 native kexts, none from outside this repository); inert
without `piano-thermal-adc`; **not run on hardware**.

#### 12.1 Purpose and gate

The battery's, the charger's and the two connector thermistors for charging safety (B4, PianoPower), the two skin thermistors (msm,
quiet) for the thermal policy, later the menu bar's battery temperature. Ubuntu exposed all eleven as monitoring-only thermal zones
(v0.7.0). A conversion is a write (to the ADC's SDAM, the PMIC's shared memory with its PBS sequencer), so it is opt-in:
`piano-thermal-adc=1`, default off; without it nothing of the SPMI arbiter is even mapped.

#### 12.2 Hardware facts

Sources: DT = `out/inputs/piano-boot.dtb`; KD = the Ubuntu kernel's `sm8750-xiaomi-piano.dts` (piano/dev, pinned in `UPSTREAM`);
G3 = Linux `qcom-spmi-adc5-gen3.c` + `qcom-adc5-gen3-common.h`; VC = `qcom-vadc-common.c`; ARB = `spmi-pmic-arb.c`; all GPL, read as
the specification only.

| Item | Value | Source | State |
|---|---|---|---|
| Arbiter | SPMI PMIC arbiter v7, `qcom,ee = 0`; core 0x0c400000 (version, APID count, APID map +0x2000), cnfg 0x0c42d000 (owner table), EE 0's observer channels 0x0c440000 + 0x20·APID, read/write channels 0x0c500000 + 0x1000·APID (writes only for the APID's owner EE) | DT, ARB | verified: PianoPower and PianoInput read this way; k27 0057 and PianoDwc3 write SDAM 0x7100 this way on the tablet |
| ADC | PMK8550 (SID 0) `adc@9000` "qcom,spmi-adc5-gen3", reg <0x9000 0x9100>: two SDAMs; SDAM 0 = PPID 0x090, its channel 0 does the immediate conversions; interrupts on peripherals 0x90/0x91 (not used: polled) | DT, G3 | verified (DT, source); needs-boot |
| SDAM 0 bytes | 0x45 HS (0x01 ready, bit 7 busy), 0x46 STATUS1 (bit 7 fault, bit 0 EOC), 0x4a EOC_STS (bit 0 channel 0), 0x4b EOC_CLR, 0x4e CONV_ERR_CLR, 0x4f SID (bus [6:5], SID [4:0]), 0x50 PERPH_CH (bit 7 a conversion, else a status clear), 0x51 TIMER_SEL (1 immediate), 0x52 DIG_PARAM (calibration [5:4], decimation [3:2]), 0x53 FAST_AVG (bit 7 enable), 0x54 the ADC channel, 0x55 DELAY_CTL ([3:0] settle), 0x5c/0x5d the result, 0xe5 CONV_REQ (the SDAM's PBS trigger) | G3, `qcom-spmi-sdam.c` | verified (source) |
| Encodings | decimation {85, 340, 1360} → 0..2; settle {15, 100, 200, 300, 400, 500, 600, 700, 1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000} µs → 0..15; one sample; calibration 1 = ratiometric | G3 | verified (source) |
| Codes | Gen3 ratiometric: code = 2^14·R/(R + 100 k), 0x8000 = no data; Gen4: code = 0xffff·R/(R + 100 k), 0x8000 valid (mid-scale) | G3, VC (Gen4: Ubuntu's own K:5812ec75bb03) | Gen3 source-verified; Gen4 verified on the tablet 2026-11-12 (adc1: batt 0x699c = 70.2 kΩ = 32.6 °C against the gauges' 33.0 °C) |
| Thermistors | 100 kΩ NTC to ground on a 100 kΩ pull-up inside the PMIC (the `*_100K_PU` channels), ratiometric, 1:1; Linux's curve is "NTCG104EF104" | DT, VC | verified (DT); the part from Linux |
| Pins | PM8550 GPIO 2, 3, 4 and PMIH0108 GPIO 6 high-impedance (the ADC node's pinctrl); PMIH0108 GPIO 12 carries charger1_therm but belongs to another EE, which keeps it high-Z (KD's comment) once its firmware runs: before the DSP's charger firmware starts the channel reads the pin's load, not the board (§12.10) | DT, KD; tablet 2026-11-12 | verified (source); the reading's dependence on the DSP verified on the tablet; the pin's state needs-boot (read at start and before each charger conversion) |
| Zones | battery, charger1, conn, conn2, skin-msm, skin-quiet, xo, wifi, display, backlight, flash: `generic-adc-thermal`, no trips | DT | verified |

The channel map (`AdcChannels.h`, in the board line's order; `check-adc-map.py` compares every column but the role with the DT):

| Name | DT label | DT reg | PMIC (SID) | ADC channel | ADC | Decimation / settle | Zone | Role |
|---|---|---|---|---|---|---|---|---|
| batt | pmih010x_batt_therm | 0x744 | PMIH0108 (7) | 0x44 AMUX1_THM_100K_PU | Gen4 | 340 / 15 µs | battery | charging: battery |
| charger | pmih010x_charger1_therm | 0x74d | PMIH0108 (7) | 0x4d AMUX4_GPIO_100K_PU (GPIO 12) | Gen4 | 340 / 15 µs | charger1 | charging: charger |
| conn | pmih010x_conn_therm | 0x747 | PMIH0108 (7) | 0x47 AMUX4_THM_100K_PU | Gen4 | 340 / 15 µs | conn | charging: connector |
| conn2 | pm8550_conn_therm2 | 0x14b | PM8550 (1) | 0x4b AMUX2_GPIO_100K_PU | Gen3 | 1360 / 200 µs | conn2 | charging: connector 2 |
| msm | pm8550_cpu_therm | 0x144 | PM8550 (1) | 0x44 AMUX1_THM_100K_PU | Gen3 | 1360 / 200 µs | skin-msm | board (skin) |
| quiet | pmih010x_quiet_therm | 0x74a | PMIH0108 (7) | 0x4a AMUX1_GPIO_100K_PU | Gen4 | 340 / 15 µs | skin-quiet | board (skin) |
| xo | pmk8550_xo_therm | 0x044 | PMK8550 (0) | 0x44 AMUX1_THM_100K_PU | Gen3 | 1360 / 200 µs | xo | board |
| wifi | pm8550_wifi_therm | 0x146 | PM8550 (1) | 0x46 AMUX3_THM_100K_PU | Gen3 | 1360 / 200 µs | wifi | board |
| display | pm8550_display_therm | 0x149 | PM8550 (1) | 0x49 AMUX6_THM_100K_PU | Gen3 | 1360 / 200 µs | display | board |
| backlight | pm8550_backlight_therm | 0x14a | PM8550 (1) | 0x4a AMUX1_GPIO_100K_PU | Gen3 | 1360 / 200 µs | backlight | board |
| flash | pm8550_flash_therm | 0x145 | PM8550 (1) | 0x45 AMUX2_THM_100K_PU | Gen3 | 1360 / 200 µs | flash | board |

#### 12.3 Scaling: from a code to degrees, derived (`Ntc.h`)

1. Resistance: R = 100 kΩ · code / (full scale − code), full scale 2^14 (Gen3) or 0xffff (Gen4), rounded to the ohm.
2. Temperature: Steinhart–Hart, 1/T = a + b·ln R + c·(ln R)^3, through three points fixed by the part's published parameters,
   R25 = 100 kΩ, B25/50 = 4250 K, B25/85 = 4311 K (a B value fixes R(T) = R25·exp(B·(1/T − 1/T25))): (25 °C, 100000 Ω),
   (50 °C, 33194.6 Ω), (85 °C, 8871.7 Ω). The solution a = 8.58857e-4, b = 2.05943e-4, c = 8.13564e-8 K⁻¹ is stored × 2^50
   (`adc_host --ntc` prints the derivation; the test solves it again in double precision and compares).
3. Integer only (the kext uses no floating point): ln R in Q32 (R = 2^k·m, ln m = 2·atanh((m − 1)/(m + 1)) by its series, within
   1e-8 of the library's), the polynomial in 128-bit products, one 64-bit division; within 0.001 °C of the formula in double from
   1 kΩ to 10 MΩ (tested); colder at higher resistance, negative above ~355.6 kΩ, 25.000 °C at 100 kΩ.
4. Plausible: −40..125 °C (the part's range; the extrapolation outside it is not trusted), else the channel is disabled.

How good: against the vendor's resistance–temperature data of the part (Linux's `adcmap7_100k`, 168 points, −40..127 °C;
`tooling/k27/check-ntc-curve.py <linux tree> out/native-kexts/PianoThermal/host-tests/adc_host` reads it at run time, nothing of it is
kept here) the curve is within **0.004 °C from 0 to 60 °C**, 0.12 °C below 0 °C and 0.46 °C above 60 °C, when the table's
temperatures are read as °C × 1024. Read as milli-degrees, as Linux returns them, the same data are 1.4 °C off in 0..60 °C and
3.5 °C at the top, and the part would miss its own R25 (100 kΩ sits at "25600"): **Linux, and so Ubuntu's v0.7.0 readings, report
these channels 2.4 % high** (25.6 °C at 25 °C, 51.2 °C at 50 °C). To compare with an Ubuntu reading, divide it by 1.024. The part's
tolerance (±1 % R25, ±1 % B) is worth about ±0.3 °C near room temperature; one Gen3 code is 0.005 °C, one Gen4 code 0.0013 °C.

#### 12.4 The conversion (`PmicAdc.h`), the state machine the host test drives

Start (reads only): the arbiter must be v7; the APID of PPID 0x090 (an entry owned by EE 0 wins); its owner must be EE 0, else OFF
with nothing written. Only then is that one APID's read/write channel page mapped and writing enabled. Then (reads) SDAM 0's
TYPE/SUBTYPE, size register, HS, STATUS1, EOC_STS, its 7 command bytes and CONV_REQ, and the five thermistor pins' TYPE, MODE_CTL and
EN_CTL (high-Z = EN_CTL bit 7 clear).

One conversion of channel c:

| Step | Access | Bound / error |
|---|---|---|
| 1 ready | read HS until 0x01, then CONV_REQ until 0 | 20 ms (Linux 15 ms), else **handshake** |
| 2 stale status | read STATUS1..EOC_STS; a fault bit: status clear via CONV_ERR_CLR, wait ready, read again; an EOC bit: status clear via EOC_CLR, wait ready, read again | still set: **faultStuck** / **eocStuck** |
| 3 command | read 0x4f..0x55; write (one 7-byte write) SID = bus << 5 \| SID, PERPH_CH = 0x80, TIMER_SEL = 1, DIG_PARAM = (found & 0xc3) \| 1 << 4 \| decimation << 2, FAST_AVG = 0x80, the channel, DELAY_CTL = settle; read back | differs: **configMismatch** |
| 4 trigger | write CONV_REQ = 1 | |
| 5 end | read STATUS1..EOC_STS: a fault → status clear via CONV_ERR_CLR, **convFault**; EOC_STS bit 0 → done | 600 ms (Linux 501 ms), else **convTimeout** |
| 6 result | read 0x5c/0x5d (little-endian) | |
| 7 status clear | write EOC_CLR = 1, PERPH_CH = 0, CONV_REQ = 1 (Linux's) | the next step 1 waits for it |
| 8 scale | §12.3; Gen3 0x8000 **invalidData**; 0 or a negative Gen3 code **shorted**; at or above full scale **open**; outside −40..125 °C **implausible** | |

Waits spin at 100 µs for their first millisecond, then sleep 1 ms per poll; every arbiter transaction waits at most 1000 × 1 µs
(Linux's) and ends done, failure/denied/dropped, or **spmiTimeout**. Step 2 and step 3's read-back are not in Linux: a poll without
the interrupt would take a stale EOC for its own, and the read-back proves the SDAM holds the command before the PBS is triggered.

Writes, all of them: bytes 0x4b, 0x4e, 0x4f..0x55 and 0xe5 of SDAM 0x9000, through its own APID's read/write channel. `writable()`
is that allowlist, and `Bus::write` refuses anything else before a store (`refused`); the arbiter's core and owner table are never
written; everything else (the survey, the pins, every other PMIC peripheral) is an observer read. Per conversion about 21 reads and
5 writes (the model: 20.8 and 55 a round). The host model audits every write and fails on one outside the allowlist, on another
APID, on core/cnfg, or on a trigger written while one is pending.

#### 12.5 Errors

| Error | Scope | After it |
|---|---|---|
| notArbiterV7, noApid, notOwned, spmiFailed / spmiDenied / spmiTimeout, handshake, eocStuck, faultStuck, configMismatch, refused | the shared machinery | the ADC **stops** for the boot: every channel off, `BoardAdcState` `stopped: <why>`, the API STOPPED |
| convTimeout, convFault, invalidData, open, shorted, implausible | one channel | that channel is **disabled** for the boot (`BoardAdc` `off: <why>`), the others go on |

A PBS that drops a conversion costs that channel (600 ms, once); a PBS that wedges costs the channel, then the next channel's
handshake stops everything (at most ~620 ms). Nothing is retried: a disabled channel is unknown, and the charging rules treat it so.

#### 12.6 The kernel side (`PianoThermalAdc.cpp`)

A thread of its own (`piano-thermal-adc`), so a slow conversion never delays the TSENS polling (10 ms near a trip). It starts after
`piano-thermal-delay`, surveys, converts at once, then every `piano-thermal-adc-s` (default `piano-thermal-log-s`, 30 s; 5..3600).
Each round: the board line, the API snapshot, the properties; the first round also the raw codes (every round with
`piano-thermal-adc=2`) and a statistics line (again every 10th round and with any change). Boot arguments: §6; properties: §5.
The hook in `PianoThermal.cpp` is four small hunks: the include, `piano-thermal-adc` implying `piano-thermal=1`, `start()` calling
`adc::hookStart`, and the `"piano-thermal-board-temps"` platform function. Cost: 11 conversions every 30 s, mostly asleep in 1 ms
polls (the first round's statistics line gives the real duration).

#### 12.7 Charging safety: the API for PianoPower

`package/include/PianoBoardTemps.h` (C and C++):

```c
struct piano_board_temps { uint32_t version, state, valid, disabled; int32_t milli_c[4]; uint32_t age_ms[4]; uint32_t period_ms, rounds; };
int piano_thermal_board_temps(struct piano_board_temps *t);   /* t->version = PIANO_BOARD_TEMPS_VERSION; the valid count, -1 bad argument */
/* or, without a link dependency, on IOService::serviceMatching("PianoThermal"): */
svc->callPlatformFunction("piano-thermal-board-temps", false, &t, nullptr, nullptr, nullptr);   /* kIOReturnSuccess / BadArgument */
```

Indices: 0 battery (batt), 1 charger, 2 connector (conn), 3 connector 2 (conn2). `state`: OFF (no `piano-thermal-adc`), STARTING,
RUNNING, STOPPED. A temperature counts only with its bit in `valid` (a working channel, at most three periods old); `disabled`
names the channels lost to an error. Lock-free (a sequence count around a copy of the last round), any thread, never blocks, no
SPMI access. Linking needs PianoThermal named as a library in PianoPower's descriptor and listed before it (today it is listed
after); the platform function needs neither.

How B4 took it at first (since 2026-12-31 only the battery and stock's connector trip count, charging-policy.md §33; `docs/drivers/charging-policy.md`, `package/PianoPower/ChargePolicy.h`; a proposal for its owner, the numbers
below not stock-verified):
- these readings may only make charging more conservative than the policy without them and the DSP's own JEITA window, never
  less; missing = unknown, never cool (the policy's "none" branch: 500 mA);
- battery: the batt NTC joins the derating's t, "the warmest of the firmware's 0x202a and the two packs", as a third source, and
  the coolest-pack checks as a third reading (in `PianoChargeInput`: `t_ntc_dc` and a `PIANO_CHG_IN_NTC` valid bit, filled by
  PianoPower from `piano_thermal_board_temps()` each cycle); the NTC and the packs more than 10 °C apart is logged, and the warmer
  counts;
- connectors: the policy keeps the input limit off the battery temperature on purpose (a warm battery is not left to carry the
  system); a hot connector is the input current's own heating (contact resistance, a damaged cable, lint), so here the input limit
  is what to lower: conn or conn2 at or above 60 °C → ICL 100 mA (as at detach) until both are under 50 °C, logged;
- charger at or above 85 °C → ICL 500 mA until it is under 75 °C.

#### 12.8 Hardware test (one RAM boot; unattended is fine, nothing is driven)

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1 piano-thermal-adc=1 piano-power=1" tooling/k27/build-native-image.sh
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img
```

Expected (numbers are examples; the codes match the temperatures shown):
```
PianoThermal: adc: piano-thermal-adc=1: the PMIC ADC5 gen3 (PMK8550 SDAM 0x9000, PBS) for the 11 board thermistors, a round every 30 s; writes: ...
PianoThermal: adc: spmi arbiter version 0x7..., N APIDs; SDAM 0x9000 (PPID 0x90): APID n (1 map entries), owner EE 0 (ours)
PianoThermal: adc: SDAM 0x9000: type 0x.. subtype 0x.., size register 0x..; HS 0x1, STATUS1 0x0, EOC_STS 0x0, CONV_REQ 0x0; command bytes ... (idle)
PianoThermal: adc: thermistor pins (DT): pm8550 gpio2 high-Z (mode 0, en 0); pm8550 gpio3 high-Z (mode 0, en 0); pm8550 gpio4 high-Z (mode 0, en 0); pmih0108 gpio6 high-Z (mode 0, en 0);
PianoThermal: adc: thermistor pin (the firmware's): pmih0108 gpio12 high-Z (type 0x10, mode 0x.., pull 0x.., en 0); a reading on it counts only while it reads high-Z
PianoThermal: adc: channels (DT reg, ADC): batt 0x744 g4, charger 0x74d g4, conn 0x747 g4, conn2 0x14b g3, msm 0x144 g3, ...
PianoThermal: adc: running: a round every 30 s
PianoThermal: [0s] adc: charger: pmih0108 gpio12 (the firmware's) high-Z (type 0x10, mode 0x.., pull 0x.., en 0): its thermistor counts
PianoThermal: [0s] board: batt 31.2 C, charger 33.0 C, conn 30.1 C, conn2 30.4 C, msm 35.2 C, quiet 31.0 C, xo 36.0 C, wifi 34.1 C, display 33.3 C, backlight 33.8 C, flash 32.9 C
PianoThermal: [0s] adc raw (code, kOhm): batt 0x6db6 74.9 charger 0x689f 69.1 conn 0x70e1 78.8 conn2 0x1c01 77.7 msm 0x18a5 62.6 ...
PianoThermal: [0s] adc: round 1: 11 conversions, 0 failed, N us each on average, N us at most; 11 of 11 channels on; 0 stale status clears; N SPMI reads, 55 writes
PianoThermal: [30s] board: ...
PianoPower: [30s] battery: ... 30.9 C ...
```

Pass: owner EE 0 and an idle SDAM; eleven readings between 15 and 50 °C at idle that move slowly; at 20..35 °C raw codes of about
0x6300..0x9000 (Gen4) and 0x1800..0x2400 (Gen3), the Gen4 readings agreeing with their Gen3 neighbours (that settles the Gen4 full
scale); batt within 3 °C of PianoPower's gauge temperature; msm and quiet rising under load; conversions of milliseconds in the
statistics line; no DISABLED or STOPPED line. Then a session with `piano-thermal-adc-s=5` to watch the battery while charging.

Failure meanings: `OFF: SDAM 0x9000's APID belongs to another EE` (not this processor's to write: nothing written, B6 needs another
route); `(BUSY or not an ADC SDAM ...)` and then `STOPPED ... handshake` (another master uses SDAM 0, or the PBS is wedged since the
boot stages); `STOPPED ... command bytes read back differ` (not memory-like: a wrong APID or a protected SDAM); `DISABLED: no end of
conversion` on every channel (the PBS does not post EOC_STS without its interrupt enabled: poll STATUS1's EOC, or take the SDAM
interrupt); Gen4 channels far from their Gen3 neighbours while those are sane (the Gen4 full scale is not 0xffff); one channel
`open` / `shorted` (its thermistor or pin: see its pin's `ENABLED`); all readings about 2.4 % below Ubuntu's (expected, §12.3).

#### 12.9 Risks and open questions

1. Gen4's full scale (0xffff) and 0x8000-is-valid come only from Ubuntu's own Gen4 patch. The full scale is settled (2026-11-12:
   the batt code gives the gauges' temperature); 0x8000 as valid has not been seen yet.
2. Polling instead of the interrupt: the PBS is expected to set EOC_STS whatever the interrupt enables (Linux's handler reads the
   same bit); unproven. Fallbacks: poll STATUS1 bit 0 as well (one line in `convert`), or the SDAM interrupt once the PDC/GIC
   helper lands. The SDAM may raise its interrupt at every EOC: nothing enables that APID's interrupt in the arbiter natively, and
   XNU enables no SPI it has no handler for, so nothing fires.
3. Another master on SDAM 0 (a boot stage, a DSP firmware): the handshake and the stale-status checks catch it, and the result is
   a stop, never a fight. Ubuntu used SDAM 0 from EE 0 the same way.
4. Observer channels are per APID and not locked across kexts: PianoPower's start reads TYPE/SUBTYPE of every SID 7 peripheral,
   PMIH0108 GPIO 6 and 12 included, which this survey reads once; a simultaneous read could garble one survey value (no write is
   involved). No other kext reads the SDAM's APID.
5. Suspend: a round may be in flight when s2idle begins (the PMIC stays on: harmless); the suspend contract should pause the ADC
   thread (a flag checked before each conversion) once docs/power.md's hooks land.
6. The pins are only read: a pin found driven makes its channel suspect and is reported, not fixed (GPIO writes are outside B6's
   write rule; GPIO 12 is another EE's anyway).
7. The PMICs' temp-alarm stages and the ADC's own threshold monitoring (ADC_TM, SDAM 1) stay unused; the latter would let the PBS
   watch a threshold without polling (a later step, after one good run).

#### 12.10 The charger thermistor and the DSP's pin (2026-11-12, queue5 P12)

**Seen** (USB console, read only): with `piano-power=1` (the DSP's charger firmware never started; adc1) the charger channel read
0x2f3e-0x2ded, 22.6-21.8 kΩ, **59.5-60.8 °C** at an idle board for the whole run, while batt read 32.6-34.6 °C against the gauges'
33.0-36.7 °C. With `piano-power=2` (powerP2) the same channel read 60.4 °C in the [7s] and [37s] rounds, the DSP booted right after
the [37s] round, and the [67s] round read **32.3 °C** (batt 33.5 °C), 32-33 °C from then on. PianoPower's `board temperatures
running, valid 0xf: ... charger 32` line came after the [67s] round: both drivers read the same snapshot and agreed at every
moment; what looked like a disagreement was the time of the reading. The decode, pull-up and scaling are right (the batt channel,
same ADC and pull-up, gives the gauges' temperature); the channel map matches the DT (`check-adc-map.py`).

**Inferred:** PMIH0108 GPIO 12 (another EE's, left out of the DT's pinctrl) is set high-impedance by the DSP's charger firmware when
it starts; before that the pin loads the thermistor node, e.g. in its reset state as an enabled digital input with a 10 µA
pull-down, which with the thermistor at the battery's 70 kΩ and a 1.8 V reference reads within 1 % of the code seen. The pin's
state was never on the console: the start line listed five pins and the console cuts a line at 255 characters, right before
GPIO 12's state.

**Fix:**
- PianoThermal (`AdcChannels.h` `kPinGates`, `PmicAdc.h` `Board::round`): GPIO 12 is read (TYPE, MODE_CTL, DIG_PULL_CTL, EN_CTL; reads
  only) before each charger conversion, and the reading counts only while the pin reads high-Z; otherwise the channel stays
  enabled, not valid (the API's valid bit 1 clear, `BoardAdc` `held: ...`, the board line `charger - (gpio12)`, the raw line the
  code with `(pin)`), tried again next round. Each change of the pin's state is a line. The firmware's pin has its own start line.
  Host-tested (`adc_host`: the pin enabled with the tablet's code 0x2f3e held out, then high-Z counted, then unreadable held out).
- PianoPower (`ChargeLink.h` `chargerReadingCounts`): the charger thermistor joins the rules only from a reading taken after
  charger_pd came up (each up again moves the mark): independent of the pin inference. A dropped reading is logged once per up
  (`policy: the charger thermistor's reading (N C) was taken N ms before charger_pd came up: not used ...`). Host-tested
  (`power_host`: an 86 °C reading older than the up does not cut the input, the next one does).

Lines:
```
PianoThermal: adc: thermistor pin (the firmware's): pmih0108 gpio12 ENABLED (type 0x10, mode 0x.., pull 0x.., en 0x80); a reading on it counts only while it reads high-Z
PianoThermal: [7s] adc: charger: pmih0108 gpio12 (the firmware's) ENABLED (...): its thermistor reads the pin's load, not the board: not valid (the DSP's charger firmware takes the pin)
PianoThermal: [7s] board: batt 33.7 C, charger - (gpio12), conn 27.4 C, ...
PianoThermal: [67s] adc: charger: pmih0108 gpio12 (the firmware's) high-Z (...): its thermistor counts
```
A pin that reads high-Z while the channel still reads ~60 °C before the DSP is up disproves the inference (then PianoPower's mark
is what keeps the rule off it; report the pin line and the raw codes).

### 13. The uplow interrupt: on unless `piano-thermal-irq=0`

Status: code, 2026-11-11; default on since 2026-12-01; since 2026-12-23 every sensor has a window between the trips of its own
consumers, and no timer reads the sensors at rest but a 1 s sweep (5 s until the review of 2026-12-23). `Trips.h` (the trips, their hysteresis, the window), `TsensIrq.h`
(the facts, the threshold encoders, the handler's decision, the state machine), `Cadence.h` (when the sensors are read),
`PianoThermalIrq.cpp` (the kernel side), the pass functions at the end of `PianoThermal.cpp`. Measured on the tablet with the
fixed window before: delivery under Gunyah, 47 sensors armed, 0 misses. The windows, the sweep clock and the load events: **host
tests only so far**.

#### 13.1 Purpose

Linux runs no thermal timer on this tablet while it is cool: the thermal core gives each zone a window between the trip under and
the trip over its temperature (`set_trips`), the TSENS threshold interrupt says when the zone leaves it, and passive polling runs
only while a passive trip is reached. The thread here used to sweep all 47 sensors every 100 ms or faster and to sample the cores'
load every 20 ms: 176.8 load samples and 21.7 sweeps a second with one chat app open, 54 and 10.8 in a quiet RAM boot (measured,
2026-12-23). Both timers are gone.

#### 13.2 Facts

Sources: DT = `out/inputs/piano-boot.dtb`; TSV2 = Linux `drivers/thermal/qcom/tsens.c` + `tsens-v2.c` (Ubuntu's tree, GPL, the
specification only); PI = `docs/power-irq.md` §2.1.

| Item | Value | Source | State |
|---|---|---|---|
| Lines | "uplow" tsens0..3 = SPI 771 / 772 / 773 / 774 (`<0 0x303..0x306 4>`), "critical" SPI 484-487 (`<0 0x1e4..0x1e7 4>`), level high; the nodes inherit the root's `interrupt-parent`, the GICv3 | DT | verified (`check-tsens-irq.py`) |
| PDC | SPI 771-774 are the outputs of PDC pins 26-29 (`qcom,pdc-ranges` first range <0 745 51>); with the GIC as the nodes' parent the PDC is never programmed for them (Linux's PDC domain only sees interrupts parented to it), so the firmware's PDC setting passes them | DT | inferred; nothing here touches the PDC |
| Interrupt registers | TM_INT_EN 0x04 [2:0]: v2's separate critical, upper and lower enables (which bit is which is not stated; Linux writes 7); TM_UPPER_LOWER_INT_STATUS 0x08, _CLEAR 0x0c, _MASK 0x10: sensor n's lower interrupt at bit n, its upper at bit 16 + n | TSV2 | spec |
| Thresholds | TM_Sn_UPPER_LOWER_THRESHOLD 0x20 + 4n: lower [11:0], upper [23:12], signed deci-C; v2 clamps trips to -204..204 C | TSV2 | spec; the readout's decode is verified on SM8750 (§2) |
| Semantics | a threshold is violated while TM_Sn_STATUS bit 17 (LOWER) / 18 (UPPER) is set (Linux reads those, not 0x08); enable = mask bit 0; disable = mask bit 1, then the clear bit 1 and 0; set_trips writes the window, then unmasks; before system suspend every lower interrupt masked, the upper ones armed (08e750858038) | TSV2 | spec |
| Delivery | ArmCpu's `armcpu_spi_attach` (INTID = SPI + 32: 803-806), level, routed to the boot CPU, priority 0xa0, one handler per INTID, no detach (a storm is stopped with `armcpu_spi_mask`) | PI | verified on the tablet (47 sensors armed, interrupts delivered, 0 misses, 2026-12-23) |

#### 13.3 Design

- **The trips** (`Trips.h`) are the limits that exist anyway, per sensor: warm (85 C, all), the silicon gate of bursts (90 C, CPU
  zones), the boot boost's back-off (88 / 90 C, while it lasts), the cluster junction limit in force (`piano-cpufreq-hot` with its
  release; the proportional loop's Fair entry while that loop is on), the ladder's cut, Policy's passive trip (the DT's; the GPU
  dies' 95 and 105 C) and the stock critical. Each has the hysteresis its consumer has. A change of a limit (the power state's row,
  a knob, the skin's junction rungs, the end of the boost) rebuilds the lists and rewrites the windows in the same pass.
- **The window** of a sensor (Linux's `thermal_zone_set_trips`): lower = 0.1 C under the highest release among the trips that are
  reached, upper = the lowest trip that is not. Both interrupts of every armed sensor are unmasked. A word is written only when it
  changes.
- **The proof**, per controller, before anything relies on the line: every up/low interrupt masked and cleared, the SPI attached,
  TM_INT_EN set to 7 when found otherwise, then the controller's hottest sensor gets an upper threshold 5 C under its reading and
  must interrupt within 250 ms, then a lower threshold 5 C above it, the same; then its window. Any failure: off for the boot.
- **The handler** (primary interrupt context, the boot CPU, under a spin lock the thread takes with interrupts off): every
  interrupt that is up and unmasked (its TM_Sn_STATUS bit, or latched in 0x08) is masked and its clear pulsed, which drops the
  level line; the bits are recorded and the thread woken. Nothing of ours up: a stray for PianoIrq.h's storm guard (more than 2000
  in 100 ms disable the line at the GIC).
- **The thread** reads the sensors at once, moves the windows of those that crossed and unmasks them. An interrupt counts as its
  crossing also when the reading is already back inside the trip's hysteresis. A bit about to be unmasked has its clear pulsed
  first; a bit recorded but not yet processed stays masked. The comparison is live and the line is level: a temperature that is
  past its window when the bit is unmasked interrupts again, so no crossing is lost while masked.
- **The stall detector**. The hardware can lose an interrupt (a dead line, a controller that was reset). Found by:
  a reading past its window for 50 ms without its interrupt (a miss; the sweep moves the window); the thresholds and TM_INT_EN read
  back against what was written (written again); and a heartbeat: at rest, every 5 s, one controller in turn gets a cool sensor's
  upper threshold under its reading and must interrupt within 10 ms (all four after a system wake; a sensor that cools below that
  threshold meanwhile is asked again, twice at most). A controller that failed one of
  these is not trusted until an interrupt of it arrives, and the guard sweeps run. Three failures in a row, more than 40 late or
  spurious interrupts in 10 s, or a line's stray guard end the path for the boot: logged once, every up/low interrupt masked, the
  thresholds and TM_INT_EN back as found, the lines disabled at the GIC, `UplowIrq` says `off: <why>`, the guard sweeps go on.
- **Never written**: the critical thresholds (0x60 + 4n), the critical interrupt registers (0x14-0x1c), SROT, the PDC. The hardware's
  own protection stays as the boot stages left it.

#### 13.4 When the sensors are read, and what wakes the thread

| Reason (`Cadence.h` `Sweep`) | Period | While |
|---|---|---|
| `start` | - | the first pass, and the first after a system wake |
| `irq` | at once | a threshold interrupt |
| `trip` | `piano-thermal-fast-ms` (5 ms; Linux's passive polling) | a polled trip is reached, a cluster is thermally limited, or a reading is past its window and its interrupt has not come |
| `guard` | 100 ms; 50 ms while any trip is reached | a core or the GPU works (the busiest core, or the GPU's load, from 200 ‰ until under 150 ‰; the GPU's start also through its notice, below), the battery charges (PianoPower's pack current from 100 mA until under 50 mA), the load is no event (the fixed level `piano-cpufreq=2`, report mode, the polled governor), the interrupt path is not proven (off, starting, a controller not trusted), a sensor has no reading, or the boot boost |
| `rest` | 1 s (`piano-thermal-irq-poll-ms`: 250..1000, never longer, never off) | none of the above |

A scheduler event is an input of the clock and with it of the memory vote, never a reason to read the sensors: a sweep is due at an interrupt
or at a time of this table only. The guard is there for an interrupt that never comes while the die heats: with every interrupt lost
the limits still act within what the 100 ms sweep gave before (§13.7).

The thread has no load timer. The scheduler's callbacks set the clock (below), and they also wake the thread when a core's load
passes the armed level (200, 500, 900 ‰; one wake-up per arming, `Schedutil.h` `LoadArm`), which is what the
bursts and the guard need to know. Other wake-ups: input, a launch, a knob, a finished board-temperature round, one-shot
deadlines (the end of a boost or burst, a publication, the report), and PianoPower's battery reading:
the pack temperature for the 48 C guard and the pack current, with every sweep but the 5 ms trip polls and a second after the last
one in any case, in every state and whatever the ADC reads (`Cadence.h` `BatteryRead`). Its deadline is exact: the wait goes
without the kernel's 1/8 timer leeway when that would pass it (the young-change publication's deadline is exact too). At rest it
comes with the rest sweep, one wake-up a second. The GPU's start: PianoA830's DCVS thread calls `piano-thermal-cpu-mhz` at most
every 200 ms while it runs with gpu-votes-follow's CPU input (mode 1's default); when the thread last saw the GPU idle and the
DCVS load word says work, that call kicks the thread once (`gpuWorkNotice`), and the guard is in force from that pass. Where the callbacks do not set the clock (`machdep.piano_cpufreq_schedutil=0`, PerfMax, a sweep pin, the
boot boost, an SCMI request in doubt) the governor samples the load itself: every 5 ms while a core works or a boost lasts, else
every 100 ms.

The registry's temperatures follow within 100 ms when a trip is reached or left, and within a second of the sweep that saw a
controller's hottest sensor move by 1 C. The messages to the registry's readers come per state change and per report, as before.

`machdep.piano_cpufreq_state`: `irq_trusted`, `sensor_period_ms` (the period in force), `sensor_polls`, `sweep_start`, `sweep_irq`,
`sweep_trip`, `sweep_guard`, `sweep_rest`, `load_kicks` (load events), `load_period_ms` (0: no load timer), `load_samples`.

#### 13.5 Boot arguments

`piano-thermal-irq=0` turns the path off for the boot (without the argument it is on: needs PianoThermal running: `piano-thermal`
≥ 1, or `piano-cpufreq` / `piano-thermal-adc`, which imply it), `-poll-ms` (1000; 250..1000), `-test` / `-test-s` (0 / 120): §6. The windows
have no argument: they are the limits'.

#### 13.6 System sleep and the suspend hooks

With the path live the power-tree sleep (§5) masks as with `piano-thermal-sleep-mask=1`. `piano_thermal_suspend_prepare()` is then the
path's own: every lower interrupt masked and its clear pulsed, the upper ones left armed (overheating still interrupts), no lower
interrupt unmasked until `finish`, which writes the path's masks again. A temperature that left its window meanwhile interrupts at
that unmask, and the first pass after the wake reads every sensor and asks every controller for a heartbeat. Not live (off,
starting, ended): the hooks' own path (lower and upper masked, the masks found put back). A suspend that began while the path was
starting keeps every lower interrupt masked through an arming that happens meanwhile, and its finish writes the path's masks instead
of the older ones found. CPU idle and cluster power collapse do not touch the TSENS controllers; the SPI wakes the boot CPU.

#### 13.7 Build and host tests

`tooling/k27/build-native-piano-thermal.sh` runs `package/common/tests/run.sh` (PianoIrq.h) and every fixture in `tests/`; with
`PIANO_THERMAL_HOST_SANITIZE=1` under ASan and UBSan, then the threads under ThreadSanitizer and the list of faults.

- `uplow_host.cpp`: the trips and windows against a reference model written after the thermal core, the machine against a model of
  the four controllers and their level lines (`TsensModel.h`) under three models of the status latch: start and proof, crossings,
  dither, new limits, lost, late, repeated and spurious interrupts, resets, heartbeats, storms, suspend, the synthetic test, random
  faults. `--threads`: the handler, the thread and the temperatures as real threads; the machine's clock is the handler thread's, so
  a loaded host does not look like a lost interrupt.
- `cadence_host.cpp`: the sweep clock, the guard's load reason, the wait, the one-shot deadlines.
- `test_thermal_events.py` with `thermal_events.cpp`: the thermal thread's own functions, cut out of `PianoThermal.cpp`, on a virtual
  clock, with the scheduler at the rates measured on the tablet (about 10,700 context switches and 2,200 FastChannel writes a
  second). Sweeps, passes and wake-ups are asserted. Results (host test, virtual clock):

| Scene | Result |
|---|---|
| the event stream at rest | 1.00 sweeps/s, 1.39 passes/s, 1.20 wake-ups/s (with the 5 s rest before the review: 0.20 / 0.57 / 0.37) |
| a quiet desktop (0.48 short loads a second) | 1.66 sweeps/s, 4.34 passes/s (before the review: 0.91 / 3.45) |
| an app at work all the time | 9.5 sweeps/s, 16.2 passes/s |
| a limit's reaction, interrupts that work | 0.1 ms after the crossing |
| every interrupt lost, random temperatures and load | 5.1 ms with a polled trip reached, 41.8 with any trip reached, 101.8 under load, 125.1 at rest; before (100 ms sweep and its 12.5 ms leeway): 112.5 |
| every interrupt lost, 95 C reached at 220 C/s | acted on within 65.0 ms (before: 64.0) |
| the fixed level (`piano-cpufreq=2`), interrupt lost, 95 C at 220 C/s | 63.0 ms (Step 89's fixed level: 5.26 s from under 70 C, 4 ms from 70 C up at its 5 ms poll; before the review's fix: 4.8 s) |
| PianoPower's battery alone at 48 C, the ADC absent or cooler | the guard hot after at most 991.6 ms (before the review's fix: 5.3 s from a normal state, 1.04 s from 47.9 C); readings at most 1001 ms apart in any state |
| charging (1.5 A), interrupts lost | 85 C acted on within 104.5 ms (before the review's fix: 938 ms) |
| the GPU starts, no core at work | the guard in force within 286 ms with gpu-votes-follow's calls, 946 ms without |
| the GPU at work, no core, interrupts lost | a passive trip beside it acted on within 5.0 ms (its warm trip had brought the faster guard) |
| a threshold record taken in the middle of a step | processed by the very next pass, an interrupt sweep (24 of 24; 9 of 24 before the review's fix) |
| nothing at work, interrupts lost: the accepted case | at most 994.9 ms (below); 111 ms once the heartbeat has found the line dead (within 12.1 s in the test, 4 x 5.6 s by construction) |

  **The accepted case** (lead decision on the review's P1-4, 2026-12-23). An interrupt line that died within its detection window,
  a heat source with no activity signal, and everything else idle (no core and no GPU at work, no charging, no boot boost): a limit
  is acted on at the next rest sweep. Measured in the model (scene `residual`: 400 phases, 10 C/s from 83 C, the line dead and not
  yet found): 85 C acted on after at most 994.9 ms (mean 0.46 s). By construction: at most 1 s + 1 ms (the wait rounded up) + one
  pass while PianoThermal sets the CPU frequency, for PianoPower's exact battery deadline comes with the rest sweep and takes the
  leeway away (plus the kernel's own timer slack, inferred under a millisecond); 1.125 s + one pass without CPU control. In it:
  Policy's passive step and critical halt, a CPU zone's first trip (85 C; its 5 ms trip polling then has the 95 C ladder 5.1 ms
  after its crossing in the same scene). Not in it: the GPU's own governor (PianoA830). The reason on record: Linux and the stock
  design have no dead-line detector at all (a zone at rest waits for its interrupt), and heat sources without a signal are slow.
  The detection window: a heartbeat every 5 s, one controller in turn, so four rounds (20 s; 22.5 s by construction).
  Work signals used: the scheduler's load events, the GPU's DCVS load word and gpu-votes-follow's call, PianoPower's pack current.
  None reaches PianoThermal today, and none is added here (a ledger row): an open neural-processor session (PianoFastrpc,
  PianoCdsp), a streaming camera (PianoCamera), an active video decode (PianoVideo calls `piano-thermal-skin-temps` on
  PianoThermal's messages and on a 5 s tick while its cap is open, a call PianoA830 and PianoPower make too, without the session's
  state), the torch (PianoTorch only reads `BoardTemperaturesDeciC`), the modem and Wi-Fi.
- `test_thermal_stall.py` with `thermal_stall.cpp`, and `stall_watch_host.cpp`: the thread stopped at every place of a pass (§18).
- `test_thermal_events.py --mutants`: one fault at a time (a scheduler event that brings a sweep, no guard, a window that does not
  move, no heartbeat, ...); each must be found.

With the DT, `tooling/k27/check-tsens-irq.py` compares the SPI table (`uplow_host --map`) with every TSENS node (names, cells,
trigger, inherited parent) and prints which PDC pin feeds each line.

#### 13.8 The synthetic test on the tablet (nothing heated)

`piano-thermal-irq-test=N` puts, per controller, the hottest cool sensor's upper threshold N tenths of a degree above its reading
for `-test-s` seconds and then restores its window. The test starts at PianoThermal's first poll; the rest of the boot warms the
hottest sensors by a degree or more, so N = 10 (1.0 C) crosses without any load. Expected lines (numbers are examples):

```
PianoThermal: uplow: tsens0 cpu0: SPI 771 (INTID 803, level) attached (0): readback 0xa003 (group 1 1, enabled 1, edge 0, priority 0xa0), router 0x...
PianoThermal: uplow: tsens0 cpu0: proof on s7 cpu-0-3-0 at 41.2 C: upper 36.2 C -> interrupt in 0 ms, lower 46.2 C -> interrupt in 0 ms (found: mask 0x..., int-en 0x...)
PianoThermal: uplow: live: 47 sensors armed on 4 controllers, each at the next trip of its own consumers (tsens0 s1: -204.0..85.0 C); masks tsens0 0x0 tsens1 0x0 tsens2 0x0 tsens3 0x0; a heartbeat every 5000 ms
PianoThermal: [23s] uplow: test: tsens0 s7 cpu-0-3-0: upper interrupt at 42.3 C after 17.6 s (threshold 42.2 C, from 41.2 C; SPI 771 count 3): PASS; threshold back to 85.0 C
PianoThermal: [61s] uplow: test: done: 4 passed, 0 missed, 0 without a crossing
```

Failure meanings:

- `uplow: OFF (proof: tsensN sS ...: upper threshold ... and no interrupt in 250 ms (status 0x..., int status 0x..., mask 0x...,
  SPI 77x count 0)) at the start`: the line was not delivered. Status bit 18 (0x40000) set means the hardware saw the crossing and
  the interrupt did not arrive; bit 18 clear means the threshold write did not take (compare the `found` values).
- `NOT attached (0x...)`: no ArmCpu slot or the INTID taken (another kext).
- `uplow: OFF (storm: SPI 77x stayed up ...)`: masking does not drop the line (its level comes from elsewhere).
- `uplow: OFF (stormy: ...)`: a burst of late or spurious threshold events.
- `MISSED` or `NO HEARTBEAT` lines: a crossing or a heartbeat without its interrupt; three in a row end the path.
- `tsensN lost its setup`: the controller was reset by someone else; its thresholds and enables were written again.

#### 13.9 Risks and open questions

1. TM_INT_EN's bit order is not in the specification read; the path writes Linux's value (7) only when the boot stages left it
   otherwise, which also sets the critical interrupt's enable: its SPI (484-487) has no handler and stays disabled at the GIC, and
   the critical *thresholds* and mask are not touched. Restored as found when the path ends.
2. TM_UPPER_LOWER_INT_STATUS's latch semantics are not documented; the handler masks on the TM_Sn_STATUS violation bits as Linux
   does, and the host test runs every scene with no latch, a latch of unmasked interrupts and a raw latch.
3. A sensor without a reading at the start is armed at its first reading; until then the guard sweeps run.
4. The handler runs on the boot CPU with a spin lock the thread holds for a few register accesses with interrupts off; a storm on
   CPU 0 is bounded by the guard (2000 entries).
5. Suspend: the upper interrupts stay armed across a sleep while the path is live (Linux's rule); whether one wakes the SoC from a
   deep state depends on the PDC (not programmed here) and the sleep driver.
6. Not done: the critical interrupt and thresholds. The critical thresholds read 204.7 C on the tablet (the review's reading:
   unprogrammed); Linux does not program them on this controller version either (`tsens.c` writes CRIT_THRESH only before
   VER_0_1, and its critical handler only clears the watchdog bark and masks a violated sensor's critical interrupt), so the
   controller's own critical line is no backstop on either side. Programming them is a separate item (ledger), with its risks: the firmware may
   route a critical violation to a hardware reset (SROT), and the registers' ownership under Gunyah / TZ is not known.

### Scheduler-driven CPU frequency (k27 0155)

With `piano-cpufreq=3` and both CPU LEVEL_SET FastChannels mapped, the governor uses context switches and
quantum expirations to request clock changes; no timer samples the load. Each thread carries a 32 ms half-life load estimate.
Each CPU also tracks continuous busy time across handoffs. Only running CPUs contribute to the cluster request.
The thermal thread sets the power and thermal limits, reconciles the last requested level and handles firmware
readback, whenever it runs (§13.4). The residency counters time every level the callbacks set. PerfMax and sweep pins keep control
of their requests. A quantum can raise the clock only if it can acquire the writer lock immediately.

A saturated core climbs a duration curve (2026-12-20; it replaced the 2026-12-13 snap, which sent a cluster to its
ceiling as soon as a core read 85 % busy, at any clock). A core's unbroken run (no idle gap of 1 ms or more) raises
its demand to 65 % of the top after 8 ms (Prime 2841.6, Perf 2400 MHz), 80 % after 16 ms (3513.6 / 2918.4 MHz: the
last levels before the firmware cost table's +15 % per MHz step) and the top after 32 ms (one PELT half-life), under
the cluster ceiling (thermal limit, power and perf caps). The 16 ms rung is a floor. A short run with high
estimated demand can request more in battery High Power. An idle cluster still drops at once.
A 4320 MHz request does not establish delivery. Check the firmware level and clock sample separately.
Every Energy Mode on a measured battery (High Power,
Balanced, Low Power, the battery-low range) keeps the firmware sustained ceiling (Prime 4089.6 MHz) or any lower applicable cap. It is the
last step of every poll's cap selection (`perf::applyOnBatteryCap`, after the full-table / policy / sweep branch, the burst
and the launch pin), so it also holds with the default full table, in a sweep, on unplugging at 4320 and on an Energy Mode
change on battery. External power permits a 4320 MHz request when eligible. Host replays include `tests/schedutil_host.cpp`
testCurveReplays; cap selection: `tests/thermal_host.cpp` testBatteryCap.

Read `machdep.piano_cpufreq_sched` for readiness, mode, context switch and quantum update counts, the number
of scheduler-driven FastChannel changes, the poll decisions at the top step (`saturated_snaps`) and the two
load shares (`target_permille`, `boost_permille`). As root, write `machdep.piano_cpufreq_schedutil=0` to use the polled
governor or `1` to resume event-driven requests. Tracking continues while requests are disabled.
`piano-cpufreq-schedutil=0` starts in polled mode. The separate `piano-cpufreq-inherit=0` boot option leaves
utility and background thread-group recommendations at XNU defaults. The load intervals below describe the
polled path. The Android comparison mode retains its own governor.

### The clusters' memory vote

Each cluster needs the DRAM rate that stock's `qcom,memlat` maps its clock to (`Sm8750ClusterMemoryKbps`, from 547 MHz up to 4761 MHz
at the last step), and the higher of the two is voted (`PianoCpuIcc.cpp` over `Sm8750BandwidthVotes.h`). A gear that
this tablet must not use is left out of what is sent ([DDR gears](ddr-gears.md)). The scheduler's callbacks,
the storage clock floor, the stall watch and the end of each pass of the thermal thread say when a clock moved. A higher need counts
once it lasted 8 ms, so a burst that ends sooner moves nothing. A lower one counts after 64 ms without more, by the most needed in
that time. Two thread calls send it; the thermal thread never waits for the RSC. A vote the RSC did not take is sent again after 64 ms.
No vote stands while the thermal thread forbids it (critical, a cut, a hot battery, an invalid sensor, an unresolved SCMI request:
`cpuicc::voteAllowed`) or across a system sleep, which waits for the withdrawal. The vote is this client's part of the shared RPMh words
(SH1, SH0, MC0, ACV), so the GPU's, the display's and the DSPs' stand beside it. `machdep.piano_cpufreq_state` shows it as
`cpu_bcm=1 ready=1 want_kBps= applied_kBps= changes= failures= park_failures= error=` with the MC0 and SH0 fields,
`ddr_skip_mhz=`, `ddr_max_mhz=` and `dram_hold_ms=`.
`piano-cpufreq-mem-bcm=0` leaves the clusters without a vote.

An unprivileged workload whose memory bandwidth saturates LLCC and DDR even after thermal throttling lowers the CPU clocks
(such as sustained all-core LLM inference in `DirectInfer` or `llama.cpp`) may hold the CPU clusters' memory request at
`Sm8750BandwidthHighestPeak` (`4761 * 4000` kB/s across both `SH0` and `MC0`) through `machdep.piano_dram_hold_ms`
(`CTLFLAG_ANYBODY`, `DramHoldLease.h`): writing `1..10000` replaces the hold window in milliseconds from now (renewed while the
workload runs, shortened by a smaller write, or released immediately by `0`; values outside `0..10000` return `EINVAL` without
altering an active lease), and reading returns the remaining milliseconds (`0..10000`). A delayed thread call wakes the voter at
expiry so the 64 ms step-down starts even when the CPU clocks have not moved. System sleep clears any active lease, and the
`Votes::Heat` (`cpuicc::voteAllowed` false on critical / battery 48–55 C) and `Votes::Sleep` withdrawals sit above the lease.

### The clusters' clock lease: `machdep.piano_cpufreq_hold_ms` (W-642, 2027-01-02)

For a program whose CPU work comes in turns with the NPU's or the GPU's. Each turn leaves both clusters idle for tens of milliseconds;
the next piece of CPU work is shorter than the climb from the lowest level (the section on the scheduler-driven frequency). Any process may write it, by the rules of
`piano_dram_hold_ms`: `1..10000` replaces the window from now, `0` gives it back, anything else is `EINVAL` and leaves a running lease
alone, and reading returns what is left. Renew it while the work lasts. While it runs neither cluster's demand is below the floor,
idle or not.

- **The level**: `machdep.piano_cpufreq_hold_mhz`, root writes, one value for both clusters, default 3072, `0..5000`. It is the fastest
  level at or under the value, as the sweep's pin; 0 or less than a cluster's lowest level is no floor.
- **The place**: `schedTarget` (`SchedulerCallbacks.inc`), beside the video's and storage's floors and before `Policy::target`'s ceiling.
  The callbacks and each pass both ask it. It is not in `Governor::floorLevel()`: that one stands until the next pass, after the lease
  has ended. Without the callbacks (`piano_cpufreq_schedutil=0`, a sweep pin, PerfMax) `cpuPlanDomain` applies the same floor.
- **Every ceiling is above it**: junction limit and cut, skin, battery temperature and charge, Low Power Mode, the stall watch. The floor
  comes back when the ceiling lifts.
- **Its end**: an idle cluster has no context switch that would lower its clock, so a thread call does at the deadline; nobody has to
  notice that the writer died. A write the firmware's limit between two writes refused is tried once more 6 ms later, and then left to
  a pass. The tablet's sleep ends it before the thermal thread parks, because a parked cluster stays at its level; a write until the
  wake is `EBUSY`.
- **The memory follows**: the clusters' memory vote goes by their clocks, so 3072 MHz on both asks for the 3686 MHz gear while it lasts.
- **The state**: `cpufreq_hold_ms=` (left), `cpufreq_hold_mhz=`, `cpufreq_holds=` (times taken; a renewal in time is the same lease) and
  `cpufreq_held_ms=` (in all), after `dram_hold_ms=` in `machdep.piano_cpufreq_state`.

What it costs at rest is not measured. The sweep pins at 3532 / 3513 MHz took the idle desktop from 3792 to 4880 mW (section 17, measured
before the memory followed the clocks). By the firmware's cost table (a level's cost goes with clock times voltage squared) 3072 MHz is
about three quarters of that: 0.8 W, an estimate. An idle CPU does not escape it: awake, cpu0-5 wait in `WFI`, and the clusters' deep
state `cl5` is not asked for ([power.md](../power.md) 2.2), so clock and voltage stand. A program can take more than that with one busy
thread, so there is no further limit on battery or in Low Power Mode.

Tablet check, a minute, on battery: `piano-cpu-hold turns`, then `piano-cpu-hold power` (`tooling/native/piano-cpu-hold`). Expect
`lease=1` at 3072 MHz on both clusters from the first additions on, and `cpufreq_hold_ms=0` with the clocks down after it.

### 14. The stock-level CPU policy: `machdep.piano_cpufreq_perf` (2026-11-22)

The owner's priority of 2026-11-21 (performance first: CPU clocks and DVFS behaviour at the stock Android levels, under the same
thermal limits) and of 2026-11-22 (macOS Low Power Mode is the one performance switch). `Perf.h` (portable, host-tested in
`thermal_host` testPerf), selected at run time by the root sysctl `machdep.piano_cpufreq_perf` (boot default `piano-cpufreq-perf`,
0), only with `piano-cpufreq=3`:

| policy | power caps | hard cap | skin step table | burst | load decisions |
|---|---|---|---|---|---|
| 0 (before) | by the measured power source | `piano-cpufreq-legacy-cap0/1` (2400 / 2438: the v13.1x line's cap0/1) | none | none | 100 ms, 3 ticks down |
| 1 (stock-level) | by PianoPolicy's profile whatever the source (Balanced / Power Saver) | `piano-cpufreq-cap0/1` when given | on (`piano-cpufreq-skin`) | to 2745 / 4089 MHz (`-burst0/1`) | `machdep.piano_cpufreq_perf_tick_ms` (20), downs held `piano-cpufreq-perf-down-ms` (100) |
| 2 (beyond stock) | as 1 | as 1 | off (the sustained 3532.8 / 4089.6 ceilings) | to 3532 / 4320 MHz (`-burst-max0/1`), over sustained only while open | as 1 |

- **Virtual skin**: the stock thermal daemon's sensor from the board thermistors of §12 (batt 500, quiet 131, charger -9, wifi 89,
  msm 232 per mille of 1000, + 1.6 C). When the DSP drives the charger pin, the other four inputs are scaled up to the full
  weight. Readings are the ADC's last round (`piano-thermal-adc-s`, 30 s).
- **Skin step table** (the stock normal scene): cpu0-5 2745.6 MHz from 15 C, 2400 at 37 C, 1996.8 at 39, 1555.2 at 41-44,
  1363.2 at 45, 960 at 46, 748.8 at 48; cpu6-7 3072 from 15 C, 2649.6 at 34, 1958.4 at 37-39, 1689.6 at 39.5, 1401.6 at 40,
  1017.6 at 44; each step leaves only under its own clear point. A sensor fault uses the lowest step.
- **Burst**: macOS gives the kernel no launch/animation hint, so a burst opens at a load onset (the governor wanted more than its
  ceiling on this decision and not on the one before), lasts at most `piano-cpufreq-burst-ms` (1500), the next one needs a new onset
  and `piano-cpufreq-burst-gap-ms` (500); none from the skin boost limit (`piano-cpufreq-skin-boost-limit`, 48 C) and none on Power
  Saver. A sustained load stays on the table's cap.
- The thermal limit (§8 item 8) stays on top in every policy. When the sensors are read does not depend on the decisions (§13.4).
- A level above sustained refused by the firmware (policy 2) turns that off for the boot without counting toward SCMI backoff.
- Lines: `cpufreq: perf policy (machdep.piano_cpufreq_perf, now N): ...` at start, `[Ns] cpufreq: perf policy N (...)` per change,
  `[Ns] perf: policy N (...), tick N ms, ...; skin NN.N C (batt .. quiet .. charger .. wifi .. msm ..); c0 step i cap N MHz, perf cap
  N MHz, N bursts N ms; c1 ...` every 30 s. `machdep.piano_cpufreq_state` (read only): the mode, the tick, the skin and per cluster
  the level, ceiling, perf cap, step, bursts and the residency per level since boot (ms), for before/after windows from user space.
- PianoPolicy `piano-policy-profile=2` (docs/policy.md): Low Power Mode on = Power Saver (profile 1, the GPU ceiling), off =
  Balanced (profile 2) whatever the power source.
- **High Power** (profile 3, 2026-11-22, macOS Energy Mode's third option, docs/policy.md §12): the external-power caps whatever the
  source and, with the perf policy >= 1, the clusters' top levels as the perf cap (`piano-cpufreq-hpm0/1`, 3532 / 4320 MHz), over
  the firmware's sustained level unless a level above it was refused this boot (then sustained, 4089.6 on cpu6-7), no skin table,
  no onset burst; the hard caps (`piano-cpufreq-cap0/1` when given), the boosts and the thermal limit (`piano-cpufreq-hot`) stay on
  top. With policy 0 High Power changes nothing (the measured source's caps). The service publishes `piano-thermal-profiles` = 3
  (PianoPolicy sends 3 only then); `machdep.piano_cpufreq_state` begins `perf=N profile=M above_refused=A/B` and ends each cluster
  with `limit_mhz=N hot_dC=N` (the thermal limit's level, the hottest cpu zone). energy-e23 (2026-11-22): the mode plumbing works
  (High Power ran a 1-thread load in 10.9 s vs 14.5 s Automatic, 20.9 s Low Power); cpu6-7 stayed at the 95 C limit's level
  (2649-3513 MHz, zones 90-95 C most of the time, a few readings above 95 C) with the High Power cap 4320 in place and no refusal:
  the thermal limit, not the mode, set the ceiling (step_wise: down at 95 C, up only under 90 C).

### 15. The full table: `machdep.piano_cpufreq_fullopp` (2026-11-22)

The owner's decision of 2026-11-22 22:43: the CPU on Android's whole frequency table and Android's thermal policy, as the GPU's
full-table line. `Perf.h` (host-tested in `thermal_host` testFullopp), at run time `machdep.piano_cpufreq_fullopp` (root, 0/1;
boot default `piano-cpufreq-fullopp`, 1 since 2026-11-24 gpu/throttle1), acting with `piano-cpufreq=3` and the perf policy >= 1 (§14); 0 = §14 unchanged.

- **Table**: the firmware's 16 + 16 levels (NCC0 384..3532.8 MHz, NCC1 1017.6..4320 MHz, the same lists the stock Android's cpufreq
  policies show); with the full table every level is allowed, 4204.8 / 4320 above NCC1's sustained 4089.6 too (a refusal turns
  that off for the boot, as in §14). The start line `cpufreq: domain N table (MHz:power cost:latency us)` logs the firmware's own
  power cost per level (SCMI DESCRIBE_LEVELS); the CPU voltages are the firmware's and are not visible to the kernel.
- **Scenes** (the stock thermal daemon's CPU rows on the virtual skin of §14): Energy Mode Automatic and Low Power = the normal
  scene (the §14 step table, boosts until 48 C; Low Power keeps the Power Saver caps on top); High Power = the nolimits scene
  (no cap below 51 C virtual skin, 748.8 / 1017.6 MHz from 51 C, clear 50 C, boosts until 51 C). Below a scene's first trigger the
  cap is the table's top (`piano-cpufreq-hpm0/1`).
- **Battery limit** (every stock scene): at or under 3 % 1785.6 / 1401.6 MHz, at or under 1 % 1363.2 / 1401.6 MHz, cleared at 4 %
  / 2 % (PianoPower's `CurrentCapacity`, read every 10 s); no burst or boost while it holds.
- **Silicon rule**: the configured passive trip (95 °C by default), normally released under `piano-cpufreq-fullopp-release`
  (87 °C by default, with earlier recovery in §16) one level per `piano-cpufreq-fullopp-rise-ms` (100; §14's policies keep `piano-cpufreq-rise-ms`,
  1000); no temperature gate on bursts and boosts beyond the thermal limit itself (`piano-cpufreq-fullopp-gate=1` keeps §14's). The
  critical cut (125 C - margin) and the protection policy stay as they are.
- **Launch clamp** (2026-11-29, `machdep.piano_cpufreq_launch_clamp`, root 0/1, see Knob table for defaults; host
  tests `thermal_host` testLaunchClamp): the launch pin (cpu0-5 2745.6, cpu6-7 4089.6 MHz, floor = cap, 1.5 s after an app or
  app-extension exec) is held under the thermal limit instead of being cancelled at its first step: the Governor keeps floor and
  ceiling under the 95 C limit, so cpu6-7 run at min(4089.6, the limit's level) and return to 4089.6 when the limit releases inside
  the window, as the stock launch hint does (min <= max under the kernel's step_wise). Before, any step of the limit (even 4320 ->
  4204.8) cancelled the pin and cpu6-7 fell to the scene's skin step for the rest of the launch (at 40-41 C virtual skin: 4089.6
  for ~0.4 s, then 1401.6 for ~1.7 s of a System Settings pane). Bursts, the input boost and `piano-cpufreq-fullopp-gate=1` keep
  the gate. With the switch on, bursts and boosts also follow the stock boost limit's hysteresis: none from 48 C until the virtual
  skin is under 45 C (nolimits: 51 / 49 C; an Energy Mode change while latched is judged on the new scene's points). No skin step,
  sensor or offset changes. 0 = the rule before.
- **Power states** (2026-11-29; host tests `thermal_host` testPowerStates, testBalanceGate, testBatteryStrict). By the measured
  power source (not the profile's power, which Automatic and High Power report as external on battery too), the battery's balance
  and state of charge, and the Energy Mode: `ac-strong` (external power and the battery not draining, below), `ac-weak` (external
  power with the battery draining, or a source under 5 W), `battery-high` (battery, High Power), `battery-auto` (battery,
  Automatic; also a source not read yet), `low-power` (Low Power, either source), `battery-low` (battery under
  `machdep.piano_cpufreq_battery_strict_pct`, root 0..100, 0 off, boot default `piano-cpufreq-battery-strict-pct` 30: entered under
  30 %, left at 33 %, whatever the mode; the state of charge is the one the battery limit reads, PianoPower's `CurrentCapacity`
  every 10 s). The GPU side uses the same names and takes `ac-strong` from this computation. At or above the strict threshold the
  battery states follow the Energy Mode.
  - Battery balance** (`ac-strong`): read once a second from PianoPower's `PianoCharge` (fresh within 10 s): the net battery
    current = the valid gauges' `Pack0MA` + `Pack1MA` (sample at most 5 s old) and the source's capability (a fresh PD contract's
    `ContractMV` x `SourceMA` or `VBUS` x `AppliedICL`, the larger). A source under 5 W (`piano-cpufreq-ac-min-mw`; a PC USB port
    gives 2.5 W) is never released; a sane source is released at once when plugged. At or above
    `machdep.piano_cpufreq_ac_hold_pct` (root 0..101, default 80) it is always released (near full the charge current tapers to ~0
    and the battery may cover load spikes at the hold). Under it the release drops after 60 s of continuous draining
    (`-ac-window-ms`, counted only under the hold point: every reading under -100 mA, `-ac-deadband-ma`, with no charge or hold
    reading in the window) whose mean is under -300 mA (`-ac-grace-ma`) from `machdep.piano_cpufreq_ac_drop_pct` (default 70) up,
    or under -100 mA below it; charging, holding or a taper at ~0 mA never counts as draining. Dropped, it is released again after
    30 s (`-ac-return-ms`) of readings at or above -100 mA, or at the hold point; a drop within 5 min of the release before it
    doubles the next return hold (up to 5 min), 5 min released resets it.
  - **Performance floor** (`machdep.piano_cpufreq_ac_floor`, root, 0 = off or cpu6-7's floor in MHz up to 3072; boot default
    `piano-cpufreq-ac-floor`, 1958; cpu0-5 `piano-cpufreq-ac-floor0`, 1555): in `ac-strong` (Automatic and High Power;
    `piano-cpufreq-ac-floor-auto=0` keeps it to High Power), in `ac-weak` with High Power (the GPU's rule: a weak charger keeps
    the floor, as unplugged does; not when the battery is warm or hotter — the guard reads the demoted `ac-weak` with the High
    Power leg off) and in `battery-high`. The values are the hispeed levels (1958.4 / 1555.2 MHz, the level one busy load decision
    jumps to anyway), so an interaction starts there instead of climbing from 1017.6 / 384 MHz. `battery-high` also keeps the launch
    pin, clamped as on power. Cost: idle power while the floor holds (both clusters at a higher operating point while idle;
    DESCRIBE_LEVELS rates a busy cpu6-7 core at 116018 at 1958.4 MHz vs 44022 at 1017.6 MHz, a relative figure, not a watt model),
    paid on external power only while the battery is not draining.
  - **Low Power cap** (`machdep.piano_cpufreq_lpm_cap`, root, 0 = the Power Saver caps alone or cpu6-7's cap in MHz, 1017..4320;
    boot default `piano-cpufreq-lpm-cap`, 1958; cpu0-5 `piano-cpufreq-lpm-cap0`, 1555), on top of the Power Saver caps (1785.6 /
    1958.4) in `low-power`, applied last so no pin or burst lifts above it; Low Power keeps no boosts. cpu6-7 1958.4 is the stock
    daily scene's cap at 37-39 C, where a System Settings pane measured about 1.0 s; cpu0-5 1555.2 is its cap at 41-44 C.
    `battery-low` takes the same cap in every mode (the Power Saver caps when the switch is 0), no floor, and no launch pin above
    the cap.
  - `battery-auto` and `ac-weak` in Automatic keep the policy as it was; `ac-weak` with High Power takes the floor above. In Automatic the normal scene's skin steps stay on top of the floor. Every floor is a Governor floor (never
    above the ceiling) and every cap a minimum, so the 95 C limit, the scene's skin steps (nolimits 51 C: 748.8 / 1017.6), the
    battery limit and the hard caps always win.
- **WALT-like demand** (`machdep.piano_cpufreq_walt`, boot default `piano-cpufreq-walt`, 0; perf policy >= 1): each core's window
  work = busy share x the cluster's frequency in that window, a history of 5 windows, demand = max(latest, mean); the cluster's
  demand is the max over its cores; the governor wants demand / 0.8, hispeed at >= 90 % busy, ups at once, downs held as in §14.
- **SCMI limits** follow [Arm DEN0056E §§4.5.3.5–10](https://documentation-service.arm.com/static/65f16c7ca1811e3f64baa2f6#page=77).
  `scmi_domains` comes from protocol attributes. Startup describes every domain, reads its range (0x06) and
  logs the wire keys. Only the two CPU domains have a mapped governor. Extra domains stay read-only.
  The CPU state reports `lim_min` and `lim_max` in MHz (−1 when unknown), `lim_keys` in min/max order,
  `lim_get` status, `lim_at_ms` sample uptime, `lim_write` permission, `lim_sets` attempt count and `lim_set`
  last SET status (meaningful after an attempt). `limit_mhz` remains the local thermal limit. Range reads
  follow periodic level verification when supported. Check freshness before comparing to `fw_mhz`.
  In mode 3 a target above a confirmed inherited cap can raise the maximum to the guarded ceiling.
  This requires domain bit 31, a fresh unchanged maximum and valid, cool sensors. SET (0x05) uses the
  ceiling's wire key and zero for the unchanged minimum. Readback verifies the new maximum. Refusal,
  a changed cap or failed verification stops further widening. The maximum is a firmware range, independent
  of the temporary PerfMax lease. Lower targets and safety cuts still use LEVEL_SET.
- **Measure clocks** in governor mode (`piano-cpufreq=3`). Read `sysctl -n machdep.piano_cpufreq_measure`, then
  issue `sudo sysctl -w machdep.piano_cpufreq_measure=1`. Requests coalesce. Wait for the completed count to
  advance and read `sysctl -n machdep.piano_cpufreq_state`. Check `measures`, uptime `clk_ms` and
  `clk=0:MHz,...,6:MHz,7:MHz`. Zero means no sample. The poll thread binds sequentially, checks the CPU ID
  before and after timing and publishes the completed sweep together. Odd completed counts walk the
  topology forward and even counts in reverse, keeping CPU labels fixed to expose wake or order bias. Best of three 200,000-add chains
  assumes one cycle per dependent add. Interrupts stay enabled. This wakes cores and pauses policy sampling
  briefly, so use it outside scored runs. It neither sets an OPP nor requires fullopp or sweep pins.
- **Test only** (`piano-cpufreq-sweep=1`): `machdep.piano_cpufreq_sweep0/1` pin a cluster at the fastest level <= the MHz written
  (floor = ceiling; no scene, burst or boost; the power and hard caps and the thermal limit on top; 0 = free).
  With the full table or the sweep a LEVEL_GET per cluster every `piano-cpufreq-fw-check-ms` (1000) compares the firmware's level
  with ours (`fullopp: domain N: the firmware reports ...`).
- During a guarded PerfMax lease, `machdep.piano_cpufreq_perf_max_options` defaults to 0.
  Bit 0 relaxes the base pin below half a CPU of demand. Bit 1 caps the normal firmware check interval at 250 ms.
  Bit 2 (value 4) shortens just the second check to at most 125 ms when a settled Prime read is below the
  top request on external power with dark idle inactive and the ceiling still at the top. This runs on the
  next eligible policy tick. Both settled reads and the existing ceiling checks still apply.
  By default a persistent shortfall gets one reassertion until a settled match, a target change or a rebase.
  Clear bit 2 to restore the normal interval.
  Bit 3 (value 8) permits additional top requests on either cluster during a pinned lease.
  Compare 4 with 12 to keep Prime confirmation fixed. Each cluster waits at least 2, 4, 8 and then
  16 seconds between attempts, including refusals. Each repeat needs two consecutive eligible settled
  under-reads after the last attempt. Missed reads and ineligible samples break the pair. GET cadence
  stays unchanged. A match, accepted target change or rebase starts a new episode.
  Repeats require measured strong AC, screen awake, cool recovery with the battery guard enabled,
  a valid skin envelope, a valid junction sample below trip, and the target, request, limit and
  effective ceiling all at the top. Sweep pins, light base operation and above-sustained refusal
  exclude the affected cluster. Clearing bit 3 restores the one-shot rule.
  `fw_reasserts` counts accepted repeats. `fw_post_checks` counts those followed by a successful, settled
  next read with no intervening accepted request or rebase. `fw_post_matches` counts exact matches among
  those reads. Compare counter deltas over the same interval, allowing for pairs crossing either boundary.
  A match does not establish a clock change. The `res_ms` histogram mixes accepted requests with readbacks.
- Lines: `fullopp: machdep.piano_cpufreq_fullopp now N ...` at start, `[Ns] fullopp: on|off, walt on|off` per change, `[Ns]
  fullopp: on, scene normal|nolimits, walt .., battery N % (limit level N), launch clamp on|off, boost limit latch set|clear; c0
  step i cap N MHz, ceiling N MHz, sweep N MHz, fw N MHz (a/b differ), demand N MHz, pin clamped N ms, N cancels; c1 ...` and
  `[Ns] power: state S, charger N mW, battery N mA (mean N), released 0|1 (return N s), floor N / N MHz on|off, Low Power cap N /
  N MHz on|off, battery N % (strict under N %: on|off)` every 30 s; `[Ns] fullopp: boost limit set|cleared at N C skin ...`, `[Ns]
  fullopp: launch clamp on|off ...` and `[Ns] cpufreq: power state S (charger N mW, battery N mA, N %, MODE): floor on|off, Low
  Power cap on|off` per change. `machdep.piano_cpufreq_state` appends per cluster `scene_step= scene_mhz= sweep_mhz= fw_mhz=
  fw_checks= fw_mismatch= demand_mhz= pin_limited_ms= pin_cancels=` (ms the launch pin ran clamped under the thermal limit; launch
  windows the gate refused, 0 with the clamp), a segment `| fo fullopp= walt= soc= soc_level= measures= clk_ms= clk=cpu:MHz,...
  launch_clamp= boost_latch=` and a last segment `| power_state= charger_mw= ac_released= ac_floor= ac_floor0= ac_floor_on=
  lpm_cap= lpm_cap0= lpm_cap_on= soc_pct= battery_strict_pct= battery_strict= battery_ma= battery_mean_ma= battery_mean_valid=
  ac_return_ms= ac_hold_pct= ac_drop_pct=`.

#### Knob table

PianoThermal selects one column per governor tick from its existing power state, including the battery guards. The columns follow
the order in `perf::PowerState`. Startup uses `battery-auto` until the first power-state decision.

| Row | ac-strong | ac-weak | battery-high | battery-auto | low-power | battery-low |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `hot` (°C) | 95 | 95 | 95 | 95 | 95 | 95 |
| `launch_clamp` | 0 | 0 | 0 | 1 | 1 | 1 |
| `perf_tick_ms` | 5 | 5 | 5 | 5 | 5 | 5 |
| `schedutil` | 1 | 1 | 1 | 1 | 1 | 1 |
| `fullopp` | 1 | 1 | 1 | 1 | 1 | 1 |
| `perf_max` | 0 | 0 | 0 | 0 | 0 | 0 |

- `machdep.piano_knob_table` reads all rows followed by `knob_state=<state>`. Root writes space-separated rows such as
  `hot=90 launch_clamp=0,0,0,1,1,1`. Supply one value to fill a row or six values in column order. Writes clamp values to each
  row's bounds. A malformed write leaves the entire table intact and logs one line.
- Writing an existing `machdep.piano_cpufreq_<row>` sysctl sets an override across all states. `machdep.piano_knob_auto` reads the
  override count. Root writes `1` to clear the overrides. `machdep.piano_cpufreq_state` appends `knob_state` and each selected row as
  `name=value(t)` for a table value or `name=value(o)` for an override.
- `piano-knob-<row>=<values>` sets a boot row. For rows with a legacy boot argument, `piano-cpufreq-<row-with-hyphens>=N`
  sets all six columns and the row argument takes precedence. The legacy `piano-cpufreq-hot` boot argument accepts `0` for the
  compiled row.
- `perf_max` keeps its guard and lease duration. A newly selected nonzero table value requests one lease when the guard admits
  it. `1` requests 1800 seconds and larger values specify seconds up to 1800. A successful sysctl write retains override precedence
  after the lease ends, and the existing sysctl read reports whether the lease is active.

### 16. The hardware safety envelope: `machdep.piano_cpufreq_skin_policy`, `machdep.piano_cpufreq_battery_guard` (2026-11-29)

The owner's direction of 2026-11-29 13:3x: macOS draws more power than Android, so performance may be released beyond the stock
comfort limits as long as the hardware temperatures stay safe. `Envelope.h` (portable, host tests `envelope_host`) replaces the
stock skin steps of §14/§15 as the limiting skin curve; the silicon rules stay as they are.

- **Junction**. The trip is 95 °C with the stock 8 °C hysteresis in every power state and Energy Mode: the stock Android DT binds each
  cluster's cpufreq cooling device there (step_wise, 4 ms passive polling). The ladder clears on a falling poll below 87 °C, and
  below 92 °C with cool recovery: High Power with `perf=1`, `fullopp=1` and the safety-envelope skin policy, a valid skin under
  40.5 °C and a normal battery. Cool recovery raises a lower release to 3 °C under the trip. An explicit
  `piano-cpufreq-fullopp-release` replaces the 87 °C. `machdep.piano_cpufreq_hot` accepts 85 to 95 °C, the knob table clamps to
  them; a boot value goes down to 40 °C. The step-down backstop is the trip + 5 °C (100 °C), the cut is at 115 °C.
  `machdep.piano_cpufreq_state` tells the trip (`junction_trip_dC`) and why: `power_state`, `cool_recovery`, `skin_mC`, `batt_mC`. The
  skin's cap shows as `env_step0/1` from 0 up with `env_cap0/1` in MHz, and `perfcap_mhz` at or under it; the die trip as `limit_mhz`
  under the top level (3532 / 4320) with `lad_trip=1` and `lad_dn` rising. `ceil_mhz` is the lower of the two.
  History: a 105 °C trip on strong external power in High Power was tried on 2026-12-25 and removed on 2026-12-26: under an all-core load the firmware held cpu0-5 at 2200-3072 MHz of the 3532 requested (181 of 181 checks) and 10 minutes gave 3.6 % less work than at 95 °C (one run each).
- **Skin touch safety** (`machdep.piano_cpufreq_skin_policy`, root 0/1, boot default `piano-cpufreq-skin-policy`, 1; 0 = the
  stock comfort scenes exactly as before), on the same virtual skin, in every Energy Mode:

  | virtual skin (rising; left 1 C under each trigger) | cpu0-5 | cpu6-7 | stock normal scene there (cpu0-5 / cpu6-7) |
  |---|---:|---:|---|
  | under 42 C | no cap (3532.8) | no cap (4320) | 2745.6 down to 1555.2 / 3072 down to 1401.6 (steps from 34-41 C) |
  | 42 C to below 43 C | 2745.6 | 3072 | 1555.2 / 1401.6 |
  | 43 C | 2400 | 2438.4 | 1555.2 / 1401.6 |
  | 44 C | 1996.8 | 1958.4 | 1555.2 / 1017.6 |
  | 44.5 C | 1555.2 | 1401.6 | 1555.2 / 1017.6 |
  | **45 C ceiling** (left under 44 C) | 748.8 | 1017.6 | 1363.2 / 1017.6 |
  | 47 C emergency (left under 45 C) | 384 | 1017.6 | 960-748.8 / 1017.6 |

  The ceiling: IEC 62368-1 Table 38 gives 48 C (TS1) for a surface held in normal use for more than 1 min and less than 8 h, the
  same for every material (the back is an aluminium unibody); our virtual skin reads 0.5-1.5 C under the stock scale its weights
  were tuned on, plus the estimate's own error: 48 - 3 = 45 C. Bursts and the launch pin end at the ceiling (latched at 45 C,
  cleared under 43 C, instead of the stock 48 / 45 C). A skin fault takes the ceiling rung. In High Power the curve also caps the
  nolimits scene's free band above 42 C (that scene's own cap comes only at 51 C, above the touch limit).
- **Battery** (`machdep.piano_cpufreq_battery_guard`, root 0/1, boot default `piano-cpufreq-battery-guard`, 1), on the warmer of
  the ADC battery thermistor and PianoPower's `PianoCharge` `BatteryTempDeciC` (the charging policy's warmest reading: both gauges,
  that thermistor, the firmware's 0x202a; fresh within 10 s): the charge current is not its business
  (stock's battery rows, [charging-policy.md](charging-policy.md) §33). 45 C (left under 43 C) no performance
  release (no frequency floor: ac-strong is taken as ac-weak, battery-high as battery-auto), 48 C (left under 45 C) the Low Power
  cap in every mode and no bursts or boosts, 55 C (left under 50 C) the slowest levels 384 / 1017.6 MHz. No reading at all is
  never cool: the guard holds at least 45 C's step.
- Lines: `envelope: machdep.piano_cpufreq_skin_policy now N ...` at start, `[Ns] envelope: skin policy ...` and `[Ns] envelope:
  battery guard warm|hot|critical|normal at N C (sources)` per change, `[Ns] envelope: skin policy N, c0 rung i cap N MHz, c1 rung
  i cap N MHz (ceiling 45 C); battery N C (sources), guard on|off LEVEL` every 30 s. `machdep.piano_cpufreq_state` ends with `| env
  skin_policy= battery_guard= env_step0= env_cap0= env_step1= env_cap1= batt_mC= batt_valid= batt_src= batt_heat=`.
- **GPU on K2V thermal.** Skin policy 1 selects the docked GPU envelope (table 3), with or without the keyboard cover: since 2026-12-08
  the GPU skin policy does not consider handheld use, so the cover no longer selects anything. The handheld envelope (table 2) stays
  reachable by root for tests only (`machdep.piano_gpu_skin_profile=1`). Skin policy 0 retains the manual tables. The 45 °C pack threshold still removes the performance floor.
  The GPU pack cap steps at 50/52/54/56/58 °C and composes with the skin cap in every Energy Mode.
  [Profile selection, GPU rungs and stock comparison](gpu-dvfs-thermal.md#docked-and-mobile-skin-bands)

### 17. The GPU-active CPU floor: `machdep.piano_cpufreq_gpu_floor` (2026-12-16, updated 2026-12-17 and 2026-12-20)

The pad2 knob session of 20261216-s47/cpufloor pinned both clusters near the top while a GPU benchmark ran and gained +2.9 % on
the Geekbench 7.1 Metal GPU score (ksw 15381 against k0's 14920 / 14891) because the CPU feeds the GPU; the cost is idle power (idle drain 3792 mW
unpinned, 4880 mW with the sweep pin, 5463 mW with the higher k3 ladder). `GpuActiveFloor.h` (portable, host tests
[gpu_floor_host.cpp](../../package/PianoThermal/tests/gpu_floor_host.cpp)) ships that shape permanently, on by default with no new
switch: while the GPU is at work the CPU minimums rise for the activity window and fall when it ends, under every ceiling.

**Since 2026-12-20 (Step 81) the floor ships with no target** (lead decision, smooth-1220): on pad1 Step 80 Weather's GPU-bound
animation engaged it in 38 of 50 half-second samples and pinned cpu0-5 at 3,532 MHz for a demand of 650-1,370 MHz, with the hottest
zones at 101-106 C; the +2.9 % above is one run, under the 3 % rule. The engagement logic below is unchanged and still reported;
`machdep.piano_cpufreq_gpu_floor_mhz` (root writes) sets the target: `0` none (default, demand only), `-1` the levels of
2026-12-16 (3532 / 3513 MHz), `N` the fastest level at or below N MHz on both clusters. Any non-zero target closes on the
silicon gate: a cluster's floor ends when its hottest zone reaches gate-end (ceiling - 5 C) and re-arms below gate-open
(ceiling - 15 C); `heat=` / `heat_closes=` on `machdep.piano_cpufreq_gpu_floor`. The A/B on Step 81 (Weather and PianoGpuBench
at 0 / -1 / intermediate targets) decides whether a lower target returns in 82.

- **Signal.** `A830Dcvs::window` samples GMU XO counter `POWER_COUNTER_XOCLK_0`, the same counter KGSL reads for gpubusy.
  At each close the GPU thread publishes the trailing 100 ms load and busy means as one snapshot (`adreno830_dcvs_load`).
  It prorates the window at the 100 ms cutoff, and a CPU poll can read the latest mean even when several windows have closed.
- **Load, not busy (2026-12-20).** A window's load is its busy time scaled by its clock, `busy x clock / top clock` — the time the
  window's work would take at the top clock. Busy percent alone is not GPU load: 65 % at 1,100 MHz and 65 % at 342 MHz are three
  times apart. With the Apps grid open on pad1 (Step 78) the GPU ran 62-73 % busy at 1,100 MHz and the first rule of 2026-12-16,
  which engaged at 40 % busy, pinned c0 at 3,532 MHz against a demand of 1.3-2.0 GHz in every animation burst
  (`ANALYSIS-cpufreq-c0-hold-1219.md`). The polled busy of GB6's GPU workloads inside their scenes is 93-100 % at the top clock
  (REA-gpu-dcvs-subtest-ramp-1216; Photo Filter and Feature Matching were polled at their onset only, 71 % and 83 %). The window
  mean of the load over 100 ms at or above `engagePermille` (850 = 85 %) engages a floor; nothing engages at a
  clock below 85 % of the top however busy the GPU is (a GPU at 832 MHz is at most 76 % loaded). Continuously below it for
  `releaseMs` (500 ms) releases it (hysteresis, no flapping on a 90/80 % square wave). The floor follows GPU activity only
  (2026-12-17, S48 measured the idle ac-strong hold at 5351 mW against the 3792 mW floors-off
  baseline, +1559 mW; the GB7 gain needs it only while the GPU is busy). The separate pre-existing AC path — Perf.h's ac-strong /
  ac-weak PowerState logic and `piano-cpufreq-ac-floor` — is untouched. `lowPower` or `batteryLow` never engages and drops an engaged
  floor at once.
- **What the change keeps and moves (host test, two measured traces through the new rule and the rule of 2026-12-16).** The GB6
  polls give the same floor as before inside every scene: 3,339 of 3,339 scene ticks on for both rules. At a workload's onset the
  floor comes later than before, because 85 ms of top-clock load must collect in the 100 ms window where 40 ms of busy did: 90-100 ms
  after the first window where the onset is already 93-100 % busy (before: 40-50 ms), 260 and 480 ms where the polled onset is
  70 % and 52-61 % (before: 60 and 80 ms). The Apps grid's bursts (2.5 s at 62.5-72.8 % busy at the top clock, then 16.8-20.2 %)
  engaged the old rule in 20 of 20 bursts and the new one in none.
- **Levels.** Both clusters get a Governor floor of the pad2 sweep session's levels — `kGpuFloorMhz` = 3532 / 3513 MHz (the fastest
  level at or below each, cpu0-5's table top 3532.8 and cpu6-7's 3513.6). It is only a floor request: `Governor::enforce` clamps it
  to the ceiling, so the thermal limit, the skin steps and the hard caps always win, and the existing sweep test knobs keep working.
- **State.** `machdep.piano_cpufreq_gpu_floor` (read-only) reports `state=on|off`, `reason=` (idle / gpu), `avg=` (the 100 ms load
  mean, the quantity against the 85 % threshold), the engage and release counters and, appended, `busy=` (the unscaled 100 ms busy
  mean); the start log names the rule. Cost is idle power only while the GPU is at work - the floor never holds on AC alone; never
  in Low Power.
- **Pad check** (the lead's tablet lane runs these): with the Apps grid open `state=off` and c0 at its demand, not 3,532 MHz; during
  a GPU benchmark `state=on reason=gpu` with `avg` at 85 % or more while the GPU is at the top clock, and c0 at 3,532 MHz; Geekbench
  7.1 Metal GPU gain kept against the runs before the change (x2 against ksw's 15381, and the installed runs of 2026-12-17 at
  16443 / 16453); idle drain within 150 mW of the 3792 mW floors-off baseline (S48's idle hold measured 5351 mW, +1559 mW);
  `sysctl -n machdep.piano_cpufreq_gpu_floor` engages/releases before and after a GPU load window; per-run GPU cap residency (the
  tablet lane's cap-residency.py), because a CPU-zone 105 C trip capping the GPU would undo the gain until the cpu-trip GPU-cap fix is in.

### 18. The watch over the thermal thread: `machdep.piano_thermal_gap` (2026-12-26)

**18.1 Why.** Since Step 93 one pass of the thermal thread stands still for 2 to 25 s at random points, on both tablets (measured,
consoles of run-A-3, run-B-1 and run-B-2). Nothing else enforces the CPU temperature: the clusters keep their last level, and the
95 °C ladder, the 115 °C cut and the 125 °C halt do not act. The cause is not shown yet (18.8). This section holds whatever it is.
`StallWatch.h` has the limits, the word and the record; `StallWatch.inc` what is done; `PianoThermal.cpp` the hand-over.

**18.2 Who watches.** The scheduler callbacks that already set the clock (context switch, quantum expiry). They need no wake-up, timer
or thread of their own. They go on during a stall: measured, `load_kicks`, which only they count, rises while `sensor_polls` stands
(run-B-1 4638 to 4639, run-B-2 7818 to 7819, run-A-3 4667 to 4668), and the clusters' levels still move (run-B-1 lines 353 to 362).
A loaded core passes one at least every 10 ms (its quantum), so a loaded cluster is always watched; at rest the idle switches do it.
The cost is one comparison of one word per callback.

**18.3 How long the thread may be silent**, from the top of a pass (about when it read the sensors) or from the event that shortened the
limit, to the end of the next pass:

| State | Limit | The thread's own cadence | Derivation |
|---|---|---|---|
| load: a core or the GPU at work | **150 ms** | 100 ms guard, 112.5 ms with the timer's leeway | the steepest recorded rise is 299 °C/s (eight loops from cold). 150 ms and 20 ms for the cut are 51 °C: a die at 47 °C reaches 98 °C |
| hot: a sweep period of 50 ms or less (from 85 °C), or an upper-threshold interrupt | **75 ms** | 50 ms guard, 56 ms with the leeway | 30 °C up to the cut at 299 °C/s are 100 ms, less the 20 ms; from the 95 °C trip, where the ladder holds the die, 20 °C at the 62 °C/s measured there are 320 ms |
| rest | **2 s** | 1 s sweep, 1.125 s with the leeway | no clock to cut; a wake-up and the record only |

- 20 ms for a cut: at most 10 ms to the next quantum, at most 10 ms until the firmware takes a FastChannel word (**inferred**; the
  firmware's pick-up has never been measured by itself).
- Slopes (measured): 295 and 299 °C/s on pad1, 274 °C/s on pad2, eight loops from cold (`thload/samples.txt` lines 11 and 12 of
  the s94bcand and s94busbl runs, `load-B-L/samples.txt` lines 11 and 12); near the trip 62 and 46 °C/s.
- A pass that waits for a silent mailbox lasts up to 60 ms, and its reading is that old: hence from the top. After so long a pass the
  next follows at once and has at least a quarter of the limit.
- An event (load, a threshold interrupt, GPU work) may only raise the pace and bring the time forward, also when the time is over
  already. One that comes while a pass runs outlives the end of that pass, because the pass may have missed it. What the watch notes
  belongs to the pass it saw late; a callback that ends after that pass changes nothing for the next.
- The GPU's start brings the limit forward from its own notice. A look at rest also reads the GPU's load, for a start without one.
- The early look at the sensors before the limit, for the 105 °C state, is gone with that state: no scene needs it with the 95 °C trip.

**18.4 What it does when a pass is late under load** (`stallLook`):

1. Both clusters go to at most **1785.6 / 1689.6 MHz**, by FastChannel, under the domain's own lock taken with a try. The thread
   never stands while it holds that lock (it masks interrupts), so the path is safe wherever the pass stands, also between
   `cpuPauseScheduler` and `cpuResumeScheduler`. It never writes a faster level than the thread asked for. When the lock is busy the
   next look is 1 ms later. Derivation of the level: eight loops held 95 °C at about 2078 / 2092 MHz with the board at 46.5 °C
   (measured); the chosen levels cost 78 % and 73 % of that in the firmware's own power table, about 84 °C on the same hot board
   (**inferred**).
2. A mailbox request that is in flight, or was never answered, may be taken by the firmware at any time, also after the watch's
   word. So while there is one every look writes again, every 10 ms, and always a word that differs from the last: the level or the
   one below it, at the slowest level the two slowest in turn. (Whether the firmware looks at changes only is not known; the test
   model assumes it.) The hold is stamped when it is written, not when the look began.
3. The protections act on the watch's own reading, with its own critical hold: a cpu zone at 115 °C or without a reading takes both
   clusters to their slowest level; one second over 125 °C parks the GPU, whatever `piano-thermal-shutdown` says, and halts if it is
   on. The sensors' status words are plain loads without a lock, and the threshold interrupt's handler reads the same registers in
   interrupt context, so a callback may read them. **Not when the thread itself stands in a sensor stage** (`sweep`, `thresholds`,
   `windows`): a second core must not follow it into an access that may not return. There the safe level is all that remains: it holds
   the die under the trip, but nothing halts at 125 °C from another cause. The same holds once one of the watch's own looks has not
   come back within 10 ms.
4. The thread gets a new wake-up, from the callback and again from a thread call. The thread call also writes the console lines, counts
   the interrupts, parks the GPU and halts, for none of that may be done in a callback.

**18.5 The boot guard is left alone.** The guard resets the tablet when a core takes no interrupt for 20 to 30 s, and its call feeds
Gunyah's watchdog. The watch neither feeds that watchdog nor calls the guard (a static check in `tests/test_thermal_stall.py`). Its
thread call has priority HIGH; the guard's has KERNEL_HIGH, another group, so it cannot be kept waiting by this one. The watch's
signal to a core only adds to a count when the core takes it, so it cannot make a hung core look alive.

**18.6 How the thread takes the clock back.** While the watch holds a cluster, every write of the thread is clamped to the held level. The
FastChannel write tests it under the lock; the mailbox request, which is too long for a spin lock, is announced before, tested again
after, and written over once more when the watch wrote meanwhile. The first pass after the stall adopts the held level as the
request in force. It releases a cluster only when it has read the sensors after the watch wrote it, every zone answered and all cpu
zones are under the trip; each cluster by itself, under its own lock. Until then the callbacks go on under the held level as their
ceiling. No lock is held across the two, and there is no switch and no boot argument.

**18.7 The record.** `sysctl -n machdep.piano_thermal_gap` (read only). First line: the three limits; `longest_ms` (under load or heat) and
`longest_rest_ms` between two passes since boot; `over` (passes over their limit); `acted` (times the watch took the clock); and for a
pass that is late at this moment `late_now_ms`, `stage_now`, `core_now`, `signal_now`. Then the last eight late passes, newest first:

| Field | Meaning |
|---|---|
| `up_ms` | uptime at its end |
| `len_ms`, `late_ms` | from the end of the pass before to its own end; the part over the limit |
| `limit_ms`, `pace` | the limit that held, and why |
| `stage` | where it spent its longest time (list below); `.0` to `.3` is the TSENS controller or the CPU domain |
| `own_us` | the thread's own CPU time in the gap |
| `cpu=a>b` | its core at the start and the end |
| `watch` | 1: the watch took the clock |
| `core`, `signal` | at the watch's last look: the core the thread was on, `-1` none, `-2` the watch did not look; whether that core took a signal within 5 ms: `yes`, `NO` (stays for that pass and core, also when it answers later), `-` not asked |
| `irq=ID:N` | the most frequent device interrupt since the limit, by its GIC number, and how often it came |
| `irq_others`, `irq_timer`, `irq_signals`, `irq_ms` | all other devices' interrupts; the timer interrupts and signals of the thread's core (of cpu0 when it was on none); the time counted |

- **The signal** is `cpu_signal(cpu_datap(core), SIGPnop)`, which leaves no work on the target, so the sender never waits; the count is
  ArmCpu's `armcpu_core_sgi[core]`, written by the core that takes it. A look sends, the next look compares. `cpu_xcall`, a broadcast
  and a stack dump wait for the other core or panic, and are not used.
- **The interrupts** are `armcpu_spi_count(ID)` for every ID from 32 to 1019, and `armcpu_core_timer`. The thread call counts first when the
  watch has seen the late pass; whoever reports counts again. The time spent in each handler is not known: ArmCpu does not measure it.
- **GIC numbers** in our drivers: 37 RSC, 165 USB (device and host), 172 and 173 to 180 Wi-Fi's PCIe, 206 video, 240 all TLMM pins (touch,
  keyboard, hall sensors), 261 ADSP doorbell, 297 UFS,
  332 GPU, 336 and 337 GPU management unit, 493 Bluetooth, 778 PMIC arbiter, 803 to 806 TSENS thresholds, 994 secure world.
- **Stages**: `wait` between passes; `park`, `dark`, `rebase` (sleep, display off, after a wake); `load` (domain locks); `sweep.N` (sensor
  status); `thresholds`, `windows` (TSENS mask, clear and threshold registers); `policy`; `pause`, `plan`, `resume` (domain locks, memory);
  `battery`, `charger`, `skin`, `gpu`, `clients` (calls into another driver or IOKit); `knobs`, `status`, `console` (our own mutexes and
  the log); `request.N` (FastChannel store); `mailbox.N`, `readback.N`, `limits.N` (a mailbox exchange with the CPU control
  processor); `inputs`, `work`, `clocks`, `report`, `settle` (computing). A test stops the thread at every foreign call and register
  access and fails when the stage there is one of the computing ones.
- **Console**, for a stall that ends in a reset (then `machdep.piano_last_console_tail` has it): a `STALL` line at the limit, one when the core
  has answered or not, one after 1, 2, 4, 8, 12 ... s, each with stage, time in it, core, signal, clocks and hottest cpu zone; from 1 s on
  a second line with the interrupts. A `pass gap` line when the pass ends. The first 20 stalls and then every 100th.
- `own work` in the console is CPU time now. **A stall that uses no CPU time no longer shows there**; use the sysctl.

**18.8 What each candidate of the cause would look like**

| Candidate | `core` | `signal` | `own_us` | `irq` | `stage` |
|---|---|---|---|---|---|
| **A device interrupt that fires again and again** on the thread's core (the live read of 12-26 points here: the time is kernel CPU time on cpu0, which goes on taking its timer; best guess a GPU line nobody serves while the GPU sleeps; **inferred**) | 0 (`cpu=0>0`) | `yes` | about `len_ms` | one ID far over all others: 336, 337 or 332 for the GPU lines | another one each time |
| Another kernel thread keeps the core | `-1` | `-` | near 0 | ordinary | another one each time |
| A loop or slow poll in our own pass | any | `yes` | about `len_ms` | ordinary | the same each time; `mailbox`, `readback`, `limits`: the firmware does not answer |
| An access that does not return, or masked interrupts | any | `NO` | about `len_ms` | nothing more for cpu0 if it is cpu0 | the same register block each time; after 20 to 30 s the guard resets: console tail |
| It waits for a lock or another driver | `-1` | `-` | near 0 | ordinary | `battery`, `charger`, `skin`, `gpu`, `clients`, `knobs`, `status`, `console` |
| Woken, but not started | `-1` | `-` | near 0 | ordinary | `wait` |

An interrupt with few but long handler runs shows a modest count and still `own_us` about `len_ms` at changing stages.

**18.9 Tests.** `tests/thermal_stall.cpp` compiles the whole `PianoThermal.cpp` on the host, with a die that heats and cools at the recorded
slopes, and stops the thread at every kernel call and register access of a pass (the onset scenes at every ninth; the pass with a
silent mailbox at about 60 of 14,574). Its firmware can take a mailbox request late and look at changed words only; the thread can
stand a second time; a callback can stand still in its write, before a lock or in the sensors; a core can take signals or none; an
interrupt can storm. Host model, no prediction for the tablet: it has no firmware limiter of its own.
Every scene runs twice, with a firmware that offers the level word (18.12) and with one that does not.

| | Before | Now |
|---|---|---|
| the first 54 stall scenes | s94b: 54 fail; the clock stays high for the whole stall, die up to 242 °C | 0 fail |
| 30 scenes of the second round | first version (299ccd7b9): 28 fail; the other two guard new code | 0 fail |
| 11 scenes without an answer from the mailbox (18.11) | second version (8947bcead): 11 fail, die 127 to 317 °C | 0 fail |
| 8 more: late answers, a lost level check | third version (04137a314): 5 fail, die up to 129 °C | 0 fail |
| 9 more: the firmware's level and limit words (18.12) | no such words read | 0 fail |
| highest die, the first 84 (without those that heat the board) | | 112.8 °C |
| clock over the safe level | | at most 166 ms |

Four runs without a stall (600 s of load three times, 1800 s at rest): no late pass and no action; the longest gaps are 63 ms hot,
112 ms under load, 1000 ms at rest. `--mutants` puts in 59 faults one at a time; each must be noticed. `stall_watch_host.cpp` tests
`StallWatch.h` alone.

**18.10 Not covered.**

- The first pass after boot and after a system sleep: there is no earlier pass to count from.
- A kernel without the callbacks (`piano-cpufreq` other than schedutil, or no FastChannel): only the sysctl's record.
- A core that no longer takes interrupts while it holds a domain's lock: that cluster cannot be written. If every core stands, nothing
  in software runs.
- The firmware taking the held level is not confirmed by the watch (a readback needs the mailbox, which the thread may be using).
- With interrupts lost and a stall that begins under 85 °C, the 150 ms limit applies and not 75 ms.
- The thread's CPU time is booked in one read at the end of a pass: a stall in that very instruction has it in the next record.

**18.11 A mailbox that gives no answer, with the thread running** (`cpuLower`, 2026-12-26). The ladder, the 115 °C cut and the 125 °C path
send a lower ceiling by the mailbox, because they want the firmware's status; until now they had nothing else when no answer came, and in
the model the die passed 115 °C. Now:

- A request that lowers a level and gets no answer goes out over the FastChannel in the same pass. In the passes after it both clusters'
  FastChannel words come before the next mailbox request, which no longer waits 10 ms for a channel that is still taken, nor longer than
  5 ms for its answer. The mailbox is asked in each pass as before, and only its answer ends the state: nothing is raised until then.
- That request asks for the level in force and not for the ladder's when that is faster: the firmware may take it at any time.
- Because a lost request may be taken late, the word is written again and again, each time a new one (the level, then the one below; at the
  slowest level the one above). Each stands for 12 ms: a firmware that looks every 8 ms, and for a change only, saw the same word each time
  while it went to and fro with every pass of 5.7 ms, and a cluster stayed at 4.3 GHz (model, up to 129 °C in the first version, 04137a314).
- A lost level check does not end the level checks. Before, one `LEVEL_GET` without an answer stopped them until some other message had one.

In the model the first lost request costs 60 ms and the die reaches 109.9 °C (101.6 °C with a mailbox that answers; 114.9 °C on an 80 °C
board); with every answer 52 ms to 3 s late, at most 112 °C. **Not covered:** a mailbox that answers every message, but only after 20 to 50 ms
(0.2 ms on average on the tablet). Nothing is lost then, only each pass is slow, and the model reaches 113 to 151 °C, as in every version
before. The FastChannel does not help for a cluster that has none or allows no LEVEL_SET (then the mailbox alone, as before; the watch has
no way either), nor when the CPU control processor itself stands: then only the halt at 125 °C is left. A level above sustained becomes
sustained. Whether the firmware reads the word while its mailbox is silent is not known. `machdep.piano_cpufreq_state` has `scmi_msgs`,
`scmi_failed`, `scmi_unanswered` (of the failed: no valid answer), `scmi_last_failed=message:status` and `fc_lowered` (these writes).

**18.12 The firmware's own level and limit words** (W-236, 2026-12-26). The receive half of the CPUCP mailbox has one 64-bit word per slot,
at `0x16430100 + 8*i` (Linux `qcom-cpucp-mbox.c`). `DESCRIBE_FASTCHANNEL` names slots 3 and 4 (`0x16430118`, `0x16430120`) for the level of
domains 0 and 1; until now the window check refused them (`refused outside CPUCP windows`, `get=0`). Slots 5 and 6 (`0x16430128`,
`0x16430130`) are where stock's `qcom-cpufreq-thermal` takes the firmware's limit, in kHz. Linux and the OnePlus port read the level there.

- **The window**: the first page of `0x16430000`, mapped read only, and only for a LEVEL_GET channel. A channel to write or a doorbell in it
  is refused, and so is the rest of the block with its status, clear and enable registers. Nothing is acknowledged or enabled.
- **The level word replaces the message only when there is nothing to correct**: it equals the driver's request, no ceiling is lowered (heat,
  skin, battery, Power Saver, a cap, a sweep pin), no High Power lease, no lost request. Any other case asks by message as before, also
  when the word is no level of the table or there is no word; and 1 of 16 checks that could use the word asks both and compares.
- **A wrong or old word cannot lead to a higher clock.** It is never a request: every request, correction and repeat needs the message's
  answer. A word that differs from the request costs one message. One that wrongly equals it hides the true level for at most 16
  checks (about 16 s), and only while no limit is lowered; then the top level is allowed anyway, so what it can hide is a slower clock.
- **Time and mailbox load**: a check by word is one uncached read; a message takes about 80 us and up to 60 ms without an answer. s94b sends
  two level messages a second. In the model at rest 20 messages do the work of 316 (160 s). Under a lowered ceiling the load stays as
  it was. The failed messages (609 of 34,126 on tablet 1) were level checks and should fall with their number (inferred).
- **`machdep.piano_cpufreq_state`** has per cluster `fc_level=` and `fw_limit=` (the two words, raw, hex; missing when the page is not
  mapped), read by the caller's own thread, so also while the thermal thread stands still; and `fc_checks=` (checks that could use the word),
  `fc_same=`, `fc_differs=` (word against message, wherever both were read; a level change between the two reads counts as a difference).
- **`fw_limit` decides nothing in the driver.** Zero proves nothing: the word may stay 0 while its slot's enable bit (`0x16434c00`), which we
  leave alone, is clear.

Not shown on a tablet yet: that our kernel may read the page, and that the word follows the level.

### CPU junction ladder = step_wise (2026-12-15)

`Governor::thermal`'s ladder path (both CPU clusters; the default when `machdep.piano_cpufreq_prop_junction=0`, with the proportional loop unchanged) now follows `step_wise` per sensor poll instead of trend-blind 50 ms step-downs and `riseMs`/bridge-band cool dwells. Per-domain telemetry appends `lad_dn`, `lad_up`, `lad_clr`, and `lad_trip` right after `hot_dC` in `machdep.piano_cpufreq_state`. Host coverage: [stepwise_host.cpp](../../package/PianoThermal/tests/stepwise_host.cpp).

Two references with different rules (corrected 2026-12-25; the table used to give the Linux 7.4 rules as "Linux / Android"): the
tablet's stock Android runs GKI 6.6, the Ubuntu port runs Linux 7.4. The file:line references are to `drivers/thermal` of the
kernel named in the column.

| # | Stock Android (GKI 6.6) | Ubuntu port (Linux 7.4) | PianoThermal (`package/PianoThermal`) | Before | Decision |
|---|---|---|---|---|---|
| 1 | 95 °C trip, 8 °C hysteresis on nine of the sixteen cpu zones (cpu0/cpu6 emergency trips) | 105 °C trip, 5 °C hysteresis on the same nine zones, 118 °C on the other seven | Trip 95 °C, release 87 °C or 92 °C cool recovery (`Cluster.h` cpuJunctionTrips, sensorRelease) | same / justified | Unchanged |
| 2 | Throttled at/over the trip itself; the hysteresis only sets the interrupt window (`gov_step_wise.c:92`, `thermal_trip.c:69`) | Throttled at/over threshold; threshold is trip before crossing, trip − hysteresis after (`thermal_core.c:376-388`, `gov_step_wise.c:83`) | Tripped state set at `hotExcessDeci >= 0`, cleared only by row 8 (`Governor.h:509-531`) | different | Adopted |
| 3 | The same trend | Per-poll trend from current vs previous zone temperature: rising, falling, or stable (`thermal_helpers.c:25-40`) | Trend of each cpu-* zone's own reading against its previous poll; none = unknown (`Governor.h` thermalLadder) | missing | Adopted (per zone since 2026-12-20) |
| 4 | The same: an instance's first evaluation at/over the trip steps down one state regardless of trend | First evaluation over threshold steps down one cooling state regardless of trend (`gov_step_wise.c:46-51`) | First trip crossing or unknown trend at/over trip steps one level down (`Governor.h:510-516`) | same | Kept |
| 5 | The same, at/over the trip only (`gov_step_wise.c:57-58`) | Throttled and rising steps down one state per poll (`gov_step_wise.c:53-55`) | At/over trip (`hotExcessDeci >= 0`) and rising: one level down per poll, no 50 ms minimum; tripped under the trip and rising: hold (`Governor.h:512-516`) | different | Adopted over trip; hold under trip (deliberate: trip stays the bound under bursty light load) |
| 5b | None | None | Backstop at `hotExcessDeci >= 50` (trip + 5 °C): one level down per poll regardless of trend (`Governor.h:512-516`) | missing | Added (prevents sensor noise stalling above the trip; never stacks with row 5) |
| 6 | At/over the trip and falling: holds ("do nothing", `gov_step_wise.c:23`); under it and falling: up one state per poll (`:60-64`) | Throttled and falling steps up one state per poll while keeping at least one state of throttling (`gov_step_wise.c:63-66`) | At/over the trip and falling: hold (no lift at/over the trip, since 2026-12-20); tripped under the trip, in the band and falling: one level up per poll, up to `top` (`Governor.h` thermalLadder) | different | Changed 2026-12-20: the hotspot answers a one-level step within a 10 ms poll, so the lift on the fall its own step made turned every poll into a step and left the level ungoverned between the trip and the +5 °C backstop (pad2 Step 84 heavy load: c1 median 97.7 °C, 70 % of the load at/over 97 °C, 17.6k steps each way in 300 s). Stock 6.6 holds here too. stepwise_host 3i replays the trace (at/over 97 °C 91.9 % -> 0.1 %, settled peak 101.8 -> 97.4 °C, mean cap 2584 -> 2320 MHz); 3c soak mean 97.9 -> 95.0 °C |
| 7 | Holds | Throttled and stable holds (`gov_step_wise.c:76`) | Tripped and stable holds (`Governor.h:509-537`) | different | Adopted |
| 8 | No clear: up one state per poll all the way (`gov_step_wise.c:60-64`) | Below threshold and falling clears the cap at once (`gov_step_wise.c:67-73`) | Tripped, `releaseExcessDeci < 0`, and falling: restore `top` and clear tripped at once (`Governor.h:526-531`) | different | Adopted (replaces `riseMs` cool dwell and bridge band) |
| 9 | Holds (only a falling zone lifts) | Below threshold and rising/stable keeps target (`gov_step_wise.c:76`) | Tripped, under release, rising/stable/unknown: hold until the next falling poll clears (`Governor.h:526-531`) | different | Adopted |
| 10 | 4 ms passive polling | 10 ms passive polling while crossed (`thermal_core.c:291-294`) | 5 ms fast poll within 10 °C of a trip or while limited (`Cluster.h:168-176`) | same | Unchanged (one step per `thermal()` call) |
| 11 | One work item per zone, each stepping in turn from the live state (up to four steps per interval on the prime cluster); the deepest target applies | The same, zones in turn; the deepest target applies (`thermal_helpers.c:166-178`) | One decision per cpu-* zone from the cluster's present state (`Cluster.h` clusterThermal fills `ZoneReadings`, `Governor::bindZones`), the cluster limit = the deepest zone target; a zone stable at/over its trip holds the present state (Linux keeps that zone's own target) | different (single hottest series until 2026-12-20) | Adopted 2026-12-20: the hottest series read a change of the hottest zone as rising/falling noise and dithered down/up at 98-99 C (pad1 Step 83 Weather, c1 335 down / 342 up in 60 s, 99.2 C peak); stepwise_host 3h replays it (single series 99.4 C, per zone 95.4 C sustained / 96.9 C burst peak) |
| 12 | The same | Cooling state *n* maps to the *n*-th OPP below top (`cpufreq_cooling.c:473-488`) | One OPP level per step (`Governor.h:514,:520,:534`) | same | Unchanged |
| 13 | The same; a 120 °C core pause above | Critical/hot trips handled outside `step_wise` (`gov_step_wise.c:132-135`) | Invalid reading or cut forces slowest level at once (`Governor.h:499-504`) with tripped kept set for rows 6/8 recovery | same intent | Kept |

### A CPU-zone trip never caps the GPU (2026-12-17)

`Policy::update` is one global worst-sensor machine: a CPU hotspot at its 105 °C trip (cpu-1-1-1, cpu-1-0-1) put the state at
PASSIVE, and the consumers of that published state capped the GPU — PianoPolicy's `gpuDone()` put the 160 MHz slot back and
PianoVideo's `thermalCapNow()` capped the video clock — while the GPU itself read 59-80 °C and the skin sat at 34 °C. Android's
`cpu-*` zones map only to cpufreq/pause/hotplug; only `gpuss-*` reaches kgsl, and the GPU die is guarded by PianoA830's own stepped
path (C2c 95/90), so no GPU-passive clamp of its own is wanted. `Policy::update` now skips cpu-* zones at the passive level, beside
the existing gpuss exclusion (`isCpuZone`: the map's cpuFirst..cpuLast on controllers 0/1), and `PolicyEvent::gpuLimited()` stays
`incomplete || after >= State::passive`: a CPU trip leaves the state at warm — `piano_thermal_state` / `ThermalState` is never
PASSIVE on it — and steps the CPU ladder as before (`Governor.h`). Warm and critical keep every zone: a cpu zone at its critical
trip and the 125 °C backstop still park/halt (`PianoThermal.cpp`); the skin-band and battery paths are unchanged. Host coverage:
[thermal_shutdown_stress_host.cpp](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp) `cpuTripGpuCap` (a CPU trip
with no GPU cap and the ladder stepped, a ddr trip still capped, a gpuss trip uncapped by the policy, an incomplete poll capped,
the power/skin/battery paths unchanged, a CPU critical trip kept),
[policy_host.cpp](../../package/PianoPolicy/tests/policy_host.cpp) (`gpuDone()` on warm puts nothing back) and
[clock_thermal_host.cpp](../../package/PianoVideo/tests/clock_thermal_host.cpp) (warm gives no die cap); the fixture fails under a
revert of the skip (mutation check).

## Fix-image gate

**HOLD (OWNER-1037).** The audit is host-only. Live System Settings propagation on AC and battery, ADC and TSENS recovery on
the installed system, the ordered CPU/GPU/charger response, physical shutdown, and qualification of higher GPU OPPs remain open.

Path: macOS 27.3's Battery settings or `pmset` selects the source-specific Energy Mode in powerd. The two Darwin notifications
carry its active state to the policy agent, then to PianoPolicy's paired sysctl. PianoThermal applies the profile against SCMI
power, skin and die ceilings. PianoA830 applies the independent ceiling slots and thermal guard before GPU clock/bus votes.
PMIC ADC5 feeds CPU/GPU virtual skin and PianoPower's battery, connector and charger votes. A confirmed TSENS trip requests the
CPU minimum and the GPU park before the optional XNU halt. The pinned Linux/Ubuntu reference supplies the TSENS and ADC register
semantics, cooling maps and hysteresis, and the Android tables supply the scene limits.
[27.3 powerd provenance](../../package/PianoPolicy/UPSTREAM) · [TSENS and ADC provenance](../../package/PianoThermal/UPSTREAM) · [GPU qualification](gpu-dvfs-thermal.md#fix-image-gate)

Checks: ours-OK in host models for the paired flags, CPU scene and die transitions, GPU slot and guard arbitration, ADC pin
ownership and freshness, charger thermal latches, and critical confirmation and recovery. Unknown on hardware for the live
powerd notification timeline, management firmware ACK timing, sleep temperature continuity, and the shutdown path through PSCI.
A failed SCMI transport remains a limit on software clock control. Hardware OPP qualification still requires per-tier
thermal and frequency receipts.

Root cause: split policy snapshots, independent GPU cap reads, unconfirmed or aged sensor evidence, and recovery paths that
could discard an active hold. The findings and the sensor-to-actuator regressions above identify the affected boundaries.

ONE change: carry conservative thermal state across Energy Mode, sensor-validity and sleep transitions, with each actuator
applying its existing limits. Preserve the daily profile and the current GPU qualification gate.
