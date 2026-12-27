// SPDX-License-Identifier: BSD-2-Clause-Patent
// The USB-C port as its one owner, PianoUsbHost, shows it to the external display's driver. The owner's thread decides what the pins
// carry, sets the switches, then runs the display's pass and the USB session's step, in this order, whenever something changed.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 9ea54d6613a21ff669bedfc4d0d4cf89efffe2f5 and
// 387a5fbac7e0f191c4e71a40f6877f4610c178c8 (the PHY), as it stands at 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/common/include/Sm8750UsbcPort.h, with this repository's names.
#ifndef PIANO_USBC_PORT_H
#define PIANO_USBC_PORT_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
struct PianoPortDisplay {
    uint8_t lanes;          // DisplayPort's on the connector, AUX on the SBU pins with them: 4, 2 beside USB 3, or 0
    uint8_t orientation;    // 0 normal, 1 reverse
    bool hpd;               // a display is there
    bool awake;             // false: the system is about to sleep, and waits for this pass
    uint32_t plugs, irqs;   // times hpd rose, and its interrupts
};
// Registers the display's pass, for the rest of the boot; the port's owner may start later.
void piano_port_display(void (*pass)(void *context, const struct PianoPortDisplay *port), void *context);
// Asks for a pass.
void piano_port_kick(void);
// In a pass: whether the port changed since it began, so that waiting any longer is for nothing.
bool piano_port_stale(void);
// In a pass: what the display needs of the USB-C PHY it shares with USB 3, on or off. The PHY stays as it is while USB 3 runs beside
// the display. False: it did not come up, or USB 3 runs on other pins.
bool piano_port_phy(bool on, uint8_t lanes, uint8_t orientation);
#ifdef __cplusplus
}
#endif
#endif
