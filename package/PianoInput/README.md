
Measured 2026-11-11 06:50 (owner pressing, live over the USB console): vol+ (PM8550 GPIO6, active low) down/up -> consumer
reports accepted (handleReport 0); vol- (PON bit 6, PON [10] 0x50) down/up; power (PON bit 7, 0x90) down/up (masked in that run
with piano-input-mask=6, so not reported to macOS). 0 read errors.

At start and resume the worker attaches or reuses SPI 746 (INTID 778),
routes PDC pin 1 level-high and asks PON and GPIO6 to trigger at their
current levels. Both must reach the handler within the donor's 20 ms proof
window. It then arms both edges and reads levels before unmasking. An
idle, proven line has no timer. Failed proof or a storm uses 40 ms level
reads. A held key, a pending debounce, a failed latch clear, a failed
read or a pending HID report takes at most 10 ms to the next sample.

The handler masks before EOI and clears only the owned accumulator bits.
The worker clears the corresponding PMIC latches before sampling. Parking
masks the line, disables both sources and returns PDC routing to its prior
state. The kernel polls the levels during suspend. W-034 still needs
attended checks of delivery, storms, short taps and handoff on Piano.

Power key and system sleep (2026-11-11, host-tested, not run; docs/policy.md 5.1, docs/power.md 4). With a PianoPolicy service
there (`piano-policy=N`), the power key is held back (`PowerKey.h`): a press still down after 1.5 s is a long press, the HID Power
usage down then and up at the release (PianoPolicy is not asked); released before, PianoPolicy is asked on the release
(`callPlatformFunction("piano-policy-power-key", heldMs)`): taken, nothing reaches macOS; not taken (level 1, no system sleep,
`piano-policy-powerkey=0`), the Power usage down and up at once. Without PianoPolicy, or with the power key masked
(`piano-input-mask`), the key is reported as it happens, exactly as before. Lines: `power key: PianoPolicy found: ...` (at the
first press after it appeared), `power key: short press N ms: PianoPolicy took it` / `...: macOS's (HID Power usage)`, `power key:
held 1500 ms: a long press, ...`. PianoInput is in the power tree (`pianopower::join`): `setPowerState(off)` parks the poll thread
between two samples, so no SPMI read is in flight while the kernel (k27 0062) polls the PON through the same observer channel
(`sleep N: the poll thread is parked ...; power key presses ...`); on wakes it (`wake N: polling again; the keys are read afresh
...`): the debounce starts over, a key down then is reported only after it has been up once, a press in progress is forgotten
(the release goes to macOS if it had the press). Host tests: `tests/buttons_host.cpp` `testPowerKey` (no PianoPolicy, taken, not
taken, long press, the 1.5 s threshold, other keys meanwhile, masked, PianoPolicy appearing mid-press, a sleep during a long press
and a key held through the wake).

Simulated presses (2026-11-24, host-tested, not run; private analysis 20261124-keys-lid): `piano-input-sim=1` registers
`machdep.piano_input_sim` (root writes `ms | keys << 16`, 50..10000 ms; keys 0 = the power key, 2 vol+, 4 vol-; reads the number of
presses accepted). The simulated keys are OR'ed into the decoded PMIC sample, so the press takes the debounce, `PowerKey.h`
(PianoPolicy's short press, the HID Power usage for a long one) and the HID report like a real one (`KeySim.h`, `buttons_host`
`testKeySim`). A real press adds only the PON / GPIO6 read and, while suspended, the kernel's power key wake. Lines: `sim N: power
down for M ms (machdep.piano_input_sim) ...`, the key edges with `, simulated (machdep.piano_input_sim)`; refusals `sim: value ...
refused: ...` (EPERM without the argument, EBUSY while one runs, EINVAL otherwise). Without the argument the sysctl does not exist.

## Goals 6 and 9 offline button safety suite

Run `python3 scripts/ci/self-tests.py --only package/PianoInput/tests/` from the repository root. The ASan/UBSan suite in
[`tests/input_buttons_safety_host.cpp`](tests/input_buttons_safety_host.cpp) feeds GPIO6 and PON samples through the live
headers' debounce, power-key policy and one-byte Consumer Control reports. It checks bounce, rapid presses, both chord release
orders, stuck-key release on resume, and a `piano_input_sim` value of `150` waking the display without interrupting physical
volume input. The suspended path uses the kernel's portable wake policy to check physical Power and RESIN edges.

PianoInput emits a report when its state changes. The host-only consumer models volume repeat with a one-entry queue,
coalesces missed ticks, and cancels pending repeats on volume changes. Opposing volume keys pause repeat until one releases.
Power bits leave the volume repeat schedule alone.

**Physical button verification remains HOLD.** On-device GPIO/PMIC behavior, firmware chord handling and macOS repeat still
require hands-on verification. The daily profile stays at `piano-input=2`.
