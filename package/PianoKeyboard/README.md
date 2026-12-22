PianoKeyboard: the Xiaomi Pad 8 Pro keyboard cover (Nanosic WN8030 over I2C on gpio56/57) as a keyboard and a pointer for native
macOS 27, and the folio's hall sensor. The default `piano-keyboard=2` publishes native HID devices with bounded status
counters and diagnostics. `piano-keyboard=0` disables the driver. See [the driver guide](../../docs/drivers/keyboard.md).

2026-11-12, offline and host-tested only: the touchpad tuned for macOS (declared resolutions, fine natural scrolling with an axis
lock, taps, a typing guard, three-finger swipes off by default) and battery work (adaptive latch polling, the hall sensor at 500 ms,
backlight off unless asked): keyboard.md §6a, §6b. Also: gpio97 by the TLMM summary interrupt (piano-keyboard-irq=1, opt-in), the
panel's brightness keys (piano-backlight-keys=1), the attach / hall / gpio95 state as properties for other drivers: §6b, §6c.
