/* SPDX-License-Identifier: GPL-2.0-or-later */
/* spk-own.bin: the speakers' tuning and calibration of the tablet the system runs on (W-537, docs/drivers/audio.md section 12.2).
 *
 * A published kext has no pin of them: both differ from what any build could know. The installer reads them from the tablet's own HyperOS
 * (tooling/installer/speaker_tuning.py) and writes this one file, so the tuning and the Re25 that belong together also arrive together.
 * The file's own digest tells damage, its mark tells another tablet's file; what is inside is checked by spk_params_parse,
 * spk_re25_parse and spk_mip_parse, as the files of a private build are. Little endian:
 *   u8 magic[8] "PSPKOWN1"; u32 bytes of spk-prot.bin; u32 bytes of spk-re25.bin (16); u32 bytes of spk-dolby.bin (0: none); u32 0;
 *   u8 tablet[16], the first half of SHA-256("piano-speaker-1:" + the bootloader's serial number in lower case);
 *   the three files one after the other, each a multiple of 4 bytes; u8 digest[32], SHA-256 of everything before it. */
#ifndef PIANO_AUDIO_SPK_OWN_H
#define PIANO_AUDIO_SPK_OWN_H
#include "AudioSha256.h"
#include "AudioSpkProt.h"

#define SPK_OWN_PATH "PianoAudio/spk-own.bin"    /* below PIANO_FW_DIR */
#define SPK_OWN_HEADER 40u
#define SPK_OWN_DIGEST 32u
#define SPK_OWN_MAX (256u << 10)
#define SPK_OWN_SERIAL_MAX 32u

typedef struct {
    const uint8_t *params, *re25, *dolby;        /* into the file; dolby null: it has none */
    uint32_t params_bytes, re25_bytes, dolby_bytes;
} SpkOwn;

static inline uint32_t spk_own_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The mark of the tablet with this serial number; 0 when there is none to go by (length 0, or longer than any). */
static inline int spk_own_mark(const char *serial, uint32_t length, uint8_t mark[16])
{
    static const char name[] = "piano-speaker-1:";
    uint8_t text[sizeof name - 1 + SPK_OWN_SERIAL_MAX], digest[32];
    uint32_t n = 0;
    while (n < length && serial[n]) ++n;
    if (!n || n > SPK_OWN_SERIAL_MAX) return 0;
    for (uint32_t i = 0; i < sizeof name - 1; ++i) text[i] = (uint8_t)name[i];
    for (uint32_t i = 0; i < n; ++i)
        text[sizeof name - 1 + i] = (uint8_t)(serial[i] >= 'A' && serial[i] <= 'Z' ? serial[i] + 32 : serial[i]);
    audio_sha256(text, (uint32_t)(sizeof name - 1) + n, digest);
    for (unsigned i = 0; i < 16; ++i) mark[i] = digest[i];
    return 1;
}

/* 0, or -1 with *why (a static string) and *o empty. MARK null: the tablet names no serial number, so the file's mark is not compared. */
static inline int spk_own_parse(SpkOwn *o, const uint8_t *file, uint32_t bytes, const uint8_t *mark, const char **why)
{
    static const char magic[] = "PSPKOWN1";
    uint8_t digest[32], differ = 0;
    const SpkOwn none = {0, 0, 0, 0, 0, 0};
    *o = none;
    *why = "this tablet's speaker file is damaged";
    if (!file || bytes < SPK_OWN_HEADER + SPK_OWN_DIGEST || bytes > SPK_OWN_MAX) return -1;
    const uint32_t body = bytes - SPK_OWN_DIGEST;
    audio_sha256(file, body, digest);
    for (unsigned i = 0; i < 32; ++i) differ |= (uint8_t)(digest[i] ^ file[body + i]);
    if (differ) return -1;
    *why = "this tablet's speaker file has another form";
    for (unsigned i = 0; i < 8; ++i) differ |= (uint8_t)(file[i] ^ (uint8_t)magic[i]);
    const uint32_t params = spk_own_le32(file + 8), re25 = spk_own_le32(file + 12), dolby = spk_own_le32(file + 16);
    if (differ || spk_own_le32(file + 20) || !params || re25 != SPK_RE25_FILE_BYTES || ((params | dolby) & 3u)) return -1;
    if (params > body || dolby > body || SPK_OWN_HEADER + params + re25 + dolby != body) return -1;
    if (mark) {
        for (unsigned i = 0; i < 16; ++i) differ |= (uint8_t)(mark[i] ^ file[24 + i]);
        *why = "the speaker file is another tablet's";
        if (differ) return -1;
    }
    o->params = file + SPK_OWN_HEADER;
    o->params_bytes = params;
    o->re25 = o->params + params;
    o->re25_bytes = re25;
    if (dolby) {
        o->dolby = o->re25 + re25;
        o->dolby_bytes = dolby;
    }
    *why = 0;
    return 0;
}
#endif
