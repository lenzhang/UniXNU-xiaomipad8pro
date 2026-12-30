// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of level 5's preset source (AudioPreset.c over FatVolume.c, AudioAmps.c's verdict) on a FAT32 image made by mtools the
// way build-esp.py makes the ESP (4096-byte sectors, one per cluster), holding a synthetic container (synthetic_fsm.h: made-up data)
// at EFI/UniXNU/piano-fs19xx.fsm, an empty file and one too big:
//   preset_host --write DIR     writes those three files into DIR (run-audio-host.sh copies them in)
//   preset_host IMAGE           the loader and the verdict on the image
//   preset_host                 the verdict alone (no mtools)
// The verdict also covers the known sets (piano-fwset, firmware/known-sets/README.md) against the fixture tables of
// tests/fixtures/fwsets (run-audio-host.sh generates them into the build dir and compiles PianoFwSets.c in): the os3 default
// refuses the synthetic preset with the same refusal line it prints today, the "test" fixture set pins it and takes it, and the
// owner's own copy of the stock file is accepted by the build's pin with nothing new said.
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioAmps.h"
#include "../AudioPreset.h"
#include "../AudioSha256.h"
#include "PianoFwSets.h"
#include "synthetic_fsm.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

static uint8_t fsm[4096];
static unsigned fsm_bytes;

static int write_file(const char *dir, const char *name, const void *data, size_t n)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    const size_t w = n ? fwrite(data, 1, n, f) : 0;
    return fclose(f) || w != n ? -1 : 0;
}

static FILE *image;
static int image_read(void *context, uint64_t offset, void *to, size_t length)
{
    (void)context;
    return fseeko(image, (off_t)offset, SEEK_SET) || fread(to, 1, length, image) != length ? -1 : 0;
}

// the owner's own copy of the stock file, when it is on this Mac (the same places the kext build looks for it): read and
// checked like level 5 does. Absent (or not the stock bytes): skipped, the verdict alone is still tested by the fixture sets.
static void testStock(void)
{
    static uint8_t stockBuf[AUDIO_PRESET_BYTES];
    const char *root = __FILE__;   // compiled with an absolute path: package/PianoAudio/tests/preset_host.c
    char paths[4][512];
    snprintf(paths[0], sizeof paths[0], "%s", getenv("PIANO_AUDIO_PRESET") ? getenv("PIANO_AUDIO_PRESET") : "");
    snprintf(paths[1], sizeof paths[1], "%.*s/../../../private/audio/fs19xx.fsm", (int)(strrchr(root, '/') - root), root);
    snprintf(paths[2], sizeof paths[2], "%.*s/../../../../xiaomipad-8pro-mainline/firmware/foursemi/piano/fs19xx.fsm",
             (int)(strrchr(root, '/') - root), root);
    snprintf(paths[3], sizeof paths[3], "%s/Downloads/XiaomiPad8Pro-Ubuntu/xiaomipad-8pro-mainline/firmware/foursemi/piano/fs19xx.fsm",
             getenv("HOME") ? getenv("HOME") : "");
    for (unsigned i = 0; i < 4; ++i) {
        if (!paths[i][0]) continue;
        FILE *f = fopen(paths[i], "rb");
        if (!f) continue;
        const size_t got = fread(stockBuf, 1, sizeof stockBuf, f);
        fclose(f);
        if (got != sizeof stockBuf || !audio_preset_is_stock(stockBuf, (uint32_t)got)) continue;
        int fe = -99, stock = -1;
        CHECK(audio_preset_check(stockBuf, (uint32_t)got, 0, &fe, &stock) == AudioPresetOk && fe == FsmOk && stock == 1);
        CHECK(!audio_preset_known_set());   // the stock file is accepted by the build's own pin: the line is today's, unchanged
        printf("preset: the owner's stock file read from %s\n", paths[i]);
        return;
    }
    printf("SKIP preset_host stock file (no copy of the owner's fs19xx.fsm on this Mac)\n");
}

static void testVerdict(void)
{
    int fe = -99, stock = -1;
    // the os3 default (no boot arg): today's verdict on the synthetic preset, today's line, no known-set claim
    piano_fwset_use(0);
    CHECK(piano_fwset_active() && !strcmp(piano_fwset_active()->id, "os3.0.303"));
    CHECK(audio_preset_check(0, 0, 1, &fe, &stock) == AudioPresetMissing);
    CHECK(audio_preset_check(fsm, AUDIO_PRESET_MAX_BYTES + 1, 1, &fe, &stock) == AudioPresetTooBig);
    CHECK(audio_preset_check(fsm, fsm_bytes, 0, &fe, &stock) == AudioPresetNotStock && fe == FsmOk && stock == 0);
    CHECK(!audio_preset_known_set());
    CHECK(audio_preset_check(fsm, fsm_bytes, 1, &fe, &stock) == AudioPresetOk && stock == 0);
    CHECK(!audio_preset_known_set());   // taken because the owner asked, not because a set pins it: nothing said
    uint8_t bad[4096];
    memcpy(bad, fsm, sizeof bad);
    bad[60] ^= 1;
    CHECK(audio_preset_check(bad, fsm_bytes, 1, &fe, &stock) == AudioPresetBadContainer && fe == FsmBadCrc);
    CHECK(audio_preset_check(fsm, fsm_bytes - 1, 1, &fe, &stock) == AudioPresetBadContainer && fe == FsmBadSize);
    // the stock file's identity: its size and digest are pinned; a container of the same size with other bytes is not it
    CHECK(AUDIO_PRESET_BYTES == 4348u && !audio_preset_is_stock(fsm, fsm_bytes));
    static uint8_t same_size[4348];
    CHECK(!audio_preset_is_stock(same_size, sizeof same_size));
    CHECK(strstr(audio_preset_error(AudioPresetNotStock), "piano-audio-preset-any=1") && !strcmp(audio_preset_error(42), "?"));
    // the refusal line level 5 prints (AudioSession.c), as the session's log would carry it: today's text plus the set the
    // preset is not in, which only the refusal line carries so pad1's healthy line is byte-identical
    char line[300];
    snprintf(line, sizeof line, "preset: %u bytes, NOT the stock file; container ok; %s; not in set %s", fsm_bytes,
             audio_preset_error(AudioPresetNotStock), piano_fwset_active()->id);
    CHECK(!strcmp(line, "preset: 364 bytes, NOT the stock file; container ok; not the stock fs19xx.fsm (size or SHA-256 "
                        "differ; piano-audio-preset-any=1 takes it); not in set os3.0.303"));
    // the "test" fixture set pins the synthetic preset (tests/fixtures/fwsets/testset.json): the same bytes are taken
    // without piano-audio-preset-any=1 and the caller's one loud line names the file, its size, its hash and the set
    piano_fwset_use("test");
    CHECK(audio_preset_check(fsm, fsm_bytes, 0, &fe, &stock) == AudioPresetOk && fe == FsmOk && stock == 0 &&
          audio_preset_known_set());
    uint8_t digest[32];
    audio_sha256(fsm, fsm_bytes, digest);
    snprintf(line, sizeof line, "preset: fs19xx.fsm %u B sha256 %02x%02x%02x%02x...: the %s known set", fsm_bytes,
             digest[0], digest[1], digest[2], digest[3], piano_fwset_active()->id);
    CHECK(!strcmp(line, "preset: fs19xx.fsm 364 B sha256 ffbb2510...: the test known set"));
    // back to the default, and a container the set pins but breaks is still refused by the container check, not the set
    piano_fwset_use(0);
    CHECK(audio_preset_check(fsm, fsm_bytes, 0, &fe, &stock) == AudioPresetNotStock && !audio_preset_known_set());
    piano_fwset_use("test");
    CHECK(audio_preset_check(bad, fsm_bytes, 0, &fe, &stock) == AudioPresetBadContainer && !audio_preset_known_set());
    piano_fwset_use("no-such-set");   // an unknown name falls back to the os3 default, never to nothing
    CHECK(audio_preset_check(fsm, fsm_bytes, 0, &fe, &stock) == AudioPresetNotStock);
    piano_fwset_use(0);
    // minor-OTA fs19xx.fsm repinned in KC via PianoFw1: accepted as stock without piano-audio-preset-any=1 while FSM CRC check still guards
    static uint8_t ota_fsm[4096];
    const unsigned ota_bytes = sfsm_build(ota_fsm, sizeof ota_fsm, 1);
    uint8_t ota_sha[32];
    audio_sha256(ota_fsm, ota_bytes, ota_sha);
    CHECK(audio_preset_check(ota_fsm, ota_bytes, 0, &fe, &stock) == AudioPresetNotStock);
    audio_preset_set_pin(ota_bytes, ota_sha);
    CHECK(audio_preset_check(ota_fsm, ota_bytes, 0, &fe, &stock) == AudioPresetOk && fe == FsmOk && stock == 1 &&
          !audio_preset_known_set());
    ota_fsm[60] ^= 1;
    CHECK(audio_preset_check(ota_fsm, ota_bytes, 0, &fe, &stock) == AudioPresetBadContainer && fe == FsmBadCrc);
    audio_preset_set_pin(0, 0);
    ota_fsm[60] ^= 1;
    CHECK(audio_preset_check(ota_fsm, ota_bytes, 0, &fe, &stock) == AudioPresetNotStock);
}

static void testImage(const char *path)
{
    image = fopen(path, "rb");
    CHECK(image);
    CHECK(fseeko(image, 0, SEEK_END) == 0);
    const uint64_t size = (uint64_t)ftello(image);
    static FatVolume v;
    CHECK(fat_mount(&v, size, image_read, 0) == FatOk && v.fat32 && v.sector_bytes == 4096);
    static uint8_t buf[AUDIO_PRESET_MAX_BYTES];
    uint32_t n = 0;
    CHECK(audio_preset_load(&v, AUDIO_PRESET_PATH, buf, sizeof buf, &n) == AP_OK && n == fsm_bytes && !memcmp(buf, fsm, n));
    int fe, stock;
    CHECK(audio_preset_check(buf, n, 0, &fe, &stock) == AudioPresetNotStock && audio_preset_check(buf, n, 1, &fe, &stock) == AudioPresetOk);
    CHECK(audio_preset_load(&v, "efi/unixnu/PIANO-FS19XX.FSM", buf, sizeof buf, &n) == AP_OK && n == fsm_bytes);   // any case
    CHECK(audio_preset_load(&v, "EFI/UniXNU/none.fsm", buf, sizeof buf, &n) == AP_NOT_FOUND && n == 0);
    CHECK(audio_preset_load(&v, "EFI/UniXNU", buf, sizeof buf, &n) == AP_NOT_FOUND);                // a directory
    CHECK(audio_preset_load(&v, "EFI/UniXNU/empty.fsm", buf, sizeof buf, &n) == AP_EMPTY);
    CHECK(audio_preset_load(&v, "EFI/UniXNU/big.fsm", buf, sizeof buf, &n) == AP_TOO_BIG);
    CHECK(audio_preset_load(&v, AUDIO_PRESET_PATH, buf, 100, &n) == AP_TOO_BIG);                    // the caller's buffer
    CHECK(strstr(audio_preset_load_error(AP_NOT_FOUND), "--audio-preset"));
    fclose(image);
}

int main(int argc, char **argv)
{
    fsm_bytes = sfsm_build(fsm, sizeof fsm, 0);
    CHECK(fsm_bytes > 100);
    if (argc == 3 && !strcmp(argv[1], "--write")) {
        static uint8_t big[AUDIO_PRESET_MAX_BYTES + 4096];
        CHECK(!write_file(argv[2], "piano-fs19xx.fsm", fsm, fsm_bytes) && !write_file(argv[2], "empty.fsm", "", 0) &&
              !write_file(argv[2], "big.fsm", big, sizeof big));
        return 0;
    }
    testVerdict();
    testStock();
    if (argc == 2) testImage(argv[1]);
    printf("PASS preset: %u checks%s\n", checks, argc == 2 ? "" : " (no FAT image: the loader not run)");
    return 0;
}
