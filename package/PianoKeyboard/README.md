PianoKeyboard: the Xiaomi Pad 8 Pro keyboard cover (Nanosic WN8030 over I2C on gpio56/57) as a keyboard and a pointer for native
macOS 27, and the folio's hall sensor. The default `piano-keyboard=2` publishes native HID devices with bounded status
counters and diagnostics. `piano-keyboard=0` disables the driver. See [the driver guide](../../docs/drivers/keyboard.md).

GPIO97 signals WN8030 frames on a rising edge. Both GPIO80 edges wake the lid
worker through the shared TLMM summary. A lid transition gets a 5 ms settle
and a 20 ms confirmation deadline. The two-second guard catches a missed
latch. A changed level gets a second reading after 20 ms. Display, retries,
keepalive, backlight and frame deadlines can end the wait earlier.

Both awake IRQs are masked before parking. GPIO95 remains the separate
policy-controlled latch for keyboard wake during system sleep. Hardware
qualification requires a working pogo connection and attended lid cycles.
