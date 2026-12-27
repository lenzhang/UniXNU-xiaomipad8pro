// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the Piano SE2 register model. Record command boundaries and simulate
// the shifter remaining active after DMA has consumed the offset and dummy.
#define main geni_register_tests
#include "geni_spi_host.c"
#undef main

static unsigned commands, active_polls, busy;
static uint32_t command[2];
static uint8_t prefix[2];

static uint32_t status(void *ctx, uint32_t reg) {
    if (commands == 1 && reg == SE_GENI_STATUS && active_polls++ < busy) return GENI_STATUS_M_ACTIVE;
    return se_rd(ctx, reg);
}

static void record(void *ctx, uint32_t reg, uint32_t value) {
    struct sim *m = ctx;
    if (reg == SE_GENI_M_CMD0) {
        CHECK(commands < 2);
        if (commands) {
            CHECK(active_polls > busy && m->seen_n == 2);
            memcpy(prefix, m->seen_tx, 2);
        }
        command[commands++] = value;
    }
    se_wr(ctx, reg, value);
}

int main(void) {
    for (int dma = 0; dma <= 1; ++dma) {
        struct sim m;
        struct geni_spi s;
        uint8_t dt[8192], dr[8192], rx[5448], tx[] = {0x35, 0};
        make(&m, &s);
        s.use_dma = dma;
        s.dma = (struct geni_dma){0, clean, clean_inval, inval, dt, dr, (uintptr_t)dt, (uintptr_t)dr, sizeof dt};
        CHECK(!geni_spi_init(&s) && !geni_spi_set_clock(&s, 9600000, 19200000, 0));
        s.se.rd = status;
        s.se.wr = record;
        commands = active_polls = 0;
        busy = 2;
        CHECK(!geni_spi_write_read(&s, tx, sizeof tx, rx, sizeof rx));
        CHECK(commands == 2 && !memcmp(prefix, tx, 2));
        CHECK(command[0] == ((GENI_M_CMD_TX_ONLY << GENI_M_OPCODE_SHIFT) | GENI_M_PARAM_FRAGMENTATION));
        CHECK(command[1] == (GENI_M_CMD_RX_ONLY << GENI_M_OPCODE_SHIFT));
        CHECK(!m.seen_n);
        for (size_t i = 0; i < sizeof rx; ++i) CHECK(rx[i] == slave(0, i));
        commands = active_polls = 0;
        busy = s.poll_limit;
        CHECK(geni_spi_write_read(&s, tx, sizeof tx, rx, sizeof rx) == GENI_ERR_TIMEOUT);
        CHECK(commands == 1 && m.writes_cancel == 1);
    }
    puts("PASS: SE2 FIFO and DMA command, CS, RX and stalled TX");
}
