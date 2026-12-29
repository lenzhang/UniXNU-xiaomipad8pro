PianoKeyboard: the Xiaomi Pad 8 Pro keyboard cover (Nanosic WN8030 over I2C on gpio56/57) as a keyboard and a pointer for native
macOS 27, and the folio's hall sensor. The default `piano-keyboard=2` publishes native HID devices with bounded status
counters and diagnostics. `piano-keyboard=0` disables the driver. See [the driver guide](../../docs/drivers/keyboard.md).

GPIO97 signals WN8030 frames on a rising edge. Both edges of GPIO80
(lid) and GPIO95 (status) share the same TLMM wait with data. A lid
transition gets a read after 5 ms and confirmation at 20 ms from the last
edge. The worker checks latches and levels again after arming.

With live interrupts and display messages, the detached worker waits
indefinitely. LED, display and sleep requests wake that wait. The running
cover keeps the 12 s keyboard power command and any configured backlight
deadline. Link recovery, early wake and failed reads keep their own
deadlines. A pin without interrupt service retains its latch checks.

The worker masks all three awake interrupts before parking. Only the
policy-controlled GPIO95 rising latch serves keyboard wake during sleep.
Hardware qualification requires a working pogo connection and attended
lid cycles.
