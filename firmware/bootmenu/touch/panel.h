// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Se2Bus.h"
#include "TouchMatrix.h"

struct PanelImage {
    const uint8_t *bytes;
    uint32_t size;
};

// All six TLMM pages are identity mapped in the FD. The pins driven by hand
// need no clocks, no DMA and no change to an address space. Keep it so: the
// serial engine with its DMA and the SMMU stopped a tablet in the menu
// (docs/drivers/touch.md section 3).
struct PanelBus {
    volatile uint32_t *page[pianotouch::kPins];
    void (*barrier)();
    void (*delayUs)(unsigned);
    uint64_t (*nowUs)();
    int (*transfer)(void *, const uint8_t *, uint8_t *, uint32_t);
    PanelImage csot, boe;
    const pianotouch::Calibration *calibration;
    int invertY;
};

PanelBus &pianoPanel();
