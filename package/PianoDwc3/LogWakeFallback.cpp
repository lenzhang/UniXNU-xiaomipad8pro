// SPDX-License-Identifier: GPL-2.0-or-later
// The build uses the driver's own wait word with reference kernels built before the log producer supplied one.
#include <stdint.h>

extern "C" {
uint32_t piano_usb_wake_generation;
bool piano_usb_log_select(bool, bool) { return false; }
}
