// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

// What the serial engine needs from the tablet. bus.cpp gives the registers,
// the test gives a model of them.
struct EngineIo {
    uint32_t (*read)(uint64_t address);
    void (*write)(uint64_t address, uint32_t value); // completes before it returns
    void (*delayUs)(unsigned);
    uint64_t (*nowUs)();
    void (*cache)(void *, size_t, bool drop); // write back, and drop the lines too
    uint32_t (*clock)(bool on);               // the engine's rate in Hz, 0 if it cannot run
    bool (*clockOn)();
};

// 0: the engine is ready for the pins. Otherwise the step that refused it, with
// everything put back: 1 clocks, 2 engine, 3 SMMU plan, 4 SMMU, 5 setup,
// 6 loopback, 7 rate.
enum EngineStep : unsigned {
    EngineReady, EngineClocks, EngineState, EnginePlan, EngineStream, EngineSetup, EngineLoopback, EngineRate
};
unsigned engineOpen(const EngineIo &io);
int engineTransfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t length);
void engineClose();
