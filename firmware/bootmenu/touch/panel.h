// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Se2Bus.h"
#include "TouchMatrix.h"

struct PanelImage {
    const uint8_t *bytes;
    uint32_t size;
};

// All six TLMM pages are identity mapped in the FD. The pins driven by hand
// need nothing else: the controller starts that way. The serial engine reads
// its reports (engine.h).
struct PanelBus {
    volatile uint32_t *page[pianotouch::kPins];
    void (*barrier)();
    void (*delayUs)(unsigned);
    uint64_t (*nowUs)();
    int (*transfer)(void *, const uint8_t *, uint8_t *, uint32_t);
    unsigned (*engineOpen)(); // 0, or the EngineStep that refused it
    int (*engineTransfer)(void *, const uint8_t *, uint8_t *, uint32_t);
    void (*engineClose)();
    PanelImage csot, boe;
    const pianotouch::Calibration *calibration;
    int invertY;
};

PanelBus &pianoPanel();
