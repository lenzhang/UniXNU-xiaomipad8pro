// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Se2Bus.h"
#include "TouchMatrix.h"

struct PanelImage {
    const uint8_t *bytes;
    uint32_t size;
};

// All six TLMM pages are identity mapped in the FD. No clocks, DMA or
// address-space changes are needed for the serial engine's GPIO pins.
struct PanelBus {
    volatile uint32_t *page[pianotouch::kPins];
    void (*barrier)();
    void (*delayUs)(unsigned);
    int (*transfer)(void *, const uint8_t *, uint8_t *, uint32_t);
    PanelImage csot, boe;
    const pianotouch::Calibration *calibration;
    int invertY;
};

PanelBus &pianoPanel();
