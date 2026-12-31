// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// UniXNULog and /chosen/piano-menu (UniXNULib patches 0017 and 0019, DarwinBoot patch 0017) consume one summary after the picker has released the bus.
// No coordinates, firmware contents or calibration data. Of the first report that could not be used, the length and two headers.
struct panel_summary {
    const char *phase;
    uint32_t setup_ms, reads, decoded, bad_checksum, contacts;
    uint32_t torn;      // of the bad checksums: reports renewed while they were read, and used all the same
    uint32_t read_us;   // the longest read of a report
    uint32_t bad_bytes; // the first unusable report: bytes read, its first 8, and the first 8 of the packet in it
    uint8_t bad_report[8], bad_packet[8];
};
extern struct panel_summary piano_panel_summary;

enum panel_contact { PANEL_UP, PANEL_DOWN, PANEL_CONFLICT };
struct panel_sample {
    uint32_t x, y;
    enum panel_contact contact;
};

enum panel_result { PANEL_FAILED, PANEL_WAIT, PANEL_MORE, PANEL_CHANGED };

int panel_open(int portrait, int resume, uint32_t *max_x, uint32_t *max_y);
enum panel_result panel_step(uint64_t now_ms, struct panel_sample *sample, unsigned *wait_ms);
void panel_close(void);

#ifdef __cplusplus
}
#endif
