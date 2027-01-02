# Charging policy: ChargePolicy (what PianoPower decides about the charger)

## Daily status (2026-11-27)

- **Installed v13.1y12q daily policy.** At **5 V**, input reaches **3 A** from a 3 A source. Fixed **9 V PD buck** is on
  by default and drew 9 V / 1.6 A (about **14 W**) on the stock charger. Both were verified on installed v13.1y12d on
  November 24. The **80/75% hold** stops charging at 80% and resumes at 75%. It is in the daily profile after the
  November 17 `chg-buck6` RAM check. Battery percentage and power state work on the installed system.
  [Support status](../STATUS.md) · [Buck charging](charging-buck-session.md)
- **Battery health.** On November 26, RAM `m120c-120` reported **122 cycles**, 9200 mAh design capacity and 8781 mAh
  full capacity. System Information showed 122 cycles and “Service Recommended” and omitted Maximum Capacity. The
  November 27 opt-in **BH-2** check on RAM `v131y12t-qual1` published `AppleSmartBatteryPack`, and `powerd` returned
  `0xe00002ca` (`kIOReturnIOError`) writing `BHPersistentStorage`. **Owner decision (2026-11-27, `OWNER-0748`):**
  host-side disassembly analysis of Apple 27.3 `powerd` is APPROVED (analysis only; never commit Apple binaries) to
  fix the battery health storage write. The [27.3 storage trace](power-bh2-powerd-analysis.md) identifies error normalization and
  the separate missing durable NVRAM backend; the raw failed operation is still unknown and the fix-image gate stays HOLD.
  Both reporting opt-ins remain default 0. [November 26 battery results](../results-2026-11-26.md#efi-memory-battery-and-video) · [November 27 RAM results](../results-2026-11-27.md#ram-qualification)
- **PPS and direct charging.** The **9 V PPS buck** path up to 2.5 A remains **host-only / built, not run** on the tablet.
  **The charge pump and MiPPS run by default since 2026-12-27** ([§32](#32-the-charge-pump-runs-by-default-2026-12-27)); the last tablet
  sessions are those of November 28.
  [Audit and RAM qualification checklist](#25-b4-9-v-pps-buck-host-audit-and-ram-qualification) · [Hardware backlog, B4](../BACKLOG-hardware.md#2-backlog-b1b15)

- **Limits in force:** [§33](#33-charging-as-fast-as-stock-allows-w-485-2026-12-31) (2026-12-31) has all of them, from the plug to the battery, next
  to stock's and the Linux port's.

## Historical charging-policy bring-up

The design, boot-argument defaults, measurements and register notes below describe the builds under test at the time.

Status 2026-11-11: `package/PianoPower/ChargePolicy.{h,c}` written and host-tested (`package/PianoPower/tests/policy_host.cpp`,
also under ASan/UBSan), compiled with the kernel's C recipe (no undefined symbol beyond the signed-overflow hooks PianoPower.o
already links with), and **wired into PianoPower level 2 behind `piano-power-policy=1`** (default 0: PianoMca.c's built-in policy,
unchanged) through `package/PianoPower/ChargeLink.h`, host-tested against the DSP model of `tests/power_host.cpp` (§8, §10);
linked into a test KC; **not run on the tablet** (images and expected lines: §14). Backlog B4 (`docs/BACKLOG-hardware.md`).
The evening runs of 2026-11-11 ([charging.md](charging.md), "Measured 2026-11-11 evening") showed the input path is open with the DSP
running (397 mA at 5.2 V while 0x2008 reads 100): the input limit is now worth writing.
**2026-11-12:** run on the tablet (P1, P2, pol-chargesleep): the firmware takes 0x2008 and the bus follows it (900 → 897 mA, 1600 →
1594 mA; [charging.md](charging.md) "Measured 2026-11-12"). Since then (built, host-tested, not run): the Type-C current **in steps**
up to 3 A (§15), the input limit written before the charge current when it rises, a write's answer awaited 3 s and a late one still
taken (§15.3), and the daily profile's charging level 2 (§16; images `ram-chg-*`, §15.5).
**2026-11-12 afternoon (§17):** the 0 mA of `chg-ramp` and `chg-late` is a charger that does not charge, not a system that takes the
input and not a stale gauge: every native boot stops charging at about 40 s of uptime, before the DSP starts, and the firmware keeps
the battery at 0 mA once it runs. Built and host-tested, not run: the charging restart (0x2003 = 0 then 1, `piano-power-kick`, default
on with the policy), the charge current of a trusted Rp (1500 mA), the steps measured against the firmware's own limit (0x2029) and a
`charging:` balance line every report; images `ram-chg-kick` and `ram-chg-kick-idle` (§17.5).
**2026-11-12 night (§19):** dev14 read the charger watchdog **off** (§18's hypothesis fails) and the charging enable command
**on** (CHGR +0x42 = 0x05, bit 0 set, the command register in control) while the charger read disabled: neither disables it, and no
driver of ours writes the charger blocks. Built and host-tested, not run: `piano-power-chgen` (default 1: the enable command set
again when it reads off; 2: a 2 s pulse of it when it reads on and the charger disabled) and a `chgr: changed since` record of every
register change between two reports, which the next boot that starts charging turns into the stop's exact register picture.
**2026-11-12 late (§20):** the 21:18 and 21:31 boots' record decoded against the family's public layouts: nothing in CHGR names a
reason beyond "disabled" (+0x0a bit 0 is set exactly while DISABLED), the input path reads healthy, and the level-2 boots show that a
DSP ready before the stop keeps the charger charging. Built and host-tested, not run: the whole complex (seven blocks, status and
configuration) logged and diffed with every report, a 2 s watch of the stop's moment, the picture in the IORegistry for a shell, and
`piano-power-chgfix` (default 0; 1: the enable command pulsed, then AICL restarted; 2: also the USB input suspended 1 s), level 1.

### 0. The answer

- One pure function, `piano_charge_decide(config, input, state, plan)`: (source type, PDOs, charge, temperatures, limits, time,
  what the firmware reads back) → (the writes to make, in order; the charging-hold level; a re-sync request; events for the log).
  `piano_charge_ack()` feeds back each answer, `piano_charge_shutdown()` covers driver stop. No I/O, clock, allocation, floating
  point or libc (the kernel object has no undefined symbol of its own), so PianoPower can drive it from the 5 s MCA cycle, the
  30 s report, a notification, `setPowerState`, alike.
- With `piano-power-policy=1` it replaces PianoMca.c's `policy()` (§8). PianoMca keeps the codec, the one-request queue, the board
  configuration (always first), the port notifications and the UCSI probe.
- A computer port (CDP) gets the CDP row, 900 mA, whatever its Type-C Rp advertises; `piano-power-rp=1` trusts a 1.5 / 3.0 A Rp,
  since 2026-11-12 in steps from the row up to the Rp current (3 A at most, `piano-power-rp-max`), each step only while the bus holds
  and the input is used up, one step back with a 60 s cool-down on a sag, a quick detach or a refusal (§15; `piano-power-ramp=0`: the old
  immediate limit within 1600 mA, §13). The board thermistors PianoThermal publishes only ever make it more conservative (§1).
- Defaults are today's caution: ceilings ICL 1600 / FCC 1500 mA (PianoMca's allowlist), 5 V only, no float change, Preserve
  Battery Health off. Every planned write passes `piano_charge_write_allowed()`; each new write has a read-back (§7).
- A charger that keeps both packs at 0 mA while the input has current to spare is restarted (0x2003 = 0, 5 s, then 1, the charge
  current again), at most three times per attach, two minutes apart (§17; `piano-power-kick=0` leaves it out).

Sources: [device.md](../ubuntu-history/device.md) §2.5, [kernel.md](../ubuntu-history/kernel.md) §2.5, §3.5 (the Ubuntu history);
`yzddmr6/linux-sm8750-piano` `drivers/power/supply/xiaomi_mca.c` at `piano/dev` 7f8d6bedde47 (GPL-2.0, read for behaviour and
numbers only: nothing copied); xnu `iokit/IOKit/pwr_mgt/IOPM.h`, `RootDomain.h`, `iokit/Kernel/IOPMrootDomain.cpp` (the k27 tree).

### 1. Input limit and charge current by source (0x2000c)

| Type | Class | Input limit (0x2008) | Charge current (0x2005), 15–48 °C | Note |
|---|---|---:|---:|---|
| 1 SDP | SDP | 500 | 500 | |
| 2 CDP | CDP | 900 | 900 | Ubuntu has no computer-port result |
| 3 DCP, 5–8 QC (HVDCP 2/3/3B/3.5) | DCP | 1500 | 2000 | QC held at 5 V unless `piano-power-b4pd=1` (HVDCP3 request) |
| 4 float, 15 OCP | float | 500 | 1000 | xiaomi_mca's table gives 15 1000/1000; the history's 500 is kept |
| 9 Type-C (Rp only) | Type-C | 500 | 500 | |
| 10 PD, 11 PD verified, 12 PPS, at 5 V | PD / PD PPS | min(5 V offer, 1500); 500 without PDOs | 2000 | the 5 V offer: the lowest current of the PDOs/APDOs covering 5 V |
| 10 PD at 9 V | PD | min(9 V offer, 1600) | 3000 | §2 |
| 11 / 12 at 9 V | PD PPS | min(9 V offer, 2500) | 3500 | stock in_pps / chg_pps |
| 0, 13, 14, 16+ | refused | no write | no write | the firmware's own values |

Ceilings (`icl_cap_ma`, `fcc_cap_ma`): **stage A** (default) 1600 / 1500, so DCP gets 1500 / 1500 and 9 V PD 1600 / 1500;
**stage B** 2500 / 3500 (the table as is) only after stage A is proven (§7). Absolute ceilings 2500 / 3500 hold whatever is
configured.

**Thermal derating** (charge current only; the input limit never follows the temperature, so a warm battery is not left to carry
the system). t = the warmer pack (whole °C, rounded down), since 2027-01-01 out of `BatteryHeat.h` ([§36.4](#364-the-batterys-temperature)); the firmware's
0x202a and the board's thermistor only when no pack has one; none at all: 880.

| t (°C) | < 15 | 15–48 | 49 | 50 | 51 | 52 | … | floor |
|---|---:|---:|---:|---:|---:|---:|---|---:|
| charge current | 500 | full | full − 300 | full − 600 | full − 900 | full − 1200 | −300/°C | 500 |

The warm band of 2026-11-29 (1000 mA from 42 °C, 500 mA from 45 °C, `piano-power-warm-fcc`) is gone since 2026-12-31: the product follows stock's
battery rows ([§33](#33-charging-as-fast-as-stock-allows-w-485-2026-12-31)).

Down at once; up one 300 mA step at most every 30 s, and only to the value a degree warmer would give. The firmware's own JEITA
window (0–55 °C) stays in force.

The next two paragraphs and the waits of §2 are the first design. Since 2026-12-31 the limits in force are those of
[§33](#33-charging-as-fast-as-stock-allows-w-485-2026-12-31): no connector ladder, no charger-thermistor cap, no wait before 9 V.

**The board thermistors** (PianoThermal's `piano_thermal_board_temps()`, `package/include/PianoBoardTemps.h`, through its platform
function, so PianoThermal need not be linked, enabled or present; [thermal.md](thermal.md) §12.7). Each counts only with its valid
bit; a missing one is unknown, never cool. They only ever make charging more conservative:

| Thermistor | Rule | Released |
|---|---|---|
| battery (`batt`) | a witness, and the guard when no pack is left ([§36.4](#364-the-batterys-temperature)); more than 10 °C from the packs: `NTC_APART`, logged once per episode | — |
| connector (`conn`, `conn2`) | either at 60 °C or more: input limit **100 mA** (the input current heats the contact) | both read below 50 °C (one that stops reading keeps the hold) |
| charger (`charger1`) | 85 °C or more: input limit **500 mA** at most; only a reading taken after charger_pd came up (its pin is the DSP firmware's: before it runs the channel reads ~60 °C at an idle board, [thermal.md](thermal.md) §12.10) | it reads below 75 °C |

**The Type-C current** (`piano-power-rp=1`, §13): a source without a PD contract (SDP, CDP, DCP, float, Type-C) whose Rp advertises
1.5 A or 3.0 A gets min(Rp, ceiling) when that is above its row; only while a connector thermistor reads and every one that reads is
below 50 °C; never during a sleep (the row). A bus below 4.5 V under such a limit, or two detaches within 30 s of one taking, end the
trust for the boot (`RP_DISTRUST`). PD sources keep their contract's 5 V offer. **Stepped** (`piano-power-ramp=1`, the default with
`piano-power-rp=1` since 2026-11-12, §15): from the row in steps of 1500, 2000, 2500, 3000 mA up to min(Rp, `piano-power-rp-max`);
up to 1500 mA without a connector reading (BC 1.2's CDP/DCP current and the 1.5 A Rp, which the DCP row takes without a thermistor),
above it only with one below 50 °C; the sag, the quick detach and a refusal each cost one step for the boot instead of the trust.

### 2. 9 V: fixed PDO and PPS APDO (opt-in, `hv` 1 or 2)

| State | Leaves when | To |
|---|---|---|
| off | PD class; a fixed 9 V PDO ≥ 100 mA (hv ≥ 1), else an APDO covering 9 V ≥ 500 mA (hv = 2, asked at min(APDO, 3000) mA as `(9000/20)<<16 \| mA/50` on 0x21017); ≥ 15 s after the attach, a wake or a new generation; past any retry time; bus < 6 V; 0x21002 reads 0 (never during an authentication, #20); charging allowed | asked (0x21018 = 9000 or the PPS word) |
| off | the bus already at 8.0–9.6 V with a 9 V offer and no request of ours (a wake without a handover) | on |
| asked | bus 8.0–9.6 V | on: the 9 V row of §1 |
| asked | not there after 15 s **and** 3 decisions, or the offer gone | blocked: 0x21018 = 5000 |
| on | bus < 6 V by itself (a Xiaomi charger does after its authentication), at most 3 times per attach | off, asked again after 10 s |
| on | anything else (bus 6–8 V, above 9.6 V, offer gone) | blocked: 5000 |
| blocked | detach; or a PD type back after an Unknown sample, within the same 3-retry budget | off |

A detach while waiting for 9 V keeps the existing 60 s cooldown where enabled. If VBUS drops before 9 V arrives,
even the immediate-request mode waits 15 s before trying again. Repeated resets double that delay up to 480 s.
A return within 1925 ms counts as the same source (USB PD tSafe0V + tSrcRecover max + tSrcTurnOn).
A longer disconnect or a successful raise clears the exponential delay. A failed PDO read changes
nothing. 5 V is always requested as the fixed 5 V PDO, also of a PPS source (stock). The battery-health stop, the sleep and the
shutdown go back to 5 V.

With `piano-power-b4pd=1`, HVDCP3/HVDCP3_B/HVDCP3P5 types use the ADSP's QC voltage property `0x2011 = 9000` after the same
15 s/three-decision guard and use an input ceiling of 1600 mA. A failed request is restored with `0x2011 = 5000`. The QC3 pulse
property `0x201d` has values `0x20` (up) and `0x10` (down), but is reserved for the later SC8541 pump regulation loop and is not
sent by this first step.

### 3. PPS with the original adapter: the direct-charging curve (specification)

Ubuntu v1.1.1 charges fast through the SC8541 2:1 switched-capacitor stage from an **authenticated** Xiaomi adapter's PPS APDO;
the battery current is set by the cells' voltage (the stock step tables), the state of charge (FFC only below 95 %) and the
temperature. `piano_charge_cp_ibat_ma()` is that curve as a pure function; **nothing calls it**: a session also needs MiPPS
authentication (VDM digests the host computes; no licence-clean description of it is in this repository, open), an SC8541 driver
(online, bus over-current set 1 A above the target, a kick within 3 s or it turns itself off) and a 500 ms loop that moves the
APDO voltage in 20 mV steps to hold the bus at half the battery target. PianoPower's 5 s cycle cannot be that loop.

| Profile | When | Battery current (both cells) by the higher pack's voltage | Ends at |
|---|---|---|---|
| normal | otherwise | 8000 mA to 4150 mV, then 7230 | 4473 mV with the float option on; 4387 (4400 − 13) without |
| FFC | float option on, adapter verified, coolest ≥ 18 °C, warmest < 48 °C, both packs < 95 % | 12400 (the stage's 12 A) to 4144, 10650 to 4300, 9040 to 4475, 7230 to 4540 | 4540 mV (float 4540) |

The step only moves forward within a profile (a voltage dip under load does not raise the current again). Start: lower pack
≥ 3450 mV, higher < end − 13 mV, |pack current| < 7 A, coolest ≥ 15 °C, warmest < 38 °C. Leave: coolest < 15, warmest ≥ 45, the
end voltage, or 7 A. Warm: from 40 °C 4500 mA, held 30 s, then +500 mA per 15 s once at or below 38 °C; coolest below 18 °C:
4500 at most. Source: at most twice min(APDO current, 6000 mA), within 67 W at the voltage asked. During a session the buck sits
at 500 / 500 mA (stock moves it to 1500 / 2000 when the bus carries > 2.7 A and > 5 A is asked); after a session, 9 V on the buck
until detach. Without authentication a PPS source gets 9 V on the buck (§2): 2500 / 3500 at stage B, derated by §1.

### 4. Float voltage (opt-in, `full_charge`)

4480 mV (stock; the firmware's 4400 "leaves the fuel gauges short of Full", Ubuntu v0.10.0); 4060 mV from 48 °C until below
46 °C; no temperature counts as hot. 0x2007 is read every cycle and reads 2 × mV − 3600 (4400 → 5200, 4480 → 5360, 4060 → 4520):
a value already in force is not sent; one that reads otherwise twice in a row is written again (three writes in all at most),
then left alone (event). The option turned off after use writes 4400 once. 4540 belongs to a direct-charging FFC session only.
In the strict buck profile with `piano-power-hv-caps=1` the same 4480 mV is the float at PD 9 V and, since 2026-12-07, on a
USB 5 V session without PD as well (`plan_fv`, §21 and §29); a PD source at 5 V and a QC session keep the firmware's 4400.
**Beside the pump (`W-525`, 2027-01-01).** When the charge-pump session charges the buck alongside it in the fast (FFC) rows, the
buck's float is 4650 mV (`PIANO_CHG_FV_PUMP`, stock's `single_cp_pmic`), set only while the session plans that share (`fv_why`
= PUMP). The charger chip senses its float at its own terminals — the cells' voltage plus 14–17 mΩ × the whole battery current —
so at 4480 mV and 7–8 A it tapered and then ended its share with the cells near 4.35 V (0x2001 = 4, then 5; tablet 1 took 6.7 A
where the row allows 9 A). The raised float reads back as the firmware rounds it down (4690 → 4590 on the Ubuntu port): a reading
above 4500 and not above 4650 is accepted, a higher one is written again. It returns to 4480 with the end of the share (cells at
4480 mV, `parallel_done`), of the session and of the fast row, in the same pass; it is never the float while the charger runs the
tablet and the battery rests (the health limit, full, a cell at its ceiling, §33.8). In a pause it is taken back too when its answer
was lost or is still to come. The cells' own per-row ceilings are unchanged.

### 5. Preserve Battery Health (opt-in)

- **Rule.** The higher pack's charge (one charger feeds both): ≥ stop (80) → stop; ≤ resume (75) → charge; in between nothing
  changes. The mode adds Ubuntu's own window inside JEITA: warmest ≥ 55 °C stops until < 53; coolest < 0 °C stops until ≥ 2.
  No charge reading: the last decision stands for 5 min, then charging goes on (event; Ubuntu stopped on any read failure, but a
  tablet that cannot charge because a gauge read fails is worse than one charged past 80 %).
- **Stop.** 0x2003 = 0 first, then the source back to 5 V and the type's 5 V limits (the system keeps running from the input).
  **Resume.** 0x2003 = 1, only where the policy wrote the 0: a 0 the firmware set itself is reported, never overridden.
  **Read-back.** 0x2003 every cycle (two disagreeing → written again, three writes in all at most); and the verdict that matters: if the
  packs still take > 100 mA a minute after a confirmed stop, a `STOP_LEAK` event (then the firmware's bit does not mean what
  Ubuntu found; turn the mode off and report).
- **Cable changes preserve the SOC stop.** Detach restores the firmware's current limits while the health inhibit stays in force.
  On a clean stop or restart, `piano_charge_shutdown()` keeps the protected profile inhibited while SOC is unsupervised.
  The stubbed charger DXE leaves the enable bit alone, and a warm reset preserves PMIC state (charging.md §0, §6).
- **The charging hold.** `plan.hold_awake` = writes on, mode on, charge known, a known source attached, charging allowed (below
  the limit, not hot/cold). PianoPower creates one assertion on first use, `getPMRootDomain()->createPMAssertion(
  kIOPMDriverAssertionPreventSystemIdleSleepBit, kIOPMDriverAssertionLevelOff, this, "com.unixnu.driver.PianoPower.charging-hold")`,
  sets it with `setPMAssertionLevel(id, hold ? kIOPMDriverAssertionLevelOn : kIOPMDriverAssertionLevelOff)` after every decision
  and releases it at shutdown (the kext of the collection never stops). IOPM.h: the bit means "the system should not idle sleep. This does not prevent demand sleep";
  raising it cancels an idle sleep in progress (`evaluateAssertions` → `cancelIdlePowerDown`). The display still sleeps.
- **With s2idle** (k27 0062, `piano-sleep=1`, [power.md](../power.md) §3): while held, idle sleep never starts, so the cycle sees
  the limit. Demand sleep (Apple menu, power key, lid through PianoKeyboard's clamshell, `pmset sleepnow`, `piano-sleep-test`)
  is not refused by this hold (§13.1 has the one that does): `kIOMessageCanSystemSleep`, the cancellable question, is asked of clients only for idle sleep
  (`askChangeDown`: "This must be idle sleep"). So the handover (§6) stops a protected charge for the sleep (`sleep_charge` 0, the
  default: Ubuntu v1.1.0's first model, "host SOC polling cannot run asleep"), or with `sleep_charge` 1 lets it charge on unwatched
  (to the firmware's full). Ubuntu's final model (refuse suspend, `-EBUSY`) has no macOS form; a later one would be a timed wake
  from s2idle for drivers (the kernel has `piano-sleep-max` for tests only).
- **Setting it (as built).** Boot arguments `piano-power-health=1`, `piano-power-health-stop=N` (80), `piano-power-health-resume=N`
  (75), validated by `piano_charge_config_limit()` (stop 50–100, resume 40..stop − 1, 0 = stop − 5; refused values leave the mode
  off, logged); `sleep_charge` stays 0 (not offered). Not built yet: the run-time switch through PianoPower's `setProperties()`
  (`ChargeLimit`, `ChargeLimitStop`, `ChargeLimitResume`, administrator only, published back as registry properties). No macOS
  settings pane drives it: those talk to a Mac's battery manager, which this tablet does not have (not checked on 27). The menu
  bar shows "not charging" on power (BatteryMap: IsCharging false, ExternalConnected true).

### 6. Sleep, wake, a new generation, #18, detach

| Event | Plan |
|---|---|
| sleep entry (`sleep = WILL_SLEEP`, repeated until `sleep_ready`) | with the mode on and below the limit: 0x2003 = 0; FCC = the type's 5 V current, derated (if written before); ICL = the type's 5 V limit (PD: its 5 V offer) (if written before); 0x21018 = 5000 if raised. Ready when all are taken or refused 3 times. Nothing attached, or an unknown source: ready at once (a tablet that charged once must still sleep on battery, Ubuntu e6da2db2e7bb) |
| wake (`wakes` + 1) | everything the firmware took is forgotten; `plan.resync` (PianoMca relinked: board configuration, port enable, UCSI read, as Ubuntu's rebind); attach again; limits, enable, float sent again; 9 V asked again after 15 s (Ubuntu v1.1.0: back at 9 V within 2 min after 25 min asleep) |
| new generation (charger_pd up again, a DSP restart, our relink) | the same without `resync` (PianoPower already relinks); the battery-health hysteresis and a stop of ours are kept |
| #18: the firmware's bus < 4 V while the PMIC Type-C block sees a source's Rp, ≥ 30 s and 3 decisions | `resync`, twice per episode, then a `WEDGED` event (log: replug or reboot). The episode ends when the firmware sees the source or the PMIC none |
| detach (bus < 4 V) | ICL = 100 (if written, or it reads above 150), FCC = 500 (if written), 0x2003 = 1 (if ours); the next source starts at 5 V |
| no bus reading | nothing (neither a detach nor an attach) |

PianoPower's contract (power.md §4): `setPowerState(off)` loops decide/send/ack for at most 2 s, then returns; the gauges' I2C idle.
`mach_absolute_time` stands still while suspended, so every timer here counts awake time.

### 7. The writes, the allowlist and the read-back plan (for the owner)

| Property | Bytes | Values | When | Read-back |
|---|---|---|---|---|
| 0x2008 input limit | 4 | 100..ceiling (A 1600, B 2500; the stepped Type-C current up to 3000, §15) | attach, type / 9 V / re-send, steps, sleep, detach (100) | 0x2008 (the requested value) ±50 mA, two disagreeing → again (three writes at most); verdict: the gauges' current and the bus current 0x20004 |
| 0x2005 charge current | 4 | 100..ceiling (A 1500, B 3500) | the same, thermal steps | none (reads 0): the acknowledgement; verdict: positive gauges' current ≤ the value at 40–90 % |
| 0x2003 charge enable | 1 | **0** and 1 | 0: battery-health stop, sleep stop, the charging restart (§17); 1: lifting our stop | 0x2003 every cycle; `STOP_LEAK`; the restart: the packs' current |
| 0x2007 float voltage | 4 (mV) | 4400; 4480, 4060 with `full_charge` | float option | 0x2007 = 2 × mV − 3600 every cycle |
| 0x21018 fixed PDO | 4 | 5000; 9000 with `hv` | §2 | bus 8.0–9.6 V within 15 s / 3 decisions, else 5 V and blocked |
| 0x21017 PPS APDO | 4 | `450 << 16 \| mA/50`, 500..3000 mA, `hv` = 2 | §2 | the same |
| 0x2011 QC voltage | 4 | 5000; 9000 with `piano-power-b4pd=1` and HVDCP3 | §2 | bus 8.0–9.6 V within 15 s / 3 decisions, else 5 V and blocked |

**The codec's allowlist with the policy** (`piano_mca_write_allowed_for`, checked by `piano_mca_queue` before a write is queued
and again by `piano_mca_next` before it is built; the policy's own `piano_charge_write_allowed` is checked first): PianoMca's
(0x2008 100–1600, up to `piano-power-rp-max` (≤ 3000) only with the stepped Type-C current (`piano_mca_allow_icl`, set from the
policy's `piano_charge_icl_max`), 0x2005 100–1500, 0x2003 = 1, 0x21018 = 5000, the three board values), plus 0x2003 = 0 **only with battery health
or the charging restart on** (§17), 0x21018 = 9000 only with `piano-power-hv` ≥ 1, 0x21017 only as the 9 V word (500–3000 mA) with `piano-power-hv=2`, and 0x2011 = 9000/5000 only with `piano-power-b4pd=1` on HVDCP3. Not
admitted: 0x2007 (the float option is not offered: `piano-power-fv` does not exist yet), 0x2019 (the built-in policy's opt-in
  un-suspend; it read 0 on 2026-11-11), stage B ceilings (not offered). `0x2011 = 9000` is admitted only with `piano-power-b4pd=1` and
  an HVDCP3 type. A write the codec refuses goes back to the policy as refused
(three: given up until the next attach). Never written: 0x2012 AICL, 0x21002 verify (nothing here authenticates), 0x2100c data
role, the MiPPS VDMs 0x21003–0x2100a. Order inside a plan: stop,
charge current, input limit, bus voltage, resume, float; since 2026-11-12 an input limit that **rises** goes before the charge
current (the system gets the input first; the first charge current write made while the input was still at the firmware's 100 mA
request was answered late twice, every one after the input limit at once: §15.3). A plan is idempotent: a write the owner could not queue comes back at the
next decision; one planned and unanswered for 10 s is planned again; 3 refusals of one value give up until the next attach, wake
or generation, except a stop (0x2003 = 0: the 80 % hold, the thermal and admin stops): refused three times, or taken three times and
read back on, it is asked again every 60 s for as long as the decision keeps it (`STOP_RETRY_MS`; Linux
`qcom_battmgr_charge_limit_update` sends the disable on every poll). `policy_host` `testStopNeverAbandoned`.

**Staging** (each a separate attended session, at 40–90 %, judged by the gauges' summed current, never by 0x2008):
A — the policy wired at stage A on a wall DCP and a PD charger; B — `hv` = 1 on a 9 V PD charger, then stage B ceilings;
F — `full_charge`, 0x2007 reading 5360, Full reached; L — the mode, crossing 80 % on the cable: 0x2003 reads 0 and the current
≈ 0 within two cycles, resume at 75; S — a sleep and wake on the cable with the mode on. `hv` = 2 and direct charging come last.

### 8. Wiring (as built 2026-11-11, `piano-power-policy=1`)

Default `piano-power-policy=0`: none of this runs, PianoMca.c's built-in policy and its log lines are as before.

1. **Build.** `tooling/k27/build-native-piano-power.sh` compiles `ChargePolicy.c` for the host, runs `tests/policy_host.cpp`, links it
   into `tests/power_host.cpp` (the wiring tests, §10) and adds it to the kext's sources.
2. **The codec** (`PianoMca.c`): `piano_mca_use_external_policy(m, stop, pps)` leaves `policy()` out and keeps `board()`;
   `piano_mca_queue(m, property, value, bytes)` queues through `piano_mca_write_allowed_for` (§7; a queue of 6, the built-in policy
   keeps its 4); `piano_mca_board_settled()`. Each `McaWritten` and a write's timeout (−60) go to `piano_charge_ack()`.
3. **The link** (`package/PianoPower/ChargeLink.h`, portable, header only). Gates: msm/adsp/charger_pd reports up (the codec's 60 s
   fallback still links the codec, but the policy waits for "up") and the board configuration of this link is taken or given up,
   so the stock board configuration always comes first. One decision per finished codec cycle (5 s, a notification, the read-back
   after writes); while a sleep or shutdown is handed over, also one per write answer. `PianoChargeInput` from the codec's last cycle
   (bus, type, limit, enable, float, verify, Tbat, PDOs; `generation` = the codec's link count), both packs only when both read
   within three report periods, the Type-C block read at each decision (the Rp current and #18), PianoThermal's four board
   temperatures. The plan's writes queued in order; a resync relinks the codec instead (the new generation sends everything); the
   input limit, the enable bit and the bus voltage request compared with the next cycle's reading (logged).
4. **PianoPower.cpp**: the link stepped from `serviceMca` before the codec's pump; every write answer logged as it arrives
   (`mca: write input limit (0x2008) = 900: ok (0)`) and handed on; events, plan changes and read-backs as `policy: ...`; a
   `[Ns] policy:` line with every report.
5. **Sleep, wake, shutdown.** PianoPower joins the power tree (`pianopower::join`, [power.md](../power.md) §4) only with the policy.
   `setPowerState(off)` raises the sleep ask and answers 3 s; the thread decides with `sleep = WILL_SLEEP` until the plan is ready (at
   most 2 s) and calls `acknowledgeSetPowerState()`. The HV-cap profile requests sleep cancellation if the charge handover is
   still unverified at the deadline. `setPowerState(on)` after an off is one more wake: the next decision forgets what the firmware took and asks for the
   resync (board configuration, port enable, UCSI read, everything read). A new charger generation (charger_pd up again) relinks the
   codec as before, and the policy sends everything again without a resync. `systemWillShutdown` waits up to 2.5 s for
   `piano_charge_shutdown()` to return the source to 5 V. Battery-health and thermal inhibits and board current caps apply through
   the handoff. The assertion is then released.
   `piano-reset-after` (PSCI, k27 0056) bypasses all of this.
   **Checked against the contract** ([power.md](../power.md) §4, 2026-11-11): off = the handover (the class's 5 V limits, 9 V back
   to 5 V, a protected charge stopped; nothing attached or nothing reachable: at once), acknowledged within the 3 s it answers (the
   contract allows 30 s); on = one more wake, the resync (#18) with the port read at the next decision; the initial `on` of the
   join counts no wake; the charging hold is off during a handover; level 1 and level 2 without the policy stay out of the power
   tree. One gap, fixed here: after the acknowledgement the thread still ran its periodic report until the freeze (the gauges'
   bit-banged I2C, the Type-C block, the RTC), so a freeze could catch a gauge read with its pins taken as GPIOs. Now
   `ChargeLink.h` `SleepReports` pauses the reports from the acknowledgement to the wake (`policy: reports paused until the wake
   ...`, then `policy: reports again ...` and the overdue report at once; host-tested `testSleepReports`). Not done, on purpose: the
   codec's DSP traffic keeps running until the freeze (Ubuntu blocks every MCA transaction until resume; here the DSP stays as it is:
   GLINK is polled, an answer that arrives while suspended waits in its FIFO and every codec timeout counts awake time only).
   **The pack sample every 5 s (W-033 A5, 2026-12-23):** the reference refreshes its gauge cache when older than 5 s
   (`bq27xxx_battery.c:2149-2150`) and notifies on change; PianoPower sampled the packs only in the 30 s report, so the
   pack-derived fields macOS shows (IsCharging, SOC, current, voltage, temperature, time) lagged behind a plug or a charge
   start/stop. `ChargeLink.h` `GaugeCadence` is asked once per pass of the worker loop while the gauges, the policy and the
   worker are live and the reports are not paused for a sleep, and calls `sampleGauges(gArgs.psFields)` at most once per 5 s.
   It adds no deadline to the loop's `next`: the pass already runs every 200 ms lit and 1 s dark (`piano-dark-idle` bit 3), so
   no wakeup is added, the sample lands within 1 s of the 5 s mark, and none runs between the sleep handover's acknowledgement
   and the wake. A report or a fix-judge sample restarts the 5 s (`fGaugeCadence.sampled`). All samples are on the one worker
   thread, so the pack readings need no lock. The sample only refreshes `fPack`/`fBattery`/`fPackMs`; publication stays per
   decision (`publishBattery`), and the report, logs, RTC and `PianoCharger` stay at `piano-power-period` (30 s). Host-tested
   in `testGaugeCadence` (power_host.cpp). One sample is 20 I2C read transactions (24 with the time registers, `psFields`),
   about 12-15 ms of busy-wait (IODelay), no sleep; a stretch timeout at worst ~0.2 s. ChargePolicy, limits, thresholds,
   timers and the pump are unchanged.
6. **The charging hold**: created on first use (`createPMAssertion(kIOPMDriverAssertionPreventSystemIdleSleepBit, Off, this,
   "com.unixnu.driver.PianoPower.charging-hold")`), set to `plan.hold_awake` after each decision (off during a handover), released at
   shutdown; on only with battery health on.
7. **Boot arguments**: `piano-power-policy=1`; `piano-power-rp=1` (§13) with `piano-power-ramp=0|1` (1, the default: the steps of
   §15) and `piano-power-rp-max=MA` (1500..3000, default 3000); `piano-power-write-ms=MS` (1000..5000, default 3000: how long a write's
   answer is awaited, §15.3); `piano-power-health=1`, `-health-stop=N`, `-health-resume=N`
   (§5); `piano-power-hv=0|1|2` (2 adds the APDO); `piano-power-b4pd=1` (attended first step: fixed-PDO/PPS/QC3 requests);
   `piano-power-kick=0|1` (1, the default: the charging restart, §17);
   `piano-power-own-bus=0|1` (0, the default; [VBUS witnesses](usb-host.md#64-vbus-h3)): with `piano-usbhost=3` through `6`, 1
   excludes the DSP's sourced VBUS from external power. A fresh UCSI provider status or, without one, a PMIC Rd reading supplies
   the evidence. An observed Rp takes precedence. The policy retires the previous attach and revokes unsent writes. It can reduce
   limits while preserving charge stops. The battery publisher excludes sourced VBUS from the AC state. The transition logs
   `PianoOwnBusGuardV1`.
   `piano-power-write=0` decides for the log only (nothing is sent). Not offered yet:
   `piano-power-fv`, the stage B ceilings, `sleep_charge`, the `setProperties()` switch. `piano-power-unsuspend` stays the built-in
   policy's.

### 9. Deliberate differences

From PianoMca.c's policy today: charge current by type with −300 mA/°C from 49 °C (was 1000 mA, 1500 at 9 V, 500 from 38 °C); type 15 on the
float row (was DCP); PD without PDOs 500 (was 900); unknown types no write (was 500); 0x2003 = 1 only to lift our own 0 (was:
whenever it reads 0, 3 times per attach); timers in ms plus decision counts (were cycles). From Ubuntu: no charge reading → charging
on after 5 min (Ubuntu stops). Detach lifts stops without a health hold. Demand sleep stops a protected charge and keeps the
5 V limits (Ubuntu v1.1.0 also keeps the limits). Direct charging from third-party PPS sources was off then; since §32 it runs, up to 4.1 A as in Ubuntu.

### 10. Tests (host, done)

`tooling/k27/build-native-piano-power.sh` runs both (`policy_host: all charging-policy tests passed`, `power_host: all passed`);
alone:

```sh
cc -std=c11 -Wall -Wextra -Werror -c package/PianoPower/ChargePolicy.c -o /tmp/ChargePolicy.o
c++ -std=c++20 -Wall -Wextra -Werror -I package/PianoPower package/PianoPower/tests/policy_host.cpp /tmp/ChargePolicy.o -o /tmp/policy_host
/tmp/policy_host        # policy_host: all charging-policy tests passed
```

**The wiring** (`tests/power_host.cpp`, `testLink*`): ChargeLink and the real codec against the DSP model (it answers reads, takes or
refuses writes, reads them back as the firmware does), stepped as PianoPower steps it, defaulting to the 2026-11-11 Mac port (CDP, 5.23 V,
Rp 3.0 A, 97 %, 29 °C, 100 mA requested): the board configuration before any policy write, then FCC before ICL; CDP 900 / 900 with
the Rp ignored, read back, nothing more while it reads back, a lost limit written again after the second disagreeing cycle; write=0
sends nothing; Rp 3.0 A → 1600, 1.5 A → 1500, the default → 900, a sag below 4.5 V and two quick detaches → distrusted for the boot,
no PianoThermal or a 52 °C connector → the row, a PD source → its contract; PD with hv 1 → 1500 at 5 V, 9 V after 15 s, 1600, the
bus read back; detach → 100 / 500 once and the row again on the next attach; a wake → one relink, the board configuration and every
limit again; a new generation → the same without a relink; charger_pd not up → no policy write, the board refused → the policy only
after the five tries; a write timeout → −60 to the policy and the write planned again; battery health 85 % → the stop first and read
back, 75 % → the resume and the hold, stale packs → no hold, health off → the codec refuses a 0; the sleep handover (stop for the
sleep, ready, the wake resumes), sleep without a cable inhibits charging on a later insert, and shutdown preserves the SOC stop; connector 61 °C → 100 mA
held while a channel is missing and released below 50 on both, charger 86 °C → 500 until below 75, the battery thermistor at 45 °C →
500 mA charge current and the gap noted; and a random walk (12 × 300 periods over options, sources, Rp, temperatures, wakes,
generations, sleeps, refusals) in which every write the model saw passes the codec's allowlist and the stage A ceilings.
`policy_host.cpp` adds the Rp row function, the sag, the board holds and the thermistor's derating as pure tests, and the Rp and the
board temperatures to its random walk (an Rp limit only with the option, a connector reading and no PD contract; a connector hold
always wins). Both pass under ASan/UBSan.
2026-11-12 (§15): `policy_host` `testRamp` (the step functions, the allowlist's ceiling, the climb 900 → 3000 at one step per 15 s
against a 0.21 Ω source, a sag, a quick detach, a refusal, the input not used up, no bus current, a low bus, no connector reading,
writes off, ramp off, a board hold mid-climb) and the random walk with the steps, a source resistance and a sagging source;
`power_host` `testMcaLate` (the codec's late answers, unmatched answers, the ICL bound) and `testLinkRamp` (the same against the
DSP model whose bus follows the limit with the Mac port's 5.23 V and 0.21 Ω, a source that gives way above 2.2 A, a port that trips
above 2.1 A, a firmware that refuses above 2000 mA, `piano-power-rp-max=2000`, a late answer, a DCP and a PD source), and the link's
random walk with steps, loads, resistances, trips and late answers.

Covered: every table row and piece; the decisions against a firmware model (writes taken or refused, read back as the real
firmware does) and a PD source model: 5 V types, refusals, lost limits, generations, thermal steps, the float voltage and its
read-back limit, fixed 9 V and PPS at 9 V with settle / block / retry / hard-reset / authentication rules, battery-health stop /
resume / leak / no charge / hot / cold, the sleep handover and the wake, #18, shutdown, the direct-charging curve; and a random walk
of 60 000 decisions checking every plan against the allowlist, the ceilings and the hold rules. The ids are checked against
PianoMca.h at compile time.

### 11. Risks

- **The wiring is untested on the tablet.** The power-tree join, the 3 s sleep acknowledgement and `systemWillShutdown` run only with
  `piano-power-policy=1`; the ADT's `sleep-disabled` keeps every native image awake, so the handover and the wake path have only the
  host tests. `piano-reset-after` (PSCI) bypasses the shutdown handover: writes made by a test stay in the PMIC across the reset
  (0x2008 = 900 is harmless; a battery-health stop is not, §14).
- **The Rp limit** (opt-in): a cable's Rp is indistinguishable from the port's; with the firmware's AICL off, a source that cannot
  hold 1.6 A is caught only by the 4.5 V sag rule or by two detaches, at the 5 s cycle. A port's over-current cut costs one or two
  reconnects. It needs PianoThermal's ADC (`piano-thermal-adc=1`, not yet run on hardware) for a connector temperature.
- **The board thermistors** are not stock-verified thresholds (thermal.md §12.7's proposal); a connector channel that fails while
  hot holds 100 mA for the boot (by design).

- **Unproven writes**: 0x2003 = 0 (Ubuntu's, on the same firmware family; our build may differ), 0x2007, 0x21017, charge currents
  above 1000 mA. Each is opt-in or stage-gated and has the read-back of §7; nothing is written for an unknown source.
- **An inhibit can outlive PianoPower** after a clean shutdown or panic. The next level 2 boot starts the DSP and reapplies policy.
- **Demand sleep below the limit** stops charging for the sleep by default (a night on the charger at 50 % stays at 50 %).
- **The charge reading**: the higher pack decides; a gauge reading high stops early, one reading low overshoots. No reading for
  5 min ends the limit.
- **Ids**: the OS3 firmware's numbering of the PD properties (charging.md §6); type 15 named OCP by the driver's defines and DCP_B
  by its enum (one row either way).
- **Thermal**: the mode's 55 °C stop only exists with the mode on; otherwise the firmware's JEITA and the charge-current derating.
- **The curve of §3 is a specification**: untested on hardware, no authentication, no charge-pump driver.

### 12. Licence note

ChargePolicy.c/.h and policy_host.cpp are new code (BSD-2-Clause-Patent, `package/PianoPower/LICENSE`). xiaomi_mca and pmic_glink
(GPL-2.0) were read as specifications of behaviour and numbers; no code, comment or structure was copied. No vendor binary was
read.

### 13. A computer port: the CDP row by default, the Rp current opt-in

On 2026-11-11 the Mac's port read type CDP (0x2000c = 2) on the firmware's side and Rp 3.0 A on the PMIC's Type-C block (sink status 0x02,
the decode corrected 2026-11-11). The USB Type-C specification ranks a sink's sources of current: a PD contract, then the Type-C
current (1.5 / 3.0 A on Rp), then BC 1.2 (SDP 500 mA; CDP and DCP up to 1.5 A), then the default USB power; so 3.0 A is what the port
itself offers. The default is still the policy's CDP row (900 mA, Ubuntu's and xiaomi_mca's value) and the Rp current is opt-in
(`piano-power-rp=1`, at most the 1600 mA ceiling), because:

1. **Nothing walks a too-high limit down.** The firmware's input-current limiting reads off (0x2012 = 0, status 0x64): a source that
   cannot hold the limit sags or trips its over-current cut instead of being met halfway. The policy's guards act at its 5 s cycle,
   not at the specification's 60 ms for a sink to follow an Rp change.
2. **The Rp may be the cable's.** A legacy USB-A to C cable carries its own Rp; a non-compliant one (10 kΩ) advertises 3.0 A on any
   port, a 500 mA one included. The PMIC cannot tell.
3. **One reading.** The decode was reversed until 2026-11-11; one session read 0x02 on one port. Ubuntu never used the Rp current.
4. **The connector carries it**: 1.6 A is above every row but DCP's, so it is taken only while a connector thermistor reads below
   50 °C (unknown is never cool).
5. **The first question is whether the firmware honours 0x2008 at all** (the 07:28 run took 900 and still drew 0 mA): the row answers
   it at the lower current.

**The budget** (the 2026-11-11 login screen on the Mac's port, image G2, 97 %, 4.35 V): the input 0.397 A × 5.21 V ≈ 2.1 W and the packs
−1.6 to −1.7 A ≈ 7.1 W, so the system draws about 9 W. At about 90 % conversion, 900 mA in brings about 4.2 W (packs ≈ −1.1 A),
1600 mA about 7.3 W (≈ −0.4 A); the packs break even at about 2.0 A in, or with the system under about 4 W (900 mA) or 7 W (1600 mA).
The charge current is the CDP row's 900 mA, derated from 39 °C (the packs reached 37.7 °C on 2026-11-11). So "battery ≥ 0 at the login
screen" on this port needs the Rp limit and a quieter system (display dimmed, GPU idle), or a wall charger.

#### 13.1 What is on the port: a computer, a dock, a charger (2026-12-27; host-tested, not run)

`ChargeSource.h` reads the firmware's type, the port's Rp and the partner's data role once, for the policy, for the QC gate and for the
adapter shown to macOS. After yzddmr6/onepluspad-2pro-macos `8ba1bacd3` (`UPSTREAM-full-chargepc-1227`).

- **The offer stays.** A 1.5 or 3.0 A Rp used to be dropped at every decision whose port reading said nothing, so a computer's input
  fell to its row and climbed again. It now ends with the source: VBUS gone, the port empty or sourced by us, another cable.
- **A dock's data lines stay the dock's.** A UCSI partner that is a USB device to the tablet (UFP, or a powered cable with one behind it)
  is no DCP or QC charger, whatever the detection says: no 0x2011 voltage request goes out on D+/D-. Its Type-C current and its PD contract
  count as before.
- **What macOS is shown** is the source: USB (500 mA), CDP (900), DCP (1500), Type-C or PD, with its own current, or the Rp's above
  500 mA. The policy's kind (dock and contract corrections included) feeds `p.adapterKind` (`BatteryTelemetry.h`); its family code and
  `Description` follow without a second table.
- **A charge keeps the system up**, its cover closed too. §5's hold is against idle sleep only, so a closed cover ended the supervised
  charge. A CPU assertion now makes the root domain stop at a dark wake (`checkSystemCanSleep`) while a charger charges. A full battery,
  a held one (limit, pause, admin stop) and a computer port sleep as before.
- **Plugged in asleep.** The wake for external power takes the same assertion until a decision names the source or finds none.

A computer at the default Rp gets 500 mA, stock's own number: no property of this firmware is known to name a higher one.
`tests/charge_source.sh` runs the worker's own code against a model firmware, with the gadget unconfigured, configured, suspended and
enumerating again, with and without a display.

### 14. Test images and expected lines (owner present, the Mac's port, RAM boots)

The historical images used the legacy tree. Use the verified standalone inputs for a new build. [Kernel build inputs](../ci.md#phase-3-standalone-kernel-build) Each command leaves the image in `out/ram`, copy it
aside before the next:

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=600 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-power=2 piano-power-policy=1" tooling/k27/build-native-image.sh
mkdir -p out/ram-power/P1 && cp out/ram/boot-piano-macos-ram-A-bundled.img out/ram/build-A-bundled.json out/ram-power/P1/
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=600 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-power=2 \
  piano-power-policy=1 piano-power-rp=1 piano-thermal=1 piano-thermal-adc=1" tooling/k27/build-native-image.sh
mkdir -p out/ram-power/P2 && cp out/ram/boot-piano-macos-ram-A-bundled.img out/ram/build-A-bundled.json out/ram-power/P2/
tooling/native/native-loop.sh out/ram-power/P1/boot-piano-macos-ram-A-bundled.img out/ram-dump/boot-piano-macos-ram-A-bundled.img
grep -E 'PianoPower: (policy|mca: write|\[[0-9]+s\] (diag:|battery|policy))' logs/native-runs/<ts>-loop/xnu-console.txt
```

| Image | Extra arguments | sha256 | Answers |
|---|---|---|---|
| P1 | none | `38518896e3c6dca0…` | the CDP row: does the firmware take 0x2008 = 900 and draw more than 397 mA |
| P2 | `piano-power-rp=1 piano-thermal=1 piano-thermal-adc=1` | `95af1c43f9874116…` | the Rp limit (1600 mA) with the connector thermistors read |

Both with `panic_on_crash_disabled=1 piano-usb=2 piano-power=2 piano-power-policy=1` and `PIANO_GPU=2 PIANO_VMM_PRESENT=0
PIANO_RESET_AFTER=600` (so also `piano-gpu=2 piano-gpu-delay=20`, `piano-reset-after=600`, Data volatile: the A830-staged seed).
Built 2026-11-11 in an agent worktree on main a40b611 + this change (main f94932b adds nothing to the KC or to these images): KC
`710a133f1d160bcd…` (kernel 0059 `d475f824a4f234af…`; `native kext rule: 21 native kexts linked, none from outside this
repository`; `com.unixnu.driver.PianoPower: linked, ..., 782 pointers`), both verify PASS. An image's hash changes with every build
(it carries its build time): rebuild in the main checkout before a run.

**P1** (the CDP row), after the lines of §5e up to `msm/adsp/charger_pd is up`:

```
PianoPower: piano-power-policy=1: ChargePolicy decides the charger writes, after msm/adsp/charger_pd is up and the board configuration is through: ...
PianoPower: piano-power-rp=0: the Type-C Rp current is not trusted: the class rows (a CDP gets 900 mA whatever its Rp says)
PianoPower: policy: joined the power tree (0): sleep hands the charger over, a wake sends everything again
PianoPower: policy: waiting for the board configuration to be taken (or given up) before the first policy write
PianoPower: mca: write CP state (0x201c) = 1: ok (0)          (and OTG configuration, CID configuration = 1800)
PianoPower: mca: board configuration taken (CP state, OTG configuration, CID): the policy follows
PianoPower: policy: no PianoThermal service: the board temperatures are unknown (never cool: no Rp limit); looked up every 10 s
PianoPower: policy: a source is attached: bus 5208 mV, type CDP, Type-C Rp 3000 mA
PianoPower: [75s] policy: CDP, input limit 900 mA (row), charge current 900 mA, 5 V, charging, hold off; 1 decisions, 2 writes queued, ...
PianoPower: mca: write charge current (0x2005) = 900: ok (0)
PianoPower: mca: write input limit (0x2008) = 900: ok (0)
PianoPower: policy: input limit (0x2008) reads 900 after the write of 900: as written
PianoPower: [80s] diag: ..., bus current (0x20004) 8xx mA, input limit (0x2008) 900 mA; ...
PianoPower: [98s] battery: 4380 mV, -1100 mA (discharging), 97 % ...
```

Pass: the write `ok (0)` and read back as written; the firmware's **bus current above the 397 mA of 2026-11-11** (up to about 900 mA at a
9 W load); the packs' current above that run's −1.6 A. The battery at or above 0 mA at the login screen is the goal, which by §13's
budget P1 reaches only with the system under about 4 W; at that run's 9 W expect about −1.1 A. The bus current still at about
400 mA with 0x2008 reading 900 means the firmware does not take its input limit from 0x2008 on this port: stop there and report
(the next suspects are the AICL state and the CDP handling of the firmware, not more current).

**P2** (the Rp current; run after P1 passed, and after thermal.md §12.8's ADC test or with it): additionally PianoThermal's own
`adc:` lines, then

```
PianoPower: policy: PianoThermal found: its board temperatures (battery, charger, connectors) join the rules
PianoPower: policy: board temperatures running, valid 0xf: battery 31, charger 33, connector 30, connector 2 30 C (disabled 0)
PianoPower: [75s] policy: CDP, input limit 1600 mA (Rp, 3000 mA advertised), charge current 900 mA, 5 V, charging, hold off; ...; Rp trusted; ...
PianoPower: mca: write input limit (0x2008) = 1600: ok (0)
PianoPower: policy: input limit (0x2008) reads 1600 after the write of 1600: as written
```

Pass: the bus current up to about 1.5 A with the bus above 4.5 V, the packs at about −0.4 A at a 9 W login screen and positive once
the system is quieter. `the source advertises 3000 mA on its Rp, but no connector temperature reads below 50 C` means the ADC gave
no connector reading (its own lines say why): the row stays. `the Rp limit is not trusted for the rest of the boot` means the bus
sagged under 1.6 A or the port cut out: the Mac's port does not deliver its Rp current through this cable.

**Battery health** (`piano-power-health=1`) is not built as a default image: at 97 % it stops charging at once (0x2003 = 0), and the
reset at the end of a RAM test bypasses the shutdown handover, so the stop would stay in the PMIC until the next DSP start. Run it as
§7's session L, attended, at 80–90 %. Use a clean shutdown to hand charging back to the firmware.

### 15. The stepped Type-C current and the write answers (2026-11-12)

Why ([charging.md](charging.md) "Measured 2026-11-12" has the evidence and what is inferred): on the Mac's port the PMIC alone
(level 1) gives about 1.5 A in (inferred), P2's 1.6 A (measured: 1594 mA) left the packs at −46 mA at the login window, and the
port advertises 3.0 A on its Rp. More input is the only lever on the cable, and the firmware's own input-current limiting is off
(0x2012 = 0): nothing walks a limit down that the source or the cable cannot hold. So the policy finds the limit itself, upwards
only on evidence, and remembers for the boot where it failed.

#### 15.1 The steps (`piano-power-rp=1`, `piano-power-ramp=1`, ChargePolicy.c `ramp()`)

| Rule | Value | Why |
|---|---|---|
| Target | min(the source budget, `piano-power-rp-max` (3000), the board holds) | non-PD: Rp; strict mode with hv=0: a fresh fixed 5 V selected RDO and source data, without a voltage transition; PD advertisements alone cannot raise draw |
| Without a connector reading below 50 °C | at most 1500 mA (`RP_WITHHELD` once) | BC 1.2's CDP/DCP current and the 1.5 A Rp: what the DCP row takes without any thermistor |
| First step | the class row (CDP 900, DCP 1500, …) | what Linux and the earlier runs wrote first; I and P1 had 100 → 900 answered at once |
| Steps | 1500, 2000, 2500, 3000 mA (SDP 500 → 1500 is 1000 mA; later increments ≤ 500 mA) | existing steps unchanged; a sag found at most one step late |
| Up when | the step taken (acknowledged), held 10 s and two decisions after the decision that saw it taken (15 s with the 5 s cycle), the bus ≥ 4.65 V under it, the bus current ≥ the step − max(100 mA, step / 8) | the source has just held this much, and the system and the battery take it all, so more is of use; demand-driven: a light load never climbs |
| Down at once | a lower target (the Rp gone, a connector at 50 °C, a PD contract, a type change) | |
| Back one step, temporary ceiling | the bus < 4.5 V under an acknowledged step above the row; a detach within 30 s of a step up (planned or taken); the firmware refusing a step three times | lower immediately, retain the ceiling for 60 s, then retry through the same ACK/hold/4.65 V/demand guards; another failure renews the cool-down |
| Restart from the row | every attach, a new charger generation, a wake, a board hold (a hot connector or charger) released, 9 V | never straight back up to a step reached before |
| Sleep handover | the row (as before: nothing watches the bus while asleep) | |

The temporary ceiling and its monotonic deadline survive detaches, generations and wakes; these events cannot shorten it. After
60 s only the ICL retry counters are refreshed, keeping pending writes and acknowledged state. The normal step guards still apply;
expiry alone cannot authorize more current. No valid bus sample means no sag or detach. A reported bus below 4 V with a live Type-C
connector enters the strict readback barrier; a valid 4.0–4.5 V reading under an acknowledged raised step backs off immediately.
This replaces the permanent boot ceiling: an early transient could otherwise hold SDP at 500 mA despite later 4.84 V/497 mA readings.
Host replay covers recovery and repeated faults; tablet qualification of this change remains pending.
Measured basis for the margins (P1, P2 on the Mac's port): 5.22 V open, 5.05 V at 897 mA, 4.89 V at 1594 mA, about 0.21 Ω
from the source to the charger, so 3 A would leave about 4.6 V: above the 4.5 V sag rule, below the 4.65 V needed to go higher.
`piano-power-ramp=0` keeps the 2026-11-11 behaviour (the Rp limit at once within 1600 mA, a sag ends the trust).

The charge current stays the class's (CDP 900 mA, derated −300 mA/°C from 39 °C): the steps raise what the system can take from the
port, not how hard the cells are charged. JEITA (0–55 °C) and the 4400 mV float stay the firmware's. **Since §17** (built, not run):
while the steps follow a trusted Rp the charge current is the DCP row's within the ceiling (1500 mA), and a step counts as used up
against the firmware's own limit (0x2029) once that has settled below the step.

#### 15.2 What the log says

```
PianoPower: piano-power-rp=1 piano-power-ramp=1: a source without PD that advertises 1.5 or 3.0 A on its Rp is stepped from its class row to that current, at most 3000 mA ...
PianoPower: charger writes: an answer is awaited 3000 ms (reads 1000 ms); one that comes later is still taken and logged
PianoPower: mca: write input limit (0x2008) = 900: ok (0)            (the input first when it rises, then the charge current)
PianoPower: mca: write charge current (0x2005) = 900: ok (0)
PianoPower: policy: input steps: up 900 -> 1500 mA (towards 3000 mA, Rp 3000 mA): it held 5040 mV with 897 mA taken
PianoPower: policy: input steps: at 2500 mA (towards 3000 mA): the bus is below 4.65 V under it; bus 4610 mV, 2498 mA   (once per step and reason)
PianoPower: policy: input steps: back from 2500 mA: the bus sagged below 4.5 V under it (bus 4420 mV); ceiling 2000 mA, guarded retry after 60 s
PianoPower: [126s] input: bus 4720 mV 2490 mA, limit 2500 mA asked, 0x2029 2500; steps 2500 mA (holding) of 3000, ceiling 0; writes 9 ok 0 no answer 0 late, 0 unmatched
PianoPower: mca: late answer to the write of input limit (0x2008) = 1600: ok (0), after the 1000 ms window (1 late so far): handed to the policy
PianoPower: mca: an answer that matches no request: opcode 2, input limit (0x2008), sequence 41, return code 0 (in flight: 43); 1 so far
```

#### 15.3 The "no answer" to 0x2005 (and 0x2008)

Evidence (2026-11-12): in P1 and P2 the first charge current write (900 mA, the first policy write after the board configuration,
the input still at the firmware's 100 mA request) got `no answer (-60)` from the codec's 1 s window; in P2 the input limit write
(100 → 1600) did too, **and the next cycle read 0x2008 = 1600 and 0x2029 = 0x4e2 (1250), then 0x640 (1600) and the bus at
1594 mA**: the write was taken and applied, only its answer missed the window (or was lost). The writes planned again were answered
`ok (0)` at once. With the built-in policy (input limit first, image I and usbhost-u0) and in pol-chargesleep (charge current 500,
about the firmware's own) no write ever went unanswered; no read ever timed out in any run.

Inferred: the firmware answers a current write once it has applied it, and 0x2029 walking 100 → 1250 → 1600 is that application
taking more than a second for a large change. Not excluded: answers lost on the way (the console cannot place the sends: USB
capture with backlog, 255-character lines that cut the diag line's "ignored" counter).

Changes: a write's answer is awaited 3 s (`piano-power-write-ms`, reads stay 1 s); the answer to a write given up on is still taken
(`McaLateWritten`: logged, handed to the policy as the acknowledgement) and the first 8 answers that match no request are logged
with their property and sequence; the input limit goes first when it rises; the steps keep each change ≤ 600 mA. A write the
firmware never answers is planned again after 10 s as before (three times, then left until the next attach). `ram-chg-late`
(§15.5) repeats P2 with the old 1 s window: `late answer` lines mean late, `no answer` without them means lost.

#### 15.4 Safety summary

Never above what the source advertises (the Rp current; a 1.5 A Rp or no connector reading: 1.5 A; the class rows otherwise, PD:
its contract); every write through two allowlists (the policy's `piano_charge_write_allowed`, the codec's
`piano_mca_write_allowed_for`, both bounded by `piano_charge_icl_max` ≤ 3000); the battery's limits are the firmware's (JEITA,
float) plus the policy's derating; on any error (a refusal, a sag, a quick detach, no reading) the limit goes down or stays, never
up; the connector thermistors' 60 °C hold (100 mA) and the charger's 85 °C hold (500 mA) win over every step. Nothing here starts,
stops or restarts the DSP.

#### 15.5 Test images (unattended, the Mac's cable, 600 s, RAM boots)

`tooling/k27/build-charge-test-images.sh [ramp l1 late]` builds them from a KC of this tree (`K27_KERNEL=<kernel-k27-0063-native.macho>
PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh`), the Turnip-staged seed (the login window) and the FD A. Every
image has `piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1 piano-thermal-adc=1
piano-reset-after=600` (the daily profile's drivers without the Mac's keyboard, plus PianoThermal's ADC), Data volatile, plus:

| Image | PianoPower arguments | Answers |
|---|---|---|
| `ram-chg-ramp` | `piano-power=2 piano-power-policy=1 piano-power-rp=1` (ramp, rp-max 3000, write window 3000 by default) | the candidate daily: how far the Mac's port goes, the packs' sign at the login window |
| `ram-chg-l1` | `piano-power=1` | the A/B partner: the PMIC alone in the same build and the same queue |
| `ram-chg-late` | `piano-power=2 piano-power-policy=1 piano-power-rp=1 piano-power-ramp=0 piano-power-write-ms=1000` | P2 again (1600 mA at once, now the input first) with the old window: late answers or lost ones |

Built 2026-11-12 in an agent worktree on main 04472f0 + this change (kernel 0063 `ee596f39be1ded3c…`; KC `2befbe8dc7e550e9…`,
`native kext rule: 23 native kexts linked, none from outside this repository`, `com.unixnu.driver.PianoPower: linked, ..., 800
pointers`; the Turnip-staged seed `f6176467`, so Data volatile), all four `verify-ram-images.py` PASS: `ram-chg-ramp`
`2db44271fc63d682…`, `ram-chg-l1` `dcb9f670afaace35…`, `ram-chg-late` `0ef0733577572aae…`, `ram-chg-dump` `973cf1e8d3054bb1…`
(each build has its own hash: it carries the build time as `droidvm-utc`; rebuild in the main checkout before a run).

Run in this order with `tooling/native/native-loop.sh out/ram-chg-<name>/boot-piano-macos-ram-A-bundled.img
out/ram-chg-dump/boot-piano-macos-ram-A-bundled.img` and a capture of at least 640 s. Read:
`grep -E 'PianoPower: (policy: input steps|\[[0-9]+s\] (battery|input|policy)|mca: (write|late|an answer))'`.

Pass for `ram-chg-ramp`: `charger_pd is up`, the board configuration taken, `write input limit (0x2008) = 900: ok` before the charge
current, then `input steps: up` lines while `input: bus` reads ≥ 4.65 V, the bus current following each step (within ~10 %), and from
about 150 s on `battery: ... mA (charging)` (or ≥ 0) at the login window, better than `ram-chg-l1`'s at the same time; no `FATAL`, no
`WARNING`. A `back from` line with its reason is a pass of the guard, and its ceiling is the Mac port's (or this cable's) value.
Fail: the packs still negative at 3000 mA (then the load, not the input, is the problem: P11's spinning daemons), or the bus current
not following the steps (the firmware clamps 0x2008: the `0x2029` field shows its own value).

### 16. The daily profile's charging level (decision, 2026-11-12)

**Level 2 with the stepped Type-C current** (`build-esp.py --profile daily` now defaults to `--charging 2`: `piano-power=2
piano-power-policy=1 piano-power-rp=1 piano-thermal=1 piano-thermal-adc=1`), installed only after `ram-chg-ramp` passed; until then
`--charging 1` (persistent-boot.md §11 pins v3 to it). Not "level 1 with an input-limit write". **Amended (§17):** `ram-chg-ramp`
did not pass (0 mA at 93 %), and level 1 does not charge either after the first 40 s of a boot (42 of 42 boots); the gate is now
`ram-chg-kick` (the same arguments, the restart on by default), and level 2 stays the only level that can restart the charger.

Why:
1. **Only level 2 can give more than the PMIC alone.** Level 1's input is about 1.5 A (inferred from the power balance; the PMIC's
   own configuration, unreadable without the DSP or a register map) and its charge current about 480 mA (measured: the flat
   +472..480 mA in 12 boots). Level 2 measured 1.6 A with the packs at −46 mA (level 1 at the same point: −63..−90 mA) and can step
   to 3 A, about 13 W usable on a ~7.5 W login window (with the spinning daemons) or ~10 W of ordinary use.
2. **Level 2 is proven on this tablet**: the DSP bring-up and charger_pd up in 6 of 6 boots since the charger_pd gate (11-11 20:22 to
   11-12 06:19), 0 FATAL; the board configuration, the policy's writes and their read-backs every time; the 0x2008 write followed
   by the bus within 6 mA.
3. **The level 1 write is not available safely**: the USBIN and charger blocks are this processor's (owner EE 0 in every boot), but
   there is no licence-clean PMIH010x register map, a guessed power-path write can suspend the input or brown the tablet out, and it
   would give up the firmware's JEITA, PD stack and the telemetry (bus current, 0x2029) that makes the steps safe.

The costs, accepted: (a) each boot spends 30–60 s at the firmware's ~400 mA before the first write (−1.2..−1.7 A for under a minute,
about 25 mAh); (b) a DSP crash would put the firmware back on its defaults (the 400 mA drain) until the next boot, since nothing
restarts the DSP natively: none seen in any native run (the `adsp:` report line counts fatal reports); (c) off the cable a little polling
(the 5 s charger cycle of 27 GLINK round trips, PianoAdsp's 20 ms doorbell poll: tens of wakeups a second against the ~12000 idle
entries a second measured, power.md 1.1); (d) the steps above 1.6 A are host-tested only, hence the gate.

### 17. The 0 mA of 2026-11-12 and the charging restart

Runs (the USB console logs, local, not published; `grep -a PianoPower`): `chg-ramp` (09:05, level 2, the steps of §15, 93 %),
`chg-l1` (09:27, level 1, 90 %), `chg-late` (14:59, level 2, 1600 mA at once, 81 %), `p8-idle`, `p8-idleold`, `p9-base`, `p9-off`
(15:28-16:44, level 1, 82-83 %; `p9-off` without PerfPowerServices and audiomxd, [power.md](../power.md) §1.2), and the survey of
every native boot of 11-11 and 11-12 with PianoPower (46 at level 1, 17 at level 2). **M** = measured, **I** = inferred.

#### 17.1 Not a stale gauge, not a system that takes the whole input

| | `chg-ramp`, 132-582 s | `chg-late`, 132-582 s |
|---|---|---|
| Asked / the firmware's own (0x2029) | 2000 / 1750-1800 mA | 1600 / 1600 mA |
| Bus (0x20002 / 0x20004) | 4.87-4.98 V, 1334-1709 mA, mean 1466 mA: **7.2 W** (6.6-8.4) | 4.88-4.95 V, 1134-1594 mA, mean 1450 mA: **7.1 W** (5.5-7.8) |
| Both packs (gauges) | **0 mA** in all 16 reports, 7999 mAh unchanged for 8 min | 0 mA in 15 of 16 (−27 mA once, with the bus at 1591 mA) |
| The firmware's pack current (0x2027) | 0 (it read 1118 mA, discharging, before the first write) | 0 |
| The system (I: 90 % of the input less the battery) | about 6.5 W | about 6.4 W |

- **The gauges are live (M).** In the same reads the packs' voltage moves (4360-4363 mV) and their temperature climbs (36.0 →
  37.1 °C); the same gauges report a few milliamps elsewhere (−11, −13, −16 mA summed, "idle" in the log, which is our label for
  |I| ≤ 20 mA, `Gauge.h`), so their deadband is a few mA per pack; the firmware's own battery current, an independent measurement,
  reads 0 as well; the remaining capacity does not move. The units are right (+478 mA early in the same boots, −1215 mA under the
  100 mA input). BatteryStatus 0x40 is bq27z561's DSG bit: "discharging or relax mode", i.e. not in charge mode; it is 0 while the
  packs take +478 mA and turns 0x40 about 55 s after the current reaches 0 (the gauge's relax entry; 01:48 run at 5 s resolution):
  a consequence of the 0 mA, not a cause. No FC (full) or TCA (terminate-charge alarm) bit is set.
- **The input is not used up (M).** The bus current moves by up to 375 mA from report to report while both packs stay at exactly 0:
  the battery is not the slack, the input is. In `chg-ramp` the firmware's own limit sat 40-470 mA above the bus current all the way
  (mean about 310 mA): about 1.4 W at 90 % (≈ +310 mA into the packs at 4.36 V) went unused at 2000 mA asked, before any higher step.
- **The steps stopped because of it (M).** Each step goes up only when the input is used up (§15.1); with the battery taking nothing,
  the system's 1.3-1.7 A never came within 250 mA of 2000, so `steps 2000 mA (not used up)` for the rest of the run. More input would
  not have helped: the charger did not use what it had.

#### 17.2 The charger stops charging at about 40 s of every native boot, before the DSP starts

- **Level 1 (M):** the PMIC alone charges at +472..+481 mA at the first reports of 36 of the 46 level-1 boots of 11-11 and 11-12
  (81-97 %; the other ten started at 0: seven at 97 %, on the float, and three at 82-93 % that followed another boot within a few
  minutes). **Of the 42 boots that logged past 45 s of PianoPower's uptime, none had the packs
  above +50 mA after it.** At 5 s resolution (01:48, 97 %): 477, 463 (28 s), 328 (33 s), 0 mA (38 s), with no discharge between, then
  0 mA for 60 s and −200 mA once the login window loads the system. In the same 5 s the DCDC block's status bytes change
  (`c3/83 19 06 0b 00 be 0a 24` → `87 00 06 0b 05 be 00 34`) and stay changed for the rest of the boot (no register map: the bytes
  are only a marker). It is not the GPU's start (20.5 s in most boots, 33.9 s in that one: the stop is at ~40 s of XNU uptime in
  both) and not the load: with `piano-cpufreq=3` the packs go negative at 20 s, but at the idle login window of `p9-off` (every CPU
  98.7-99.9 % idle, the system at its lightest) the packs read exactly 0 mA from 70 s to 890 s at 82 % and 4.24 V.
- **Level 2 (M):** the DSP's bring-up waits `piano-power-delay` (30 s) and takes another 30 s, so charger_pd comes up at 60-75 s,
  after the stop. Of the 16 level-2 boots that logged past 45 s, **none** had the packs above +50 mA after it, whatever the input:
  100 mA (−1.2 to −1.7 A), 900 mA (−0.7 to −0.9 A), 1600 mA (−173 → −46 mA, then 0), 2000 mA (0 mA).
- **What the firmware reads (M):** charging enable 0x2003 = 1, input suspend 0x2019 = 0, the charge current written (900: `ok`;
  0x2005 reads nothing back), the float 0x2007 = 5200 (4400 mV; the packs 40-170 mV below it), the battery 30-35 °C (0x202a; inside
  the firmware's 0-55 °C JEITA window and below our 38 °C derating). 0x2001 reads 0x7 in every state (discharging at 100 mA, idle at
  2000 mA, before and after every write) and so says nothing we can decode. Nothing in what is read says "not charging".
- **Inferred:** a not-charging state of the PMIC's charger latched at about 40 s of uptime, which the DSP firmware, once started,
  neither reports nor clears: it takes the limits and keeps the input on (the system runs from USB), and the battery stays at 0. What
  sets it is not known: candidates, none provable without a PMIH010x register map, are a charger watchdog left armed by the boot
  stages that nothing pets natively (our FD's charger DXE pets none, [charging.md](charging.md) §0; Linux starts the DSP within
  seconds of its boot), or a termination or inhibit decision; a fixed time after the boot stages fits the ~40 s better than any event
  of ours. Not excluded: that this firmware does not charge from a computer port (CDP) at all; Ubuntu has no computer-port result
  ([device.md](../ubuntu-history/device.md) §2.5), every native run was on the Mac's port.
- **2026-11-12 evening:** the charger watchdog is the hypothesis with the most support (the CHGR state byte reads full-on → disabled
  at the stop, the 40 s fits a 32 s bark + 8 s bite); the fix (pet it, clear "a bite disables charging") is §18.

#### 17.3 The fix as built (ChargePolicy.c, `piano-power-policy=1`)

1. **The charging restart** (`kick()`, `cfg.kick`, boot argument `piano-power-kick`, default 1 with the policy). When both packs read
   within 30 mA of 0 on two gauge readings 20 s apart or more, while the bus is at 4.65 V or more and its current is 150 mA or more
   below the limit it is held to (the one taken, or 0x2029 when lower), the policy's input limit and charge current are taken and
   nothing of them is in flight, charging is allowed (battery health, its hot and cold stops), the firmware's own enable reads 1 (a
   0 of its own is never overridden), the higher pack is at most 95 % and 30 mV or more below the float voltage in force, and the
   packs read 15-45 °C: 0x2003 = 0, held 5 s (one charger cycle), then 1 by the enable's own rule (a stop of ours is lifted at the next
   decision), then the charge current again (it has no read-back), and the first gauge reading 15 s on judges it: +50 mA or more is
   `CHARGING again`, else `no change`. At most three per attach, wake or charger generation, two minutes apart; then
   `none more until the next attach`. 0x2003 is the charging enable the stock AP driver writes (one byte, as xiaomi_mca records), the
   one Ubuntu's battery protection stops and resumes with.
   **The chip-idle restart (`W-525`, 2027-01-01).** A second restart trigger exists for the strict-contract path: the charger chip
   reads idle (0x2001 = 6 or 7) with charging on. It now fires only after the chip has read idle for a full 10 s
   (`PIANO_CHG_PMIC_IDLE_MS`, `s->pmic_idle_ms`, reset when not idle or older than the attach). Before this it acted on the status
   read from *before* the plug: 0.3 s after a plug it raised a false "charging restart 1 of 3", turned charging off for ~6 s, and that
   kept the pump's start gate at "safety" so 9 V was asked and taken back before the pump started from 5 V (tablet 1, 11:32:43–49). Its
   log line names the chip state and how long it has been idle, not the packs' current.
2. **The charge current of a trusted Rp.** While the steps follow a 1.5 / 3.0 A Rp above the class row, the charge current is the DCP
   row's (2000 mA) within the ceiling: **1500 mA** at stage A (CDP 900 before), derated −300 mA/°C from 39 °C as before. 1.5 A is
   0.17 C for the 8.6 Ah of the two packs (Ubuntu measured 1.2-1.34 A per cell at 9 V); the input limit still governs the input, the
   system first. `piano-power-ramp=0` keeps the row's.
3. **The steps against the firmware's own limit.** 0x2029 (now a policy input) is taken as the limit to use up once it has stayed
   below the step for 15 s (its highest reading at the step): in `chg-ramp` it held 1750-1800 under 2000 asked, so a charging battery
   that took the input up to it would still have left the steps at 2000. While it still rises (the firmware walks it up ~50 mA a
   cycle after a step) the step is the limit, as before. The request above it changes nothing the firmware does not allow; the sag,
   quick-detach and refusal rules are unchanged.
4. **The balance line, every report** (`piano_charge_balance()`, all levels), `chg-ramp`'s state as it would read:

   ```
   PianoPower: [282s] charging: in 1466 mA at 4911 mV (7.1 W), battery +0 mA at 4362 mV (0.0 W), system ~6.4 W; limit 2000 asked,
     0x2029 1750, enable 1; NOT CHARGING with input to spare; restarts 0          (one line on the console)
   ```

   The system is 90 % of the input less the battery (an estimate: the charger's efficiency is not read); the verdict is `charging`
   (+50 mA or more), `NOT CHARGING with input to spare` (within 50 mA of 0, 150 mA or more under the limit), `input used up by the
   system`, `draining: the system takes more than the input`, `on battery`. At level 1 it has the battery half only.

Safety (§15.4 holds): the only new write is 0x2003 = 0, admitted by the codec only with battery health or the restart on, planned
only in the decision that starts a restart; every path that cuts a restart short ends at 1 (the enable's own rule after 5 s, a detach,
the sleep handover, which now also lifts a restart's stop, the shutdown handover, a wake or a new generation, a refused or unanswered
0); the worst case is a reset (`piano-reset-after`, a panic) inside the 5 s: charging off until the next DSP start, which is the state
the restart answers anyway, with the system still on the input. The float voltage, JEITA and the input rules are untouched.

#### 17.4 Tests (host)

`policy_host`: `testKick` (the 2026-11-12 state against a charger model that stays at 0 mA until its enable goes 0 and back to 1:
the 0 alone in its plan, held 5 s, the 1, the charge current again, the verdict 15 s on, the steps then on to 3000 with the battery's
share; a restart without effect: three, two minutes apart, then none until the next attach, 0x2003 at 1 each time; none near full, at
the float voltage, with the input used up, warm, cold, with the option or the writes off, with the firmware's own 0, with battery
health holding, without the gauges, on a single 0 reading; cut short by a detach, a shutdown, a wake, a generation, a refused 0, a
sleep), `testRampAicl` (the steps on past 2000 under a settled 1750; held while 0x2029 still rises), `testBalance` (`chg-ramp`'s
numbers and every verdict); the random walk with the packs at 0, a stuck charger and the firmware's own limit, checking that a 0 comes
only from battery health or a restart's start and never more than three restarts. `power_host` `testLinkKick`: the same through the
codec and the DSP model (0x2003 = 0 then 1 as one byte each through the codec's allowlist, the charge current again after it, the
steps to 2500 once the packs take current; three without effect; none with `piano-power-kick=0`; a detach and a shutdown between the 0
and the 1). Both also under ASan/UBSan.

#### 17.5 Test images (unattended, the Mac's cable, 900 s, RAM boots)

`tooling/k27/build-charge-test-images.sh` (default now `kick kick-idle`), the arguments of §15.5's `ram-chg-ramp`
(`piano-power=2 piano-power-policy=1 piano-power-rp=1` and the daily drivers), 900 s:

| Image | Adds | Answers |
|---|---|---|
| `ram-chg-kick` | this tree's PianoPower (the restart on by default, 1500 mA, 0x2029, the balance line) | does 0x2003 = 0 → 1 restart charging at the login window; how far the steps go then |
| `ram-chg-kick-idle` | `k27-deny-exec=…,/usr/libexec/PerfPowerServices,/usr/libexec/audiomxd` (`PIANO_DENY_EXEC`) | the same with the idle login window's load (p9-off's), so more of the input is left for the battery |

Built 2026-11-12 in an agent worktree on main 8e64cc5 + this change (kernel 0064 `2fe50b346041ab9f…`; KC `204b760e153263e7…`,
`native kext rule: 25 native kexts linked, none from outside this repository`; the Turnip-staged seed, so Data volatile), all three
`verify-ram-images.py` PASS: `ram-chg-kick` `20c7b70cd98633cd…`, `ram-chg-kick-idle` `d4333cbfb22d2e9a…`, `ram-chg-dump`
`23b13c86912e3d51…` (each build has its own hash: rebuild in the main checkout before a run). Queue lines (`TAG IMG DUMP SECS`):
`chg-kick out/ram-chg-kick out/ram-chg-dump 930`, `chg-kick-idle out/ram-chg-kick-idle out/ram-chg-dump 930`.

Read: `grep -aE 'PianoPower: (policy: (input steps|charging restart)|\[[0-9]+s\] (battery|charging)|mca: write)'`. Pass: `charging
restart 1 of 3: both packs at 0 mA ...` after the steps settle (about 150-200 s), `charging restart 1: the packs take +N mA now:
CHARGING again`, then `charging: ... ; charging` lines to the end, `input steps: up 2000 -> 2500` (and on) once the packs take
current, the percentage rising; `kick-idle` with more battery current than `kick` at the same step. Fail: `no change` three times
(0x2003 does not restart this charger: §17.6).

#### 17.6 If the restart does not restart it (attended, next)

1. Unplug and replug the cable at the login window and read the `charging:` lines: a real re-attach makes the PMIC run its detection
   and start a charge cycle; charging again says the state is the PMIC's and is cleared by an attach (then the input's own suspend,
   0x2019 = 1 then 0, is the soft replug to try, attended only: a suspend that sticks would outlive a warm reset and leave the tablet
   on battery in ABL).
2. Start the DSP before the stop (`piano-power-delay=0`, the bring-up still takes ~30 s; or a shorter firmware read): charging from
   the first write would say the stop is something the firmware prevents when it runs early, as under Linux.
3. A wall charger (DCP or PD) instead of the Mac's port: whether a computer port is the condition.

### 18. The charger watchdog (2026-11-12 evening; run at dev14: not armed, §19)

The hypothesis for §17.2's stop: the charger PMIC's BARK/BITE watchdog. In Qualcomm's SCHG charger family a host must pet a watchdog
in the MISC block; its configuration can make a bite **disable charging** (input kept on), and the boot stages leave it armed. Natively
nothing pets it (our FD's charger DXE pets none, §0 of [charging.md](charging.md); the DSP starts after the stop or not at all), so
the bite ends charging ~40 s into every boot and it stays so. **M** = measured, **I** = inferred, **F** = a register fact of another
generation of the family.

#### 18.1 Register facts and where they are on piano

Read for the facts only (no code copied): Linux's `drivers/power/supply/qcom_smbx.c` (GPL-2.0, PMI8998: the family's one mainline host
driver) and the PM8150B DT (`pm8150b.dtsi`: vbus regulator @1100, Type-C @1500 for the charger @1000).

| Block, register | Fact (F) | On piano (I) |
|---|---|---|
| MISC +0x43 `BARK_BITE_WDOG_PET` | bit 0 pets | 0x2c43 |
| MISC +0x51 `WD_CFG` | 7 AFP on a bite, 6 bark irq, 5 bite irq, 4:3 safety timer after the irq, 2 the irq starts it, 1 timer on at plug-in, 0 timer on | 0x2c51 |
| MISC +0x53 `SNARL_BARK_BITE_WD_CFG` | **7 a bite disables charging**, 6:4 snarl, 3:2 bark 16 s << n (16/32/64/128), 1:0 bite 1 s << n (1/2/4/8) | 0x2c53 |
| CHGR +0x06 `BATTERY_CHARGER_STATUS_1` | 2:0 state: 0 trickle, 1 pre, 2 fast, 3 full-on, 4 taper, 5 terminated, 6 inhibited, 7 disabled | 0x2606 |
| CHGR +0x42, +0x51 | charging enable command bit 0; `CHGR_CFG2` (7 enable by command, 0 inhibit) | 0x2642, 0x2651 |
| Block order | CHGR, DCDC +0x100, BATIF +0x200, USBIN +0x300, DCIN +0x400, Type-C +0x500, MISC +0x600 | CHGR = Type-C − 0x500 = 0x2600, MISC = Type-C + 0x100 = 0x2c00 |

The Type-C block at 0x2b00 is verified (attach, CC, Rp in every boot). The MISC offsets are the same in two generations (PMI8998's
+0x643 from the charger base, the vendor SMB5 MISC + 0x43/0x51/0x53), hence the best guess for PMIH010x; this generation's own map is
not public. ChargerPmic.h's names (from SunUEFI) call 0x2600 "DCDC" and 0x2800 "USBIN"; in this layout they are CHGR and BATIF.

#### 18.2 Evidence

For:
- **The state byte (M + decode I).** 0x2600 +0x06 read `c3`/`83` while the packs took +470 mA and `87` from the stop on, in this
  boot (`v3-boot2`: `dcdc c3 19 02 03 00 be 14 28` at 0 and 30 s, `87 00 0a 03 05 be 00 38` from 60 s) and in the 01:48 run at 5 s
  resolution (§17.2). Bits 2:0 go 3 → 7: **full-on → disabled**, not terminated (5) or inhibited (6), and the input stays up (the
  system runs from USB; at level 2 the firmware's bus current flows). A bite that disables charging does exactly that.
- **The timing (M).** ~40 s of uptime in every native boot, at both levels, whatever the load (idle login window or a busy boot):
  a fixed timer, not an event of ours. Bark 32 s + bite 8 s = 40 s in the family's encodings (I, a fit, not a measurement).
- **Ownership (M).** The charger complex's APIDs are EE 0's: this processor is the charger's host as far as the arbiter is concerned,
  which is where a host watchdog is expected to be petted from.
- **Level 2 does not recover (M)**: a latched bite fits a firmware that, started after it, reads its own enable 1 and changes nothing.

Not yet known (the next boot logs it): MISC's configuration itself. No log has ever read 0x2c00. The status bytes past +0x06 do not
decode sensibly with PMI8998's layout (+0x0d `28` → `38` would be "too cold"), so this generation's status map differs in places; the
MISC offsets are the guess with the most support, not a certainty. The fall over 28-38 s (477 → 463 → 328 → 0 mA) is the gauge's ~1 s
average catching a step.

#### 18.3 The fix as built (`ChargerWdog.h`, PianoPower at both levels, default on)

`piano-power-wdog=2` (default): right after the SPMI probe, before the gauges (PianoPower starts in the first seconds of XNU's uptime:
its `[30s]` report still shows the packs charging; the stop is at ~40 s), PianoPower locates CHGR and MISC from the Type-C block, logs the watchdog as the boot stages left it, clears **bit 7 of
MISC +0x53 alone** (read-modify-write, read back; Linux's PMI8998 driver writes the whole register 0 and clears AFP/plug-in/bark in
`WD_CFG`; we keep the timer, its timeouts and `WD_CFG` as they are) and pets the watchdog at once, then every quarter of the bark time
(4-15 s; 8 s for a 32 s bark) from its own thread (one SPMI write; the thread already wakes every 30 s). `=1` pets only (the vendor
driver's way); `=0` reads and logs only. The clear is tried at most three times per boot, never once the DSP runs (level 2: its
firmware owns the configuration from then; the pets go on). With the bit clear a stop is also impossible while the system sleeps and
the thread cannot pet.

Gates before any write: MISC present at Type-C + 0x100, owner EE 0, TYPE 0x02 (every SCHG block's; ChargerPmic.h's charger block is
one), its configuration read; a pet only while `WD_CFG` reads armed (bit 0 or 1), the clear only then and while bit 7 is set. The
allowlist (`ChargerWdog::allowed`): MISC +0x43 = 0x01 and MISC +0x53 = (its value without bit 7); the write channel mapped is MISC's
page alone. The float voltage, charge and input currents, JEITA, the safety timer and the enable command are not written. Worst case
if the map is wrong: one write of 0x01 to a register 0x2c43 and bit 7 of 0x2c53 cleared, logged with before/after.

Log lines (all `PianoPower: `):

```
wdog: piano-power-wdog=2 (pet and clear the bite's charging stop); CHGR 0x2600 (APID 702, EE 0, type 02/..), MISC 0x2c00 (APID 708, ...)
wdog: as the boot stages left it: WD_CFG (+0x51) 0x.. (timer on, on plug-in on, ...), timeouts (+0x53) 0x.. (a bite DISABLES charging,
  bark 32 s, bite 8 s, ...); MISC rt ..; CHGR state 3 (full-on), +0x42 enable command .., +0x51 cfg2 ..
wdog: start: MISC 0x2c00 +0x53 0x87 -> 0x07 (bit 7, a bite disables charging, cleared; bark 32 s, bite 8 s kept): ok, read back 0x07
wdog: first: MISC 0x2c00 +0x43 = 0x01 (pet): ok (channel status 0x1)
wdog: petting every 8000 ms from this thread (a quarter of the 32 s bark time, 4-15 s)
charger block 0x2200: APID 698 EE 0, type 02/ba, +06 ..., rt .., +51..53 .. .. ..      (one per block 0x2200-0x2f00, once)
[30s] wdog: WD_CFG .. timeouts .. (bite does not disable charging), MISC ... ; CHGR state 3 (full-on) ...; pets 5 (0 failed), clears 1
[30s] charging: in ? (level 1: ...), battery +470 mA at 4287 mV (2.0 W); charging; CHGR state 3 (full-on); wdog pets 5
```

#### 18.4 Tests (host)

`power_host` `testWdog`: piano's complex (charger block 0x2200 subtype 0xba, CHGR 0x2600, Type-C 0x2b00, MISC 0x2c00) against a model
of the watchdog armed with a 32 s bark and an 8 s bite that disables charging: without our writes the model stops at 40 s (state 3 →
7, for good); with the default the clear (0x87 → 0x07, read back) and the first pet at once, a pet every 8 s, no stop in 10 minutes,
`WD_CFG` never written, nothing but the two allowed writes; pets alone also hold it; a 16 s bark pets every 4 s; no write with MISC owned
by another EE, of another TYPE, absent, or the watchdog not armed; the bit already clear: pets only; a clear that does not read back:
three tries in all; a refusing channel: three failed pets, then none; no clear once the DSP owns the charger; no writer: every write
refused. Also under ASan/UBSan. A mutation (pet period twice the bark) fails eight checks.

#### 18.5 Reading the next boot (pass / fail)

`grep -aE 'PianoPower: (wdog|charger block|\[[0-9]+s\] (battery|charging|wdog))'`.

- **Pass:** `as the boot stages left it` shows the timer on and `a bite DISABLES charging`; `start: ... -> ...: ok`; the packs stay
  at +400..+480 mA past 60 s (the `charging:` lines say `charging`, `CHGR state 3` or another charging state), percentage rising.
- **The hypothesis fails** if the watchdog reads not armed or without bit 7 (then no write is made: `wdog: not armed`), or if the
  writes are made and the stop still comes (`CHGR state 7` at ~40 s with `pets` rising). Then, in this order, from the same log
  (the block survey and the `wdog:` line already read every one): the **charging enable command** CHGR +0x42 bit 0 and its source,
  `CHGR_CFG2` +0x51 bit 7/6 (a 0 at the stop: something cleared it; the source bit set: a pin decides); **inhibit** (`CHGR_CFG2` bit
  0, state 6); **termination** (state 5, status bit 6 soft-terminate; `+0x07` changes 0x19 → 0x00 at the stop); the **safety timer**
  (`WD_CFG` 4:3 and 2: a watchdog interrupt that starts it); **AICL/input** (DCDC 0x2700 and USBIN 0x2900: +0x06..+0x0b, the ICL,
  AICL and power path status in the SMB5 layout); then §17.6 (a replug, an early DSP, a wall charger).
- **Map wrong:** MISC's TYPE not 0x02 or no APID at 0x2c00: `no write: ...`; the block survey shows where TYPE 0x02 blocks are and
  which one holds a watchdog-like +0x51..+0x53.

### 19. The charging enable command, and what dev14 rules out (2026-11-12 night; built, not run)

Run: `dev14` (20:18, the desk-dev image with ChargerWdog.h, level 1, the Mac's port; its USB console log, local, and the boot line's
tail from the tablet's unified log, where the console had cut it). **M** = measured, **I** = inferred, **F** = a register fact of
PMI8998 (Linux's `qcom_smbx.c`, read for the facts only).

#### 19.1 What dev14 read

| Register | Read (M) | Decode (F, its place on piano I) |
|---|---|---|
| MISC 0x2c00 +0x51, +0x53 | 0x00, 0x00 | the watchdog off, "a bite disables charging" clear: nothing to pet or clear |
| CHGR 0x2600 +0x06 | 0x87 from the first report (0 s) to the last (210 s) | state 7, DISABLED |
| CHGR +0x40, +0x41, +0x42 | 0x04, 0x45, **0x05** | +0x42 bit 0 set: the charging enable command is **on** |
| CHGR +0x51, +0x52, +0x53 | **0x07**, 0x05, 0x02 | CHGR_CFG2 bits 7/6 clear: the **command register** decides (not the pin), active high; bit 2 AUTO_RECHG, bit 1 analog drop, bit 0 CHARGER_INHIBIT (Linux writes 0x01 on PMI8998) |
| SID 7 0x2200-0x2d00 | every block mapped twice: APIDs 547-558 owner EE 3, 698-708 owner EE 0, the same bytes | EE 0 is this processor; EE 3 (I) the audio DSP's channel, whose charger firmware drives these blocks under Linux; EE 4 owns the regulators and the RTC (the AOP's) |

The per-report `wdog:` line's `cmd 04 45 05` is +0x40, +0x41, +0x42: the 0x04 is +0x40, not the enable command. The boot line's own
decode (`+0x42 enable command 0x05, +0x51 cfg2 0x07`) is in the tablet's unified log (`log show` with the predicate
`eventMessage CONTAINS "PianoPower: wdog: as"` over desk-ssh, read only).

#### 19.2 What that rules out, and what is left

- **Not the watchdog (M, one caveat).** Off as the boot stages left it. Caveat: dev14 started already disabled (below), so the stop
  itself has not been watched with the new code; the boot stages run anew at every reset, and a watchdog they arm would read armed
  in this boot as well, so it is very unlikely (I).
- **Not the enable command (M + F).** It reads on, with the command register in control, while the charger reads disabled. In the
  family's semantics the command asks for nothing more: the disable comes from another input of the charger's state machine. The
  default-on rule of §19.3 (set the bit when it reads off) is a guard for the next boots, not the fix of dev14's state.
- **Not our drivers (M).** Every SPMI write path in the repository: PianoPower (MISC +0x43/+0x53 only, gated; dev14 made none,
  `pets 0, clears 0`; dev8n, dev13w and the v3 boots ran the read-only level 1 and stopped all the same); PianoDwc3 (the eUSB2 repeater
  at SID 7 0xfd00, the SDAM restart reason at SID 0 0x7148 on request); PianoTorch (SID 1 0xee00); PianoThermal (the ADC SDAM at SID
  0 0x9000, and not in the desk-dev images at all: no `PianoThermal:` line in dev13w or dev14, so its charger-thermistor hold is not
  the writer); PianoBluetooth (a SID 5 GPIO); PianoWifi and PianoUsbHost read only. None writes SID 7 0x22xx-0x2fxx.
- **The stop is one transition in several registers (M).** In the five boots of 11-12 that started charging (v3-first, v3-layer,
  v3-boot2, dev13w, desk-dev1), between the 0/30 s and the 30/60 s reports, always together: CHGR +0x06 `c3`→`87`, +0x07 `19`→`00`,
  +0x0a `00`→`05`, +0x0c `0a`/`14`→`00`, +0x0d `28`→`38`/`18`; CHGR rt `0x22`/`0x02`→`0x20`/`0`; 0x2800's rt bit 6 (`0x40`) → 0;
  the Type-C block unchanged (attached, 3.0 A Rp). +0x0a is the one byte that is 0 while charging and set after: the best marker of
  the reason. PMI8998's status map does not decode this generation (+0x07 `0x19` while charging would read "battery terminal missing,
  too cold").
- **It survives a warm reset (M).** dev8n, the second boot of dev13w and dev14 (each a few minutes after a boot that had stopped,
  through ABL) started at `87`; v3-boot2's second boot, after a boot of 600 s and more, started charging (`c3`), as did 36 of the 46
  level-1 boots of §17.2. So the latch is cleared by something the boot stages or time do, not by every reset (I).
- **Who writes it (I).** Nothing of ours; the DSP does not run at level 1, so EE 3's channel is idle; what is left is the PMIC itself
  (its charger state machine or a PBS sequence), acting on a condition this map does not name, at a fixed time (~40 s of XNU's uptime
  whatever the load).

#### 19.3 The fix as built (`ChargerEnable.h`, PianoPower at both levels until the DSP runs, default on)

`piano-power-chgen=1` (default; `=0` reads and logs only). With every report, after the watchdog's read, CHGR +0x42 is written with
bit 0 set (the value read a moment before, every other bit kept), read back with the state byte, when all of these hold:

- CHGR located (Type-C − 0x500), the EE 0 entry of its PPID (EE 3's mapping is named in the start line and never written), TYPE 0x02,
  and +0x06..+0x0d, +0x40..+0x47, +0x50..+0x57 read;
- CHGR_CFG2 bits 7 and 6 read 0 (the command register decides, active high);
- the charger reads DISABLED (state 7) and the enable command's bit 0 reads 0;
- a source on the port (Type-C attached, a source's Rp); the DSP not running (level 2: its firmware owns the enable from then);
- both packs read, neither full (FC bit, 100 %), both below 4350 mV (the DSP firmware's 4400 mV float less 50; stock 4480 mV), both
  15-45 °C;
- at most five sets per boot.

The next report judges it (`after the set at [N s]: ... CHARGING again`, `the charger left DISABLED` or `no change`). The allowlist
(`ChargerEnable::allowed`): CHGR +0x42 alone, bit 0 alone, set from clear, through CHGR's own write channel page (mapped only when the
gate passes; the watchdog's MISC page is the other). The float voltage, the currents, JEITA, the inhibit and every other bit stay.

`piano-power-chgen=2` (opt-in) also **pulses** an enable that reads on while the charger reads disabled, under the same gates: bit 0
cleared, 2 s on PianoPower's thread, set again (read back; retried every second until it reads set), at most three per boot, two
minutes apart. It tests the one cheap hypothesis dev14 leaves: that an edge of the command restarts this charger's state machine.
Its cost is a 2 s "off" of a charger that is not charging; a reset inside the 2 s leaves the command at 0, which the default rule sets
at the next boot's first report.

The record (every level and mode): each report compares CHGR's +0x06..+0x0d, rt, +0x40..+0x47, +0x50..+0x57 and MISC's +0x06..+0x0d,
rt, +0x51, +0x53 with the previous report's and logs what changed; a change of the enable command that is not ours is named with its
time window. Log lines (all `PianoPower: `; the `[60s]` ones as a boot that starts charging would read if the command were cleared):

```
chgen: piano-power-chgen=1 (set the enable command when it reads off); CHGR 0x2600 APID 702 (EE 0: the one written), also APID 551
  (EE 3: the DSP's channel (inferred), never written); +0x42 0x05 (the enable command ON), +0x51 0x07 (the command decides, active
  high, inhibit on)
[60s] chgr: changed since [30s]: CHGR +06 c3>87 +07 19>00 +0a 00>05 +0c 0a>00 +0d 28>38 +10 22>20 +42 05>04
[60s] chgen: the enable command went 0x05 -> 0x04 between [30s] and [60s], not by PianoPower; CHGR state 3 -> 7 (DISABLED); ...
[60s] chgen: set: CHGR 0x2600 +0x42 0x04 -> 0x05 (bit 0, the charging enable command): ok, read back 0x05, state now 7 (DISABLED)
[90s] chgen: after the set at [60s]: CHGR state 3 (full-on), +0x42 0x05, the packs +470 mA: CHARGING again
[90s] charging: in ? (level 1: ...), battery +0 mA ...; not charging; CHGR state 7 (DISABLED), enable command 0x05, cfg2 0x07;
  chgen: the enable command is on: the charger is disabled by something else; wdog pets 0, chgen sets 0, pulses 0     (dev14's state)
```

#### 19.4 Tests (host)

`power_host` `testChgEn`: dev14's complex (every block mapped for EE 3, then for EE 0) with a charger model (DISABLED while bit 0 is
clear, charging after an edge unless stuck): the EE 0 APID chosen, EE 3's found and never written; dev14's state (0x05, 0x07,
DISABLED): no write in ten minutes, the reason kept; a cleared command: one set (0x04 → 0x05, read back), judged at the next report,
nothing else written; cleared again by another at 40 s: the 60 s report names the change, its window and the changed bytes, and
sets it again; a clear that keeps coming: five sets, then none; each gate alone keeps the write out (the pin, bit 6, charging,
terminated, EE 3, TYPE, off, the DSP, no source, one pack, the FC bit, 100 %, 4350 mV, 14.9 and 45.1 °C) and the limits themselves let
it through; a set that does not read back, or is refused: failures, five at most; no writer: refused, nothing sent; `=2`: the pulse
(0x05 → 0x04, 2 s, → 0x05) restarts the model, three pulses two minutes apart on a stuck one with the command never off for more than
2 s, a refused second half retried every second until it goes through; `diffViews` on the stop's bytes. Also under ASan/UBSan. A
mutation (no state gate) fails four checks.

#### 19.5 The next boots (pass / fail)

`grep -aE 'PianoPower: (chgen|wdog|\[[0-9]+s\] (battery|charging|chgr|chgen|wdog))'`.

- **A boot that starts charging** (after a long off time) answers what the stop is: its `chgr: changed since` line has every byte
  that moved. +0x42 among them: something cleared the command (the line says not us), the default sets it again, and `CHARGING
  again` is the fix (`no change`: the command is not the cause). +0x42 not among them: the reason is in the bytes that move (+0x0a
  first).
- **A boot that starts disabled** (dev14's state): the default writes nothing (`the enable command is on`); `piano-power-chgen=2`
  tests the pulse: `pulse off ... ok`, `pulse on ... ok`, then `after the pulse: ... CHARGING again` (make it the default) or `no
  change` three times (an edge does not restart it; next §17.6: a replug at the login window, an early DSP, a wall charger).
- The desk-dev image's command line is 990 bytes against the limit of 1000: `piano-power-chgen=2` does not fit there and goes in an
  image with a shorter line (e.g. `out/ram` of `tooling/k27/build-native-image.sh` with `PIANO_EXTRA_ARGS`).

### 20. What the stop's bytes say, the whole complex in view, and a gated recovery (2026-11-12 late; built, not run)

Runs (the USB console logs, local, not published): the 21:18 RAM boot (`v32-probe`, level 1, 84-85 %, +480 mA at the start), the
installed system's 21:31 boot (v3.2a, level 1, 85 %, +823 mA at the start), dev14, dev15 and v3.1 (20:18-21:00, the block survey),
and the survey of every native boot of 11-11 and 11-12 with PianoPower (the `dcdc` field of the `usb:` line is CHGR 0x2600). **M** =
measured, **F** = a register fact of another generation of the family, read for the facts only (SMB5: the downstream charger driver
of the PM8150B generation, `smb5-reg.h`, `qpnp-smb5.c`, `smb5-lib.c` and its vendor DT; PMI8998: mainline `qcom_smbx.c`; all GPL),
**I** = inferred. No PMIH010x register map is public; every name below is the family's, placed on piano by inference.

#### 20.1 The blocks

| piano (TYPE/SUBTYPE) | Family place (PM8150B) | Evidence |
|---|---|---|
| 0x2b00 (02/c3) Type-C | 0x1500 | M: attach, CC and Rp in every boot; SMB5's status decode fits byte for byte (F): +0x06 0x02 SNK_RP_3P0, +0x09 0x63 bit 5 the attach state, +0x0b 0x29 attached on CC1 with the debounce done |
| 0x2600 (02/be) CHGR | Type-C − 0x500 | I: +0x06 bits 2:0 read 3 while the packs take +470..+970 mA and 7 when they take 0, in every boot (M); 3 is full-on and 7 disable in both enums (F; SMB5: 0 inhibit, 1 trickle, 2 pre, 3 full-on, 4 taper, 5 terminate, 6 pause, 7 disable) |
| 0x2700 (02/bf) DCDC | − 0x400 | I: +0x06..+0x09 0x1e = 30 × 50 mA = 1500 mA, SMB5's ICL_MAX_STATUS, ICL_STATUS and AICL_ICL_STATUS in 50 mA steps (F): a CDP's 1.5 A; +0x0a 0x01 AICL_DONE (F); rt 0x80 switcher-power-ok in SMB5's interrupt order (F); the same in boots that start charging and boots that start disabled (M) |
| 0x2800 (02/c0) BATIF | − 0x300 | I: status bytes 0; rt 0x40 while charging and 0 after (M); bit 6 is "buck-oc" in SMB5's order (F), which a charger would not run with: the bits differ here |
| 0x2900 (02/c1) USBIN | − 0x200 | I: rt 0x11 in every boot (M), bit 4 usbin-plugin (F); +0x07/+0x08 do not read as SMB5's APSD status (+0x08 0x0f names four charger types) |
| 0x2a00 (02/c2) DCIN | − 0x100 | I: status 0, rt 0x04 |
| 0x2c00 (02/c4) MISC | + 0x100 | I: watchdog off (§19); +0x08 0x02 in every boot (SMB5: SKIN_TEMP_UB, F); +0x06 bit 6 follows the load (§20.2); rt 0 always (M; SMB5: bark 1, aicl-fail 2, F) |
| 0x2300 (02/bb) | none | M: +0x06 0x87, +0x0a 0x05, +0x0c 0, +0x0d 0x10, +0x51..53 07 03 02 in every boot, charging or not: a second charger-state block that is always DISABLED (I) |

#### 20.2 The CHGR bytes, charging and DISABLED (every boot of 11-11/11-12)

| CHGR | Charging (M) | DISABLED (M) | Reading |
|---|---|---|---|
| +0x06 | 0xc3, 0x83 | 0x87 | state 3 → 7 |
| +0x07 | 0x19 | 0x00 | set only while charging, so not error bits (an error would appear at the stop); PMI8998's layout reads 0x19 as "terminal missing, too cold", SMB5 names bit 1 only (BAT_OV): the layout differs (I) |
| +0x08, +0x09 | 0a/03, 06/0b, 0e/0b, 02/03 | the same | toggle in both states together with +0x0d bits 3/2: comparator-like status, not the stop (M) |
| **+0x0a** | 0x00 or 0x04 | **0x05**, always | **bit 0 set exactly while DISABLED**, in every boot and in 0x2300 too; bit 2 varies in both states. A "disabled" flag, or a reason field whose only value ever seen is 1 (I); PMI8998's +0x0a (the post-JEITA charge current) does not fit |
| +0x0b | 0xbe; 0xa0 once the DSP ran | the same | not the stop (M); the DSP's firmware changes it (I: it writes a configuration this byte mirrors) |
| +0x0c | 0x0a, 0x14 | 0x00 | the charge current in force, 50 mA steps (I): 0x0a = 500 mA with the packs at +472..+481 mA, 0x14 = 1000 mA with +823..+971 mA (M) |
| +0x0d | 28, 24, 14, 04, 34, 38, 08, 18 | the same set | bit 3 or bit 2, never both or neither; bits 5/4 follow the load (0x18 while the packs discharge, 0x38 at 0 mA). SMB5's battery-temperature bits would read hot and cold at once: not those (I); not the stop (M) |
| rt +0x10 | 0x22, 0x02 | 0x20, 0x00 | bit 1 exactly while charging (SMB5: chg-state-change, F), bit 5 varies; bit 0 (chgr-error) never set (M) |
| +0x40..+0x47, +0x50..+0x57 | | | unchanged across every stop the change logger saw (M): not the enable command, not CHGR_CFG2 |

MISC +0x06 bit 6 (the 21:31 boot: set at [30 s] with +502 mA, clear at [60 s] after the stop): SMB5's THERM_REG_ACTIVE (F). It is
also set while DISABLED with the packs discharging (21:31 [150 s] −558 mA; dev14 [330 s] −255 mA) and before v3.1's stop (+553 mA),
and the 21:18 and dev15 boots stopped without it (M): a regulation flag that follows the load, not a warning of the stop (I).

#### 20.3 What is ruled out, and the new fact

- **No reason code beyond "disabled".** What changes at the stop is its consequence (the current to 0, the charging bits off,
  +0x0a bit 0 on), and 0x2300, which never charges, shows the same signature (M, I). The CHGR error interrupt never asserts (M).
- **Not the input**: DCDC (1500 mA, AICL done) and USBIN (plug-in) read the same in boots that start charging and boots that start
  disabled, and the system runs from USB after the stop (M).
- **Not a family safety timer** (192-1536 min for fast charge, CHGR +0xA2, F; a pre-charge timer does not stop a full-on charge),
  **not an AICL rerun** (AICL reads done after the stop, M). The 30-60 s remains unexplained by any named timer.
- **New (M): a DSP that runs before the stop keeps the charger charging.** Of the level-2 boots of 11-11/11-12, the two whose DSP
  was ready before the stop (`03:26` and `13:19`, the DSP's bring-up at 30-60 s of PianoPower) kept CHGR at 0xc3 for 56 and 31
  reports to the end (they drained only because the firmware's input limit was 100 mA, §17); every other one stopped before its
  DSP was ready and stayed DISABLED with the DSP running. So the stop is what this PMIC does when no charger host has taken over in
  time; the firmware prevents it when it is early and does not undo it when it is late (I). This makes §17.6's second test (the DSP
  early, `piano-power=2 piano-power-delay=0`) the most promising one, and the snapshot below shows what the firmware writes.

#### 20.4 Built: the whole complex in view (every level, read only, on by default)

`ChargerFix.h` (`ChargerComplex`, `ChargerWatch`) and PianoPower.cpp:

- At start: the seven blocks at their places from Type-C, and their configuration as the boot stages left it, `+0x40..+0xbf` of
  each (one line a block): the charge current (+0x61), float (+0x70), inhibit (+0x72), JEITA (+0x90..), safety timer (+0xA0/A2), the
  AICL rerun time (MISC +0x61), the thermal-regulation sources (MISC +0x70), USBIN's ICL and AICL options (+0x70, +0x80) in the
  family's places.
- With every report: all seven blocks (+0x06..+0x10 and +0x40..+0xbf, 126 reads of 8 bytes) and one `chgr: changed since` line of
  every byte that moved (it replaces §19's CHGR/MISC-only line). At level 2 the report after the DSP's start lists what its firmware
  wrote.
- The watch (`piano-power-chgwatch=S`, default 180, 0 off): the status bytes of the seven blocks every 2 s for the first S seconds
  and for 90 s after each recovery step; a change of CHGR's state is a `chgr: watch:` line with the two ticks' times, the XNU uptime
  and every status byte that moved within those 2 s. Then nothing (no polling past the window).
- The IORegistry (§20.6), refreshed with every report, watch change and recovery event.

```
complex: the blocks at their SCHG places from Type-C (inferred): CHGR 0x2600 APID 702 EE 0 type 02/be, DCDC 0x2700 ..., MISC 0x2c00 ...
complex: status +06..+0f, rt: CHGR c3 19 0a 03 00 be 0a 28 00 00 rt 22 | DCDC 1e 1e 1e 1e 01 e2 08 00 .. rt 80 | ... | MISC 00 00 02 ...
complex: CHGR 0x2600 +40..+bf: 04450500... (16 groups of 8 bytes, "--" for a group that did not read)
complex: watching the charger's state every 2 s for 180 s (piano-power-chgwatch; read only)
[38s] chgr: watch: CHGR state 3 (full-on) -> 7 (DISABLED), the STOP, between +36.0 s and +38.0 s (XNU uptime 52.4 s): CHGR +06 c3>87 ...
[60s] chgr: changed since [30s]: CHGR +06 c3>87 +07 19>00 +0a 00>05 +0c 0a>00 +0d 28>38 +10 22>20; BATIF +10 40>00; ...
```

#### 20.5 Built: the recovery (`piano-power-chgfix`, level 1 only, default 0)

When CHGR has read DISABLED for 20 s with its enable command on, CHGR_CFG2 bits 7/6 clear, and every gate of §19.3's set passing (a
source on the port, both packs read, below 4350 mV, not full, 15-45 °C; level 1, not with the DSP), one step at a time, each judged
15 s after its last write (the CHGR state and the packs read afresh: `CHARGING again` at +50 mA, `the charger reads a charging state`,
`the charger left DISABLED`, or `no change`):

| Step | `chgfix` | Write (each read back and logged) | Why (F) |
|---|---|---|---|
| A | 1, 2 | CHGR +0x42 bit 0 cleared, 2 s, set again (ChargerEnable's allowlist, `fixPulse`) | SMB5 toggles the enable command off and on around a JEITA zone change (its soft-JEITA arbitration) |
| B | 1, 2 | MISC +0x44 = 0x02 (only when it reads 0x00, a command register at rest; else passed over) | SMB5's AICL_CMD: bit 1 restart, bit 0 rerun |
| C | 2 | USBIN +0x40 bit 0 set, 1 s, cleared (only with USBIN rt bit 4 set and bit 0 clear before; the clear retried every second until it reads back) | SMB5's USBIN_CMD_IL suspend: the driver's input suspend, also its charge-termination workaround (a soft replug) |

The next step 15 s after a `no change`; a step that works is the one used again on a later stop (two minutes apart); six attempts
a boot; when no step works, `no step brought charging back: none more this boot`. The allowlist (`ChargerFix::allowed`) lets
through MISC +0x44 0x00 → 0x02 and USBIN +0x40 bit 0 alone, each only while that step's write is armed; CHGR +0x42 goes through
ChargerEnable's. No limit is written (currents, float, JEITA, timers, inhibit). A reset inside step A's 2 s leaves the command
off: chgen=1 (the default) sets it at the next boot's first report. A reset inside step C's second leaves the input suspended: with
`chgfix` 1 or 2 the next boot clears it at start (`chgfix: start guard`) when a source is attached. Not taken: an APSD rerun (USBIN
+0x41; it redoes BC1.2 on the data lines the USB console and network use), a charge-current write (a limit), the DSP's "charger
reset" (no DSP at level 1; no public PMIC register).

Log lines (all `PianoPower: `):

```
chgfix: piano-power-chgfix=1 (steps A (the enable command pulsed) and B (AICL restarted))
[60s] chgfix: step A (the enable command pulsed) (attempt 1): CHGR 0x2600 +0x42 0x05 -> 0x04: ok, read back 0x04, CHGR state now 7 (DISABLED) (channel status 0x1)
[62s] chgen: chgfix pulse on: CHGR 0x2600 +0x42 0x04 -> 0x05 (bit 0, the charging enable command): ok, read back 0x05, state now ...
[64s] chgr: watch: CHGR state 7 (DISABLED) -> 3 (full-on) between ...           (when A works)
[77s] chgfix: after step A (the enable command pulsed) (attempt 1): CHGR state 3 (full-on), the packs +468 mA: CHARGING again
[92s] chgfix: step B (AICL restarted) (attempt 2): MISC 0x2c00 +0x44 0x00 -> 0x02: ok, read back 0x00, CHGR state now 7 (DISABLED) ...
[107s] chgfix: after step B (AICL restarted) (attempt 2): CHGR state 7 (DISABLED), the packs +0 mA: no change
[107s] chgfix: no step brought charging back: none more this boot (2 attempts, 0 worked)
```

#### 20.6 Watching the charger live on the installed system (read only, no reboot)

PianoPower publishes on its IORegistry entry (class `PianoPower`; the owner's shell reads it, no root needed):

- `PianoChargerText`: one line, `[Ns] state 7 (DISABLED), packs +0 mA 4266 mV 84 %, stops 1, piano-power-chgfix=1: ... | CHGR 87 00
  0a 03 05 be 00 38 00 00 rt 20 | DCDC ... | BATIF ... | USBIN ... | DCIN ... | TYPEC ... | MISC ...`;
- `PianoCharger`: a dictionary: `time-s`, `uptime-ms`, `snapshot-s`, `state`, `state-name`, `packs-mA` (text, signed), `packs-mV`,
  `soc`, each block's status bytes +0x06..+0x10 as data (`CHGR`, `DCDC`, `BATIF`, `USBIN`, `DCIN`, `TYPEC`, `MISC`), each block's
  +0x40..+0xbf (`CHGR-40` ..), `stops`, `first-stop-s`, `first-stop-uptime-ms`, `watching`, `chgfix`, `chgfix-attempts`;
- `PianoChargerChanges`: the last eight watch changes and recovery writes/judges, oldest first.

```sh
ioreg -r -c PianoPower -l -w0 -d1 | grep -E '"PianoCharger(Text|Changes)"'      # the line and the last changes
ioreg -r -c PianoPower -l -w0 -d1 | grep '"PianoCharger" ='                      # the dictionary (block bytes as <hex>)
while sleep 10; do ioreg -r -c PianoPower -l -w0 -d1 | grep '"PianoChargerText"'; done
sudo /usr/bin/log show --last 10m --style compact --predicate 'eventMessage CONTAINS "PianoPower: "' \
  | grep -E 'complex|chgr|chgfix|\[[0-9]+s\] (battery|charging)'                  # the kernel lines (root; zsh's log is a builtin)
```

The picture is refreshed every report (30 s), at once on a watch change and on each recovery event; nothing is read on demand.

#### 20.7 Tests (host)

`power_host` `testChgFix`: the 21:18 boot's complex (dev14's arbiter map, the DCDC, USBIN and MISC bytes) against a charger model
that charges until 40 s and then reads DISABLED with its command on, restarted by one chosen step: the places and both snapshot
parts, the diff (status only unless both are full; a cut line ends in `...`) and the status line; `chgfix=0`: the watch catches the
stop between two ticks (40.0-42.0 s) with its bytes, 91 ticks, then none, nothing written in 10 minutes; `=1` with a charger an edge
restarts: A at 60 s (stop + 20 s), its restore at 62 s, the judge at 77 s `CHARGING again`, nothing but +0x42 written, chgen counts
none of it as another's; an AICL-cured charger: A `no change`, B at 92 s, charging; a charger neither cures at `=1`: A, B, then none
more, no USBIN write; `=2` with a suspend-cured one: A, B, C (the input suspended at most 1.5 s); the lift refused by the channel:
again every second until it reads back clear; a step that works and a charger that stops a minute later: the same step six times,
at least two minutes apart; each gate alone (level 2, no source, one pack, full, 4350 mV, 45.1/14.9 °C, the DSP, the pin decides)
keeps every write out with its reason logged once, the limits themselves let it through; a command that reads off: no write (that
is chgen's); MISC +0x44 not at 0x00: B passed over; USBIN's plug-in bit clear: C passed over; the start guard (cleared at `=1` with a
source, left at `=0` and without one); the allowlist with nothing armed; no writer: refused; chgen's own pulses and judge untouched
by the fix's. Also under ASan/UBSan. `testChgEn` passes unchanged (its gates now share `chgBatteryGate`).

#### 20.8 The next boots (pass / fail)

`grep -aE 'PianoPower: (complex|chgfix|\[[0-9]+s\] (battery|charging|chgr|chgfix))'`, or §20.6 on the installed system.

- **Any boot (read only):** the `complex:` configuration lines (what the boot stages set), the `chgr: watch:` line of the stop with
  every status byte that moved within 2 s and the XNU uptime (a fixed uptime across boots says a timer from the boot stages, a fixed
  time after PianoPower's start says something of ours), the `chgr: changed since` lines over all seven blocks.
- **`piano-power-chgfix=1`** (default off this time): `after step A ...: CHARGING again` → the enable edge restarts it (make A the
  default, keep the watch to time any second stop); `no change` for A and B → `chgfix=2` (C, the soft replug) next, then the early
  DSP (§20.3).
- **Level 2 with the DSP early** (`piano-power=2 piano-power-delay=0`, the policy for the input limit): CHGR stays at 3 past 60 s and
  the `chgr: changed since` line of the report after the DSP's start names the firmware's writes.

### 21. The buck fast-charge set behind boot arguments (charge/pd1, 2026-11-23; built and host-tested, not run)

What the Ubuntu port's charger driver does on the buck path above 5 V, read as a specification (behaviour, sequence and numbers
only; no code taken), and what PianoPower now has for it, each **off by default** so the daily profile stays at 5 V. All four act
only in the strict buck session (`piano-power-policy=1`) and only inside its existing gates: a validated contract (with
`piano-power-pdo-mca=1` on this tablet's UCSI 1.1 PPM, which offers no PDO details), the reduced-current barrier (ICL and FCC at most 500 mA
acknowledged and the input limit read back) before any voltage request, the legacy 15 s attach wait outside the redesigned PD path,
the 8.0-9.6 V window,
15-45 degC on every temperature, the connector (50/60 degC) and charger (75/85 degC) holds, CP off, a dry port, no gauge alert,
verify 0, and Preserve Battery Health (80/75, unchanged).

| Boot argument | What it does | Ubuntu port behaviour it follows |
|---|---|---|
| `piano-power-hv-order=1` | mode 1 takes a PPS APDO covering 9 V when the source has no fixed 9 V PDO; mode 2 takes the fixed 9 V PDO when the source has no such APDO; an object once asked for stays the one judged | a fixed 9 V PDO first, else a 9 V PPS request (fixed vSafe5V for 5 V) |
| `piano-power-hv-caps=1` | validated PD/PPS can use up to 2500 mA buck input within the RDO and source object, with battery-driven CC/CV and warm-float protection. QC3 keeps its 1600/3500 mA row and QC2 its 1200/2600 mA row, with QC FCC limited to twice input current. | stock PPS buck ceiling and QC rows, with the Ubuntu 9 V fixed-PD buck ceiling |
| `piano-power-qc=1` | QC2/QC3/3B/3.5 (firmware type 5-8) with a fresh UCSI status of a connected non-PD sink: the barrier, then 0x2011 = 9000; on at 8.0-9.6 V; 0x2011 = 5000 on any loss (a health stop or mode 0 may ask again; a lost or unreached 9 V waits for the next attach) | 0x2011 9000 for a QC type, 9 V counted from the bus |
| `piano-power-fv-hot=1` | 0x2007 = 4060 mV from 48 degC (the warmest reading) until below 46, back to the firmware's 4400; charging held (0x2003 = 0, reason 9) while the higher pack is within 5 mV of 4060, released 150 mV below or when the warm row ends | the warm row's float from 48 degC with 2 degC hysteresis and the voltage hold |

Not brought over (separate lanes, each with its own analysis): SC8541 direct charging (the charge pump, the PPS stepping to twice
the battery voltage, the 500/700 ms regulation loop: the port's real fast charge) and MiPPS authentication (whose only consumer
is the pump's source budget). The registry's `PianoCharge` now also carries the indicator data: `ChargePath` / `ChargePathName`
(USB 5 V, PD 5 V, PD 9 V, PPS 9 V, QC 9 V, asking 9 V), `InputMW`, `BatteryMW`, `HV`, `HVPPS`, `HVQC`, `HVBudgetMA`, `TermHot`,
`FVHold`, `FastOptions` (bits 1 order, 2 caps, 4 qc, 8 fv-hot) and the real `FVTarget`; one `buck-fast:` line per report
(`[PianoFastChargeV1]`). Host test: `tests/fastcharge_host.cpp`.

### 22. T-14: at 5 V the source's advertised current, at most 3 A, also with a 9 V mode (2026-11-23; built and host-tested, not run)

Owner 2026-11-23 18:45/18:47: at 5 V as much input current as the source advertises (Type-C Rp 1.5 / 3.0 A, or the PD 5 V
contract), at most 3 A; never above the advertisement; the USB default keeps the class row.

- **Non-PD sources:** unchanged. §15's steps already go to the Rp current within `piano-power-rp-max` (3000), in the daily profile
  since 2026-11-12. Confirmed on the tablet: 500 -> 3000 on the Mac's port.
- **PD sources at 5 V:** the 5 V contract budget (the RDO's operating current, the same guarded steps and connector rule, at most
  3000) applied only with `hv` = 0. It now also applies with `hv` 1/2 once the session is settled at 5 V: the 9 V request asked
  and not reached (BLOCKED, 5 V until a detach), no 9 V object (fallback SOURCE), or the health stop (HEALTH).
  - Before a 9 V request, while one is asked or in force, and while the session is held off for a reason that may clear (SAFETY
    with the session OFF), the row stays: the barrier never has to undo a step.
  - `ChargePolicy.c` `hv_settled_5v`, `contract_5v_budget`.
- **Fixed on the way:** after a 9 V request that was not reached, the BLOCKED session never recomputed its transition, so the
  barrier's 500 mA stayed in force for the rest of the attach, below the 5 V row. strict_hv's BLOCKED branch now recomputes it
  once the 5 V withdrawal is confirmed.
- **Unchanged:** the allowlists (<= 3000 already), the FCC ceilings (stage A 1500 at 5 V), the 9 V rows, the 80/75 policy, the
  thermal derating, the board holds, sleep (the row), detach (100 mA back, the steps from the row), the ADSP lifecycle. There is no
  new boot argument.
- **Tests:** `tests/policy_host.cpp` testT14FiveVoltMax. Analysis: the private note T14-ICL.md (charging lane).

### 23. The buck path at 9 V, by default (charge/pd2, 2026-11-24; host-tested, not run)

The daily profile has carried the buck fast-charge set since v13.1y10 (`piano-power-hv=1 -pdo-mca=1 -hv-order=1 -hv-caps=1 -qc=1
-fv-hot=1`, §21): a PD charger with a fixed 9 V object is asked for 9 V, and its input limit is min(RDO operating current, object,
2500 mA) with a connector reading below 50 °C, else the in_pd row 1600 (§22, T-14 9 V). The sink's fixed RDO current is formed by the
charger firmware, not by this driver (we write only the voltage, 0x21018 = 9000); on chargers where the firmware asks 1600 mA, fixed
9 V stays at 9 V / 1.6 A, as on stock Android (in_pd 1600). A PPS request carries its current (0x21017), so PPS 9 V (mode 2) is the
buck's only path to in_pps 2500.

- **Changed:** a PPS 9 V contract above 1600 mA now takes the same connector rule as the fixed one (a connector that reads below
  50 °C, no hot hold), else 1600. Before, PPS got 2500 with no connector reading. `ChargePolicy.c` (the 9 V input limit).
- **Unchanged:** the charge pump and MiPPS (both off at the time; since 2026-12-27 see §32), every ceiling and allowlist, the
  80/75 policy, the barrier, the 8.0-9.6 V window, 15-45 °C for 9 V, the board holds. No new boot argument.
- **Tests:** `tests/policy_host.cpp` testT14NineVolt (PPS cases: 2500 with a cool connector; 1600 without a reading or at 51 °C;
  100 mA at 60 °C; a 2 A APDO; 80/75 from PPS).

### 24. The charging ladder, in the Ubuntu port's order (charge/mipps2, 2026-11-24; host-tested, not run)

A line-by-line comparison with the Ubuntu port (yzddmr6/linux-sm8750-piano, `xiaomi_mca.c` at v1.4.0 and at v1.6.3; read for behaviour
only) covers PD, MiPPS, the pump session, the 9 V buck, AICL, the input caps, the thermal and stop limits and the replug, retry and
fallback paths: 64 rows, 40 the same, 21 different (each safer or equal: stepped 5 V raises, one 9 V request per attach, the contract's
object confirmed, liquid and gauge alerts stop charging, an earlier connector limit), 3 not done (MiPPS revocation while pumping above
5 A, the adapter SVID diagnostic, writing the firmware's AICL enable). v1.6.3 changes nothing on these paths except the liquid and
gauge-alert holds, which ours already treat more strictly.

The ladder (logged as `ladder: <stage>`, published as `Ladder`, `LadderObject`, `LadderRefused`, `LadderRefusal`):
1. 5 V: the class row, the Type-C current through the steps.
2. 5 V on a validated contract whose object the latest 0x21011 list holds (a fixed vSafe5V contract, or a PPS contract at 5 V on a listed
   APDO: the firmware's own move to a verified MiPPS adapter's object).
3. MiPPS at 5 V: while it is pending or running no voltage is asked (Ubuntu authenticates only with the bus at
   5 V and nothing asked yet).
4. 5 V ready: the pump starts from here when its gates hold (§32), and the buck then asks nothing; otherwise the buck
   asks 9 V: the fixed 9 V object first, the APDO in mode 2, each only when the latest list advertises it, after the reduced-current barrier.
5. 9 V asked, then 9 V confirmed: the contract on the object asked for and the bus 8.0-9.6 V. Another object, or no confirmation within
   15 s: vSafe5V again, and no 9 V until the next attach. The pump may also start from a confirmed 9 V.
6. The pump's PPS steps: from 2 x VBAT + 300 mV, +40 mV while opening, 20 mV in regulation, each step up only after the previous word is
   taken with the bus following it (within -1.2/+0.3 V) and no pump fault; a PPS word no listed APDO covers is refused and logged.
Not Ubuntu's order, and not used: 9 V fixed before MiPPS (Ubuntu never authenticates once 9 V is asked).

At 5 V a PD source gets its class row at once (at most 1.5 A) and, once it is settled at 5 V, min(RDO, the vSafe5V object, 3 A) through
the 10 s steps under the connector rule. The firmware's own AICL (0x2029) still holds the input where a weak source's bus sags: on the
Mac mini's Rp 3 A port the request is 3 A and the firmware holds 1.8 A at 4.72 V; no host setting raises that safely.

#### 24.1 A PD RDO that does not decode, at 5 V (cp-first2, 2026-11-24; host-tested, not run)

On the RAM boot cp-first2 the firmware, after MiPPS, formed RDO 0x7301f441 (object 7, PPS layout 5000 mV / 3250 mA) while its own
0x21011 list held 4 entries and the first of them was no 5000/5000 object (the only conjunct of the old test that could fail: the
console line read `error=6 fresh PD status/invalid RDO ... obj=7 unmapped=0 mca_pdos=4`). The input stayed at 100 mA, FCC 500, at a
5.0 V bus. 0x21011 is the firmware's list, not the source's Source_Capabilities by position (cp-first1: object 7 with 2 entries).

| Ubuntu v1.4.0 (`xiaomi_mca.c`, clone `linux-sm8750-piano` b5100d5f) | ours (charge/mipps2) | mark |
|---|---|---|
| L1828-1841 `xiaomi_mca_pd_5v_ma`: the first 5000/5000 entry of 0x21011 at any slot, else 500 (L277) | `pd_unmapped_row`: the same rule, within the class row (<= 1500) and the ceiling | same |
| L2050-2081 `xiaomi_mca_5v_input`: PD at 5 V = min(that, the UCSI contract or min(that, 3000)), at most 3000; never the RDO | an undecodable RDO of a fresh PD sink status at a 4.0-6.0 V bus, list read: the row above, not 100 mA | same (lower cap: 1500) |
| L2462-2485 `xiaomi_mca_apply_policy`: 5 V row whenever the bus is below the 5 V window and hv is off | the same; no list read at all: the firmware's 100 mA (nothing known of the source) | different (safer) |
| L4104-4125 `xiaomi_mca_cp_apdo`: the pump's APDO from 0x21011 at any slot, no RDO position | the pump needs a validated PPS contract (section 24 step 2) | different (safer; open) |

Registry keys that survive the dmesg ring and the swap back: `McaPDO1-7` / `McaPDOCount` / `McaPDOUnusable` (the last non-empty list),
`McaPDOPrev1-7`, `McaPDONow`, `McaPDOSeenMs`, `McaPDOAttach`, `McaPDOLists`; `PDUnmappedRDO`, `PDUnmappedClass` (bit 0 beyond the count,
1 empty slot, 2 another object there, 4 no vSafe5V at slot 1, 5 no vSafe5V at all), `PDUnmappedMs`, `PDUnmappedChanges`; `MiPPSRuns`,
`MiPPSResults`, `MiPPSResultError`, `MiPPSResultVerified`, `MiPPSResultAdapter`, `MiPPSResultMs`, `MiPPSVersion`, `MiPPSCleared`.
Test: `tests/pdo_firmware_host.cpp` cpFirst2Replay (fails on a8ff8e74 with ICL 100 / FCC 500, as on the tablet).

### 25. B4 9 V PPS buck host audit and RAM qualification

**Mode 2 remains host-only / built, not run on the tablet.** The daily profile keeps `piano-power-hv=1` with
`piano-power-hv-order=1`, and 80/75% health hold; the pump and MiPPS were off then. Mode 1 prefers fixed
9 V and can use PPS when no fixed 9 V PDO is available. Mode 2 prefers PPS and can use fixed 9 V when ordering
is enabled and no eligible APDO is available. A USB source stays on its 5 V row.

| Gate | Host audit result |
|---|---|
| Source and RDO | `ChargeContract.h` decodes the selected RDO in its original source position. On this PPM, two agreeing UCSI status reads validate the firmware's `0x21011` list. Mode 2 takes the strongest current-matched PPS APDO with endpoints within 3.3–11 V and coverage at 9 V. The request is exactly 9000 mV and capped at the advertised current, 2500 mA and the thermal limit, rounded down in 50 mA units. Before a raise, FCC and ICL must be ACKed at or below 500 mA and ICL read back at or below that limit. Higher draw requires a matching APDO/RDO, RDO current at or below the request, and measured VBUS in 8.0–9.6 V. An unmapped vendor RDO authorizes only the 5 V row when the bus is in that band. An out-of-range APDO, changed offer or mismatched RDO withdraws an active PPS request. |
| Contract revocation | Mode 2 PPS cancels unsent work and starts fixed-5 V fallback on `notify_pending`, including when CCI clears it in the same worker pass. A connector event, snapshot age over 15 s or UCSI quarantine also revokes PPS. The bounded notification grace still applies to steady fixed 9 V. The already-sent MCA transaction remains matched to its own ACK. A retry after notification withdrawal requires measured 5 V, fresh contract evidence, the current barrier and a 15 s wait. |
| PPS watchdog | An identical MCA `0x21017` refresh is due 4 s after the previous acknowledged request's plan time, independent of the 5 s read cycle. An ACK at or beyond the 8 s watchdog, an MCA ACK timeout or a refusal starts withdrawal and blocks PPS on that attachment. A late ACK cannot extend the deadline. Withdrawal lowers current through the barrier and then requests `0x21018 = 5000`. If 5 V is ACKed but VBUS remains high, up to two more fixed-5 V writes are allowed behind the barrier. |
| 80/75% hold | The higher pack entering 80% queues `0x2003 = 0` first, cancels an unsent PPS refresh and starts fixed-5 V withdrawal. The vote persists through detach, 76–79%, missing SOC and thermal changes. If the firmware reports Enable=1 on reattach, the first decision reasserts the inhibit. At 75%, valid gauges permit resume through the normal voltage gates. |
| Thermals and stale data | PPS requires fresh pack data, a coolest battery temperature of at least 15 °C and a warmest whole-degree reading of at most 45 °C across valid pack, firmware and battery NTC evidence. Over 1600 mA also requires a valid connector below 50 °C with all readable connectors below 50 °C, charger below 75 °C and virtual skin below 42 °C. The ADC exporter drops skin inputs older than two periods and board inputs older than three. Loss of evidence for the higher cap withdraws that session to 5 V before any lower-cap retry. Skin at 44 °C blocks PPS until below 42 °C. Connector at 60 °C and charger at 85 °C latch 100 mA and 500 mA caps respectively until valid release readings below 50 °C and 75 °C. Pack or NTC at 55 °C stops charging until below 53 °C. Liquid and gauge alerts also withdraw and inhibit charging. |
| OwnBusGuard | With the guard armed, fresh UCSI provider status or a PMIC Rd witness in the absence of fresh status excludes sourced VBUS from the sink policy. The worker rechecks the role before serializing queued PD voltage writes, including fixed-5 V withdrawal. A positive source witness discards those unsent writes. |
| CP and MiPPS | With `cp=0`, the worker skips pump-driver probing and session writes. The ordinary buck policy reads SC8541 CTRL2 and requires a fresh, clear switching bit (0x10) for either voltage direction. With `mipps=0` and no pump session, the worker skips MiPPS authentication and key loading. The buck MCA allowlist rejects pump-range PPS words, QC pulses and MiPPS writes in this configuration. |

PPS entry also requires writes enabled, charger service up, successful board setup, dry LPD and complete clear
gauge-alert status, idle authentication and 4400 mV float readback. The charger thermistor counts from the current
charger service generation. A hard reset to 5 V blocks PPS on that attachment. Confirmed detach can clear a UCSI
timeout quarantine. An attach interrupted during the first voltage request gets a 60 s backoff.

`python3 scripts/ci/self-tests.py --only pps_buck_hv2_audit_host` runs under ASan/UBSan. It sends synthetic MCA
writes and ACKs, exercises UCSI notification and timeout frames, and uses PianoThermal's ADC snapshot exporter.
The stress loop completes 128 renewals with varied ACK delays. The host checks what reaches MCA and what the
policy observes. Only the attended analyzer capture can establish how the ADSP translates each MCA renewal to
USB PD traffic. [USB-IF PPS timing and source timeout tests](https://www.usb.org/sites/default/files/Power%20Delivery%203%200%20Tests%20v1p14%20r2.pdf)

#### Future attended RAM checklist

Use a RAM image built from the audited revision. Replace conflicting values in its effective boot arguments and
record the image revision and arguments. Start with a cool, dry port, both packs at 40–70%, and a PD analyzer
logging packets, VBUS and IBUS. Use a known PPS source, a fixed-9 V-only source and a USB 5 V source.

```text
piano-power=2 piano-power-policy=1 piano-power-write=1 piano-power-board=1 piano-power-gauge=1 piano-power-period=5
piano-power-ucsi=1 piano-power-pdo-mca=1 piano-power-hv=2 piano-power-hv-order=1 piano-power-hv-caps=1
piano-power-health=1 piano-power-health-stop=80 piano-power-health-resume=75
piano-power-b4pd=0 piano-power-qc=0
piano-thermal=1 piano-thermal-adc=1 piano-thermal-adc-s=5
```

| Check | Required evidence and pass condition |
|---|---|
| Preflight and isolation | In `PianoCharge`, confirm `Mode=2`, `HealthEnabled=1`, `HealthStop=80`, `HealthResume=75`, `Safety=15`, `LPDValid=1`, `LPD=0`, `DTPT=0`, valid packs and thermals, readable `CPControl` with bit 0x10 clear, `MiPPSActive=0` and `MiPPSRuns=0`. Record `BoardValid`, `Board*AgeMs` and `VirtualSkinValid` throughout. Use a source without MiPPS, so the pump stays out (§32). |
| Entry and wire cadence | Record `SourcePDO*`, `LadderObject`, `RDO`, `ContractMV`, `ContractMA`, `SourceMA`, `VBUS`, `IBUS`, `ICLReadback`, `AppliedFCC` and `PPSAckPlanMs`. Require fixed 5 V and ICL/FCC at or below 500 mA before the first 9 V Request. Run 10 min at moderate load. Each wire Request must use the advertised APDO at 9000 mV, within its current and thermal budgets and at most 2500 mA. Require successive Requests no more than 10 s apart, VBUS 8.0–9.6 V and draw within the active limit. A source Hard Reset, rejection or repeated renegotiation fails this segment. |
| Hold and replug | At the first higher-pack sample of 80%, require `HealthHold=1`, a disable request preceding withdrawal, fixed 5 V and cessation of PPS traffic. Within two settled samples require `EnableReadback=0` and near-zero or negative net pack current. More than +100 mA after 60 s fails. Replug in the 76–79% band and verify the inhibit at the first settled readback. At 75% verify resume. Require fresh 5 V evidence and the current barrier before renewed PPS. |
| Revocation, controls and sleep | With a controllable source, record `ContractNotifyPending`, `ContractValid`, `ContractAgeMs`, `UCSIQuarantined`, `RequestedVoltageProperty` and `RequestedVoltageValue` around connector change or a rejected renewal. Require cancellation of unsent PPS and fixed-5 V withdrawal (`0x21018 = 5000`) once the current barrier is met. On replug, require fresh evidence before PPS. Confirm fixed 9 V on the fixed-only source and 5 V on USB. On cool hardware, require 5 V and charge disable before PM acknowledgement, zero PPS traffic during sleep, and fresh contract/barrier after wake. Any `PianoChargeHandoverFault` fails. |
| Sourced VBUS | Use a separate attended run with `piano-power-own-bus=1` and a USB host level in 3–6. Level 4 supports the existing OTG witness capture. Require `OwnBusGuard=1`, `OwnBusInput=1` and `OwnBus=1` while VBUS is sourced, with zero transmitted PPS or fixed-PD voltage writes during that interval. [USB host OTG witness capture](usb-host.md#83-h3h4-test-images-and-the-batched-tablet-list-piano-usbhost34) |
| Abort limits | Disconnect on telemetry loss, liquid/gauge alert, any pump switching, a voltage/current budget violation, failure to withdraw to the 5 V band or failure to inhibit charging. Also abort on pack/NTC outside 15–45 °C, connector at 50 °C, charger at 75 °C, or virtual skin/case surface at 42 °C. Record the first failing sample and preceding analyzer trace. Exercise hard thermal trips and stale ADC cases in the host fixture. |

Charge Pump / MiPPS remains a separate owner-present B4 qualification.

### 26. Ubuntu charging policy port

OWNER-0452 and OWNER-0453 brought the following behavior to the strict
session. The pump's gates, stops and retries are in §32. Voltage requests
of the buck still require the corresponding HV or QC option.

| Area | Host-verified behavior |
|---|---|
| PPS source and cable | MCA preserves up to 6000 mA in a programmable capability. Standard RDO decoding and unverified CP requests are capped at 5000 mA, and the pump uses the highest-current APDO covering the requested voltage. A request above 5000 mA requires the current attachment's successful MiPPS result and live `0x21010 = 1`. Authentication loss stops a high-current session and latches the pump for that attachment. Requests are bounded by the APDO, 11 V and the 67 W policy limit. |
| Parallel SC8541 and PMIH010x | Opening uses a 500 mA FCC vote with buck ICL paused. With the pump in CC, the buck steps through 1, 2, 3 and 4 A FCC as the source and battery targets permit. The controller reserves 200 mA of source headroom and accounts for live buck input and acknowledged battery-current votes. It caps the SC8541 stage target at 3800 mA. Before taper the buck returns to 500 mA FCC and zero ICL. A hard exit stops the pump immediately and issues the reduced buck votes. Voltage handback waits for the stop proof and safe buck limits. The buck can restart AICL with `0x2014` after restoring its limits. |
| Selection and recovery | MiPPS runs first, then the pump starts from 5 V (§32). The PD buck fallback prefers fixed 9 V, then PPS at 9 V, then 5 V. QC3B and QC3.5 stay on the 9 V buck. A failed session hands the source to the buck's 9 V and comes back from it (§32). Five failures of the pump itself latch the attachment. A completed taper hands the source back for buck charging until the charge has fallen three points. |
| Normal full charging | Without the 80/75% limit, valid dual-gauge evidence allows up to 4480 mV FV and selects 246 mA ITERM. Software CV trims FV in 5 mV steps and FCC in 50 mA increments near the endpoint. Status 5 can reassert charging at capacity-weighted raw SOC of 97% or less. Status 6 and 7 use a bounded restart after returning to 5 V. Sleep, detach and gauge loss restore the 4400 mV/100 mA profile, subject to the warm-cell float policy. |
| Buck input | On qualified 5 V sources, FCC can follow ICL up to 3000 mA. DCP, FLOAT and UNKNOWN can run hardware AICL through `0x2012` and `0x2013`. A collapse within 10 s of a raised vote holds the source at its 1500 mA DCP or 1000 mA FLOAT/UNKNOWN floor for the attachment. A validated fixed 9 V PD contract can use up to 4000 mA FCC with `piano-power-hv-caps=1`, within twice the RDO-bounded input limit. |
| QC3B and QC3.5 | Entry and regulation use measured VBUS for both pulse directions. Requests stay within 9500 mV for QC3B and 10000 mV for QC3.5. |

The SC8541 retains its 45 °C battery exit, 50 °C connector exit, 125 °C
die exit, and 7 A limit on each pack. Its register allowlist, agreeing
readbacks, VAC/BUS OVP, battery and bus OCP, 1 s watchdog service and
guarded stop proof remain in force. LOST and STUCK latch at the first
occurrence, and a stuck pump retains voltage ownership until switching
is proven off. Moisture, gauge alerts, own-bus exclusion and the macOS
5 V sleep handover continue to apply.

The host regression suite runs these cases under ASan and UBSan with
`-Wall -Wextra -Werror`. The simulated limits support 7.6 A from the
SC8541 plus 4 A from the buck, for 11.6 A nominal combined battery
current. Hardware measurements are pending for 55–67 W-class charging
and the 100% endpoint.

### 27. Battery-driven 9 V buck charging

The current Pad1 stock-table build authenticates at 5 V before raising PD
voltage. Its fixed 9 V input row is 1600 mA. See the
[Android comparison and host replay](charging-android-parity.md).

With strict policy, `piano-power-hv-caps=1` and an enabled HV mode, the
first eligible 9 V request follows contract and current-barrier checks.
The fixed-PD request specifies 9000 mV and the ADSP selects the RDO
current. PPS requests 9000 mV and up to 3000 mA from the selected APDO,
rounded down to 50 mA. Eligible APDOs cover 9 V and stay within 3.3–11 V.
The buck input vote stays within the confirmed RDO and source object
and the stock and Ubuntu ceiling of 2500 mA at 9 V. The board reference
places the buck OVP boundary at 10 V.

The protected profile votes 3500 mA FCC and lets the PMIC regulate CC/CV
up to 4480 mV. The optional health-off fast buck profile uses up to 4000 mA.
The higher pack still stops charging at 80% and permits resumption at 75%.
A settled 5 V PD fallback with the existing 5 V budget option applies the
validated current once VBUS is at least 4.65 V. A sag under 4.5 V returns
it to its source row. Leaving the 8.0–9.6 V range during 9 V charging
withdraws HV. A sustained 15 s detach clears the sag latches.
The 4060 mV warm float applies from 48 °C until below 46 °C. A warm pack
requires 4060 mV readback before charging can continue.
Sleep and shutdown preserve the SOC inhibit while the host is unavailable.

The soft HV input cap starts after 10 s at or above 42.5 °C virtual skin
or 44 °C at the warmest cell. The 2500 mA cap falls in 250 mA steps for
each additional half-degree, with successive downward steps at least
5 s apart. Cooling releases one step after 10 s at least 0.3 °C below
that step's entry temperature. The PPS contract keeps its current budget
through this local derate. A 44 °C virtual skin reading withdraws HV
immediately and latches withdrawal until below 42 °C. Above 1600 mA
requires valid connector evidence below 50 °C.

### 28. Source current and AICL

The daily strict policy uses the Type-C Rp advertisement as the input
current limit (ICL) at 5 V. Rp 3.0 A and 1.5 A give 3000 and 1500 mA
respectively, subject to the configured Rp ceiling and board temperature.
Default Rp uses the BC1.2 row, with 500 mA for SDP, 900 mA for CDP, and
1500 mA for DCP. A valid PD contract takes priority over Rp.

The charger enables AICL through `0x2012` and applies the source's current
in the same decision; it does not wait for the enable to read back, because
`0x2012` reads 0 on this tablet after a write it took (2026-12-31). When it
does read 1, `0x2013` starts the scan once ICL is read back. `0x2029` reports
the current the PMIC can sustain while `0x2008` remains the requested ceiling.
A bus below 4.50 V, a bus lost under the raised vote or a refused vote starts
the steps: down to at most 1500 mA, then up by 100 mA with measured demand and
at least 4.55 V. VBUS collapse with Rp still present returns the input to
100 mA before probing resumes.

Battery current follows the buck profile and pack temperature
independently of ICL. The daily fast buck profile allows up to 3000 mA
at 5 V, 3000 mA at fixed 9 V and 3500 mA at 9 V PPS. The firmware
regulates actual battery current after serving the system load. The
fixed PD input vote remains bounded by the source object, the selected
RDO, the thermal cap, and 2500 mA.

### 29. The float voltage by session: Ubuntu's xiaomi_mca.c against ours (2026-12-07)

pad2 stopped at **94 % / 4371 mV** on the Mac mini's 15 W USB port (`buck-fast: path=USB 5 V ... fv=4400
fallback=1`): `plan_fv`'s full-float rule was gated on the 9 V PD session, so a 5 V session without PD kept the
firmware's 4400 mV, below this cell's full-charge voltage (the port's normal CV table ends at 4473 mV), and the
restart's 30 mV margin was never met (4371 + 30 > 4400). The rule now takes a USB 5 V session too (the class row
or the Type-C current, in the strict buck profile with `piano-power-hv-caps=1`): 4480 mV, 4060 from 48 °C, 4500
cold, the firmware's 4400 whenever its guards fail, as at 9 V. Host: `policy_host.cpp usb_fallback_float`,
`charge_parity_host.cpp usbFiveVoltFloat`, `fastcharge_host.cpp usbFiveVoltFloat`. Not yet run on a tablet.

**2026-12-08, the skin latch off the plain 5 V float.** After that change pad2 sat at **89 % "not charging"** on the same
kind of source (`buck-fast: path=USB 5 V ... icl=2200 fv=4400 fallback=1`, `icl_why` RP, packs 43 °C, `hot=0`,
`desired=1`): the one term of the rule with no readable field was `!s->pps_skin_hot`, the PPS pump's latch (set at a
44.0 °C virtual skin, released only below 42.0 °C), held in that band after a GPU run. xiaomi_mca.c's float selection
has no skin or board term at all (the cells' own temperatures: 4480 up to 48 °C, 4060 from 48, 4500 cold), so the USB
5 V branch no longer requires it; the 9 V / PPS session keeps the latch (`strict_hv` withdraws it to 5 V while it
holds, so there the line reads `fallback=2`), and every current cap, the board holds and the warm/cold rows stand. The
same change adds `fv_why=<NAME>` after `fv=` on the `buck-fast` line: `plan_fv` reads its own predicate term by term and
records the first false one (`PIANO_CHG_FV_WHY_*`: `FULL` when the stock float is the target; `NORMAL_FULL`,
`NO_PD_BUCK`, `NO_CHARGE`, `NOT_5V_OR_9V`, `ICL_WHY` for a board hold, the guards `CONTRACT_TRANSITION` to `TERM_HOT`,
`SKIN_HOT` on the 9 V path only; `FULL_PATH` / `WARM_FLOAT` / `COLD_FLOAT` when a later branch sets the float). Host:
the three suites above, each with pad2's shape (the skin latched at 44.0 °C and held at 43.0 °C, packs 43 °C: 4480,
`fv_why=FULL`, the input limit unchanged). Not yet run on a tablet: the read expected on pad2 is `fv=4480 fv_why=FULL`.

Ubuntu column: `linux-sm8750-piano/drivers/power/supply/xiaomi_mca.c` (the pinned port driver), ours:
`package/PianoPower/ChargePolicy.c` (`.h` where marked). Line numbers as of the 2026-12-08 change.

| Step | Ubuntu `xiaomi_mca.c` | Ours `ChargePolicy.c` | Verdict |
|---|---|---|---|
| Option and default | `full_charge = true` (`:322`, needs `charge_policy`); the constants `:313-320` | the full float under `strict_contract && hv_caps && hv` (`piano_charge_pd_buck`, ChargePolicy.h:160; all three default on in the daily profile); the non-strict `full_charge` opt-in is its own path (`:1790-1792`, ChargePolicy.h:102) | same in the daily profile |
| Normal float target | `xiaomi_mca_cell_fv` `:2771-2778` → `MCA_TERM_FULL_MV` 4480 (`:314`) | `PIANO_CHG_FV_FULL` 4480 (ChargePolicy.h:94) at `:1789` | same |
| Where it applies | `xiaomi_mca_full_charge_poll` `:3037-3099`, from the work loop `:5619` with no type or bus condition: every source class at 5 V and 9 V | PD 9 V: `:1770-1772` (the 9 V row + a validated contract); USB 5 V without PD since 2026-12-07: `:1766-1769` (the class row or the Type-C current, 4-6 V bus) | **different**: a PD source sitting at 5 V and a QC session keep 4400 — `hv_float_matches` `:1263-1273` gates the 9 V request on the firmware's float, QC keeps its own rows |
| Firmware default, option off | `MCA_TERM_DEFAULT_MV` 4400 (`:313`); option off → `xiaomi_mca_restore_term_volt` `:2981-2993` (`:3047-3049`) | 4400 (ChargePolicy.h:93); the restore `:1799-1802` when the float was written or reads 4480 after HV | same value; ours restores whenever its rule does not hold, Ubuntu only with the option off |
| Hot float | `term_hot` → `MCA_TERM_HOT_MV` 4060 (`:2773-2774`, `:318`); written `+30` = 4090 (`:2788`), reported 4060 (`:6307`); entered ≥ 48 °C, left < 46 (`:319-320`, `:3073-3075`) | 4060 (ChargePolicy.h:95) at `:1793-1795`, written and read back; 48 / 46 at `:1899-1900` | same thresholds; **different** written value: ours 4060, 30 mV lower |
| Cold float | `MCA_TERM_COLD_MV` 4500 (`:301`); `cold_fv` once every sensor is ≤ 16 °C, left at 18 (`:2663-2664`); `:2777-2778` | 4500 (ChargePolicy.h:88) at `:1796-1798` with `stock_table`; `:1890-1892` | same |
| Gauge reading missing | the last accepted voltage stands (`:310`); a transport error retains every vote (`:3056-3072`); three misses → 4400 (4090 hot) + ITERM 100 (`:4019`, `:4028-4029`, `:4037-4040`) | the rule needs `gauge_fresh` (`:1785`): 4400 at the first missed reading (`:1799-1802`); charging held from the second (`stale_soc_stop`) | **different**: ours lowers the float at once (more conservative) |
| Temperature missing | no temperature is never a vote; a surviving hot sensor still holds (`:3056-3072`) | `t->valid` required (`:1786`): without a temperature never 4480, 4400 if it was written | **different**: Ubuntu keeps its last accepted float, ours the firmware's |
| Board thermistors | none in the float selection: only the cells' own temperatures decide (`xiaomi_mca_gauges`, `:3051`); the die derate `:4344-4353` acts on the pump's bus current | only the class row / Type-C current qualify (`:1769`): a connector or charger hold restores 4400, as at 9 V | **missing on Ubuntu** (ours more conservative) |
| CV trim near full | `fv - buck_cv_steps * 5` (`:2789`) | `full_fv` `:1258-1261`, the cp-full branch `:1744-1752` | same steps; off on this image (cp compiled off) |
| ITERM | `xiaomi_mca_pmic_iterm` `:2745-2750`: 100 (`:316`), 246 with the option | 100 / 246 (`:17-18`); written only under `cp_full` (`:406-408`, `:1746-1747`) | same values; **different** on this image: ours never writes ITERM, the firmware's own stands |
| Hot and cold charge stops | 55 / −9 °C, release 53 / −7 (`:3999-4002`, `:4009-4012`) | `:1879-1885` with `stock_table` | same |
| Restart margin | none (status 5 reasserts at ≤ 97 % raw SOC, [Android comparison](charging-android-parity.md)) | 30 mV below the float in force (`:94`, `fv_in_force` `:2143-2146`, `:2199`) | **missing on Ubuntu** (the port's restart); at 4371 mV it re-arms under 4480 (109 mV) and never did under 4400 (29 mV) |

### 30. Fixed 9 V when the source's own request cannot be decoded (2026-12-13; host-tested on a captured sequence, not run)

Captured on the tablet with the Xiaomi original charger: the attach gives a two-entry list (5 V 3 A, 9 V 3 A) and a decodable
fixed 5 V request (RDO `0x1304b12c`). During the 28 s MiPPS exchange the firmware renegotiates by itself; afterwards the list
has four entries, APDO first (3.6-10 V 5 A, 3.6-11 V 5 A, 5 V 3 A, 9 V 3 A), the type is PD PPS (11) and the request reads
`0x7301f441` (object 7), which indexes nothing in that list. The session of §23/§24 asks for 9 V only from a decoded 5 V
request, and its MiPPS proof wanted firmware type 12, which this charger never reports: 9 V was never requested. In the same
capture the input limit alternated between 500 and 100 mA eight times per status poll for the whole exchange and no limit
reached the firmware.

The reference against ours (line numbers: `xiaomi_mca.c` of the Ubuntu port's kernel; ours at this change):

| Ubuntu `xiaomi_mca.c` | ours before | mark | ours now |
|---|---|---|---|
| L5476 worker: authenticate, then the policy | MiPPS started 8 ms after the first PD decision, the 5 V limits queued behind it | different | `ChargeLink::authMayStart`: after the 5 V limits are answered, 3 s at most |
| L851 `authenticated`: this attachment's result, no type test; L4128 adds 0x21010 == 1 | `pdAuthenticated`: type == 12, 0x21010 == 1, 0x21002 == 0 | different | PD types 10/11/12; the two reads kept |
| L2234 `pd_9v_ma`: fixed 9000/9000 at any slot of 0x21011 | the decoded request's source list only | missing | `list_fixed9_ma` |
| L2266 `request_volt`: 0x21018 = mV, never an object, never the RDO | asks only from a decoded 5 V request | different | `strict_list` asks from the list entry |
| L2350 OFF: 0x21002 == 0, input to min(ma, 1600), request | input and charge current <= 500 mA answered and read back, request | different (lower) | the same barrier |
| L2376 REQUESTED: on when VBUS is in 7.6-10.0 V; asks again otherwise | on only with a decoded 9 V request and 8.0-9.6 V; 15 s; then 5 V until a detach | different (stricter) | on when the request is answered and the bus is in 8.0-9.6 V; a bus that never follows in 15 s: 5 V until a detach |
| L2393 ON: while the list offers 9 V and VBUS is in the window; source back at 5 V: OFF, re-evaluate | a decoded 9 V request and the window; any loss: 5 V until a detach | different | list, window, PD type, the gates; the request the observer reads is no part of it (only a decoded request for another voltage ends it); left by the source: 5 V, asked again after 10 s, three times per attach |
| L2413 exit: 0x21018 = 5000, wait for VBUS < 6 V | the same, behind the transition barrier | same | same |
| L2473 input at fixed 9 V: min3(list, request current or 1600, 2500) | stock row by class: PD 1600, PD PPS 2500 | different (lower) | decoded fixed 9 V request: min(list, request) within the type's stock row; not decoded: 1600 |
| L2309 gates: enabled, not done, not wet | health, 15-45 degC, connector and charger thermistors, skin, CP off, LPD/DTPT, float | different (more) | the same gates |

Every remaining difference is stricter than the reference. `strict_list` is fixed 9 V only: it never writes a PPS word or
touches the pump. The limit flapping: a notification hold (T-14b, §22) now keeps the limit the last contract decision
planned while its write is still pending, and a notification alone on an unchanged valid 5 V snapshot no longer cancels the
queued limits (`step()` still drops any queued limit above the next plan). An unsent charge-current raise is no longer
counted as a raise in force (it made the row climb 300 mA per 30 s).

Host test: `tests/xiaomi_orig_replay_host.cpp` replays the captured sequence (fixture
`tests/fixtures/xiaomi_orig_pad1_20261213.h`, captured values only) through the observer, the codec and `ChargeLink` in the
worker's order. The firmware's answer to a 9 V request from the object-7 state was never captured, so the 9 V part runs
once per possible answer: the request decodes afterwards (2500 mA; 2000 mA at a 44.6 degC pack), the bus rises and the
request stays undecodable (1600 mA), the request is ignored, the request is refused (both: 5 V 3 A for the rest of the
attach, no loop). Unchanged and checked there: no 9 V above a 45 degC pack, 100 mA and 5 V at a 60 degC connector, no request
while the exchange runs or when 0x21010 does not read 1.

Second capture, the same day (the first build with this session, installed): the firmware answers 0x21018 = 9000 from the
object-7 state by raising the bus to 8.95 V within 0.3 s while its request still reads `0x7301f441` for 4 s; then a
connector change empties the observer's snapshot (a new generation, no request, no notification pending) and 32 ms later the
fixed 9 V request `0x230280a0` (object 2, 1600 mA) is read. The first version of the session wanted "an undecodable request,
or the fixed 9 V one, or a notification in flight" as evidence, called the empty snapshot a loss, wrote 5000 and held 5 V
until a detach. Now the ON row above is the reference's. Two more defects of that run, both fixed: a contract recheck armed
by a new generation at 5 V was never cleared and switched the notification hold (§22) off for the rest of the attach, so
every status poll planned the Type-C class and the PD class in turn (charge current 3000 and 1500 mA in turn); and a held
decision reported the type's class and recomputed the ladder stage without a contract. A held decision now keeps the class
and the stage of the decision whose limits it holds. The replay runs the captured order (`NineCaptured`) and the state after
a withdrawal in the captured order; the input at 9 V is the request's own 1600 mA (14.4 W).

### 31. A sample that could not be taken is no observation (2026-12-13; host-tested on a captured sequence, not run)

Third capture, the same day (the first build whose 9 V session holds: 9.5 W in, the battery charging). Two defects, one rule.

**The drop.** 45 s into the 9 V session one decision's safety sample did not read one byte: pack B's ISC alert
(`buck-safety: seq=2034 valid=0x17`; the sample before and the one 9 ms later read `0x1f`; one miss in 2034 decisions, no
alert). `GaugeAlerts::complete()` wanted all four alert bytes from the same sample, so `PIANO_CHG_SAFE_DTPT` was missing for
that decision, the 9 V session's health gate closed (`fallback=2`) and the driver wrote 0x21018 = 5000 itself. 9 V was back
after 15 s, the 1600 mA input after 29 s.

**The plan going back and forth.** The PPM sends a notification for every command it completes, so four for each 5 s status
poll of the observer, and the same notification is how it reports a connector change. Until the CCI read that follows
(7-8 ms) the observer withholds its snapshot (`piano_contract_fresh`). Each such window forced a decision (eight per poll,
each with its own safety sample: six times the chances of a miss) that saw no contract. In a steady session §22's hold
covered it; in a transition (the 500 mA barrier before the second 9 V request) the decisions planned "DCP/QC 1500 mA" and
"PD 500 mA" in turn, cancelled each other's writes, and the power source's adapter was published as "Rp" and "PD contract"
in turn on every poll.

| step | Ubuntu (`xiaomi_mca.c`, `ucsi.c`, `ucsi_glink.c`) | ours | verdict |
|---|---|---|---|
| a notification arrives | `pmic_glink_ucsi_notify` reads CCI, `ucsi_notify_common` acts on its connector field, else completes the pending command | `ChargeContract.h` `notify_pending`, the CCI read, `connector_event` | same |
| what consumers see until the CCI read | unchanged: the connector status and the power supply keep their values until GET_CONNECTOR_STATUS answers (`ucsi_handle_connector_change`) | was: no contract. Now `piano_contract_held`: the last validated snapshot, for at most `PIANO_CONTRACT_NOTIFY_GRACE_MS` (1000 ms) | fixed; bounded where the reference is not |
| class of the source | the firmware's type, the last successful read (`xiaomi_mca_read_usb`) | `ChargeLink::fill` from the held snapshot | fixed |
| decision on a command completion | none (the 2 s poll and change notifications) | `checkContract` / `receiveContract`: none on a held, unchanged snapshot | fixed |
| 9 V session exits | `xiaomi_mca_hv_step`: wet port, no 9 V in the list, the bus out of 7.6-10 V | those plus health, 15-45 degC, pump off, LPD, DTPT, verify, float | stricter, kept |
| an alert byte that cannot be read | `xiaomi_mca_dtpt_poll`: level 0, "as in both stock getters", every 5 s | was: unknown, 9 V withdrawn in that decision. Now the field's last successful reading (clear or alarm) for 10 s (`GaugeAlerts::kKeepMs`), then unknown | fixed; stricter than both |
| a confirmed alert | the cell rows at 8/10 (`xiaomi_mca_dtpt_ma`) | a fault: 9 V withdrawn | stricter, kept |
| real detach, real change of contract | after the status read | the CCI read that names the connector ends the held snapshot at once (a new generation) | same |
| class hysteresis | none (the class is the firmware's type) | none added | same |

The rule, at both places a sample is taken: the last validated observation stands for a bounded time, and anything observed
ends it at once.

- `piano_contract_held` / `piano_contract_status_held` (`ChargeContract.h`): the snapshot across an unresolved notification.
  A connector event, a command or transport error, quarantine and the snapshot's own 15 s age end it. Used by
  `ChargeLink::fill`, `checkContract`, `receiveContract`, the adapter publication and the `buck-contract` line. The policy's
  `contract_notify_pending` is set only for a notification that outlives the grace; §22's hold is the second line from
  there. Still on the strict form: the mode 2 PPS revoke, the pump session, the MiPPS start, the AC-gone path.
- `GaugeAlerts::sampled(readValid, nowMs)`: a field whose read failed keeps its last successful reading for 10 s (two stock
  periods). A byte that was read and is no level (above 3, all-ones after its rereads) is an observation and is never held
  over; a held field keeps its alarm; a confirmed alarm on another field shows through a miss. `SafetyValid` in the log
  stays what the sample read; `SafetyHeld` / `SafetyHolds` in the registry say what stood in and how often. The pump's
  control byte follows the same rule in `PianoPower::sampleSafety`.

No limit, threshold or table changed; `ChargePolicy.c` is untouched.

Host tests: `tests/xiaomi_orig_replay_host.cpp` (the rig now takes a safety sample per decision and can fail one): the
missed read at 9 V writes nothing and the session stays; reads failing for good withdraw 9 V after the bound; 30 s of
polls at 9 V take 12 decisions instead of 54 and never change what the adapter is published from; a poll inside the
barrier on the way back to 9 V changes no class and cancels nothing (before: 14 class changes, 8 back-and-forth plans); a
real detach and a real change to 5 V end the snapshot 5 ms after the event; a notification that is never resolved is held
for the grace only. With the grace and the keep switched off the same scenarios fail 1101 of 2410 checks.
`tests/contract_host.cpp` and `tests/power_host.cpp` hold the two helpers' own cases.

### 32. The charge pump runs by default (2026-12-27)

Owner decision of 2026-12-27. The SC8541 session and MiPPS have no boot argument, no sysctl and no arm. `piano-power-cp`, `-cp-auto`,
`-cp-mca`, `-cp-full`, `-cp-parity` and `piano-power-mipps` have no reader; the image builder drops them from a line that still has
them. `machdep.piano_power_pause=1` ends a running session and holds charging, as before.

The ladder of one attach: 5 V, MiPPS at 5 V, the pump when `piano_cp_start_gate()` is open, else the buck (fixed 9 V, PPS 9 V, 5 V). The
buck leaves the 5 V to the pump for at most 15 s after the authentication while only an observation is missing. That is asked once, before
the buck begins its step to 9 V, and not again during it ([§34](#34-one-decision-at-a-source-and-limits-for-the-battery-alone-w-556-w-558-2027-01-01)).

| Start gate | Value | Stock / Ubuntu port |
|---|---|---|
| Adapter | the authentication of this attach has finished and VERIFY_PROCESS = 0. Passed, with PD_VERIFIED = 1: up to 6 A. Failed or not available: up to 4.1 A at the input and 8 A at the battery (CN `third_pps_ibus_max`, `third_pps_ibat_limit`) | the same |
| Source | an APDO of at least 1.5 A that covers 2 x cell + 300 mV | the same |
| State of charge | below 91 % | below 91 % |
| Cells | lowest at least 3450 mV, highest at most 4550 mV and at most the profile's float | the same |
| Battery | 8 °C or more, below 55 °C (after a stop: below 53 °C); 4320 mA from 48 °C | 8 °C to 55 °C, 4520 mA in total from 48 °C |
| Connector, die | one thermistor reads, no connector trip ([§33](#33-charging-as-fast-as-stock-allows-w-485-2026-12-31)); die below 125 °C | the same trip in stock, none in the port; 125 °C |
| Cell current | below 7 A on each pack | the same |

Battery current: the stock voltage and temperature tables, the skin levels, 12.4 A in total, 3.8 A of bus current through the
SC8541, 67 W, and the source's own current less 200 mA. The battery current is the cells' alone: what the tablet takes comes on top at the
input (§34).

How a session starts: the buck input is paused and read back, PPS is asked at 2 x cell + 300 mV, and the request is walked (2 V, 1 V, 500,
200 or 100 mV by the error) until the bus is within -200 / +300 mV of that. The pump is then enabled. An enable that does not take is
stopped, proven off and repeated, three times. Once the pump carries 300 mA, a source that gives voltage up at its current limit keeps it.

How a session ends:

| Reason | Next |
|---|---|
| Detach, sleep, a USB host loan, the 80/75 hold | the buck; the pump again when that is over |
| Taper (below 3 A for three polls), full | the buck finishes; the pump again once the charge has fallen three points |
| Battery at 55 °C, or below 8 °C | the buck (no charge from 55 °C); the pump again below 53 °C and from 8 °C, however often |
| The source gave up its voltage or sent another list with the cable in ([§35](#35-one-failed-transfer-and-another-list-of-the-source-2027-01-01)), an I²C transfer that failed twice in a row, a contract or gauge lost, an enable, opening or start failure, no bus current, the die limit, a current above the target | the pump again at once, three times; then the buck's 9 V first and the pump 30, 120 and 480 s after it is up. Eleven tries without a delivery; no quota once the pump has carried 300 mA on this attach |
| A hot connector | charge off; the pump again once both thermistors read below 55 °C |
| Five failures of the chip itself (I²C while it runs, no current, a missed deadline, a stage that switched itself off while its input was there, a protection flag) | final for the attach |
| 11 V or 7 A on the bus, above 9 A in a pack or 7 A in pack B, a register that reads back wrong, a verified adapter that is no longer verified, a pump that does not stop | final for the attach |

"Final" lasts until the next plug-in, never until the next boot. After every end the pump is proven off before the voltage goes back to 5 V,
and the buck continues from there. A retry starts from the decoded 9 V. After MiPPS the 9 V may be one nobody can decode (the firmware's
list): that one goes back to 5 V for the retry. Each state change is one log line. A session without a verified adapter has no authorization to
lose: a proof that is missing or a firmware exchange ends it as `contract` at most, with the pump again by the first row ([§33](#33-charging-as-fast-as-stock-allows-w-485-2026-12-31)).

Reading it without a meter: `machdep.piano_power_charge` and the `Pump` string of `PianoCharge` carry one line:
`pump state= gate= adapter= auth= rung= ask= bus= buck= batt= cell= tbat= tconn= tskin= tdie= sessions= carried= errors= last= exits=`.
Temperatures are in tenths of a degree. `carried` counts the sessions that really carried current; `exits` counts the ends by reason. After a failure
`fail=` is the bus and current the pump measured and the voltage asked, `tries=` the retries taken and `next=` the seconds to the next one.
While the pump holds the source (`W-525`, 2027-01-01) the line adds `want=<battery>mA/<pump>mA load=<mA> by=<limit> chgr=<0x2001>`: the battery
current the session targets, the pump's input for it, the tablet's own load asked on top at the battery's voltage (`W-558`, §34), what sets that target (`row` the cells' voltage/temperature row, `source` the
charger's power, `skin` the skin level, `pack-temp` a pack's own row, `pack` one pack's 7 A, `third` another maker's ceiling), and the
charger chip's state (3 full-on, 4 taper, 5 ended). This is how `W-525` named why tablet 1 took 6.7 A where the row allowed 9: `by=row`
with the buck's share gone (see §4).

Two lines follow it since 2027-01-01 (§35):
`pump-bus: repeated= failed= last=<register>:<result> blocks= trip=<0x13..0x17>/<0x18..0x1c>` counts since boot the transfers to the SC8541 that were made again
and those given up, names the last one, and shows the chip's status and flags at the last end that came with a protection flag.
`pump-offer: notices= folds= read_ms=<last>/<most> notice_to_fold_ms= fold_to_stop_ms= stop_bus= warm_flag=` tells how another list of the source reached the pump:
the firmware's word, the list read, the stop, and the bus the pump measured in that pass (-1: did not happen).

Packaging: without the MiPPS key file no authentication runs. The policy then counts it as not available (`pd_auth_unavailable`), which
opens the adapter gate like a failed one: a charger whose own list has a usable PPS object is pumped, up to 4.1 A at the input and 8 A at the
battery (`cp_session_host`, `unverifiedLadder`; seen on tablet 2 for a few seconds, 2026-12-31, §33.5). A Xiaomi charger that lists PPS only after MiPPS stays at the
`source` gate and on the 9 V buck, 1.6 A. For a private, single-unit build with the key, use `PIANO_POWER_MIPPS=require`, stage the
file on the ESP, and check with `tooling/k27/check-mipps-packaging.sh KC ESP_IMG`.
**The public build (`W-525`, 2027-01-01)** carries no key and no hash of one. The installer reads the authentication table from the
tablet's own HyperOS — `/bin/batterysecret` in the `vendor` partition, mounted read only by `stock_firmware` — and writes
`mipps-keys.bin` in the driver's `PMIPKEY1` form to the ESP (`tooling/installer/mipps_keys.py`, at each install alongside the panel
numbers). In `.data` stand N seeds of 16 bytes, then N keys of 32, then a plaintext current table; the addresses the code takes say
where each begins, and only one N fits them. On OS3.0.303 (N = 10, VA 0x10078, 0x10118, 0x10258) the file made so is byte for byte the
private build's; no other version has been looked at. The public kext reads that file
unpinned (`piano_fw_read_esp`) and accepts it only by its own format and trailing SHA-256 (`piano_mipps_keys_parse`); the private
build stays pinned. No file, or an unknown HyperOS layout: charging as today. No byte or hash of the material is ever printed, logged
or committed; the data comes only from the user's own tablet and never ships with a release (the `mipps-keys` leak guard).

Tablet evidence: three attended sessions on 2026-11-28 (40 s, then two ended by faults of ours that are fixed). Not yet run on a
tablet with this policy. Host tests: `cp_session_host`, `cp_sim_host`, `cp_mca_host`, `cp_safety_invariants_host`, `cp_driver_host`,
`charge_parity_host`, `policy_host`, `loan_settle_host`, `pump_route_host`.

### 33. Charging as fast as stock allows (W-485, 2026-12-31)

Owner decision of 2026-12-31: no limit of our own. Where an earlier section names a warm band, a 45 °C stop, a connector ladder, a
charger-thermistor cap, a distrust rule or a wait, **this section replaces it**. There is no switch for the old behaviour.

What stays: Xiaomi's current and voltage ceilings, stock's battery temperature rows, the protections inside the chips, and the electrical
order of pump, buck and PPS. Host-tested and compiled; **not run on a tablet**.

Evidence keys: B, D, E, G, J, K, Q = lines of the stock dump analysis (B/J = MCA parameter rows, D = the driver's binary, E/G = Android's log,
K = kernel log, Q = device tree); X = line of the Linux port's `xiaomi_mca.c` (read for behaviour only). "Not known" = no stock evidence found.

#### 33.1 All limits, from the plug to the battery

| Limit | Before | Stock | Linux port | Now |
|---|---|---|---|---|
| **Input current** | | | | |
| 5 V SDP / CDP / float / DCP | 500 / 900 / 1000 / 1500 | the same (B3-18) | DCP and float up to 3000 with AICL | stock's rows; a Type-C Rp of 1.5 / 3 A raises them |
| 5 V, the source's own 3 A (PD contract, Rp 3 A) | 10 s wait for `0x2012`, then +100 mA every 10 s, because it reads 0 here | firmware AICL | written at once (X2050-2083) | written at once; a sag below 4.5 V, a lost bus or a refusal goes back to at most 1500 mA |
| 9 V fixed PD | 1600 | 1600 (B33; log `ap_icl 1600`, `adsp_icl 1600`, G30242-48) | contract, at most 2500, else 1600 | 1600, then what the source's object says, up to **3000**, once the RDO shows it (33.2, above stock) |
| 9 V PPS, buck | 2500 | 2500 (B34) | 2500 | what the source's object says, asked up to 3000; above 2500 drawn 200 below the request (**2800**, above stock) |
| 9 V QC2 / QC3 | 1200 / 1600 | the same (B4, B12) | the same | the same |
| Pump, no MiPPS (third party) | 4100, of which 700 held back for a buck share (3400 for the pump) | 4100 (Q64-68, D3496-3503); buck share 0 on such a source (E1085-1114, measured) | 4100 | 4100 asked; drawn as stock: half the row less 100 (36.1); no buck share |
| Smallest PPS object for the pump | 1900 | not known | 1500 | 1500 |
| Pump, verified | 5000, 6000 after a second read | up to 6000 | the same | the same |
| Input during a voltage change | 500 | not known | min(source, 1600) | min(source, 1600) |
| **Battery current** | | | | |
| 9 V fixed PD / PPS buck | 3000 / 3500 | 3000 / 3500 (B33-34); 4000 on this buck beside the pump (X4330-42) | 4000 | stock's up to stock's input (1600 / 2500); **4000** with more input |
| 5 V, a 3 A source | 3000 | follows the input | = input | 3000 |
| Pump | 12400 → 7230 fast, 8000 → 7230 normal; third party 8000 | the same (K7218-39, Q68) | the same | the same; the fast rows with Xiaomi's charger alone (36.1) |
| One pack | from 7000 final for the attach, a soft stop at half the target + 2000 before it | 9000 either pack, 7000 pack B (K, `ocp_threshold`) | the same (X4530, 2551-2575) | stock's latches; pack A at 7000-9000: the session ends and may come back |
| **Voltage** | | | | |
| Float, buck | 4400 or 4480 by source and skin | 4480; 4060 from 48 °C; 4500 cold | the same, on every source | 4480 on every source; 4060; 4500 |
| Pump CV | 4473 normal, 4540 fast | the same (K7218-39) | the same | the same |
| 9 V accepted as reached | 8000-9600 mV | not known | 7600 to below 10000 mV | 7600-9999 mV |
| Pump request / bus stop | 11000 mV | 11000 (Q64) | 11000 | the same |
| Pump, lowest cell at the start | 3450 mV | 3450 | 3450 | the same |
| **Battery temperature** | | | | |
| 9 V input by skin and cell | from skin 42.5 °C or cell 44 °C, 250 mA less per 0.5 °C | the skin levels below | none | the skin levels below |
| Total current by row | from 42 °C 1000 mA, from 45 °C 500 mA, pump off at 45 °C, off outside 15-45 °C for the 9 V | < -9 off; -9..3 880; 3..8 1768; 8..13 4520; 13..18 7232; 18..48 full; 48..55 4520; ≥ 55 off until < 53 (J9-18, K7218-39) | the same | **stock's rows**; pump 4320 (8-13 °C and 48-55 °C) and 7100 (13-18 °C); pump from 8 °C |
| 9 V asked by battery temperature | 15-45 °C | no such rule found | none | none (off only with the charge itself) |
| **Other temperatures** | | | | |
| Skin | latch at 44 °C, pump off until 42 °C | wired levels by scene (D3828, `thermal-normal.conf`:48-53) | none | stock's levels, the looser of the two scenes; never stops the pump. 38 °C 9000, 40 °C 5500, 42 °C 3600, 44 °C and more 2000 mA; 9 V PPS buck input 1800 / 1700 / 1200 |
| Connector | ladder from 45 / 48 / 50 °C, 60 °C trip | trip ≥ 65 °C, ≥ 60 °C with the board ≤ 50 °C, or ≥ 35 °C rising ≥ 4 °C/s; back < 55 °C; opens the VBUS switch | none | **stock's trip**: charge off, input 100 mA, pump off (we cannot open that switch) |
| Charger thermistor | 500 mA from 85 °C | not known | none | none |
| SC8541 die | start ≤ 115 °C, less from 120, stop 125 | 125 (`die_temp_max`) | no start limit, from 120, stop 125 | start < 125, the rest the same |
| **Time** | | | | |
| 9 V after an attach / a wake / a failure | 15 s / 60 s / 15 s doubling, "blocked" after three | not known | no wait (X2388-2390) | none; the first retry at once, then 15 s doubling to 480 s, never final |
| Pump retry | 30, 120, 480 s at once; three tries; final after three connector or five other ends | not known | no timer; 11 errors, 5 of them of the chip, per attach (X3236-3268) | three at once, then 30, 120, 480 s: 11 tries; 5 chip errors are final until the replug |
| Pump after a wake | 3 s | not known | none | 3 s (the gauges and the bus have to be read first) |
| **State of charge** | | | | |
| Pump start | < 91 %; with the 80 % setting on < 77 %; after a taper again 3 points lower | < 91 % | < 91 % | < 91 %; after a taper the same |
| Full: 9 V, float, charge again | 5 V, 4400, from 97 % | 5 V, from 97 % (Linux port X3009-22, X3842-3911) | as stock | 9 V and 4480 stay, from 99 % (33.8) |
| 80/75 setting | the user's | not compared | none | the same: it is the user's choice, off by default |
| **Distrust** | | | | |
| Rp after a sag | off for the attach | not known | cap for the attach | steps again after the cool-down |
| Pump without MiPPS, a part of the source's proof missing for a moment | final for the attach (`auth-lost`) | not known | no such check: the authorization is read only above the standard current (X4509-4528) | the pump goes on and asks nothing meanwhile; missing for 8 s, or the PPS lease of 8 s over: `contract`, tried again |
| Pump without MiPPS, VERIFY_PROCESS set (an exchange of the firmware's own) | final for the attach | not known | no such check | ends in order as `contract`; the pump again once it reads 0 |
| Wet port | charging off | not known | 5 V, no pump, the buck goes on | as the Linux port |
| Gauge silent | charge off | not known | 500 mA, float 4400 | as the Linux port; with the 80 % setting on, off after 60 s |
| Gauge alarm byte unread (255) | 500 mA, no 9 V | not known | ignored | ignored |
| Gauge alarm confirmed (ISC level 3, SOA) | off | 8/10 of the row | 8/10 of the row | **off (stricter, kept: a sign of an internal short)** |

#### 33.2 Fixed 9 V above 1.6 A (W-492, 2027-01-01)

**Host-tested only; not run on a tablet.** Owner's rule (2027-01-01): what the source itself advertises is what we may try; stock's own input rows are
no limit for it. So this goes above stock's 1600 mA for a plain PD source (`in_pd`, B33; log 1600 / 1600, G30242-48) and above its 2500 mA for a PPS
source on the buck (B34). What bounds it now:

| Bound | Value | Where it comes from |
|---|---|---|
| the source | its object, and the RDO in force | never more than either |
| our ceiling, input | 3000 mA | a fixed object names more than 3 A only with a 5 A cable, which we do not read. The PMIC's input register goes to 5000 mA (register 0x2952, 50 mA x 100; table at `0x601d0660` of `adsp.b20`) |
| our ceiling, battery | 4000 mA | stock's own most for this buck (beside the pump, X4330-42) and the Linux port's for PD. The PMIC's register goes to 10000 mA (0x2654, 50 mA x 200; `0x601d06f0`) |
| temperature | as before | battery rows, skin rows (input 1800 / 1700 / 1200 mA), the connector's trip, the PMIC's own guard |
| float | as before | 4480, 4060 hot, 4500 cold |

The register ranges say what the PMIC accepts, not what it can shed as heat: 27 W through the buck was never measured here. 12 V is not possible:
the firmware's device tree names 11000 mV as the sink's most (`snk-max-voltage-mv`) and the SC8541 on the same bus stops at 11 V.

**What the charger firmware does** (disassembly of `adsp.b19`, base 0x60000000, of the ROM in `android-ref-20261120`; whether the tablet runs exactly
this build was not compared):

| Property | Source type | What happens |
|---|---|---|
| `0x21018` = 9000 | any PD | `0x60028330`-`0x60028358`: the matching fixed object's current is cut to 1600 mA **in the firmware's copy of the list**, then requested. Hence RDO `0x230280a0` from a 3 A source (measured 2026-12-31) |
| `0x21017` = mV / 20 << 16 \| mA / 50 | 10, plain PD | `0x600333e8`-`0x6003342c`: first the function of `0x21018` with the word's voltage, then (`0x60028390`) a request at the voltage **in force** with the word's current, at most the object's in the list |
| the same | 11, 12 | the PPS function (`0x600280d0`), which looks at PPS objects only |

A `0x21017` word for 9 V gains nothing: its first step cuts the list to 1600 mA again. A word whose voltage no object has fails the first step
without touching the list, and the second step still runs. Reading `0x21011` copies the source's list anew (`0x60028400`) and undoes an earlier cut.
The request itself is bounded only at 6100 mA (`0x600ae0e4`). The sink capabilities in the firmware's device tree say 9 V / 1.6 A (`snk-caps-pdos`
`0x0002d0a0`); a source does not have to look at them.

**The Linux port** (`xiaomi_mca.c`, ae345e8) writes `0x21018` in mV only, with neither a current nor an object position (X2266-2275), and then takes its input
limit from the RDO that UCSI reports: min(object, RDO, 2500), or 1600 without one (X1923-1949, X2473-2476). Its 2.5 A is therefore a ceiling, and with
this firmware the RDO says 1600. No measurement or power figure was found in that file or its commit messages.

**What we do now** (`ask_fixed_current` in `ChargePolicy.c`):

1. 9 V is requested as before, at 1600 mA.
2. After it has stood for 10 s (two charger cycles, each reads `0x21011`), and only for type 10 with VERIFY_PROCESS 0 and an object of more than 1600 mA in
   the firmware's list: `0x21017` = `1 << 16 | mA / 50`, 20 mV with min(object, 3000) mA. The same current is asked once an attach.
3. The input limit follows the RDO read back from UCSI, never the answer to the write. A source or a firmware that refuses or ignores it leaves 1600 mA.
4. **A PPS source (type 11, 12)** cannot be asked for more than 1600 mA of its fixed 9 V: this firmware has no request for it. Such a source's PPS object is
   asked for 9 V instead when it lists more than the fixed object would give (`strict_hv`, `hv_order`). Above 2500 mA 200 mA of the request stay
   unused, because a PPS source at its limit lowers its voltage. It is renewed every 4 s; when that stops being answered, 8 s later: 5 V, then the
   fixed object at 1600 mA for the rest of the attach.
5. **A sag** (bus outside 7.6-10 V, or a source that resets, with more than 1600 mA drawn): 5 V, then 9 V with 500 mA less than was drawn, never
   below 1600. After 480 s the whole current is tried again, in place. A replug forgets it.
6. The codec lets the current word through only for type 10, VERIFY_PROCESS 0, above 1600 and at most 3000 mA.

An RDO above 1600 mA that comes without our asking now counts as well (it was cut to 1600).

**A request no table names** (`strict_list`). The Xiaomi charger after MiPPS lists its ranges first (3.6-10 V and 3.6-11 V 5 A, 5 V 3 A, 9 V 3 A) and
stands on RDO `0x7301f441`, object 7 (captured 2026-12-13, `fixtures/xiaomi_orig_pad1_20261213.h`). That was the case that got 1600 mA from the fixed 9 V only.
Now its range is asked for 9 V 3000 mA first, by rule 4. The session rests on the answer to the write and on the bus; the input passes 1600 mA only once
the raw RDO reads 9 V as a PPS request (20 mV and 50 mA steps; the captured one reads 5000 mV 3250 mA so), and never beyond its current. No such RDO within
10 s, a refusal, or 8 s without an answer: 5 V, then the fixed 9 V at 1600 mA for the rest of the attach. That this charger's RDO will read
`0x70038xxx` for 9 V is **inferred**. The pump starts from this 9 V directly, as from a decoded one.

**Open, for the owner:** a PPS source whose fixed 9 V says 3 A but whose PPS object does not reach 9 V or gives less than 1600 mA. Its RDO can only
say 1600 mA. Drawing more than the RDO names but less than the object lists would be a change of one line. The risk: the source may count
it as an overload and cut its output (its limit follows the request, commonly plus a margin we do not know), and a cut at 9 V costs the way through 5 V each
time. It is **not** built.

**To measure on a tablet first:** a 9 V / 3 A charger without PPS, below 60 %. The RDO should go from `0x230280a0` to `0x2304b12c` (inferred) about 10 s after
9 V, `0x20002` should read 9 V throughout, and the bus current should pass 1.6 A with the screen on. What a source does on the second request, and whether
the first step really leaves 9 V alone, is known from the binary only. Then a PPS charger while its pump is off (above 91 %): the RDO names the PPS object,
the bus reads 9 V, the input limit 2800 mA.

#### 33.3 What power follows

**Calculated, not measured**, except where marked. Cell voltage under charge assumed 3.95 / 4.20 / 4.42 V at 20 / 50 / 80 %; battery 18-48 °C, skin
below 38 °C. Pump (third party, as in 36.1): half of min(8000 or 7230, 2 x source) less 100, less up to 140 mA of regulation band. Buck: 90 % of 14.4 W, less 1-2.5 W for the system; at 3 A 27 W, at 87 %.

| Charger | Path | From the plug | Into the cells at 20 % | 50 % | 80 % |
|---|---|---:|---:|---:|---:|
| 9 V / 3 A PD, no PPS, idle | buck, 9 V up to 3 A (33.2) | 19-23 W | 15.8 W | 16.8 W | 17.7 W (the 4000 mA battery current is the limit) |
| the same, 1.6 A (before W-492, or refused) | buck, 9 V 1.6 A | 14.4 W | 10.5-12 W | 10.5-12 W | 10.5-12 W |
| Xiaomi charger, no key, PPS not listed | one of the two rows above | 14.4 W or more | the same | the same | the same |
| Xiaomi charger, no key, PPS listed | pump, 4.1 A | ~32 W | 28-30 W | 30-32 W | 32-33.5 W |
| PPS 3 A, an object up to 11 V | pump, 2.9 A | ~24 W | 20-22 W | 22-23.5 W | 23-25 W |
| PPS 5 A (45 W and more) | pump, 3.9 A, 3.5 A from 4150 mV on | ~33 W | 28-30 W | 30-32 W | 32-33.5 W |

The one measured point: Android on a third-party 5 A PPS charger took 7.504 A and 30.8 W into the cells at 42 % (E1085-1114). Before W-485 the pump
held 700 mA of the source back: 4.6 A (3 A PPS) and 6.8 A (5 A PPS) into the cells, now 5.6 and 7.6 A (calculated). The power of a plain
9 V charger did **not** change with W-485 while the battery is below 42 °C; what changed is how soon and how long it lasts. W-492 adds 3.8-5.3 / 4.8-6.3 /
5.7-7.2 W into the cells at 20 / 50 / 80 % on an idle tablet, because the 4000 mA battery current takes over. In use, with 6 W for the system at 50 %,
about 7 W reach the cells at 1.6 A and 16.8 W at 3 A. At the plug it is at most 12.6 W more (27 against 14.4 W). At 91 % or more the pump
does not start (stock), and the buck finishes.

#### 33.4 Heat

- **Battery 45 °C:** the charge current stays full (stock's row runs to 48 °C). PianoThermal's battery guard gives no more performance *releases*.
- **48 °C:** pump 4320 mA and CV 4053 mV, buck float 4060 mV; back to the full rows below 46 °C. PianoThermal: the Low Power cap on CPU and GPU.
- **55 °C:** charging off until below 53 °C. PianoThermal: the slowest levels.
- **Hot connector:** charge and pump off, input 100 mA, until both connector thermistors read below 55 °C. The pump session reads them itself
  about every 0.7 s, the policy every cycle (5 s).
- **No loop:** the battery guard lowers the CPU and the GPU and never the charge; the charge policy reads temperatures and never a CPU or GPU
  limit. The one shared input is the skin. A hotter skin lowers both, both take heat away, and each step of either has its own hysteresis
  (2-3 °C); neither ends the pump, so there is no off/on cycle. More charging power does make the CPU's skin steps (42-45 °C) come earlier
  under a long load, as with stock.

#### 33.5 Kept although it is ours, and why

1. A confirmed gauge alarm stops the charge (stock: 8/10). A short circuit in a cell is not a speed limit.
2. The pump needs at least one connector thermistor that reads. Without one, stock's connector trip could not work.
3. 100 mA in place of stock's open VBUS switch on a hot connector: the nearest we can do.
4. Above 48 °C the buck charges only after the 4060 mV float has been read back.
5. The 15 s in which a requested 9 V has to be on the bus, and the 3 s after a wake: they are observations, not pauses at a low current
   (5 V charging goes on during both, at up to 1600 mA during the first).
6. The restart of a stuck charger: three an attach, two minutes apart.
7. The paths of old boot arguments (no strict contract) keep their waits. The product does not take them.
8. A pump session that began verified and loses that is final for the attach, as in the Linux port (X3278).

**The evidence for the two `contract` rows.** Tablet 2, v1.3.4 without a key, a Xiaomi charger straight in the port, 84 %, 24 °C, 2026-12-31 21:55
(measured): seconds after the plug `sessions=1 carried=1 batt=3173mA bus=9388mV list=3 adapter=PD PPS`, then `state=latched last=auth-lost
exits=auth-lost:1` and no pump until the replug; the buck gave 9 V 1.6 A, 11 W into the cells. So this charger lists PPS without a key and the pump
runs on it. Which reading was missing was not logged. From the code, each of these ended the session in one pass:

| Reading | When it is missing |
|---|---|
| UCSI status | from a connector change until the next status answers. Captured 2026-12-13 (§30): about 4 s after a voltage change, for 32 ms. The most likely one here (inferred) |
| PD state `0x2100d` | reads other than 2 while a request is in transition (inferred, not captured), or one read fails |
| VERIFY_PROCESS, the list, the bus | one read times out or fails; the next cycle has it again |
| Bus older than 8 s | no cycle finished for 8 s. The PPS lease ends at the same time, so this one ends the session, now as `contract` |

The session logs the missing one: `cp session: the source's proof is missing: ...`, once per reason.

#### 33.6 Tests

All in `package/PianoPower/tests`, run by `run-charge-host.sh` unless marked.

| Limit removed | Test |
|---|---|
| Warm band, 15-45 °C window, cold stop | `policy_host` `stockTemperatureRows`, `testThermal`; `fastcharge_host`; `charge_parity_host` |
| 1600 / 2500 mA at 9 V (33.2) | `qc_buck_host` `fixedMoreCurrent` (followed, ignored, refused, sag by steps and the whole again, replug, skin, codec bounds), `pdSelection` (which object, PPS refused), `pumpHandover`; `power_buck_health_stress_host` |
| 1600 mA for the Xiaomi charger's list (33.2) | `xiaomi_orig_replay_host` `ppsNine` (the captured charger: read back, never read back, refused, renewal refused, after our own 5 V); `direct_supply_host` `listed`; `fastcharge_host` `stockTable5v`; the pump's start from it: `pump_route_host` `droop`, `cp_mca_host` |
| 5 V and the 4400 float at full; the drain in a hold (33.8) | `direct_supply_host` (fails with the policy before it) |
| 5 V steps and the `0x2012` wait | `policy_host` `source_current_at_once` (fails with the policy before it); `power_buck_health_stress_host` `sourceCeilings`, `sourceSag` |
| 15 / 60 s before 9 V, "blocked" | `policy_host` `testNineVolt`, `testContractSession`; `pps_buck_hv2_audit_host`; `qc_buck_host` |
| Captured fallback to 5 V | `xiaomi_orig_replay_host`, `pdo_firmware_host` |
| Pump stop at 45 °C, connector ladder, skin latch, strikes | `cp_session_host` `gates`, `exits`, `bounded`; `cp_sim_host`; `session-stock` |
| Pump retry slots | `pump_route_host` |
| `auth-lost` of an unverified session | `cp_session_host` `proofGap`; `cp_mca_host` `unauthenticatedPps` (each reading in turn; both fail without the change) |

| Protection kept | Test that it trips |
|---|---|
| Connector 65 / 60 °C, fast rise, fresh release | `cp_session_host` `contactTrip`; `policy_host` `testRpAndBoard` |
| Battery 55 / 53 °C, -9 / -7 °C, 48 °C row and float | `policy_host` `stockTemperatureRows`; `cp_session_host` `gates`, `exits` |
| Pack 7 / 9 A, 11 V, 7 A bus, chip flags, 5 chip errors | `cp_session_host` `exits`, `bounded`; `cp_safety_invariants_host` (run by hand) |
| Die derate and stop | `cp_session_host` `derate` |
| Pump off before the voltage falls, stuck pump | `cp_session_host` `stuck`, `buckHandback`; `cp_sim_host` (30000 random episodes run alone, 3000 in the suite) |
| 5 V sag, lost bus, refused current | `policy_host` `source_current_at_once`, `testDailyFiveVoltBudget` |
| The electrical guards while the proof is missing; a verified session that loses it | `cp_session_host` `proofGap` |
| Gauge alarm, silent gauge | `power_buck_health_stress_host`; `policy_host` `stale_session_rows` |

#### 33.7 For the second reviewer

- The skin takes the *looser* of stock's two scenes, because we do not know which one stock would be in.
- The check of the gauge's current sign and the soft per-pack stop are gone; the stock latches and the SC8541's own trips remain.
- A trip of the SC8541 itself is retried up to five times an attach (X4595-4600). Bus or pack over-current latches at once.
- The pump runs across 48 °C on its own 4053 mV CV while the buck's float is still being written.
- The first 9 V retry comes without a wait.
- 4480 mV on every source, also a 500 mA one.
- A wet port keeps charging at 5 V.

Second reader (Kimi, 2026-12-31): one finding, fixed: at the hand-over from the pump to the buck the policy decided from its own gauge sample,
up to 5 s old; it now gets the pump session's (temperature, voltage and current of both packs).

#### 33.8 Near full, full and held: the charger runs the tablet (W-495, 2027-01-01)

**Host-tested only; not run on a tablet.** Owner's rule: while it charges, the battery keeps taking current through changes of the load until it is full;
then, or at the user's limit, the charger supplies the tablet and the battery rests; plugged in, the percentage does not fall.

**What was measured** (tablet 1, v1.3.6, Xiaomi charger, 2027-01-01): after the pump's taper the buck had fixed 9 V at 1.6 A, cells 4.39-4.45 V, load 9-14 W.
"Charging" and "not charging" changed every 15-40 s at 98 %. With the limit switched on at 99 % the battery gave 1.1-1.3 A while the buck gave 0-34 mA;
only a load peak drew 1369 mA from the charger.

**Causes:**

1. *The tail:* 1.6 A x 9 V x 90 % is 13 W, less than the peaks of the load (calculated). And "charging" was simply "50 mA or more in this sample".
2. *The hold:* with the charge off, the float went back to the firmware's 4400 mV. That is below cells at 4.39-4.45 V, so they fed the system rail, and the
   buck began only when a peak pulled them under it (**inferred**; it fits all three readings, and explains why nobody saw it at 80 %, 4.2 V).
3. *Full:* the same, and 9 V was given back for 5 V, 13.5 W at the most, until the battery had fallen to 97 %.

It was not a lack of voltage at 9 V. The two packs are in **parallel** (one cell of 4.4-4.5 V for the buck, `Gauge.h`); 9 V is twice that. A PPS request of 10 V would
carry the same current with more loss in the buck, so the request stays 9 V.

**Now:**

| State | Contract | Float | Charge switch | Battery |
|---|---|---|---|---|
| Tail | the source's PPS object at 9 V, 2.8 A of 3 A (about 23 W for the system and the battery); else fixed 9 V as in 33.2 | 4480 | on | what the load leaves, more than 0 |
| Full; held at the limit; a cell above its ceiling | the same | **4480** (was 4400) | off | 0; it helps only above the charger's power |
| Full, then 99.0 % raw or less | the same | 4480 | on again (was 97 %) | takes back what a peak took |

`direct_supply` in `ChargePolicy.c` is the one condition: the charge is off for one of these three reasons and nothing else is wrong. A hot or cold battery, a
confirmed gauge alarm, a hot connector, a silent gauge and an administrator's stop withdraw 9 V and the float as before; the 4060 mV float from 48 °C is unchanged,
also when that lets a fuller battery run down to it. The ceilings are unchanged: with the charge switch off the float is the voltage of the system rail, not a charge.
The Xiaomi charger of the measurement takes the PPS row only through its undecodable list (33.2). From 35 °C on the skin stock's wired row holds the buck's input
at 1800 mA: about 14.5 W for the system and the battery, still above most of the measured load, not above its peaks.
PPS is renewed every 4 s; when it stops: 5 V, fixed 9 V at 1600 mA, and 5 V when that goes too (33.2). The pump comes back by its own rules.

**macOS's "charging"** (`ChargingShown`, `BatteryMap.h`) starts at once and ends at once for full, the limit, a charge switched off and an unplug.
When only the current dips it ends after 60 s. At 20 % or less there is no such minute, because the low-battery warnings read the same word.

**Why ours differs from stock and the Linux port**, which go to 5 V while full or held: 5 V x 3 A is 13.5 W at the system, and this tablet takes 9-14 W with macOS
on the screen and more under load. The Linux port accepts the fall to 97 %; the owner does not.

**What stays open:**

- At the limit, what a peak above the charger's power takes is not put back before 75 %: the limit forbids it.
- A plain 9 V charger that gives only 1.6 A carries 13 W. Loads above it still take from the battery; the status does not flip for less than a minute.
- 12 V: not possible (33.2).

**To read on a tablet:** (a) charger in at 97-99 %, the pump ended: rung `PPS 9 V`, `icl=2800`, `fv=4480`, battery current above 0 in every line, one change of the status, to
full. `icl=1800` instead means a skin of 35 °C or more; `icl=1600` with a fixed 9 V rung means the PPS request was refused or its RDO did not read 9 V: note the RDO. (b) The limit on at 99 %: `hold=1`, `fv=4480`, battery within about ±50 mA, the buck's input x 9 V x 0.9 about the system's power, the percentage the same after
30 minutes. If the battery still gives current there, cause 2 is wrong: note `0x2007` and `0x2008` as read back. (c) A heavy load for 30 s, then idle: negative
during it, back to 0 or above within some seconds. (d) Unplug in the tail: "not charging" at once.

### 34. One decision at a source, and limits for the battery alone (W-556, W-558, 2027-01-01)

Host-tested and compiled; **not run on a tablet**.

#### 34.1 The flip-flop at a third-party PPS charger (W-556)

Tablet 1, 2027-01-01 18:54 (measured): an Anker charger (PPS 5-11 V / 5 A, 5 V / 3 A, 9 V / 3 A), 91 %. Attach at 39.24 s; PPS 9 V at 59.4 s, lost again
at 59.5 s, back at 60.1 s with 2.8 A.

| Seconds after the attach | What happened |
|---|---|
| 0 - 0.65 | board configuration, first UCSI answer, first limits |
| 0.65 - 1.7 | MiPPS, first try: the first command sent twice, 500 ms each, no answer |
| 1.7 - 3.7 | the pause before the second try |
| 3.7 - 4.8 | second try, the same |
| 4.8 - 8.3 | the proof of ordinary PD at the next cycle, then two cycles of 1.5 s in which nothing was decided |
| 8.3 - 19.9 | the input limit between 3000 and 1600 mA, 33 times a second |
| 19.9 - 20.9 | PPS 9 V asked, there, withdrawn after 100 ms, asked again |

**Cause.** Two deciders asked each other. At 91 % the pump cannot start (gate `soc`), so the buck began its step to 9 V: the input down to 1600 mA,
`contract_transition` set. During such a step the pump's session is not shown the source (`runCpSession` does not call `CpMcaObservation::fill`), so its gate
turned from `soc` to `source`. `source` is one of the gates that mean "an observation is still to come", for which the pump goes first, so the next
decision took the buck's step back. Then the source was visible again, the gate said `soc`, and it began anew, until the 15 s were over.

**Now.** Whose turn it is, is asked before the input goes down (`raising` in `ChargePolicy.c`) and holds until that step has ended. A due retry of the
pump (`cp_reserve`) still ends it. Three waits are gone with it:

- The buck's decision follows at once when the pump does not take the 5 V, not with the charger's next cycle.
- Ordinary PD whose list has a range that is not the pump's (3.3-5.9 V): the gate is `range`, an answer, and the buck does not wait 15 s. A verified adapter
  is different: its ranges come into the list after the authentication, and the pump's turn stays.
- The source's answer to the 9 V request makes UCSI read the connector anew, and the proof of ordinary PD stands on that reading. Missing for 40 ms, it
  took the 9 V down 100 ms after it came. A session at 9 V now waits for that reading for at most 2 s, at no more than 1600 mA, as the decoded path
  did before (§30). Everything else ends it at once as before: the bus, the type, the gauges, the temperatures, a refused or expired request.

On the host (`mipps_attach.sh`, case `settles`, the tablet's write and read times): 9 V 4.9 s after the attach, three writes of the input limit, one raise in five
minutes. At 60 % the pump starts after 5.7 s, as before. The old code on the same case: 105 to 157 changes of direction, 9 V after 10.3 s, **then 5 V and 9 V in
turn every 10 s without an end**. That loop is the third item above: each raise makes the reading that withdraws it. On the tablet it needs a decision inside
the 40 ms and was seen once. It may be what users describe as "stays at 5 V" (GitHub #40); that is not shown. Two more ways past 15 s: each pump session
that fails starts the 15 s anew (at most three quick tries), and so does a charger that resets its link under load.

4.2 of the 4.8 s are MiPPS's two tries and the pause. The firmware knows after 30 ms that the adapter did not take the first command (state 101 in
`0x21012`); the driver does not read that for this. Whether it is reliable with the Xiaomi charger has to be read on a tablet first.

**MiPPS only with Xiaomi's vendor number (`W-652`, 2027-01-02, host-tested).** Every command of the handshake is a vendor message that breaks into what the
firmware does with the partner, a monitor's DisplayPort negotiation too ([displayport.md](displayport.md)). `0x2100f` (OS 4: `0x21010`) is set when the partner has
named its vendors: `0x2717` if Xiaomi's is among them, else the first one, `0xff01` for a monitor; 0 before that, and for as long as the tablet is the data device.
Stock's `batterysecret` reads it before every command and ends unless it is `0x2717`. So does `ChargeMipps.c` now:

| Vendor number | The tablet is | |
|---|---|---|
| `0x2717` | either | the handshake, as before |
| another | either | it ends, nothing (more) is sent; the charger is an ordinary PD or PPS source |
| 0 | data host | asked again for 1 s, then it ends |
| 0 | data device | the handshake, 0.5 s after the attach. The three Xiaomi chargers in our reports are data hosts (`0x200b0000`), and nobody is asked for a vendor then |

Stock asks for the data role in the last case, and so always has the number; we do not. The `mipps:` line shows `vendor=` and `host=`. The price is up to half a second
for a Xiaomi charger (9 V 4.3 to 5.8 s after the plug on the host); a monitor or a dock that charges gets to its 9 V sooner.

#### 34.2 The battery's rows without the tablet's load (W-558)

The tablet runs from the same node as the cells. `parallel_target` asked the pump for half of the row, less the buck's share, so the load came out of the
battery's current. Now the row is for the cells: `system_load` in `ChargePumpSession.c` finds the load, and the pump's input target rises by half of it.

**How the load is known.** Twice the pump's input plus the buck's battery current is what is given; the gauges show what goes into the cells; the rest is load.

| Error | Rule |
|---|---|
| The gauges follow about 1 s late and are read every 0.7 s | the load lies between the least and the most given in the last four steps, less the gauges; the value held moves only when it is outside. A ramp or a step of the loop itself is no load |
| One gauge reads low | twice the higher pack counts (the packs share within 1 %, measured): one wrong gauge cannot add load |
| Noise, a short peak | a load counts after 13 of 14 steps (9.1 s), and the least of those: it goes with the second step without it and comes slowly (§36.5) |
| Both gauges read nothing | no load is known, none is asked |

**What does not move:** the row, the pack's 7 A, the voltage steps (the loop cuts on the gauges' sum and on the cells' voltage as before), the most through the
pump and from the source (3800 mA and the source's less 200 mA then; §36 now), the pump's trips. The limits a temperature sets are about heat, and the load is part of it: row and load together stay under
the skin level's current and a pack's own temperature row, and the 8-18 °C and 48-55 °C rows add no load at all. The buck's steps are still chosen by the row alone.

**A load that ends** goes into the cells until the gauges show it and the loop cuts. In the model (12 W end at once, gauges 1 s late, row 9040): at most 10023 mA, 5.0 A
in a pack, above the row for 4.1 s; with gauges 3 s late 8 s. The bound does not depend on the estimate: pump 2 x 3800 and buck 3000 give 10600 mA together,
17 % above that row and below the 12400 of the first. It can come back only after another 10 s of steady load. A load that changes every 0.7-1.5 s lifts single
moments to 9.5 A while the average stays at 8.2-8.4 A. Before, the input alone kept the cells under the row whatever the gauges did; now a fault of **both**
gauges in the same direction would count as load, up to the same 10600 mA.

Model (`cp_sim_host`, 6 A Xiaomi charger, gauges 1 s late, 30 mA noise; means over 30 s), before -> after:

| Charge, row | Tablet takes | Input | Into the cells | What limits now |
|---|---:|---:|---:|---|
| 48 %, 12400 mA to 4144 mV | 2 W | 40.1 -> 40.1 W | 9177 -> 9177 mA | the source: 5.8 A for pump and buck |
| 48 % | 12 W | 44.6 -> 44.6 W | 7681 -> 7681 mA | the same |
| 70 %, 9040 mA | 2 W | 40.3 -> 40.8 W | 8535 -> 8637 mA | the row, less the 400 mA regulation band (measured on tablet 2: §35.4) |
| 70 % | 12 W | 41.6 -> 48.4 W | 6422 -> 7869 mA | 5.8 A of the source, 3800 mA of the pump |
| 89 %, 7230 mA | 2 W | 31.4 -> 33.2 W | 6210 -> 6577 mA | 3800 mA of the pump (the buck ends at 4480 mV) |
| 89 % (4476 mV: between 9040 and 7230) | 12 W | 42.4 -> 47.1 W | 6415 -> 7392 mA | the cells' voltage |

Above about 85 % the cells soon reach 4540 mV and the voltage sets the current (tablet 1, 89-91 %: 4.1-5.5 A, measured). There the pump already followed the load,
and the change shows only in the first seconds or under a heavy load.

**The most this code could take from a charger, and what was wrong here:** 5.8 A at 2 x cell voltage plus drops, and 3.8 A above 4480 mV. The 3800 was derived from "the
SC8541's 8 A battery-side trip in stock's register table". Stock writes that value and switches the trip **off**; the trip was ours. §36.2 has the whole answer.

**To read on a tablet** (`sysctl machdep.piano_power_charge`, twice a second from before the plug):

- Anker 250 W at 91 % or more: `gate=soc`, one line with the input at 1600 mA, PPS 9 V within 6.5 s of the attach, then 2800 mA without a return to 5 V for 5 minutes. Below
  85 %: the pump in `cc` within 7 s.
- Xiaomi charger at 50-70 % with a steady load (screen on, a benchmark): `load=` above 0 after about 10-15 s, `batt=` at most `want=`, and about `load=` higher than in v1.3.7. Load off:
  `load=0` within 3 s, `batt=` back to `want=` or below within 5 s.
- The same above 85 %: `load=` 500-1000 idle, then `state=cv`, where `batt=` follows the cells' voltage.

### 35. One failed transfer, and another list of the source (2027-01-01)

Host-tested and compiled; **not run on a tablet**. What it answers was measured: tablet 2, the original Xiaomi charger, 48 % to 76 % in 15 minutes, 50-52 W at the input,
10.2 A into the cells, and two stops of the pump of about 4 s each.

#### 35.1 One failed transfer (19:07:06, `last=i2c`)

10.2 A, pump die 55.5 °C, battery 43.3 °C: nothing was near a limit. A pass makes four transfers (CTRL2, the ten status bytes, the ADC's control, its twenty bytes) and once a second
the watchdog's read, read, write and read back. One of them failed; the record does not say which. `pump-bus` and the log line `cp: faults` now do.

Stock (`mca_strategy_quickchg`: a failed current read makes the regulation return -1, the error count goes up, the charging stops) and the Linux port both end the session at the
first failed read and count it, 5 of the chip and 11 in all. Both use the SoC's I²C controller. Ours is clocked by software, and a worker held up in the middle of a transfer breaks it.

Now a read, and a write that is read back, is made once more at once (`ChargePumpImpl.h`). The second failure in a row is what the first was: the session ends and it is counted. Two
reads that disagree before a write are read once more as a pair; a read-back that differs is read once more. Never repeated by themselves: the write that sets CHG_EN, and the reads
that prove the stage off. The chip's own protections, its watchdog and the rule that three failures in a row give the chip up
(`PIANO_CP_MAX_BUS_ERRORS`) do not depend on any of this.

Model (`cp_sim_host`, 70 %, one failed transfer every 3 s for 90 s): 8638 mA into the cells, 8641 without them. Before: final for the attach after five, 264 mA on average.

#### 35.2 Another list (19:19:41, `last=pump-fault`)

| | Before | After |
|---|---|---|
| The source's list | 3.6-10 V / 6 A, 3.6-11 V / 6 A | 3.6-10 V / 4.95 A, 3.6-11 V / 4.85 A |
| The contract | 10.2 V / 6 A (`0x6303fc78`) | **5.0 V / 2.6 A** (`0x7301f434`) |

**VBUS did not fall because of the lower offer but because of the tablet's own charger firmware.** It answers every new list with a request of its own, and that one is for 5 V
(`pe_snk_state_evaluate_capabilities_init`), whatever was in force and still offered. The stage then switched itself off, and the chip's flag was counted as a fault of the chip: five
such lists on one attachment, and the pump was off until the next plug.

- **Who gave up** is decided by two things together: the chip's flags name nothing but the input (`PIANO_CP_INPUT_FELL_MASKS`: its current under the lower limit, VBUS too low), and VBUS
  is more than a tenth under twice the cells while a request never under that is in force. Then the end is `source-lost`: no count, no latch, the pump again at once. Any other flag, or VBUS
  still there, is `pump-fault` and counts as before.
- **What announces it:** the firmware's notification 2 (stock: `MCA_CHARGER_ADT_CAP_CHANGE_NOTIFY`), 4 ms before the new list could be read on tablet 1 (2027-01-01 11:32:44.623). The list is now read at that word instead of with the next 100 ms, and the pump stops in the pass that learns of it. Whether the word comes before VBUS falls is **not known**:
  `notice_to_fold_ms`, `fold_to_stop_ms` and `stop_bus` show it with the next such change.
- **Any change of the list ends the session**, also one that still holds the request in force: the firmware asks for 5 V in both cases.
- The charger's own temperature flag (notification 7, property `0x21025`: 1 normal, 2 warning, 3 over) is logged and shown as `warm_flag`. Stock stops fast charging for as long as it is 2. Here it is
  not acted on: this charger carried the pump again after 4 s.

Bench (`mipps_attach.sh`, case `list`, seven changes on one attachment): no fault counted, never latched, the pump back after at most 8.1 s, the same as before on that bench (about 4 s on the
tablet). With the word 60 ms ahead of the fall all seven stops come before it. Before: five faults counted, then latched.

#### 35.3 The list after it: 10 V at 4.95 A, 11 V at 4.85 A

From 19:19:49 to the end of the record the request stood at exactly 10000 mV, and the cells got 7.0-7.7 A of the 9.04 A their row allows. The session had taken the row with the most
current, and only a row with at least the current already asked could follow: the one that reaches 11 V has 100 mA less. This cost more than both stops.

Now the session climbs into such a row (`apdo_over_*`, `step_top`): from the end of its own, by 20 mV, at that row's current, and only with room for what is drawn (200 mA reserve and the
200 mA band), so the next step is not back. No request exceeds the current of the row it is made in. Under 10 V it returns to 4.95 A by itself.

#### 35.4 What is missing to the row (8.7 A of 9.04)

Measured over 430 s at `want=9040mA/3020mA`: the pump 2832 mA, the buck 1994 mA at the input and 3000 mA into the cells, the gauges 8706 mA. Twice the pump and the buck's share are 8664 mA: **there was no
load of the tablet in it**, so `W-558` does not change this case. The 334 mA are the regulation's own band: it raises only when the pump is 200 mA and the cells 400 mA under their
targets. One step of 20 mV moved the pump by 34 mA and the cells by 67 mA here (26 steps; 139 mA at most), where the regulation assumes 140 and 280.

A band of 140 / 280 mA was tried in the model: 8745 instead of 8637 mA (1.2 %), and after a load that ends the cells stay above their row for 5.7 s instead of 4.1, up to 10150 mA. Not
taken here; §36 took 140 / 200 (stock: 100 / 200).

**To read on a tablet** (original Xiaomi charger, 48 % to 76 %, one block a second):

- `pump-bus`: `failed=0`. `repeated=` may grow; `exits=` without `i2c`, and `state=cc` in the seconds in which it grows.
- At a change of `source-lists`: `exits=` counts `source-lost` or `contract`, never `pump-fault`; `errors=0`; `state=cc` again within 5 s; `pump-offer` with `folds=1`.
  `notice_to_fold_ms` of 5-20 and `stop_bus` above 8500 mV: the word comes in time. `stop_bus` near 5000: it does not.
- Then, with 10 V / 4.95 A and 11 V / 4.85 A and the cells above 4.39 V: `ask=` 10020-10300 mV at 4850 mA, `batt=` 7.8-8.3 A (was 7.0-7.7), input 41-43 W (was 36-40).

### 36. Stock's currents without our margins, guarded by a temperature that is not one reading (W-578, 2027-01-01)

Host-tested and compiled; **not run on a tablet**. Owner's rules: no limits of our own; the official currents are the target for every kind of charger; the battery's
temperature is the guard, and a single reading decides nothing.

Sources: **Q** = `mca_strategy_quickchg.ko`, offsets in its code; **BC** = `mca_strategy_buckchg.ko`; **FG** = `mca_strategy_fg_comp.ko`; **DT** = the live device tree, by line; **DS** = Southchip's
[SC8541 datasheet V1.0.2](https://www.southchip.com/rest/assets/8fa17c3a-a4a3-4044-a7dc-3fd3c2f56767) and [product page](https://www.southchip.com/en/product/SC8541). "Ours" is the model of
`cp_sim_host` (2 W for the tablet), steady at that cell voltage.

#### 36.1 What stock takes, and what we take

Stock's regulation (every 700 ms, Q 0x6698): `cur_max` = the least of the voltage row, the temperature row, the skin's level, 12000 (`div_single_curr`) and twice the source's current. The bus gets half of it,
the cells all of it. Xiaomi's charger: nothing is taken off, and 300 mA more are allowed on the bus. Any other PPS charger: 200 mA less at the cells, then at most 8000 (Q 0x6a2c).

| Charger, cells | Stock asks | Stock: bus / cells at most | Ours before | Ours now | What limits now |
|---|---|---|---|---|---|
| **Xiaomi, MiPPS, 6 A** | | | | | |
| to 4144 mV (below ~48 %) | 2 x cell + drops, to 11 V, 6000 mA | 6000 (the source) / 12000 | 5133 / 9265 mA, 39.9 W | 5947 / 10767 mA, 45.5 W | the source |
| 4144-4300 mV | the same | 5625 / 10650 | 5234 / 9494 mA, 43.1 W | 5753 / 10401 mA, 46.6 W | the row |
| 4300-4475 mV (~60-80 %) | the same | 4820 / 9040 | 4860 / 8762 mA, 41.6 W | the same | the row |
| 4480-4540 mV | the same, no buck share | 3915 / 7230 | 3746 / 6804 mA, 34.6 W | 3851 / 7008 mA, 35.6 W | the row |
| **Xiaomi, its later list, 4.95 A** | | | | | |
| to 4144 mV | 4950 mA | 4950 / 9900 | 4072 / 7257 mA, 32.0 W | 4883 / 8762 mA, 37.8 W | the source |
| 4144-4300 mV | 4950 mA | 4950 / 9900 | 4116 / 7375 mA, 34.3 W | 4869 / 8762 mA, 40.0 W | the source |
| 4300-4475 mV | 4950 mA | 4820 / 9040 | 4256 / 7670 mA, 36.9 W | 4860 / 8762 mA, 41.6 W | the row |
| 4480-4540 mV | 4950 mA | 3915 / 7230 | 3663 / 6644 mA, 33.8 W | 3851 / 7008 mA, 35.6 W | the row |
| **Third-party PPS, 5 A** (pump alone) | | | | | |
| to 4150 mV | to 11 V, 4100 mA | 3900 / 7800 | 3649 / 6558 mA, 30.1 W | 3932 / 7105 mA, 32.5 W | the row; the tablet's load on top (§34.2) |
| 4150-4473 mV | the same | 3515 / 7030 | 3656-3661 / 6600-6630 mA, 32-33 W | 3750 / 6783-6812 mA, 32.7-34.0 W | the same |
| above 4473 mV | nothing: the normal rows end | the buck finishes | 3663 / 6644 mA up to 4540 mV | the pump holds 4473 mV, then the buck | the cells' voltage |
| **Third-party PPS, 3 A** | 3000 mA | 2900 / 5800 | 2614-2627 / 4556-4639 mA, 21.4-24.1 W | 2802-2813 / 4920-4990 mA, 23.0-25.3 W | the source |
| **PD without PPS** | 9 V, only if the list has exactly 9 V; else 5 V. No 12, 15 or 20 V | buck 1600 mA in, 3000 mA charge (BC) | up to 3000 in, 4000 charge | unchanged | the source's object; **above stock** by the owner's W-492 (33.2) |
| **PPS on the buck** (the pump not possible) | 9 V | 2500 in, 3500 charge (BC) | 2800 in, 4000 charge | unchanged | above stock, the same decision |

Measured, not modelled: stock on a third-party 5 A PPS charger 7504 mA and 30.8 W into the cells at 42 % (E1085-1114); ours before this change with the Xiaomi charger 50-53.5 W at the input, 10.2 A
(tablet 2, 48-57 %). That is more than the model's 39.9 W, because the tablet took its own load on top and the charger's voltage was higher.

**Where ours was stricter than stock, all of it:** 200 mA under any source (stock 0 with Xiaomi's, 100 at the bus with others); 3800 mA through the pump (stock 3915 at most); the regulation band of
200 / 400 mA (stock 100 / 200; now 140 / 200, because a step moves up to 140); the buck's share, which ended at the first reading of 4480 mV and, worse, **went round for good** on many sources: the
pump made room for a larger share, that took the draw under the limit that had asked for it, and the share was withdrawn, every 4 s. In the model that cost 1.5 A at 6.0 A and 30 %, 2.2 A at 4.2 A, and
happened at 3.1-3.9, 4.2, 4.6-5.2 and 5.6-6.1 A. Now a wish stands while room is made for it (`share_wanted`); 96 sources of 3.0-6.1 A at 30, 70 and 89 %: none goes round.

**Where ours was looser than stock:** every PPS charger got the fast rows, up to 4540 mV. Stock gives them to a verified Xiaomi charger alone (Q 0x7dec-0x7e20). Corrected in `profile_input`: a third-party
charger gets 7030 mA from 4150 mV on, and the pump ends at 4473 mV. It is a cell voltage, not a speed margin; one condition brings it back. In the model (5 A charger from 90 %) the old rows held the cells at
4536 mV with 5.4 A and never ended; now the pump holds 4473 mV, its current falls to 3 A, and the buck finishes, in one session.

**Left as it is:** the request of 4100 mA and 8000 mA at the cells for third-party chargers (stock's values for this model; 5000 / 10000 stand in the same tree for the global one); 5000 mA until the
charger reads verified after the start; VBUS trip 11 V (stock 13 V; the chip is rated for 11, DS).

#### 36.2 The three questions

1. **The 8 A.** Register 0x02 of the SC8541, battery over-current: 7 bits of 100 mA, 0 to 12.7 A, bit 7 switches it off (DS). It is a value the driver writes. Stock writes 8000 (`0x50`, DT) **with bit 7 set**
   (`sc8541` driver 0x1c8c): off. We wrote 8000 with the trip on. But 8 A is also what the chip is rated for (DS: "Max Charge Current 8A"), so the pump's own share is now held to 4000 mA at the bus,
   8 A at the cells, by the loop, and the trip stands at 12000, still on. Stock has one pump (`cp-num = 1`), and so have we. Its 12 A are for pump and PMIC together; the pump alone has 3915 mA at most.
2. **5.8 A from 6 A.** The 200 mA were ours (from the Linux port), not stock's.
3. **67 W.** In stock's files it is a class and a name: `max_power 67000`, `adapt_power 0x43`, `P81_9200mah_67w`. No row reaches it: 6.0 A at the 9.0-9.8 V this pump needs are 54-59 W at the plug. That is the
   most any code can take from this charger through one 2:1 pump.

#### 36.3 Strongest objections

- *The cells get more when a load ends.* 12 W ending at 70 %: at most 10535 mA above the row of 9040 (before 10024), for 4.1 s, 6.5 s when the gauges are 3 s late (before 8.0); 5.27 A in a pack. Stock's own first row is
  12400, and the gauges end it.
- *The source has no reserve left.* Xiaomi's gives its 6.0 A by contract, and stock takes them. When a source lowers its voltage at its limit, the loop sees the pump's current fall, not rise. If one resets, that is
  `source-lost`: no count, the pump again at once (§35.2).
- *More current through one pump.* At most 4000 mA at the bus instead of 3800, so 8 A at the cells, the chip's rating. The die was 58.5 °C at most at 3140 mA on tablet 2, and our derating starts at 120 °C. The
  heat at 4000 mA is not measured.
- *The board's thermistor no longer counts as a battery.* See below: stock does not use it for the rows, and it was 9.6 °C above both packs at 10 A. Taken as before it would have stopped charging with cells of 46 °C.

#### 36.4 The battery's temperature

**What was filtered before: nothing.** The gauge measures once a second and gives that value as it is; neither stock nor we averaged. One wrong word was the 48 °C row or the 55 °C stop, and one failed read ended the pump.

| Sensor | What it is | What it does now |
|---|---|---|
| Pack 0, pack 1 | the gauges' register 0x06 | the hotter one counts; below 18 °C the colder one (as stock: FG, `cool_threshold` 180) |
| Board (`batt`, PMIC channel) | next to the charger; recorded up to 9.6 °C above both packs, 13.3 above the cooler one | beside packs: the cells are at least 12 °C under it; more than 20 °C above both packs it counts as it is. Alone: the guard |
| `0x202a` | the charger firmware's, whole degrees | helps only when no pack is left |
| SC8541 `TSBAT` | stock reads the raw value and uses it for nothing | not used |

Stock's driver knows gauges by a letter of their name (bq27z561 and relatives, NFG1000, MPC7xxx, MPC8011) and twelve cell makers; all answer the same register in 0.1 K, and there is one battery for this tablet
(`P81_9200mah_67w`, 4620 mAh a pack). Neither changes a temperature curve. Reading the maker needs a manufacturer command our driver does not send, so a pack whose design capacity is not
4550-4650 mAh is logged once as unknown and used by its standard registers. A gauge that answers in 0.1 °C is understood once five readings agree with another sensor.

**The filter** (`BatteryHeat.h`): the median of the last 3.5 s, three readings at least. 3.5 s are five readings at the pump's 0.7 s; a wrong register value stands for one second, is read twice, and leaves three good
ones. Three in a row over a limit move the median: a real rise acts 1.4 s after its first reading. **55 °C does not wait**, unless the reading came by a jump no battery can make (5 °C plus 0.5 °C/s).
The pack's 7 A and the cells' voltage near the end are read twice more in the same pass, and the middle value counts.

**Left out** (once in the log, and in `battery-temp:`): no answer; outside -30..90 °C; the same tenth for 5 min with 2 A or more in a pack, for 30 min from 0.75 A on; far from the other pack **and** from the board without
having warmed up to it; up and down by more than a battery can. It counts again after five good readings. With no sensor left the pump and 9 V end (`no-battery-temp`); 5 V goes on at the source's current, with 880 mA
at most for the battery (stock's row below 3 °C).

| Case | Before | Now |
|---|---|---|
| one reading +8 or +20 °C, at 43 °C | 48 °C row, or the 55 °C stop | nothing |
| one reading -8 °C | nothing | nothing; at 48.5 °C the row stays |
| +8 / +30 °C every 10th reading | 59 rows / stops in 10 min | nothing |
| 1 °C in 10 s | 48 °C at 80.1 s, 55 °C at 150.1 s | 81.5 s, 150.1 s |
| 10 °C in 10 s | 35.3 s, 42.3 s | 36.7 s, 42.3 s |
| the same at the buck's 5 s | 36.0 s, 46.0 s | 41.0 s, 46.0 s |
| pack 0 silent, 0, -40, 125 °C, in 0.1 °C | the pump ends, or 48 °C | the other pack counts |
| pack 0 stuck at 33 °C, the battery goes to 50 | 48 °C row by the board | by the other pack, at its own 48 °C |
| both packs stuck | by the board | by the board |
| all stuck / all silent | goes on / ends | ends after 300 s / 1.7 s |

In the loop, 70 % and below: 38 to 47.5 °C full current; 44 -> 46 -> 49 -> 55.5 °C at 0.1 °C/s: the 48 °C row 3.3 s after the cells pass it, at most 3462 mA at 49 °C, the stop 1.1 s after 55.0, the pump again at 52.6, all of it
at 45.5 °C. 16 °C 6724 mA, 10 °C 3549 mA (the pump's rows of 7100 and 4320 mA, the latter less the buck's 1000).

**What this does not see:** a pack that is left out may be hotter than the one that stays, by what the packs differ (recorded 4.9 °C). Both gauges low by the same 15 °C: the 55 °C stop still comes, from the board.
The 5 min and 30 min come from two recorded charges; no steady hour at low current was recorded.

#### 36.5 What it shows

`sysctl -n machdep.piano_power_charge` (renewed about once a second while it charges, as recorded on tablet 2; the battery's own reading every 5 s):

- `input-power: now=51230 mW avg10s=50980 mW (15 readings) battery=... avg10s=...`: the mean of the readings of the last 10 s, one each 0.7 s with the pump, one each renewal without.
- `battery-temp: warm=43.1 cool=41.0 pack0=43.1 pack1=41.0 board=50.2 firmware=42.0 guard=packs`: a sensor that is left out says why (`pack0=33.0:stuck`).
- `load=` counts after 9.1 s, and one reading without it no longer ends it.

#### 36.6 To read on a tablet

One block a second from before the plug; the average is `avg10s`. Screen on, nothing else running.

| Charger, charge | Expected | Not as expected |
|---|---|---|
| Xiaomi, 30-45 % | `ask=` 6000 mA; pump + `buck=` 5800-6000 mA; `batt=` 10.5-11.0 A; `avg10s` 52-56 W (was 50-52) | `exits=` with `source-lost`, `bus-high` or `cell-ocp`: the source has no reserve, back to 5.9 A |
| Xiaomi, 50-58 % | `batt=` 10.2-10.6 A, `want=10650mA` | |
| Xiaomi, 60-78 % | `batt=` 8.6-9.0 A, `want=9040mA`, `buck=` steady | `buck=` between two values every few seconds: the share goes round |
| Xiaomi, above 85 % | cells from 4480 mV: `buck=0`, `batt=` to 7.2 A, later `state=cv` | |
| Anker PPS, 30-45 % | `ask=` 4100 mA, pump 3.8-4.0 A, `batt=` 7.0-7.6 A, `avg10s` 32-36 W; stock had 7.5 A | |
| Anker PPS, 60-80 % | `want=7030mA`, `batt=` 6.7-7.0 A | |
| PD without PPS | 9 V: `icl=` up to the object's current, at most 3000; unchanged | |
| all | `guard=packs`, no `:` behind a pack; `die` below 75 °C; `errors=0` | a pack with `:stuck` or `:far-off`: note the whole line |

### 37. A verified 6 A source that stayed at 9 V and 14 W (W-633, GitHub #40, 2027-01-02)

**Host-tested only; not run on a tablet.** The report (v1.3.10, HyperOS 4 firmware, the original charger): exchange passed in 440 ms, list 5-11 V 6000 mA,
5 V 3 A, 9 V 3 A; `pump state=idle gate=source adapter=PD PPS auth=yes rung=PD 9 V sessions=0`, `hv=2 pps=0`, 14 W.

#### 37.1 14 W: the 6 A range was left out (reproduced on the host)

`list_pps9_ma` (33.2, "A request no table names") took a PPS range for the buck's 9 V only up to 5000 mA. A verified charger lists 6000. What remained was
the fixed 9 V, which the firmware cuts to 1600 mA (33.2): 8.84 V x 1.6 A = 14.1 W on the bench. The bound is gone. The request is still at most
`pps_request_max` (3000 mA), the input at most 2800. The captured list of 2026-12-13 has 5000 mA in its ranges, so the case was not seen there.
Stock has no such bound that we found: `strategy_buckchg_process_cap_change` (`mca_strategy_buckchg.ko` 0x4d08) reads the list anew for types 10-12 and looks for
9 V (0x5ab4) by the voltages.

#### 37.2 `gate=source`, no session: the pump's turn was over (reproduced; which gate closed it is not known)

With this list and nothing else closed the pump starts on the bench. The report's line needs two things: a gate that was closed when the pump's turn came at 5 V
(the buck then raises 9 V at once, `piano_cp_goes_first`), and a 9 V request that UCSI does not name afterwards. From the buck's 9 V the pump needs a decoded
contract, so the gate reads `source` whatever else is closed: a nearly full battery shows it too. `route_service` took such a 9 V back to 5 V only after a session
that had failed. None had begun here, so the pump had no way back until the next plug.

Now (`pump_route_unread`): when nothing but the unread 9 V has kept a first session from starting for 10 s, the source counts as given to the fixed contract, and the
slots of a failed session apply, the first at once, with their own limits. A session that starts is an ordinary one. With a closed gate nothing is lowered.

#### 37.3 What the report could not say

`turn=<gate>@<ms>ms` at the end of the `pump` line: the gate that gave the source to the buck on this attachment, and how long the pump's turn had lasted.
Beside it `buck-contract` (the RDO) and `buck-pack` (the charge) decide the rest.

Bench: `mipps_attach.sh . 6a`, six rows. The old `ChargePolicy.c` fails three of them; with the new one and the old route, one.

#### 37.4 To read on a tablet

Original charger, HyperOS 3 keys, `sysctl -n machdep.piano_power_charge` once a second from before the plug.

| Charge | Expected | Not as expected |
|---|---|---|
| 30-60 % | `state=cc`, `sessions=1`, no `turn=`, 50 W or more | `turn=`: that gate is the one to look at |
| 91 % or more | `turn=soc@`, `rung=PPS 9 V`, `hv=2 pps=1`, `icl=` up to 2800 | `rung=PD 9 V` after 10 s at 9 V: the PPS request is not read back; `buck-contract` has the RDO |
| from 91 % or more down to 90 %, plugged in | the pump starts by itself, at most one short pause at 5 V | repeated pauses: note `exits=` and `attempts` |

### 38. Where the charger's power goes, in the log and on the screen (W-644, 2027-01-02)

**Host-tested and compiled; not run on a tablet.** The case, measured on tablet 2 with the original charger at 50 %: 33.2 W came in (mean of 10 s), 18.4 W went into the battery, the tablet
took the rest while an AI program ran. The charger had lowered its own offer from 4.95 A to 3.95 A. Nothing on the screen said so, and the kernel log reached back ten seconds.

#### 38.1 The log

A line is written when something that decides has changed: path, limits, votes, faults, the kind of contract. A measured value or a counter that moved writes nothing, and a fault that stays is
one line. `machdep.piano_power_charge` has the present values of all of them.

| Line | Before, in a steady charge | Now |
|---|---|---|
| `buck-fast`, `buck-contract`, `buck-safety` | each twice a second, forced by `fallback=6` and `error=6` | at a change; a PPS request counts without its voltage, which the pump moves by 20 mV steps |
| `mca: write PPS request` | every 4 s, the same value | when its current or its answer changes, or its voltage by 0.5 V |
| `cp session (running)` | every 10 s | another limit (`by=`), at most once a minute; else every 5 minutes |
| `ps:` | every 1 % (half a minute at 10 A) | every 5 % |
| the report (14 lines: `battery:`, `usb:`, `adsp:`, `diag:` ...) | every 30 s | for the first 5 minutes, then every 10 minutes |

The report's work (gauges, watchdog, clock) keeps its 30 s. With `piano-power-period=S` in the boot line, or `machdep.piano_log_verbose=1`, each report is in the log as before.

#### 38.2 A change of the offer

One line for each change of the list on one plug (`ChargeOffer.h`), written when the pump's answer is known, after 15 s at most. From the bench:

`charger-offer: 150s after the plug 3.6-10V/5A/50W,3.6-11V/5A/55W,5V/3A/15W,9V/3A/27W -> 3.6-10V/3.95A/39.5W,3.6-11V/3.9A/42.9W,5V/3A/15W,9V/3A/27W in_before=41580mW pump: ended (source-lost), back after 7.0s, asks 9220mV/3950mA`

The time is that of the change, `in_before` the mean input of the 10 s before it. The last four stay in the state text, the newest first, with the second they happened in. `source-lists:` ends with
`best=`, the strongest list since the plug (`-`: nothing plugged in, or no list). The list that an authentication adds is a change, too.

#### 38.3 On the screen

Piano Monitor's menu bar panel and its page for battery and speed show charger = battery + tablet and losses. The tablet's part is the difference of the two others as they are shown, so they add up. All are
means of 10 s. Under them one sentence says what limits (`PianoReading.limit`, the only place):

| State | Sentence |
|---|---|
| `by=source`, and the pump asks for all that is offered; without the pump, 85 % of the offer up to 9 V is drawn | at most N W now; if `best=` gave more, lowered by itself from M W, "usually because it is hot"; at 3 A: the charger or its cable |
| `by=source` with less asked than offered and `auth=no`; `by=third` | no Xiaomi fast charging check, so not its full power |
| `by=skin`, `by=pack-temp`, `by=row` from 48 °C or under 18 °C; gates `battery-temp`, `connector`, `die-temp` | warm, or cold |
| `state=cv`; `by=row` with cells from 4470 mV; gates `soc`, `tail` | nearly full |
| `by=row` otherwise, `by=pack` | nothing: that is what the battery takes |

N and M are the offered current times the voltage at the tablet **now** (3.95 A x 8.37 V = 33 W), not the 39.5 or 42.9 W of the list: those need 10 or 11 V, which the pump does not use at this charge. The charger tells
neither its temperature nor a reason, hence "usually".

#### 38.4 To read on a tablet

| Step | Expected |
|---|---|
| original charger, 30-60 %, screen on, 10 minutes after the start | `dmesg \| grep -c PianoPower` grows by no more than 2 in a minute without a change |
| the same until the charger gets hot | one `charger-offer:` line in the log for each change, and the same in `sysctl -n machdep.piano_power_charge` |
| panel and page meanwhile | the three numbers add up, match `avg10s=`, and the sentence has N near the input |
| a charger with 3 A; a battery above 85 % | the 3 A sentence; "nearly full" |
