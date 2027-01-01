# PianoTorch

Piano Monitor and `piano-torch on [MA [SECONDS]] | off | toggle | status` use the same
PianoTorch service. The console user and root may request changes. Control is available by
default. The lamp starts off. The existing `piano-torch=1` setting requests a read-only
survey and `piano-torch=0` disables the service. There are no boot lighting tests.

The monitor offers Off and 100, 200, 300 and 400 mA total. A plain on requests 400 mA.
Each sink takes 5 mA steps, so the effective total is rounded down in 10 mA steps with
one step minimum. Zero means off. Zero or absent seconds means steady light. A positive
duration is in unsigned 32-bit seconds. The worker wakes on requests, checks at most a
second apart while active and shortens the wait for a nearer deadline. No idle polling.

The driver checks the calling task through IOKit. Console requests retain their originating
task through dispatch and while lit. When the console changes the next dispatch drops stale
work and clears the old light. Root and driver requests have no console owner. Sleep,
shutdown and stop cancel pending work and quiesce synchronously. A failed OFF readback is
reported as unconfirmed and blocks relighting until cleanup. See `PianoTorchClient.h` for
registry keys and platform calls. A current change notifies interested clients after unlock.

## Piano board data

`FlashHw.h` and `UPSTREAM` document PM8550 SID 1, PPID 0x1ee and channel indices 0 and 1.
The 400 mA total is OWNER-0717/0801's two 200 mA sinks, ITARGET and clamp 39.
The module's lowest-threshold STATUS2 sample uses Linux's four-channel PM8550 sequence
and restores both threshold fields. Neither temporary derating ceiling reduces Piano's
400 mA. While the lamp is lit BOB1 is voted to 3960 mV, piano's stock maximum: below that a
cool lamp stays dark on a nearly full battery (W-555, `docs/drivers/torch.md` section 5).
At normal thresholds a thermal trip or wired short turns the lamp off. A low supply
and a current limit are told in `piano-torch-state` ("; the module reports ..."). An open indication can accompany the real-time fault bit. It does
not prove a short or establish optical output. Lost enables or two unreadable guard
samples also cause OFF.

PianoThermal supplies `BoardTemperaturesDeciC.flash` (ADC 0x145), which is logged. The flash
thermistor has no qualified independent cutoff. AppleSmartBattery supplies `Temperature` in
centidegrees, logged as well. Neither the battery's (45 °C until W-504) nor the processor's
temperature (85 °C until W-453) is a limit: stock's flash drivers read none for a torch.
The driver keeps the PMIC guard when other providers have no sample.

## Host checks

Run the two C++ tests using the build lines in their headers. In the paired tree run
`nice -n 19 bash tooling/native/piano-torch/test-cli.sh --sanitize` and
`nice -n 19 bash tooling/native/piano-torch/tests/run-pair-host.sh`. The latter links
Swift commands and the CLI to the real service methods with test-only registry, clock
and bus implementations. No device is involved. B12's 20 and 50 mA trials had register
readback with no visible light. Actual output, current and extinction need attended observation.
