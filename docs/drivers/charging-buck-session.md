# Contract-bounded buck charging

See [Pad1 charging comparison with stock Android](charging-android-parity.md)
for the current daily buck limits, MiPPS ordering and the attended pump profile.

The `piano-power=2 piano-power-policy=1` path now observes UCSI through the existing
charger GLINK client. A source advertisement and a voltage-request ACK do not
prove a contract. A current, connected PD sink snapshot must include the selected
raw source PDO and decoded RDO. Fixed RDO operating current uses 10 mA units;
PPS uses 20 mV and 50 mA. Malformed, stale or failed reads revoke authorization.
This implementation is host-tested; PD/PPS and runtime health actuator behavior
still need tablet verification.

The observer polls status every five seconds and on port events, including a
connected non-PD SDP sink. Such a sample has a fresh status sequence and age,
with PD contract validity and budget remaining zero. CONTROL readback is only
diagnostic: completion follows serialized CCI command/ACK indications, even when
CONTROL reads zero or an older value. Transport timeouts still quarantine the
unsequenced channel until relink. Status diagnostics distinguish the built-in
observer from the legacy probe, and include stage, CCI and quarantine state.

The first tablet run booted and charged on SDP, but the extra CONTROL-echo check
prevented status completion and voided its actuator precondition. One later gauge
report also contained an invalid all-ones voltage. Gauge voltage/error/failed
command are now exposed per pack. The follow-up spec waits within a shared
75-second budget for a newer valid dual-gauge report; it retains rejected
attempts and never treats a failed read or an older valid report as fresh.

The limits in force are in [charging-policy.md §33](charging-policy.md#33-charging-as-fast-as-stock-allows-w-485-2026-12-31); this section and the next describe the first
profile. The first buck profile caps HV input at 1600 mA and battery current at 1500 mA,
requires the existing 4400 mV float setting, and reads SC8541 CTRL2 to confirm the
pump is off. It never enables the pump. Missing pump state prevents source voltage
changes. Successful board configuration, fresh dual gauges, temperature, dry LPD,
clear ISC/SOA and the current contract are required for new HV. Voltage changes
wait for reduced-current ACKs and an ICL readback; the new RDO and measured bus
must settle before current can rise. An expected RDO re-read has a bounded
15-second window at ICL 100/FCC 500 mA; a failed read withdraws that exception.
An idle or active UCSI notification suspends authorization until CCI separates a
command completion from a connector event. A healthy existing HV session waits
at ICL 100/FCC 500 for at most five seconds, without renewing the snapshot age or
extending the deadline under notification storms. A pending 5 V restore remains
an obligation across cable and mode changes until its ACK and readback agree.
The existing protected 5 V SDP/Rp ramp remains available without a PD contract.

Boot with `piano-power-health=1 piano-power-hv=1` for the 80/75 vote and fixed 9 V
preference. Mode 2 explicitly selects a 9 V PPS APDO. Firmware safety gates remain
in force. No PD PHY, role swap, second GLINK owner or separate ADSP lifecycle is
introduced. Protocol state and short `buck-*` lines are published alongside the
`PianoCharge` IORegistry dictionary. `Seq` advances with decisions; connection
`Generation` changes on actual invalidation/connection changes; `HealthGeneration`
and `ConfigRevision` advance with complete admin transactions.

The kernel keeps its revision-checked admin transaction (enabled, stop, resume, mode 0=5 V,
1=fixed, 2=PPS, optional inhibit of at most 180 s), validated as a whole and applied on its
worker: stop 50–100, resume 40–stop−1. No userspace helper ships for it: the
`piano-charge-config` command and its LaunchDaemon that reapplied saved thresholds were removed
from the userland layer (owner decision 2026-11-29), so nothing re-installs a 80/75 cap after
OWNER-1720. Charge mode selection (fixed voltage, PPS) stays in the driver and policy layer
(boot arguments such as `piano-power-hv=1`). Disabling health clears only the SOC vote;
thermal and firmware stops remain. Missing gauges retain an established hold and repeated
failures stop controlled charging.
The portable regressions include exact 79/80/76/75 hysteresis, leak detection,
firmware disable, atomic rejection, RDO units, generation and transition barriers:
`bash package/PianoPower/tests/run-charge-host.sh`.

The observer initializes each new PPM generation before issuing GET commands:
read VERSION/CCI, clear a latched reset if needed, PPM_RESET with RESET_COMPLETE
polling, enable command/error notifications and complete its CCI/ACK handshake,
then query capabilities and enable the supported charging events. A cold PPM in
notifications-disabled state need only process RESET and notification-enable;
a GLINK WRITE response alone does not complete GET_CAPABILITY. The independent
cold PPM regression enforces that boundary, including delayed reset, missing
notifications, old CONTROL, reconnect and bounded failure. `PianoUcsiMessageInV4`
identifies the initialization trace; `PianoCharge` also exposes initialization,
enabled events, request/reply counts and the timeout layer. The tablet has
confirmed RESET, basic notification enable, ACK and GET_CAPABILITY completion;
the tablet has also confirmed fresh non-PD status and the real stop/resume
actuator. PD/PPS charging still needs tablet qualification.

COMMAND_COMPLETE with CCI `0x80001000` carries a successful 16-byte capability
response. UCSI 1.1 MessageIn is at offset 16 in the 48-byte mailbox, or offset 28
in the GLINK READ_BUF response. Connector count uses seven bits; optional PD/PDO
capabilities do not prevent observing a non-PD sink. A PD contract still requires
advertised PDO-query support and the complete selected PDO/RDO validation.
Locally rejected capability data is acknowledged before quarantine, without
restarting the PPM. The bounded `ucsi-message` trace and `UCSIMessageIn0..3`,
`UCSIMessageLength`, `UCSIMessageCommand`, `UCSIAttributes`, `UCSIFeatures` and
`UCSIConnectors` retain the evidence for the next status-path qualification.

`PianoBuckAlertsV5` identifies the gauge alert decoder. ISC level 3 is an
alarm; bytes outside 0..3 are unknown and clear that field's validity bit.
Unknown safety inputs limit nothing since 2026-12-31 (a reading that failed is
no alarm). SOA nonzero remains an alarm, including an all-ones byte.
A confirmed alarm survives unreadable samples until that field reads clear;
another missing field cannot hide it. `SafetyValid`, raw `Pack0/1ISC` and
`Pack0/1SOA`, `DTPT` and `SafetyAlarmMask` distinguish these states.

## The source list from the charger firmware (`piano-power-pdo-mca`, default 1)

This tablet's PPM is UCSI 1.1 with `bmOptionalFeatures` 0 (`UCSIFeatures` 0 in the
saved chg-buck4 and installed-v12 snapshots): it offers no PDO details, so the
observer never sends GET_PDOS and a PD sink status has an RDO but no source
list. Without a list no PD contract is ever valid: the strict policy holds a PD
charger's input at the firmware's 100 mA and never asks for 9 V, whatever
`piano-power-hv` says. With `piano-power-pdo-mca=1` the owner offers, after each
charger-firmware cycle whose PD state (0x2100d) reads SNK_Ready, that cycle's
decoded source list (0x21011 {min mV, max mV, max mA}). A PD sink status then
gets a second, agreeing status read and the list is re-encoded as standard
source PDO words in object order (fixed: 50 mV / 10 mA; PPS: 100 mV / 50 mA,
rounded inward). The list must start with vSafe5V, keep fixed objects strictly
ascending and before any APDO, and stay within 5 A / 21 V; anything else is
rejected. With the option the codec also keeps a list whose object exceeds 5 A within its PD
field (a 67 W 3.3-11 V 6.1 A APDO) and reads that object as 5 A; today one such object
discards the whole list. RDO, PD opmode, sink and connection still come from UCSI alone, and
the RDO must fit its object. A connection or opmode change drops the offer;
two cycles without a ready list withdraw it. A PPM that does offer PDO details
keeps its own list. All later gates (transition barrier, 15 s wait, VBUS
8.0–9.6 V, HV ICL 1600 / FCC 1500, 80/75, CP off) are unchanged.
`SourcePDOOrigin` (1 UCSI, 2 firmware), `FirmwarePDO1..7`, `FirmwarePDOOffer`,
`FirmwarePDORejects` and `FirmwarePDOWithdrawals` in `PianoCharge`, the
`ucsi: firmware source list offered` / `ucsi: PD contract from the ...` lines and
the `PianoPdoFirmwareV1` marker identify it. Host replay:
`tests/pdo_firmware_host.cpp` (part of `run-charge-host.sh`).

### When the firmware's list is empty (W-432)

A user's PPS charger stayed at 5 V, 1700 mA: RDO `0x6301f464` (object 6, PPS,
5000 mV, 5000 mA), 0x21011 read without an error and empty, no contract
(`error=10`). The firmware's PPM implements GET_PDOS although it does not
advertise it (`adsp.b19`, `ppm_proccess_get_pdos_command`: read only, complete
with length 0 past the end or without a list). So once a PD sink session has
been published with an RDO and no list, and a whole charger-firmware cycle after
it still read an empty 0x21011, the observer sends GET_PDOS (partner, source)
with every status refresh, until the firmware's list appears or the session
ends. The answer has the wire positions and becomes the contract's list
(`SourcePDOOrigin` 1); `ChargeLink` also puts it in place of the empty 0x21011
for that decision, so a PPS contract at 5 V, the 5 V row and the 9 V request find
their objects. A 6 A APDO reads as 5 A, as in the firmware's list. A 9 V request still needs a listed 9 V object, the barrier and
VBUS 8.0–9.6 V. An empty, refused or malformed answer leaves the session
without a list, as before; a timeout ends the asking until the ADSP link comes
up again.

`buck-source` in `machdep.piano_power_charge` (in the feedback bundle) tells the cases
apart: `list=0` with `ask=1/N/0` and `buck-pdo` lines is a list only UCSI had;
`ask=1/N/N` is an empty store; `pd` is the firmware's PD state, `volt` the voltage
request wanted and the one taken. `list` and `offers` count the firmware's list only;
`used` is the list decided with.

**Why it was empty: it was asked under the wrong number (W-525).** In the firmware GET_PDOS
and the list property read one and the same store (`adsp.b19`, `0x602b13a8`, filled from
each event of the policy engine), so a whole list for the one and none for the other
cannot be. OS4.0.6.0's charger firmware has one more USB-C property, at 0x2100b, and
every id from there on is one higher than in OS3.0.303 (the getter and setter tables in
`adsp.b19`; `firmware/known-sets/README.md`). Asked with the ids of OS3.0.303:

| Asked | OS3.0.303 | OS4.0.6.0 | So macOS saw |
| --- | --- | --- | --- |
| 0x2100d | PD state (2: a contract) | data role (1: UFP) | `pd=1` |
| 0x21011 | the source's list | pd_verified (0) | `list=0` |
| 0x21017 | the PPS request | cable orientation, a write does nothing | a request taken, and no effect |
| 0x21018 | the fixed request, mV | the PPS request | nothing: 9000 is no valid word there |

Five reports (v1.3.6 and v1.3.7) have exactly `pd=1 list=0` under a PD contract, with
different chargers, plugged before the start or up to 20 minutes after it, and after
several replugs. So a new attach does not bring the list, and a reset of the connector
(UCSI has one) could not either: it was there all the time. The reports do not name their
HyperOS version; that these tablets run such a firmware is inferred from the two values.

So where a PD source has no list at 0x21011, the codec reads the next id in the same cycle
(`PianoMca.c`, `ask_above`). OS3.0.303 has one small number there, the last vendor command
answered. A list with a 5 V object there can only be the moved table's: from then on every id
from 0x2100b on is asked one higher, until the next start, and the cycle starts again
before anything is decided on the neighbours' values (`list_above`). It is a read like any
other; nothing is reset and no authentication is asked for. The log has one line, with both
counts:

```
mca: a PD source and no list at 0x21011, but 4 objects at 0x21012: this charger firmware has its USB-C properties one id higher from 0x2100b on, as HyperOS 4.0.6 has, and they are asked so from here on
mca: a PD source and no list at 0x21011 nor at 0x21012 in 8 cycles: only UCSI can give it
```

Until the first PD source since the start the old ids are asked; what the firmware says of
the port by then (plug-in, sink/source, Type-C mode, CC toggle) is the neighbour's value
on such a firmware, as before. In the second case everything stays as described above and below.

A firmware without a list answers 0x21018 (fixed) with an error (0x202, `0x60028170`), the
5 V request of a withdrawal too, and acknowledges 0x21017 (PPS) without doing anything
(read in `adsp.b19`, `0x60027570`).

The rules for such a source (W-525), each bounded:

- The buck and the pump take the list UCSI gives with the checks of any other source
  (`CpMcaObservation::ownList`). An unauthenticated pump session stays at 4.1 A, has
  eleven tries an attachment, and the buck's 9 V follows.
- A voltage asked by PPS is given back by PPS: 0x21017 with 5 V goes out where the
  policy asks 0x21018 = 5000 (`piano_mca_5v_as_pps`). 0x21018 would be refused and a
  raise that the firmware keeps alive would stay, at 500 mA.
- When the 5 V request is refused three times, the contract and the bus read 5 V and
  the last raise is 15 s old, the withdrawal or the pump's hand-back is over
  (`volt_refused` in `strict_hv`). A PPS contract at 5 V counts as 5 V (`returned5`).
- The 100 ms watch on the firmware's list starts only from a list the firmware has; an
  empty one would read as an offer withdrawn.

Report 636833aa (v1.3.7): a PPS charger of another make, connected before the start,
seven objects by GET_PDOS only, `pd=1`, RDO `0x7301f43c`. v1.3.7 wanted the
firmware's list and `pd=2` as the proof of an ordinary charger and stayed at 5 V
(`fallback=9`, `gate=auth`, 4684 mV x 1200 mA). Now the pump and then the buck ask for
a PPS voltage. On the bench, if the firmware passes it on: the pump 21 W, the buck's
9 V 23 W at the input (3 A is all the charger declares, so the pump gains nothing
there); if it ignores it: 5 V as before. Its `icl=1400` is not what limited it: the input gave 1200 mA under any
limit at that bus voltage. Host replay: `tests/mipps_attach_host.cpp`, cases `pps` and
`pump`. That tablet most likely has the moved table: with it the same replay finds the
list 0.3 s after the plug and then behaves as with the other, pump 21 W, buck 23 W (case
`os4`). Not measured on a tablet.

`left=why/status/enable/ms` is the last raised voltage that was given up: the reason
(`PIANO_CHG_FALLBACK_*`), the charger status (`0x2001`) and the enable bit (`0x2003`)
of that decision, -1 when not read, and its uptime. `fallback=6` (READBACK) in
`buck-fast` is not a reason of its own then: it is the wait until 5 V is on the bus
and in the contract (`strict_hv` in `ChargePolicy.c`). Measured on 2026-12-31, bus
5071 mV with the 9 V contract still in hand for 4.7 s, because the charger announces
no change of its request and the status poll runs every 5 s. A bus reading that
contradicts the contract now has the contract read at once. The input then goes to the
9 V row in the same decision; a wait of ours for `0x2012`, which reads 0 on this tablet
after a write it took, had kept it at 100 mA for 10 s (402.5-412.6 s in that recording).

After our own write of the enable bit the codec calls the bit and the charger status
unknown until they are read again. A decision in between used to take our own old 0
for a stop by the firmware and gave 9 V up, for example when the charge limit was
lifted.
