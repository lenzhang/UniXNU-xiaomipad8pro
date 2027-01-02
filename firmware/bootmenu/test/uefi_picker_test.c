/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "uefi_picker_glue.h"
#include "uefi_picker_disk_detect.h"
#include "uefi_picker_record.h"
#include "pogo_uefi_kb.h"
#include "piano_gh_wdt.h"

#include <Guid/FileSystemInfo.h>
#include <Guid/FileInfo.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 320, H = 232, STRIDE = 332, GUARD = 16, MS = 1000000 };
enum { UP = 1, DOWN, RIGHT, LEFT, ESC = 0x17, VOLUME_UP = 0x80, VOLUME_DOWN };

struct scheduled_key {
    unsigned ms;
    EFI_INPUT_KEY key;
};

static const struct scheduled_key *keys;
static size_t key_count, key_index;
static uint64_t clock_ns;
static unsigned stalls, stall_delay_ms, pings;
static bool at_callback;
static unsigned pointer_cases;

static EFI_TPL enter_callback(EFI_TPL tpl)
{
    assert(!at_callback && tpl == TPL_CALLBACK);
    at_callback = true;
    return 4;
}

static void leave_callback(EFI_TPL tpl)
{
    assert(at_callback && tpl == 4);
    at_callback = false;
}
static EFI_STATUS input_error, stall_error;

EFI_GUID gEfiSimpleFileSystemProtocolGuid;
EFI_GUID gEfiFileInfoGuid;
EFI_GUID gEfiFileSystemInfoGuid;
EFI_GUID gEfiPartitionInfoProtocolGuid;
static const CHAR16 kernel[] = u"\\EFI\\UniXNU\\Payloads\\kernel";
static const CHAR16 tree[] = u"\\EFI\\UniXNU\\Payloads\\kernel.adt";
static const CHAR16 grub[] = u"\\EFI\\ubuntu\\grubaa64.efi";
static const CHAR16 shim[] = u"\\EFI\\ubuntu\\shimaa64.efi";
static const CHAR16 bootmgfw[] = u"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
enum { KERNEL = 1, ADT = 2, GRUB = 4, DIRECTORY = 8, EMPTY = 16, SHIM = 32, BOOTMGFW = 64 };
static const CHAR16 label_esp[] = u"ESP", label_data[] = u"DATA", label_mbr[] = u"esp-mbr";
struct mock_volume {
    EFI_PARTITION_INFO_PROTOCOL partition;
    unsigned files;
    const CHAR16 *label;
};
static struct mock_volume config_esp, secondary_esp, data_partition, mbr_esp;
static EFI_HANDLE volumes[] = {&data_partition, &mbr_esp, &secondary_esp, &config_esp};
static unsigned files_on_disk, closes, handle_buffer_releases;
static const CHAR16 *label_on_disk;
static EFI_STATUS locate_status;
static EFI_FILE_PROTOCOL root, file;
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;

static int path_equal(const CHAR16 *path, const CHAR16 *expected, size_t bytes)
{
    size_t length = 0;
    while (path[length])
        ++length;
    return (length + 1) * sizeof *path == bytes && memcmp(path, expected, bytes) == 0;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **out, CHAR16 *path,
                            UINT64 mode, UINT64 attrs)
{
    assert(self == &root && mode == EFI_FILE_MODE_READ && attrs == 0);
    unsigned opened = 0;
    if (path_equal(path, kernel, sizeof kernel))
        opened = KERNEL;
    else if (path_equal(path, tree, sizeof tree))
        opened = ADT;
    else if (path_equal(path, grub, sizeof grub))
        opened = GRUB;
    else if (path_equal(path, shim, sizeof shim))
        opened = SHIM;
    else if (path_equal(path, bootmgfw, sizeof bootmgfw))
        opened = BOOTMGFW;
    if (!(opened & files_on_disk))
        return EFI_NOT_FOUND;
    *out = &file;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *self)
{
    assert(self == &root || self == &file);
    ++closes;
    return EFI_SUCCESS;
}

static EFI_STATUS file_info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buffer)
{
    assert(self == &file && guid == &gEfiFileInfoGuid && *size >= sizeof(EFI_FILE_INFO));
    EFI_FILE_INFO *info = buffer;
    info->Attribute = files_on_disk & DIRECTORY ? EFI_FILE_DIRECTORY : 0;
    info->FileSize = files_on_disk & EMPTY ? 0 : 4096;
    *size = sizeof *info;
    return EFI_SUCCESS;
}

static size_t label_length(const CHAR16 *label)
{
    size_t length = 0;
    while (label[length])
        ++length;
    return length;
}

static EFI_STATUS root_info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buffer)
{
    assert(self == &root && guid == &gEfiFileSystemInfoGuid);
    if (!label_on_disk)
        return EFI_DEVICE_ERROR; /* A volume whose label cannot be read. */
    EFI_FILE_SYSTEM_INFO *info = buffer;
    for (size_t i = 0; i <= label_length(label_on_disk); ++i)
        info->VolumeLabel[i] = label_on_disk[i];
    *size = SIZE_OF_EFI_FILE_SYSTEM_INFO + (label_length(label_on_disk) + 1) * sizeof(CHAR16);
    return EFI_SUCCESS;
}

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self, EFI_FILE_PROTOCOL **out)
{
    assert(self == &fs);
    *out = &root;
    return EFI_SUCCESS;
}

static EFI_STATUS handle_protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out)
{
    for (size_t i = 0; i < sizeof volumes / sizeof volumes[0]; ++i) {
        if (handle != volumes[i])
            continue;
        struct mock_volume *volume = handle;
        if (guid == &gEfiPartitionInfoProtocolGuid) {
            *out = &volume->partition;
        } else {
            assert(guid == &gEfiSimpleFileSystemProtocolGuid);
            files_on_disk = volume->files;
            label_on_disk = volume->label;
            *out = &fs;
        }
        return EFI_SUCCESS;
    }
    return EFI_NOT_FOUND;
}

static EFI_STATUS locate_handles(EFI_LOCATE_SEARCH_TYPE search, EFI_GUID *guid, void *key,
                                 UINTN *count, EFI_HANDLE **handles)
{
    assert(search == ByProtocol && guid == &gEfiSimpleFileSystemProtocolGuid && !key);
    if (locate_status != EFI_SUCCESS)
        return locate_status;
    *handles = volumes;
    *count = sizeof volumes / sizeof volumes[0];
    return EFI_SUCCESS;
}

static EFI_STATUS free_pool(void *buffer)
{
    assert(buffer == volumes);
    ++handle_buffer_releases;
    return EFI_SUCCESS;
}

static EFI_FILE_PROTOCOL root = {.Open = open_file, .Close = close_file, .GetInfo = root_info};
static EFI_FILE_PROTOCOL file = {.Close = close_file, .GetInfo = file_info};
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs = {open_volume};

static EFI_STATUS read_key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input, EFI_INPUT_KEY *key)
{
    assert(input == gST->ConIn);
    if (input_error)
        return input_error;
    if (key_index == key_count || clock_ns < (uint64_t)keys[key_index].ms * MS)
        return EFI_NOT_READY;

    *key = keys[key_index++].key;
    return EFI_SUCCESS;
}

static EFI_STATUS stall(UINTN us)
{
    assert(us == 10000 && !at_callback && pings == stalls + 1);
    assert(++stalls < 1500);
    clock_ns += us * 1000 + (uint64_t)stall_delay_ms * MS;
    return stall_error;
}

UINT64 GetPerformanceCounter(void) { return clock_ns; }
UINT64 GetTimeInNanoSecond(UINT64 ticks) { return ticks; }

struct sample {
    unsigned ms;
    uint64_t x, y;
    unsigned buttons;
};

static struct {
    EFI_ABSOLUTE_POINTER_PROTOCOL protocol;
    EFI_ABSOLUTE_POINTER_MODE mode;
    const struct sample *samples;
    unsigned count, next, lookups, checks;
    unsigned init_ms, unplug_ms, read_delay_ms, second_finger_ms;
    bool unplug_on_release, axes_change;
    EFI_STATUS check_error, read_error;
} touch;

static EFI_STATUS pointer_check(EFI_EVENT event)
{
    assert(!at_callback && event == &touch);
    ++touch.checks;
    if (touch.check_error)
        return touch.check_error;
    if (touch.next && clock_ns == 100 * MS) {
        if (touch.unplug_on_release)
            touch.unplug_ms = 100;
        if (touch.axes_change)
            ++touch.mode.AbsoluteMaxX;
    }
    return touch.next < touch.count && clock_ns >= touch.samples[touch.next].ms * (uint64_t)MS
        ? EFI_SUCCESS : EFI_NOT_READY;
}

static EFI_STATUS pointer_read(EFI_ABSOLUTE_POINTER_PROTOCOL *self, EFI_ABSOLUTE_POINTER_STATE *out)
{
    assert(!at_callback && self == &touch.protocol && touch.next < touch.count);
    assert(!touch.unplug_ms || clock_ns < (uint64_t)touch.unplug_ms * MS);
    if (touch.next) {
        /* AbsolutePointer cannot encode a second contact. This provider
         * reports an ambiguous read instead of collapsing it to one tap. */
        if (touch.second_finger_ms && clock_ns >= (uint64_t)touch.second_finger_ms * MS)
            return EFI_DEVICE_ERROR;
        if (touch.read_error)
            return touch.read_error;
        clock_ns += (uint64_t)touch.read_delay_ms * MS;
    }
    const struct sample *s = &touch.samples[touch.next++];
    assert(clock_ns >= (uint64_t)s->ms * MS);
    *out = (EFI_ABSOLUTE_POINTER_STATE){s->x, s->y, 0, s->buttons};
    return EFI_SUCCESS;
}

static EFI_STATUS pointer_locate(EFI_GUID *guid, void *registration, void **out)
{
    static const EFI_GUID expected_guid = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID;
    assert(!registration && !memcmp(guid, &expected_guid, sizeof *guid));
    assert(!at_callback);
    if (++touch.lookups == 1)
        clock_ns += (uint64_t)touch.init_ms * MS;
    if (!touch.samples || (touch.unplug_ms && clock_ns >= (uint64_t)touch.unplug_ms * MS))
        return EFI_NOT_FOUND;
    *out = &touch.protocol;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_TEXT_INPUT_PROTOCOL input = {read_key};
static EFI_SYSTEM_TABLE system_table = {&input};
static EFI_BOOT_SERVICES boot_services = {
    .RaiseTPL = enter_callback,
    .RestoreTPL = leave_callback,
    .Stall = stall,
    .LocateProtocol = pointer_locate,
    .CheckEvent = pointer_check,
    .HandleProtocol = handle_protocol,
    .LocateHandleBuffer = locate_handles,
    .FreePool = free_pool
};
EFI_SYSTEM_TABLE *gST = &system_table;
EFI_BOOT_SERVICES *gBS = &boot_services;

static uint8_t pixels[GUARD + STRIDE * H * 4 + GUARD];
static uint8_t expected[STRIDE * H * 4];
static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {W, H, PixelBlueGreenRedReserved8BitPerColor, STRIDE};
static EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, 0, sizeof expected};
static EFI_GRAPHICS_OUTPUT_PROTOCOL gop = {&mode};

static void setup(const struct scheduled_key *sequence, size_t count)
{
    uefi_picker_set_idle(15, 0);
    uefi_picker_set_notice(PICKER_NOTICE_NONE);
    for (unsigned i = 0; i < PICKER_VERSIONS; ++i)
        uefi_picker_set_version((enum picker_version)i, NULL);
    memset(&touch, 0, sizeof touch);
    touch.mode.AbsoluteMaxX = W - 1;
    touch.mode.AbsoluteMaxY = H - 1;
    touch.protocol = (EFI_ABSOLUTE_POINTER_PROTOCOL){
        .GetState = pointer_read, .Mode = &touch.mode, .WaitForInput = &touch
    };
    keys = sequence;
    key_count = count;
    key_index = 0;
    clock_ns = 0;
    assert(!at_callback);
    pings = stalls = 0;
    stall_delay_ms = 0;
    input_error = EFI_SUCCESS;
    stall_error = EFI_SUCCESS;
    mode.FrameBufferBase = (uintptr_t)(pixels + GUARD);
    memset(pixels, 0xa5, sizeof pixels);
    memset(expected, 0xa5, sizeof expected);
}

static void verify_frame(const struct picker_state *state)
{
    struct picker_surface surface = {expected, sizeof expected, STRIDE * 4, W, H};
    assert(picker_render(&surface, state, NULL));
    assert(memcmp(pixels + GUARD, expected, sizeof expected) == 0);
    for (unsigned i = 0; i < GUARD; ++i) {
        assert(pixels[i] == 0xa5);
        assert(pixels[GUARD + sizeof expected + i] == 0xa5);
    }
}

static void countdown_test(void)
{
    static const struct scheduled_key noise[] = {{40, {0, 'x'}}};
    enum picker_action action;
    setup(noise, sizeof noise / sizeof noise[0]);
    stall_delay_ms = 15; /* Simulate a slower host; elapsed time includes more than Stall. */
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 100, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && stalls == 4 && key_index == 1);
    struct picker_state state;
    picker_init(&state, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 100);
    assert(picker_handle(&state, PICKER_TICK, 50) == PICKER_NO_ACTION);
    verify_frame(&state);

    static const struct scheduled_key at_deadline[] = {{100, {RIGHT, 0}}, {110, {0, '\r'}}};
    setup(at_deadline, sizeof at_deadline / sizeof at_deadline[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 100, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && key_index == 2);
}

static void digit_test(void)
{
    enum { WIDTH = 1600, HEIGHT = 1068, BYTES = WIDTH * HEIGHT * 4 };
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION digit_info = {WIDTH, HEIGHT, PixelBlueGreenRedReserved8BitPerColor, WIDTH};
    static const struct scheduled_key confirm[] = {{0, {0, '\r'}}};
    uint8_t *frame = malloc(BYTES);
    assert(frame);
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE digit_mode = {&digit_info, (uintptr_t)frame, BYTES};
    EFI_GRAPHICS_OUTPUT_PROTOCOL digit_gop = {&digit_mode};
    uint32_t signatures[9];
    for (unsigned i = 0; i < 9; ++i) {
        enum picker_action action;
        setup(confirm, 1);
        assert(uefi_picker_run(&digit_gop, PICKER_ANDROID, PICKER_AVAIL_ANDROID, 0,
                               1000 * (i + 1) - 300, &action) == EFI_SUCCESS);
        assert(action == PICKER_BOOT_ANDROID);
        uint32_t signature = 2166136261u;
        unsigned ink = 0;
        for (unsigned y = 694; y < 720; ++y) {
            for (unsigned x = 716; x < 884; ++x) {
                uint8_t shade = frame[(y * WIDTH + x) * 4];
                if (shade) {
                    assert(x >= 795 && x < 805 && y >= 701 && y < 716);
                    ++ink;
                }
                signature = (signature ^ shade) * 16777619u;
            }
        }
        assert(ink > 10);
        for (unsigned prev = 0; prev < i; ++prev)
            assert(signatures[prev] != signature);
        signatures[i] = signature;
    }
    free(frame);
}

static void setup_volume(struct mock_volume *volume, unsigned type, unsigned system,
                         unsigned files, const CHAR16 *label)
{
    memset(volume, 0, sizeof *volume);
    volume->partition.Type = type;
    volume->partition.System = system;
    volume->files = files;
    volume->label = label;
}

static void probe_tests(void)
{
    setup_volume(&config_esp, PARTITION_TYPE_GPT, 1, KERNEL, label_esp);
    assert(!uefi_picker_has_macos(&config_esp, kernel) && closes == 3);
    config_esp.files = ADT;
    assert(!uefi_picker_has_macos(&config_esp, kernel) && closes == 4);
    config_esp.files = KERNEL | ADT;
    assert(uefi_picker_has_macos(&config_esp, kernel) && closes == 8);
    assert(!uefi_picker_has_file(&config_esp, grub));
    config_esp.files = GRUB | DIRECTORY;
    assert(!uefi_picker_has_file(&config_esp, grub));
    config_esp.files = GRUB | EMPTY;
    assert(!uefi_picker_has_file(&config_esp, grub));
    config_esp.files = GRUB;
    assert(uefi_picker_has_file(&config_esp, grub));
    assert(!uefi_picker_has_file(&config_esp, NULL));
    assert(!uefi_picker_has_file(&root, grub));

    setup_volume(&secondary_esp, PARTITION_TYPE_GPT, 1, GRUB | SHIM, label_esp);
    setup_volume(&data_partition, PARTITION_TYPE_GPT, 0, GRUB | SHIM, label_data);
    setup_volume(&mbr_esp, PARTITION_TYPE_MBR, 1, GRUB | SHIM, label_mbr);
    config_esp.files = SHIM;
    EFI_HANDLE volume;
    const CHAR16 *loader = uefi_picker_find_ubuntu(&config_esp, &volume);
    assert(loader && path_equal(loader, shim, sizeof shim) && volume == &config_esp);
    config_esp.files = GRUB | EMPTY;
    loader = uefi_picker_find_ubuntu(&config_esp, &volume);
    assert(loader && path_equal(loader, grub, sizeof grub) && volume == &secondary_esp);
    secondary_esp.files = 0;
    assert(!uefi_picker_find_ubuntu(&config_esp, &volume) && !volume);
    assert(handle_buffer_releases == 3);

    locate_status = EFI_NOT_FOUND;
    assert(!uefi_picker_find_ubuntu(&config_esp, &volume) && !volume);
    assert(handle_buffer_releases == 3);
    locate_status = EFI_SUCCESS;
}

static void windows_probe_tests(void)
{
    EFI_HANDLE volume;
    unsigned releases = handle_buffer_releases;

    /* No bootmgfw.efi anywhere: no tile. */
    config_esp.files = SHIM;
    secondary_esp.files = GRUB | SHIM;
    data_partition.files = GRUB | SHIM;
    mbr_esp.files = GRUB | SHIM;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    assert(++releases == handle_buffer_releases);

    /* One non-ESP FAT volume carries it: found without a partition-type
     * requirement (Windows may own a plain FAT ESP or share ours). */
    data_partition.files |= BOOTMGFW;
    const CHAR16 *loader = uefi_picker_find_windows(&config_esp, &volume);
    assert(loader && path_equal(loader, bootmgfw, sizeof bootmgfw) && volume == &data_partition);
    ++releases;

    /* Two volumes with it: the preferred (config) volume wins. */
    config_esp.files |= BOOTMGFW;
    loader = uefi_picker_find_windows(&config_esp, &volume);
    assert(loader && volume == &config_esp);
    ++releases;
    loader = uefi_picker_find_windows(&data_partition, &volume);
    assert(loader && volume == &data_partition);
    ++releases;

    /* A directory or an empty file in the standard tree is no loader. */
    config_esp.files = BOOTMGFW | DIRECTORY;
    secondary_esp.files = 0;
    data_partition.files = 0;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    ++releases;
    config_esp.files = BOOTMGFW | EMPTY;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    ++releases;

    /* No SimpleFileSystem handles at all: no tile. */
    config_esp.files = BOOTMGFW;
    locate_status = EFI_NOT_FOUND;
    assert(!uefi_picker_find_windows(&config_esp, &volume) && !volume);
    assert(releases == handle_buffer_releases);
    locate_status = EFI_SUCCESS;
}

static void volume_match_tests(void)
{
    /* The partition GUID bytes as they sit in the GPT entry (mixed-endian
     * against the canonical 12345678-9abc-def0-0102-030405060708 text). */
    static const UINT8 config_guid[] = {
        0x78, 0x56, 0x34, 0x12, 0xbc, 0x9a, 0xf0, 0xde, 1, 2, 3, 4, 5, 6, 7, 8
    };
    static const UINT8 data_guid[] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 9, 10, 11, 12, 13, 14, 15, 16
    };
    memcpy(&config_esp.partition.Info.Gpt.UniquePartitionGUID, config_guid, sizeof config_guid);
    memcpy(&data_partition.partition.Info.Gpt.UniquePartitionGUID, data_guid, sizeof data_guid);
    config_esp.partition.Type = PARTITION_TYPE_GPT;
    data_partition.partition.Type = PARTITION_TYPE_GPT;
    config_esp.files = BOOTMGFW;
    data_partition.files = BOOTMGFW;

    assert(uefi_picker_volume_match(&config_esp, config_guid, NULL));
    assert(!uefi_picker_volume_match(&config_esp, data_guid, NULL));
    assert(uefi_picker_volume_match(&config_esp, NULL, label_esp));
    assert(uefi_picker_volume_match(&config_esp, NULL, u"esp"));
    assert(uefi_picker_volume_match(&config_esp, NULL, u"Esp"));
    assert(!uefi_picker_volume_match(&config_esp, NULL, u"DATA"));
    assert(!uefi_picker_volume_match(&config_esp, NULL, u"ESPM"));
    /* Specifiers combine conjunctively. */
    assert(uefi_picker_volume_match(&config_esp, config_guid, label_esp));
    assert(!uefi_picker_volume_match(&config_esp, config_guid, label_data));
    assert(!uefi_picker_volume_match(&config_esp, data_guid, label_esp));
    /* Only GPT partitions carry a unique GUID. */
    assert(!uefi_picker_volume_match(&mbr_esp, data_guid, NULL));
    memcpy(&mbr_esp.partition.Info.Gpt.UniquePartitionGUID, config_guid, sizeof config_guid);
    assert(!uefi_picker_volume_match(&mbr_esp, config_guid, NULL));
    /* Refusals: no volume, no specifiers, unreadable labels. */
    assert(!uefi_picker_volume_match(NULL, config_guid, NULL));
    assert(!uefi_picker_volume_match(&config_esp, NULL, NULL));
    config_esp.label = NULL;
    assert(!uefi_picker_volume_match(&config_esp, NULL, label_esp));
    config_esp.label = label_esp;
}

static void subset_tests(void)
{
    static const unsigned centers[][5] = {
        {160}, {128, 192}, {96, 160, 224}, {64, 128, 192, 256}, {32, 96, 160, 224, 288}
    };
    static const struct scheduled_key nav[] = {
        {0, {RIGHT, 0}}, {10, {RIGHT, 0}}, {20, {RIGHT, 0}}, {30, {0, '\r'}}
    };
    static const struct scheduled_key only_options[] = {
        {0, {0, '\r'}}, {10, {ESC, 0}}, {20, {ESC, 0}}
    };
    enum picker_action action;
    for (unsigned mask = 0; mask <= PICKER_AVAIL_ALL; ++mask) {
        enum picker_item last = PICKER_OPTIONS;
        unsigned count = 0;
        for (enum picker_item item = PICKER_MACOS; item < PICKER_OPTIONS; ++item) {
            if (mask & (1u << item)) {
                assert(picker_default_item(item, mask) == item);
                last = item;
                ++count;
            } else {
                assert(picker_default_item(item, mask) == picker_default_item(PICKER_OPTIONS, mask));
            }
        }
        if (count) {
            setup(nav + 4 - count, count);
            assert(uefi_picker_run(&gop, PICKER_OPTIONS, mask, 0, 0, &action) == EFI_SUCCESS);
            assert(action == (enum picker_action)(PICKER_BOOT_MACOS + last));
        } else {
            setup(only_options, sizeof only_options / sizeof only_options[0]);
            uefi_picker_set_idle(1, 0); /* Esc leaves the Options page, never the menu */
            assert(uefi_picker_run(&gop, PICKER_MACOS, 0, 0, 9000, &action) == EFI_TIMEOUT);
            assert(action == PICKER_NO_ACTION && key_index == 3 && clock_ns == 2020ull * MS);
        }
        unsigned painted = 0;
        for (unsigned x = 0; x < W; ++x) {
            unsigned card = 0;
            while (card <= count && abs((int)x - (int)centers[count][card]) > 22)
                ++card;
            for (unsigned y = 90; y < 124; ++y) {
                const uint8_t *pixel = pixels + GUARD + (y * STRIDE + x) * 4;
                if (pixel[0] || pixel[1] || pixel[2]) {
                    assert(card <= count);
                    painted |= 1u << card;
                }
            }
        }
        assert(painted == (1u << (count + 1)) - 1);
    }
}

static void boot_tests(void)
{
    static const struct scheduled_key keyboard[] = {{0, {DOWN, 0}}, {10, {VOLUME_DOWN, 0}}, {20, {0, ' '}}};
    enum picker_action action;
    setup(keyboard, sizeof keyboard / sizeof keyboard[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_UBUNTU);
    struct picker_state state;
    picker_init(&state, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    verify_frame(&state);

    static const struct scheduled_key keypad[] = {{0, {LEFT, 0}}, {10, {RIGHT, 0}}, {20, {0, '\r'}}};
    unsigned options_mask = 1u << PICKER_INSTALL;
    setup(keypad, sizeof keypad / sizeof keypad[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_MACOS, options_mask, 500, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS);
    picker_init(&state, PICKER_MACOS, PICKER_AVAIL_MACOS, options_mask, 0);
    verify_frame(&state);
}

/* The menu a persistent HyperOS default shows: 3 s on HyperOS, then the android action (once Android, restart). One press of
 * a volume key and power start macOS, and any press ends the countdown for good. */
static void android_default_tests(void)
{
    const unsigned both = PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID;
    enum picker_action action;
    setup(NULL, 0);
    assert(uefi_picker_run(&gop, PICKER_ANDROID, both, PICKER_ALL_OPTIONS, 3000, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && clock_ns == 3000ull * MS);
    static const struct scheduled_key to_macos[] = {{2900, {VOLUME_UP, 0}}, {9000, {0, '\r'}}};
    setup(to_macos, 2);
    assert(uefi_picker_run(&gop, PICKER_ANDROID, both, PICKER_ALL_OPTIONS, 3000, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS && key_index == 2 && clock_ns == 9000ull * MS);
    static const struct scheduled_key around[] = {{100, {VOLUME_DOWN, 0}}, {200, {VOLUME_DOWN, 0}}, {300, {0, '\r'}}};
    setup(around, 3); /* the other volume key gets there too: HyperOS, Options, macOS */
    assert(uefi_picker_run(&gop, PICKER_ANDROID, both, PICKER_ALL_OPTIONS, 3000, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS);
    /* no HyperOS entry on the ESP: the first system there is, macOS */
    setup(NULL, 0);
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_MACOS, PICKER_ALL_OPTIONS, 3000, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS);
}

static void windows_tests(void)
{
    static const struct scheduled_key keyboard[] = {
        {0, {DOWN, 0}}, {10, {DOWN, 0}}, {20, {DOWN, 0}}, {30, {0, '\r'}}
    };
    enum picker_action action;
    /* The Windows tile sits between Ubuntu and Options and launches like the
     * other OS tiles, from keys or the volume keys. */
    setup(keyboard, sizeof keyboard / sizeof keyboard[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_WINDOWS);
    struct picker_state state;
    picker_init(&state, PICKER_WINDOWS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    verify_frame(&state);

    static const struct scheduled_key volume[] = {
        {0, {VOLUME_DOWN, 0}}, {10, {VOLUME_DOWN, 0}}, {20, {VOLUME_DOWN, 0}}, {30, {0, '\r'}}
    };
    setup(volume, sizeof volume / sizeof volume[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_WINDOWS);

    /* Without detection there is no tile: the same two DOWNs land on Ubuntu
     * and the countdown, layout and launch behavior are exactly today's. */
    static const struct scheduled_key four_tile[] = {{0, {DOWN, 0}}, {10, {DOWN, 0}}, {20, {0, '\r'}}};
    setup(four_tile, sizeof four_tile / sizeof four_tile[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL & ~PICKER_AVAIL_WINDOWS,
                           PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_UBUNTU && key_index == 3);
}

static void options_tests(void)
{
    static const struct scheduled_key options[] = {
        {0, {UP, 0}}, {10, {0, '\r'}}, {20, {0, '\r'}},
        {510, {0, '\r'}}, {530, {0, '\r'}}, {1150, {0, '\r'}}
    };
    enum picker_action action;
    setup(options, sizeof options / sizeof options[0]);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_INSTALL && key_index == 6);

    struct picker_state state;
    picker_init(&state, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    picker_handle(&state, PICKER_PREVIOUS, 0);
    picker_handle(&state, PICKER_CONFIRM, 0);
    verify_frame(&state);

    for (unsigned steps = 1; steps <= 3; ++steps) {
        struct scheduled_key nav[] = {
            {0, {VOLUME_UP, 0}}, {10, {0, '\r'}}, {20, {RIGHT, 0}},
            {30, {RIGHT, 0}}, {40, {RIGHT, 0}}, {50, {0, '\r'}}
        };
        nav[steps + 2] = nav[5];
        setup(nav, steps + 3);
        assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
        assert(action == (enum picker_action)(PICKER_INSTALL + steps));
    }

    static const struct scheduled_key back[] = {
        {0, {LEFT, 0}}, {10, {0, '\r'}}, {20, {ESC, 0}}, {30, {ESC, 0}}
    };
    setup(back, sizeof back / sizeof back[0]);
    uefi_picker_set_idle(1, 0);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 3000, &action) == EFI_TIMEOUT);
    assert(action == PICKER_NO_ACTION && key_index == 4);
    picker_init(&state, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    picker_handle(&state, PICKER_PREVIOUS, 0);
    verify_frame(&state);
}

/* Nobody at the tablet: from any page the menu goes back to how it opened, counts down and starts that, in the time the
 * caller gave it. It never ends in anything else. */
static void idle_tests(void)
{
    enum picker_action action;
    setup(NULL, 0);
    stall_delay_ms = 10;
    uefi_picker_set_idle(15, 3000);
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && clock_ns == 18000ull * MS && pings == 900 && stalls == 900);

    static const struct scheduled_key wander[] = {
        {100, {UP, 0}}, {200, {UP, 0}}, {300, {0, '\r'}}, {900, {RIGHT, 0}}
    }; /* the Options page, with Fastboot selected */
    setup(wander, 4);
    uefi_picker_set_idle(1, 3000);
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 9000, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && key_index == 4 && clock_ns == 4900ull * MS);

    /* macOS is paused: the page opens on Install or Repair, and comes back to it. */
    static const struct scheduled_key away[] = {{100, {ESC, 0}}};
    for (unsigned keyed = 0; keyed <= 1; ++keyed) {
        setup(away, keyed);
        uefi_picker_set_idle(1, 3000);
        uefi_picker_set_notice(PICKER_NOTICE_MACOS_INSTALL);
        assert(uefi_picker_run(&gop, PICKER_INSTALLER, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
        assert(action == PICKER_INSTALL && clock_ns == (4000ull + 100 * keyed) * MS);
    }

    /* A key in the second countdown stops it like the first. */
    static const struct scheduled_key again[] = {{1500, {RIGHT, 0}}, {1900, {0, '\r'}}};
    setup(again, 2);
    uefi_picker_set_idle(1, 3000);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && key_index == 2 && clock_ns == 1900ull * MS);

    /* Nothing that starts by itself: twice the wait, then the caller's last resort. */
    setup(NULL, 0);
    uefi_picker_set_idle(5, 0);
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_TIMEOUT);
    assert(action == PICKER_NO_ACTION && clock_ns == 10000ull * MS);
}

/* The version an entry's path names is on the screen; a path without one shows nothing, and nothing of the last one stays. */
static void version_tests(void)
{
    static const struct scheduled_key confirm[] = {{100, {0, '\r'}}};
    static const struct { const char *path, *version; } paths[] = {
        /* the installer's (tooling/installer/assembly.py), the marks with and without a letter */
        {"\\EFI\\UniXNU\\Payloads\\v-1.3.12-0a1b2c3d\\kernel.macho", "1.3.12"},
        {"EFI/UniXNU/Payloads/v-1.3.11-01234567/kernel.macho", "1.3.11"}, {"Payloads/v-1.3.12-rc1-89abcdef/kernel.macho", "1.3.12-rc1"},
        {"EFI/UniXNU/Payloads/k273/kernel.macho", NULL}, {"EFI/UniXNU/Payloads/maint-0a1b2c3d4e5f/Image", NULL}, {"v-1.3.12-0a1b2c3d", NULL},
        {"EFI/UniXNU/Payloads/v-1.3.12/kernel.macho", "1.3.12"}, {"\\EFI\\UniXNU\\Payloads\\v-1.3.12-rc1\\kernel.macho", "1.3.12-rc1"},
        {"EFI/UniXNU/Installer/1.3.12-0a1b2c3d/Image", "1.3.12"}, {"\\EFI\\UniXNU\\Installer\\1.3.12-rc2-01234567\\Image", "1.3.12-rc2"},
        {"EFI/UniXNU/Installer/Image", NULL}, {"EFI/UniXNU/v-next/kernel.macho", NULL}, {"v-123456789012345678901234567890/k", NULL},
        {"EFI/UniXNU/Installer/1.3.12-0a1b2c3/Image", NULL}, {"EFI/1.3.12-0a1b2c3d", NULL}, {"", NULL}
    };
    enum picker_action action;
    struct picker_state state;
    for (unsigned i = 0; i < 2 * sizeof paths / sizeof paths[0]; ++i) {
        CHAR16 wide[96] = {0};
        const char *path = paths[i / 2].path;
        for (size_t c = 0; path[c]; ++c)
            wide[c] = (CHAR16)path[c];
        enum picker_version which = i % 2 ? PICKER_VERSION_INSTALLER : PICKER_VERSION_MACOS;
        enum picker_item preferred = i % 2 ? PICKER_INSTALLER : PICKER_MACOS;
        setup(confirm, 1);
        uefi_picker_set_version(which, u"v-9.9.9/old");
        uefi_picker_set_version(which, wide);
        assert(uefi_picker_run(&gop, preferred, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
        picker_init(&state, preferred, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
        state.versions[which] = paths[i / 2].version;
        verify_frame(&state);
    }
}

/* The notice and the language the caller and the user set are on the screen, and the language stays for the next run. */
static void language_tests(void)
{
    static const struct scheduled_key english[] = {{100, {0, 'l'}}, {200, {0, '\r'}}};
    static const struct scheduled_key confirm[] = {{100, {0, '\r'}}};
    enum picker_action action;
    struct picker_state state;
    for (unsigned run = 0; run < 3; ++run) {
        setup(run == 1 ? confirm : english, run == 1 ? 1 : 2);
        uefi_picker_set_notice(PICKER_NOTICE_NOT_STARTED);
        assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_SUCCESS);
        assert(action == PICKER_BOOT_MACOS);
        picker_init(&state, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
        state.notice = PICKER_NOTICE_NOT_STARTED;
        state.language = run == 2 ? PICKER_CHINESE : PICKER_ENGLISH;
        verify_frame(&state);
    }
}

static void error_tests(void)
{
    enum picker_action action;
    setup(NULL, 0);
    assert(uefi_picker_run(NULL, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    info.PixelFormat = PixelBltOnly;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    info.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
    mode.FrameBufferSize = sizeof expected - (STRIDE - W) * 4 - 1;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    mode.FrameBufferSize = sizeof expected;
    info.PixelsPerScanLine = W - 1;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_UNSUPPORTED);
    info.PixelsPerScanLine = STRIDE;
    for (size_t i = 0; i < sizeof pixels; ++i)
        assert(pixels[i] == 0xa5);
    /* No console, or one that fails: the menu is there all the same and its countdown runs. */
    gST->ConIn = NULL;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 300, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS);
    gST->ConIn = &input;
    setup(NULL, 0);
    input_error = EFI_DEVICE_ERROR;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 300, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS);
    input_error = EFI_SUCCESS;
    stall_error = EFI_DEVICE_ERROR;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action) == EFI_DEVICE_ERROR);
    assert(action == PICKER_NO_ACTION);
}

struct scheduled_report {
    unsigned ms;
    uint8_t usages[6];
};

struct cover {
    struct pogo_uefi_kb kb;
    const struct scheduled_report *reports;
    unsigned count, next, stop_steps;
    bool attached, fail_release;
};

static bool cover_ready(const struct cover *cover)
{
    return cover->next < cover->count && clock_ns >= (uint64_t)cover->reports[cover->next].ms * MS;
}

static bool cover_sample(void *context, bool *status_high, bool *frame_ready)
{
    struct cover *cover = context;
    assert(!cover->stop_steps);
    *status_high = cover->attached;
    *frame_ready = cover_ready(cover);
    return true;
}

static int cover_transfer(void *context, uint8_t address, const uint8_t *tx, size_t tx_bytes,
                          uint8_t *rx, size_t rx_bytes, unsigned timeout)
{
    struct cover *cover = context;
    assert(address == 0x4c && tx[0] == 0x4c && timeout == POGO_UEFI_I2C_TIMEOUT_US);
    if (!rx) {
        assert(tx_bytes == 67 && cover->stop_steps == (tx[9] ? 0u : 1u));
        return 0;
    }
    assert(!cover->stop_steps && tx_bytes == 1 && rx_bytes == POGO_UEFI_FRAME_BYTES);
    memset(rx, 0, rx_bytes);
    rx[0] = 0x57;
    if (!cover->attached) {
        rx[2] = 0x39;
        rx[3] = 0x23;
        rx[5] = 0x38;
        rx[6] = 0x80;
        rx[7] = 0xa2;
        rx[12] = 1;
        cover->attached = true;
    } else if (cover_ready(cover)) {
        rx[2] = 0x39;
        rx[3] = 5;
        memcpy(rx + 6, cover->reports[cover->next++].usages, 6);
    }
    for (unsigned i = 2; i < 67; ++i)
        rx[67] = (uint8_t)(rx[67] + rx[i]);
    return POGO_UEFI_FRAME_BYTES;
}

static bool cover_mask(void *context)
{
    struct cover *cover = context;
    assert(++cover->stop_steps == 1);
    return true;
}

static bool cover_sleep_reset(void *context, unsigned settle_us)
{
    struct cover *cover = context;
    assert(settle_us == 10000);
    assert(++cover->stop_steps == 2);
    return true;
}

static bool cover_release(void *context)
{
    struct cover *cover = context;
    assert(++cover->stop_steps == 3);
    return !cover->fail_release;
}

static void start_cover(struct cover *cover, const struct scheduled_report *reports, unsigned count)
{
    static const struct pogo_uefi_io io = {
        cover_sample, cover_transfer, cover_mask, cover_sleep_reset, cover_release
    };
    memset(cover, 0, sizeof *cover);
    cover->reports = reports;
    cover->count = count;
    assert(pogo_uefi_kb_start(&cover->kb, &io, cover));
}

static void combined_input_tests(void)
{
    struct cover cover;
    enum picker_action action;
    static const struct scheduled_key usb_and_keypad[] = {{0, {RIGHT, 0}}, {0, {LEFT, 0}}};
    static const struct scheduled_report right_enter[] = {{0, {0x4f, 0x28}}};
    static const struct scheduled_report left_enter[] = {{0, {0x50, 0x28}}};
    config_esp.files = KERNEL | ADT;
    secondary_esp.files = GRUB;
    unsigned available = 0;
    EFI_HANDLE volume;
    if (uefi_picker_has_macos(&config_esp, kernel))
        available |= PICKER_AVAIL_MACOS;
    if (uefi_picker_find_ubuntu(&config_esp, &volume))
        available |= PICKER_AVAIL_UBUNTU;
    assert(available == (PICKER_AVAIL_MACOS | PICKER_AVAIL_UBUNTU));

    setup(usb_and_keypad, 2);
    start_cover(&cover, right_enter, 1);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_ANDROID, available, PICKER_ALL_OPTIONS,
                                    500, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_UBUNTU && key_index == 2 && cover.next == 1);
    assert(cover.stop_steps == 3 && pogo_uefi_kb_exit_boot_services(&cover.kb));

    setup(NULL, 0);
    start_cover(&cover, NULL, 0);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_ANDROID, available, PICKER_ALL_OPTIONS,
                                    100, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS && stalls == 10 && cover.stop_steps == 3);

    static const struct scheduled_key to_options[] = {{0, {UP, 0}}};
    static const struct scheduled_report confirm[] = {
        {10, {0x2c}}, {20, {0x2c}}, {30, {0}}, {40, {0x2c}}
    };
    setup(to_options, 1);
    start_cover(&cover, confirm, 4);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 500, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_INSTALL && stalls == 4 && cover.stop_steps == 3);

    setup(NULL, 0);
    start_cover(&cover, left_enter, 1);
    gST->ConIn = NULL;
    assert(uefi_picker_run_with_pogo(&gop, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                                    0, &action, &cover.kb) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_ANDROID && cover.stop_steps == 3);
    gST->ConIn = &input;

    setup(NULL, 0);
    start_cover(&cover, left_enter, 1);
    cover.fail_release = true;
    assert(uefi_picker_run_with_pogo(&gop, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                                    0, &action, &cover.kb) == EFI_DEVICE_ERROR);
    assert(action == PICKER_NO_ACTION && cover.stop_steps == 3);

    static const struct scheduled_report escape[] = {{0, {0x29}}};
    setup(NULL, 0);
    start_cover(&cover, escape, 1);
    uefi_picker_set_idle(1, 0);
    assert(uefi_picker_run_with_pogo(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action, &cover.kb) == EFI_TIMEOUT);
    assert(action == PICKER_NO_ACTION && cover.stop_steps == 3);

    setup(NULL, 0);
    start_cover(&cover, NULL, 0);
    assert(uefi_picker_run_with_pogo(NULL, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0, &action, &cover.kb) == EFI_UNSUPPORTED);
    assert(action == PICKER_NO_ACTION && cover.stop_steps == 3);
}

static void store64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* A selector record: magic written last, version, flag_ok|flag, the decision, keys, wrote|flag-now. */
static void fill_record(uint8_t *rec, uint64_t magic, uint64_t version, uint64_t target, uint64_t flag_now)
{
    store64(rec + 8 * UEFI_REC_MAGIC, magic);
    store64(rec + 8 * UEFI_REC_VERSION, version);
    store64(rec + 8 * UEFI_REC_FLAG_READ, 1u << 8 | 0x00);
    store64(rec + 8 * UEFI_REC_TARGET, target);
    store64(rec + 8 * UEFI_REC_KEYS, 0);
    store64(rec + 8 * UEFI_REC_FLAG_NOW, flag_now);
}

static void record_tests(void)
{
    static const uint64_t other_targets[] = {0, 1, 3, 5, 1000}; /* piano_target STOCK/ANDROID/FASTBOOT plus unknowns */
    uint8_t rec[UEFI_PICKER_RECORD_BYTES], window[UEFI_PICKER_RECORD_BYTES + 1];

    /* Once maintenance: only this boot's record starts it, and it is no picker preference. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_MAINT, (1ull << 32) | 0x00);
    assert(uefi_picker_record_wants_maint(rec, sizeof rec, 0x00, 1) == 1);
    assert(uefi_picker_record_wants_maint(rec, sizeof rec, 0xE8, 1) == 0);
    assert(uefi_picker_record_wants_maint(rec, sizeof rec, 0x00, 0) == 0);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0x00, 1, PICKER_MACOS) == PICKER_MACOS);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_MACOS, 0x00);
    assert(uefi_picker_record_wants_maint(rec, sizeof rec, 0x00, 1) == 0);

    /* Fresh records win over the config default in both directions. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_UBUNTU);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_MACOS, 0x00);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0x00, 1, PICKER_UBUNTU) == PICKER_MACOS);

    /* The wrote bit in r[5]'s high half does not affect freshness; consumed one-shots compare clean. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU,
                (uint64_t)1 << 32 | 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_UBUNTU);

    /* Stale (the FD was fastboot-booted without the selector) falls back to the config default. */
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xA1, 1, PICKER_ANDROID) == PICKER_ANDROID);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0x00);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Unreadable flag or record, or a null record, is stale by definition. */
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 0, PICKER_UBUNTU) == PICKER_UBUNTU);
    assert(uefi_picker_preferred_from_record(NULL, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Truncated input: len must cover all six fields. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    for (size_t len = 0; len < UEFI_PICKER_RECORD_BYTES; ++len)
        assert(uefi_picker_preferred_from_record(rec, len, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* Bad magic or version. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC ^ 1, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION + 1, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, 0, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);

    /* A persistent HyperOS default: only this boot's record preselects it. A selector that names plain ANDROID (1) never
     * comes here, that is the stock kernel. */
    fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_ANDROID_MENU, 0xE4);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE4, 1, PICKER_MACOS) == PICKER_ANDROID);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE5, 1, PICKER_MACOS) == PICKER_MACOS);
    assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE4, 0, PICKER_MACOS) == PICKER_MACOS);
    assert(uefi_picker_record_wants_maint(rec, sizeof rec, 0xE4, 1) == 0);

    /* Only the macOS, Ubuntu and menu-with-Android decisions are preferences; STOCK, ANDROID, FASTBOOT and unknowns fall back. */
    for (size_t i = 0; i < sizeof other_targets / sizeof other_targets[0]; ++i) {
        fill_record(rec, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, other_targets[i], 0xE8);
        assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_MACOS) == PICKER_MACOS);
        assert(uefi_picker_preferred_from_record(rec, sizeof rec, 0xE8, 1, PICKER_ANDROID) == PICKER_ANDROID);
    }

    /* Byte-wise reads make even an unaligned but complete window readable. */
    fill_record(window + 1, UEFI_PICKER_RECORD_MAGIC, UEFI_PICKER_RECORD_VERSION, UEFI_PICKER_TARGET_UBUNTU, 0xE8);
    assert(uefi_picker_preferred_from_record(window + 1, UEFI_PICKER_RECORD_BYTES, 0xE8, 1, PICKER_MACOS) == PICKER_UBUNTU);
}

static void pointer_selection_test(void)
{
    /* All four OS tiles plus Options, first card centred at (32,109). */
    static const struct sample tap[] = {{20, 32, 109, EFI_ABSP_TouchActive}, {100, 32, 109, 0}};
    setup(NULL, 0);
    touch.samples = tap;
    touch.count = 2;
    enum picker_action action;
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                           300, &action) == EFI_SUCCESS);
    fprintf(stderr, "pointer-only action=%d at %llu ms, samples=%u, stalls=%u\n",
            action, (unsigned long long)(clock_ns / MS), touch.next, stalls);
    assert(action == PICKER_BOOT_MACOS && clock_ns == 100 * MS && touch.next == 2);
}

static const struct sample mac_tap[] = {{20, 32, 109, 1}, {100, 32, 109, 0}};

static void queue_tap(void)
{
    setup(NULL, 0);
    touch.samples = mac_tap;
    touch.count = 2;
}

static void expect_pick(unsigned timeout, enum picker_action expected_action, unsigned at_ms)
{
    enum picker_action action;
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                           timeout, &action) == EFI_SUCCESS);
    assert(action == expected_action && clock_ns == (uint64_t)at_ms * MS);
    assert(!at_callback && pings == stalls && touch.checks <= stalls + 1);
    ++pointer_cases;
}

static void gesture_tests(void)
{
    /* A cancelled sequence must leave the original countdown and focus intact. */
    static const struct {
        unsigned count;
        struct sample frames[5];
    } cancelled[] = {
        {1, {{80,32,109,0}}},                                      /* stray up */
        {1, {{20,32,109,1}}},                                      /* lost release */
        {2, {{0,32,109,1}, {100,32,109,0}}},                       /* already held */
        {2, {{20,32,109,1}, {50,32,109,0}}},                       /* below dwell */
        {2, {{20,32,109,1}, {780,32,109,0}}},                      /* stale */
        {2, {{20,32,109,1}, {100,96,109,0}}},                      /* another card */
        {2, {{20,32,109,1}, {100,64,109,0}}},                      /* gap */
        {2, {{20,64,109,1}, {100,32,109,0}}},                      /* drag in */
        {3, {{20,32,109,1}, {50,63,109,1}, {100,32,109,0}}},       /* out and back */
        {3, {{20,32,109,1}, {50,UINT64_MAX,109,1}, {100,32,109,0}}},
        {2, {{20,32,109,1}, {100,32,H,0}}},
        {3, {{20,32,109,1}, {50,32,109,3}, {100,32,109,0}}},       /* conflict */
        {3, {{20,32,109,2}, {50,32,109,1}, {100,32,109,0}}},       /* alt */
        {4, {{20,32,109,1}, {30,32,109,0}, {40,32,109,1}, {120,32,109,0}}},
        {2, {{20,12,89,1}, {100,12,89,0}}},                       /* rounded corner */
        {2, {{20,160,152,1}, {100,160,152,0}}}                     /* countdown */
    };
    for (unsigned i = 0; i < sizeof cancelled / sizeof cancelled[0]; ++i) {
        setup(NULL, 0);
        touch.samples = cancelled[i].frames;
        touch.count = cancelled[i].count;
        expect_pick(800, PICKER_BOOT_ANDROID, 800);
        assert(touch.next == touch.count && stalls == 80);
    }

    /* Moving inside one enabled card is OK. Return exactly once on lift. */
    static const struct sample valid[] = {
        {20,32,109,1}, {40,39,115,1}, {70,43,119,0}, {70,96,109,1}, {150,96,109,0}
    };
    queue_tap();
    touch.samples = valid;
    touch.count = 5;
    expect_pick(0, PICKER_BOOT_MACOS, 70);
    assert(touch.next == 3);
    queue_tap();
    expect_pick(100, PICKER_BOOT_ANDROID, 100); /* expiry beats simultaneous lift */
    queue_tap();
    expect_pick(101, PICKER_BOOT_MACOS, 100);
    queue_tap();
    touch.read_delay_ms = 30;
    expect_pick(120, PICKER_BOOT_ANDROID, 130);
    queue_tap();
    static const struct sample recover[] = {
        {20,32,109,1}, {30,32,109,0}, {130,32,109,1}, {180,32,109,0}
    };
    touch.samples = recover;
    touch.count = 4;
    expect_pick(200, PICKER_BOOT_MACOS, 180);
}

static void provider_tests(void)
{
    /* Missing or unusable protocols cost just one discovery. No open,
     * reset, allocation or event registration is required from the menu. */
    for (unsigned i = 0; i < 6; ++i) {
        queue_tap();
        switch (i) {
        case 0: touch.samples = NULL; break;
        case 1: touch.protocol.Mode = NULL; break;
        case 2: touch.protocol.GetState = NULL; break;
        case 3: touch.protocol.WaitForInput = NULL; break;
        case 4: touch.mode.AbsoluteMinX = W; break;
        case 5: touch.mode.AbsoluteMaxY = 0; break;
        }
        expect_pick(300, PICKER_BOOT_ANDROID, 300);
        assert(touch.lookups == 1 && !touch.checks && !touch.next);
    }
    queue_tap();
    touch.check_error = EFI_DEVICE_ERROR;
    expect_pick(300, PICKER_BOOT_ANDROID, 300);
    assert(touch.checks == 1);
    queue_tap();
    touch.unplug_ms = 60;
    expect_pick(300, PICKER_BOOT_ANDROID, 300);
    assert(touch.next == 1 && touch.checks == 6);
    queue_tap();
    touch.unplug_on_release = true;
    expect_pick(300, PICKER_BOOT_ANDROID, 300);
    assert(touch.next == 1 && touch.checks == 11);
    queue_tap();
    touch.axes_change = true;
    expect_pick(300, PICKER_BOOT_ANDROID, 300);
    assert(touch.next == 1 && touch.checks == 11);
    queue_tap();
    touch.read_error = EFI_DEVICE_ERROR;
    expect_pick(300, PICKER_BOOT_ANDROID, 300);
    assert(touch.next == 1 && touch.checks == 11);
    static const struct sample two_fingers[] = {
        {20,32,109,1}, {50,96,109,1}, {100,32,109,0}
    };
    queue_tap();
    touch.samples = two_fingers;
    touch.count = 3;
    touch.second_finger_ms = 50;
    expect_pick(300, PICKER_BOOT_ANDROID, 300);
    assert(touch.next == 1 && touch.checks == 6);
    queue_tap();
    touch.init_ms = 120;
    expect_pick(100, PICKER_BOOT_ANDROID, 120);
    assert(!stalls);
    queue_tap();
    touch.init_ms = 65;
    expect_pick(200, PICKER_BOOT_ANDROID, 205);
    assert(stalls == 14);

    /* No stale session or retained press on the next entry. */
    queue_tap();
    expect_pick(200, PICKER_BOOT_MACOS, 100);
}

static void pointer_key_tests(void)
{
    static const struct scheduled_key navigation[] = {{100, {VOLUME_DOWN, 0}}, {130, {0, '\r'}}};
    static const struct scheduled_key during[] = {{50, {RIGHT, 0}}, {130, {0, '\r'}}};
    static const struct scheduled_key escape[] = {{100, {ESC, 0}}};
    static const struct scheduled_report confirm[] = {{100, {0x28}}};
    const struct scheduled_key *sequences[] = {navigation, during};
    for (unsigned i = 0; i < 2; ++i) {
        queue_tap();
        keys = sequences[i];
        key_count = 2;
        expect_pick(100, PICKER_BOOT_UBUNTU, 130);
        assert(touch.next == 2 && key_index == 2);
    }
    queue_tap();
    keys = navigation;
    key_count = 2;
    touch.init_ms = 120; /* A key queued during discovery must survive expiry. */
    expect_pick(100, PICKER_BOOT_UBUNTU, 130);
    assert(key_index == 2);
    queue_tap();
    keys = navigation;
    key_count = 2;
    touch.unplug_ms = 60;
    expect_pick(300, PICKER_BOOT_UBUNTU, 130);
    assert(key_index == 2 && touch.next == 1);
    queue_tap();
    keys = escape;
    key_count = 1;
    enum picker_action action;
    uefi_picker_set_idle(1, 0);
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, 0, 300, &action) == EFI_TIMEOUT);
    assert(!action && touch.next == 2 && key_index == 1);
    ++pointer_cases;

    struct cover cover;
    for (unsigned i = 0; i < 4; ++i) {
        queue_tap();
        start_cover(&cover, i == 0 ? confirm : NULL, i == 0);
        cover.fail_release = i == 1;
        if (i == 2)
            input_error = EFI_DEVICE_ERROR;
        if (i == 3)
            stall_error = EFI_DEVICE_ERROR;
        EFI_STATUS status = uefi_picker_run_with_pogo(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL,
                                                     0, 300, &action, &cover.kb);
        assert(status == (i & 1 ? EFI_DEVICE_ERROR : EFI_SUCCESS)); /* a console that fails leaves the finger */
        assert(action == (i & 1 ? PICKER_NO_ACTION : i ? PICKER_BOOT_MACOS : PICKER_BOOT_ANDROID));
        assert(!at_callback && cover.stop_steps == 3 && pings == stalls);
        if (i < 2)
            assert(touch.next == 2 && stalls == 10);
        ++pointer_cases;
    }
}

static void pointer_layout_tests(void)
{
    /* BOE and CSOT use the same linear GOP. Their axis inversion and unit
     * calibration belong to the provider. Exercise pixel and scaled reports,
     * portrait letterboxing, and a full-width EFI coordinate interval. */
    static const struct {
        unsigned w, h;
        uint64_t min_x, min_y, max_x, max_y, x, y;
    } panels[] = {
        {3200,2136, 0,0,3199,2135, 320,1000},
        {3200,2136, 100,500,32100,21860, 3300,10500},
        {2136,3200, 0,0,2135,3199, 214,1555},
        {1920,1080, 0,0,1919,1079, 313,506},
        {713,517, 0,0,UINT64_MAX,UINT64_MAX, UINT64_MAX/10,UINT64_MAX/2}
    };
    for (unsigned i = 0; i < sizeof panels / sizeof panels[0]; ++i) {
        unsigned w = panels[i].w, h = panels[i].h;
        size_t bytes = (w + 7) * h * 4;
        uint8_t *frame = malloc(bytes);
        assert(frame);
        memset(frame, 0x3c, bytes);
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION layout = {w, h, PixelBlueGreenRedReserved8BitPerColor, w + 7};
        EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE display = {&layout, (uintptr_t)frame, bytes};
        EFI_GRAPHICS_OUTPUT_PROTOCOL screen = {&display};
        const struct sample tap[] = {{20,panels[i].x,panels[i].y,1}, {100,panels[i].x,panels[i].y,0}};
        queue_tap();
        touch.samples = tap;
        touch.mode = (EFI_ABSOLUTE_POINTER_MODE){
            panels[i].min_x, panels[i].min_y, 0, panels[i].max_x, panels[i].max_y, 0, 0
        };
        enum picker_action action;
        assert(uefi_picker_run(&screen, PICKER_ANDROID, PICKER_AVAIL_ALL, 0, 200, &action) == EFI_SUCCESS);
        assert(action == PICKER_BOOT_MACOS && touch.next == 2 && pings == 10 && stalls == 10);
        for (unsigned row = 0; row < h; ++row)
            assert(frame[((w + 7) * row + w) * 4] == 0x3c);
        free(frame);
        ++pointer_cases;
    }

    struct picker_surface surface = {expected, sizeof expected, STRIDE * 4, W, H};
    struct picker_state state;
    picker_init(&state, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    for (unsigned i = 0; i < 4; ++i)
        assert(picker_hit_test(&surface, &state, (i & 1) ? W - 1 : 0, (i & 2) ? H - 1 : 0) == -1);
    /* Compare the card's top edge with the rendered highlight. */
    assert(picker_render(&surface, &state, NULL));
    assert(expected[4 * (90 * STRIDE + 96)] && !expected[4 * (88 * STRIDE + 96)]);
    assert(picker_hit_test(&surface, &state, 96, 90) == PICKER_ANDROID);
    assert(picker_hit_test(&surface, &state, 96, 88) == -1);
    assert(picker_hit_test(&surface, &state, 96, 135) == PICKER_ANDROID);
    assert(picker_hit_test(&surface, &state, 96, 136) == -1);
    assert(picker_hit_test(&surface, &state, 75, 89) == -1);
    /* At every subset size, omitted entries have no independent hot zone. */
    for (unsigned mask = 0; mask <= PICKER_AVAIL_ALL; ++mask) {
        picker_init(&state, PICKER_MACOS, mask, 0, 0);
        unsigned seen = 0;
        for (int x = 0; x < W; ++x) {
            int hit = picker_hit_test(&surface, &state, x, 109);
            if (hit >= 0)
                seen |= 1u << hit;
        }
        assert(seen == (mask | (1u << PICKER_OPTIONS)));
    }
    for (unsigned mask = 0; mask <= PICKER_ALL_OPTIONS >> PICKER_INSTALL; ++mask) {
        picker_init(&state, PICKER_OPTIONS, 0, mask << PICKER_INSTALL, 0);
        assert(picker_handle(&state, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && state.in_options);
        unsigned seen = 0;
        for (int x = 0; x < W; ++x) {
            int hit = picker_hit_test(&surface, &state, x, 118);
            if (hit >= 0)
                seen |= 1u << hit;
        }
        assert(seen == (mask | (1u << 4))); /* Return */
    }

    /* Only macOS and Windows are present. The old Windows coordinate
     * now belongs to Options, so a stale fixed slot table must fail. */
    static const struct sample sparse[] = {{20,160,109,1}, {100,160,109,0}};
    queue_tap();
    touch.samples = sparse;
    enum picker_action action;
    assert(uefi_picker_run(&gop, PICKER_MACOS, PICKER_AVAIL_MACOS | PICKER_AVAIL_WINDOWS,
                           0, 300, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_WINDOWS && stalls == 10);
    ++pointer_cases;

    /* Enter Options, ignore bounce on the new screen, miss the disabled
     * location beside them, then pick the only enabled action beside Return. */
    static const struct sample options[] = {
        {20,288,109,1}, {100,288,109,0}, {110,139,118,1}, {170,139,118,0},
        {280,118,118,1}, {350,118,118,0}, {460,139,118,1}, {520,139,118,0}
    };
    queue_tap();
    touch.samples = options;
    touch.count = 8;
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, 1u << PICKER_RESTART,
                           200, &action) == EFI_SUCCESS);
    assert(action == PICKER_RESTART && stalls == 52 && touch.next == 8);
    ++pointer_cases;

    /* No enabled option actions. Return is centred and does not rearm the timer. */
    static const struct sample back[] = {
        {20,288,109,1}, {100,288,109,0}, {220,160,118,1}, {300,160,118,0},
        {420,32,109,1}, {500,32,109,0}
    };
    queue_tap();
    touch.samples = back;
    touch.count = 6;
    assert(uefi_picker_run(&gop, PICKER_ANDROID, PICKER_AVAIL_ALL, 0, 200, &action) == EFI_SUCCESS);
    assert(action == PICKER_BOOT_MACOS && stalls == 50 && touch.next == 6);
    ++pointer_cases;
}

int main(void)
{
    idle_tests();
    version_tests();
    language_tests();
    countdown_test();
    digit_test();
    probe_tests();
    windows_probe_tests();
    volume_match_tests();
    subset_tests();
    boot_tests();
    android_default_tests();
    windows_tests();
    options_tests();
    error_tests();
    combined_input_tests();
    record_tests();
    pointer_selection_test();
    ++pointer_cases;
    gesture_tests();
    provider_tests();
    pointer_key_tests();
    pointer_layout_tests();
    printf("PASS: %u absolute pointer loop cases with mock time, input arbitration and watchdog checks\n", pointer_cases);
    puts("PASS: mock ESP files, Windows scan and volume specifiers, OS subsets, GOP guards, ConIn and Pogo, numeric countdown, idle, notices and languages, every action, teardown and selector decision records");
    return 0;
}

/* Every non-terminal pass must ping exactly once before the mock stall. */
int64_t PianoGhWdtHostSmc(uint64_t Fn, uint64_t A1, uint64_t A2)
{
    assert(Fn == GH_WDT_PING && !A1 && !A2 && !at_callback);
    ++pings;
    return 0;
}
uint32_t PianoGhWdtHostRead(uintptr_t Addr)
{
    (void)Addr;
    return 0u;
}
void PianoGhWdtHostWrite(uintptr_t Addr, uint32_t Val)
{
    (void)Addr; (void)Val;
}
