/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoBluetooth level 4: the controller's rampatch and NVM read in place from the tablet's own firmware partition, never from this
 * repository. `bluetooth_a` (else `bluetooth_b`) is a populated FAT prefix read through NativeUfs, read only; the files are under `image/`
 * (gngbtfw20.mbn, gngbtnv20.bXX by board id, gngbtnv20.bin). The firmware is proprietary and must not be redistributed
 * (docs/drivers/bluetooth.md section 11); nothing of it is logged but names and sizes. */
#ifndef PIANO_BT_FIRMWARE_H
#define PIANO_BT_FIRMWARE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
    PianoBtFwOk = 0,
    PianoBtFwNotReady = -1,   /* NativeUfs has not published the partition yet */
    PianoBtFwNoPartition = -2,
    PianoBtFwNotFat = -3,
    PianoBtFwNotFound = -4,
    PianoBtFwReadError = -5,
    PianoBtFwNoMemory = -6,
    PianoBtFwRange = -7,
};

/* The level 4 diagnostic can fall back to a UART survey. The live transport
 * needs the controller, even if storage publishes after the survey deadline. */
static inline int piano_bt_firmware_retry(int rc, int transport, unsigned attempts)
{
    return rc == PianoBtFwNotReady && (transport || attempts < 30);
}

static inline const char *piano_bt_firmware_error(int rc)
{
    switch (rc) {
    case PianoBtFwOk: return "ok";
    case PianoBtFwNotReady: return "NativeUfs has not published bluetooth_a/bluetooth_b";
    case PianoBtFwNoPartition: return "no mounted firmware partition";
    case PianoBtFwNotFat: return "invalid FAT metadata or missing physical prefix";
    case PianoBtFwNotFound: return "file not found";
    case PianoBtFwReadError: return "firmware partition read failed";
    case PianoBtFwNoMemory: return "firmware reader allocation failed";
    case PianoBtFwRange: return "firmware range outside file";
    default: return "unknown firmware error";
    }
}

/* Mounts the firmware partition (idempotent). `partition` gets the name that worked (a static string). */
int piano_bt_firmware_open(const char **partition);
/* The size of a firmware file. */
int piano_bt_firmware_stat(const char *name, uint32_t *bytes);
/* `length` bytes of it at `offset`, straight into `to`. */
int piano_bt_firmware_read(const char *name, uint64_t offset, void *to, size_t length);
/* Drops the mount and its one-block cache (level 4 is over). */
void piano_bt_firmware_close(void);

#ifdef __cplusplus
}
#endif
#endif
