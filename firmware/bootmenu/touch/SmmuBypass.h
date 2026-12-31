// SPDX-License-Identifier: BSD-2-Clause-Patent
// Modelled on UniXNU-sm8750-common kits/Sm8750Platform/SmmuTakeover.h: ARM
// SMMUv2 registers, a bypass context bank with 64-bit addresses, the bounded
// TLB sync with a non-zero value. New here: every write is undone.
#pragma once
#include <stdint.h>

// One stream of the apps SMMU through a bank with translation off, for as
// long as the menu reads the panel. Read and write take offsets from the SMMU.
struct SmmuBypass {
    enum : uint32_t { Valid = 1u << 31, Translate = 1u, Va64 = 1u, Stage1 = 0x10000u };
    unsigned pages = 0, slot = ~0u, bank = ~0u;
    uint32_t smr = 0, s2cr = 0, sctlr = 0, cbar = 0, cba2r = 0;
    bool set = false;

    uint32_t sctlrAt() const { return (pages + bank) * 4096; }
    uint32_t cbarAt() const { return 0x1000 + 4 * bank; }
    uint32_t cba2rAt() const { return 0x1800 + 4 * bank; }
    uint32_t smrAt(unsigned i) const { return 0x800 + 4 * i; }
    uint32_t s2crAt(unsigned i) const { return 0xc00 + 4 * i; }

    // Reads only. True with slot and bank, or with no slot when the stream
    // already passes untranslated and nothing has to be written.
    template <class Read>
    bool plan(uint16_t stream, uint32_t window, Read rd)
    {
        *this = {};
        const uint32_t idr0 = rd(0x20), idr1 = rd(0x24), idr2 = rd(0x28);
        unsigned groups = idr0 & 255;
        const unsigned banks = idr1 & 255;
        pages = 1u << (((idr1 >> 28) & 7) + 1);
        if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (idr1 >> 31) || !groups || banks < 2 ||
            banks > 128 || pages > 128 || (pages + banks) * 4096 > window)
            return false;
        if (groups > 128) groups = 128; // Qualcomm: the ones above are not architectural
        uint64_t used[2] = {};
        for (unsigned i = 0; i < groups; ++i) {
            const uint32_t match = rd(smrAt(i));
            if (!(match & Valid)) {
                if (slot == ~0u) slot = i;
                continue;
            }
            const uint32_t to = rd(s2crAt(i)), type = (to >> 16) & 3, b = to & 127;
            if (!type) used[b / 64] |= 1ull << (b % 64);
            if ((match ^ stream) & 0x7fff & ~(match >> 16)) continue;
            // Someone mapped this stream. Use it as it is or not at all.
            slot = ~0u;
            return type == 1 || (!type && b < banks && !(rd((pages + b) * 4096) & Translate) &&
                                 (rd(0x1800 + 4 * b) & Va64));
        }
        if (slot == ~0u) return false;
        for (unsigned b = banks - 1; b-- > 0;) {
            if (((used[b / 64] >> (b % 64)) & 1) || (rd((pages + b) * 4096) & Translate)) continue;
            bank = b;
            return true;
        }
        return false;
    }

    template <class Read, class Write, class Expired>
    static bool sync(Read rd, Write wr, Expired expired)
    {
        wr(0x68, ~0u); // TLBIALLNSNH
        wr(0x70, ~0u); // sTLBGSYNC
        while (rd(0x74) & 1)
            if (expired()) return false;
        return true;
    }

    template <class Read, class Write, class Expired>
    bool apply(uint16_t stream, Read rd, Write wr, Expired expired)
    {
        if (slot == ~0u) return true;
        smr = rd(smrAt(slot));
        s2cr = rd(s2crAt(slot));
        sctlr = rd(sctlrAt());
        cbar = rd(cbarAt());
        cba2r = rd(cba2rAt());
        set = true;
        wr(sctlrAt(), 0);
        wr(cba2rAt(), Va64);
        wr(cbarAt(), Stage1);
        if ((rd(sctlrAt()) & Translate) || rd(cba2rAt()) != Va64 || rd(cbarAt()) != Stage1) return false;
        wr(s2crAt(slot), bank);
        if ((rd(s2crAt(slot)) & 0x300ff) != bank) return false;
        wr(smrAt(slot), Valid | stream);
        return rd(smrAt(slot)) == (Valid | stream) && sync(rd, wr, expired);
    }

    // The match goes first: from there on the engine cannot reach memory.
    template <class Read, class Write, class Expired>
    void undo(Read rd, Write wr, Expired expired)
    {
        if (!set) return;
        set = false;
        wr(smrAt(slot), smr);
        wr(s2crAt(slot), s2cr);
        (void)sync(rd, wr, expired);
        wr(cbarAt(), cbar);
        wr(cba2rAt(), cba2r);
        wr(sctlrAt(), sctlr);
    }
};
