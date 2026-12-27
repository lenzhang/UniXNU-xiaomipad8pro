// SPDX-License-Identifier: BSD-2-Clause-Patent
// Include the Mu ESP fixture so both real callers see the same synthetic file.
#include "host.h"
#include "BootArgs.h"
#include "WindowSize.h"
#include <stdio.h>
#include <setjmp.h>

static int live;
static void *pool(size_t bytes) { ++live; return malloc(bytes); }
static void release(void *p) { if (p) --live; free(p); }
#define malloc pool
#define free release
#define main early_cases
#include "Test/early-boot-picture.c"
#undef main
#undef free
#undef malloc

static EFI_GRAPHICS_OUTPUT_PROTOCOL panel;
static EFI_GUID gEfiGraphicsOutputProtocolGuid;
static struct { EFI_HANDLE ConsoleOutHandle; } system_table, *gST = &system_table;
static EFI_STATUS protocol(EFI_HANDLE h, EFI_GUID *guid, VOID **out)
{
    if (guid != &gEfiGraphicsOutputProtocolGuid) return HandleProtocol(h, guid, out);
    *out = &panel;
    return EFI_SUCCESS;
}

static UINT32 *fb, *snapshot;
static UINTN bytes, pitch;
static unsigned console, entered;
static jmp_buf jump;
enum { Width = 3200, Height = 2136, Guard = 0x12345678 };
static const UINT32 black = 0xff000000;

static void *flush(void *base, UINTN size)
{
    assert(base == fb && size == bytes);
    return WriteBackInvalidateDataCacheRange(base, size);
}

typedef struct { UINT64 Base, Entry; } KERNEL;
typedef struct { UINT64 Type, PhysicalStart, NumberOfPages; } EFI_MEMORY_DESCRIPTOR;
#define BLOCK_SIZE (2ULL << 20)
#define EFI_PAGE_SIZE 4096
#define EFI_PAGES_TO_SIZE(n) ((n) * EFI_PAGE_SIZE)
#define EFI_SIZE_TO_PAGES(n) ((n) / EFI_PAGE_SIZE)
#define ALIGN_VALUE(n, a) (((n) + (a) - 1) & ~((a) - 1))

// One descriptor, no actual page allocation. The request exceeds this run by one block.
static EFI_STATUS GetMap(EFI_MEMORY_DESCRIPTOR **map, UINTN *capacity, UINTN *size, UINTN *key, UINTN *stride)
{
    *capacity = *size = *stride = sizeof(**map);
    *key = 0;
    *map = pool(*size);
    **map = (EFI_MEMORY_DESCRIPTOR){EfiConventionalMemory, BLOCK_SIZE, EFI_SIZE_TO_PAGES(DARWIN_WINDOW_FLOOR)};
    return EFI_SUCCESS;
}
static int refuse;
static EFI_STATUS pages(int how, int kind, UINTN n, UINT64 *start)
{
    assert(how == AllocateAddress && kind == EfiLoaderCode);
    assert(EFI_PAGES_TO_SIZE(n) == DARWIN_WINDOW_FLOOR && *start == BLOCK_SIZE);
    return refuse ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
}

static EFI_STATUS locate(EFI_GUID *guid, VOID *search, VOID **out)
{
    assert(!search);
    return protocol(NULL, guid, out);
}

#define Print(...) (++console)
#define WriteBackInvalidateDataCacheRange flush
#define mPianoUfsLu0 loader_lun
#include "video.inc"
// A single synthetic glyph suffices to expose the old direct GOP writes.
#define UnicodeSPrint(buffer, size, ...) do { \
    log_debug(DEBUG_ERROR, "legacy", __VA_ARGS__); \
    (buffer)[0] = 'X'; (buffer)[1] = 0; \
} while (0)
#include "loader.inc"
#undef mPianoUfsLu0

static void entry(UINT64 args, UINT64 pc, UINT64 base, UINT64 size, unsigned path)
{
    const UINT64 expected[] = {(UINTN)fb, 1, pitch * sizeof(*fb), Width, Height, 0x10020};
    assert(!memcmp(((DARWIN_BOOT_ARGS *)args)->Video, expected, sizeof(expected)));
    assert(pc == base + 4 && size == BLOCK_SIZE);
    entered = path;
    longjmp(jump, 1);
}
void DarwinEnter(UINT64 args, UINT64 pc, UINT64 base, UINT64 size)
{
    entry(args, pc, base, size, 1);
}
void DarwinEnterExtra(UINT64 args, UINT64 pc, UINT64 base, UINT64 size,
                      UINT64 records, UINT64 count, UINT64 pool_base, UINT64 pool_size)
{
    assert(records == 24 && count == 1 && pool_base == 32 && pool_size == 16);
    entry(args, pc, base, size, 2);
}

static int padding_ok(void)
{
    for (UINTN y = 0; y < Height; ++y)
        for (UINTN x = Width; x < pitch; ++x)
            if (fb[y * pitch + x] != Guard) return 0;
    return 1;
}

// Measure the visible ink bounds and an optional synthetic progress sample.
// No change to row zero is exempted by this annotation step.
static void annotate(BOOT_PICTURE_RECT track)
{
    unsigned left = Width, right = 0, top = Height, bottom = 0;
    for (unsigned y = 1; y < Height; y++) {
        if (y == track.Y) continue;
        for (unsigned x = 0; x < Width; x++) {
            if (fb[y * pitch + x] == black) continue;
            if (x < left) left = x;
            if (y < top) top = y;
            if (x > right) right = x;
            if (y > bottom) bottom = y;
        }
    }
    assert(left <= right && top <= bottom);
    printf("%u %u %u %u ", left, top, right - left + 1, bottom - top + 1);
    UINT32 *line = fb + track.Y * pitch + track.X;
    unsigned fill = 0;
    while (fill < track.Width && line[fill] == 0xffffffff) ++fill;
    printf("%u %u %u %u %u ", track.X, track.Y, track.Width, fill, line[track.Width - 1] & 255);
}

static void handoff(int extra, int meter)
{
    EFI_STATUS Status;
    EFI_FILE_PROTOCOL *Root = NULL;
    struct { EFI_HANDLE Volume; } request = {&Esp}, *Request = &request;
    DARWIN_BOOT_ARGS args = {0}, *Args = &args;
    UINT64 ArgsAddress = (UINTN)Args, Address = BLOCK_SIZE, Used = BLOCK_SIZE, VirtualBase = 0;
    UINT64 TreeAddress = 16;
    KERNEL Kernel = {0, 4};
    enum { MEMORY_PLAN_LEVEL_L0 = 0 };
    struct { int Present; UINT64 Outside; } Memory = {extra, 8};
    struct { int level, outside_count; } Plan = {MEMORY_PLAN_LEVEL_L0, 1};
    struct { UINT64 base, size; } FastrpcDma = {32, 16};
    // Boot's actual video locals, GOP read, ESP selection, drawing and boot_args copy.
#include "present.inc"
    printf("%d %d %d ", padding_ok(), live, Flushes);
    for (unsigned x = 0; x < Width; ++x) assert(fb[x] == black);
    assert(fb[1068 * pitch + 1547] == (TestCase == Good ? 0xff000000u |
           LogoBytes[BootLogoHeaderSize + (1068 - 970) * LogoWidth + 1547 - 1520] * 0x010101u : 0xffffffffu));

    // Distinct data in each first-row pixel exposes black clears as well as green markers.
    for (unsigned x = 0; x < Width; ++x) fb[x] = 0xff123400u + x;
    BOOT_PICTURE_RECT track = BootPictureGeometry(Width, Height, Video[5]).Track;
    if (meter) {
        for (unsigned x = 0; x < track.Width; ++x)
            fb[track.Y * pitch + track.X + x] = x < track.Width / 2 ? 0xffffffff : 0xff262626;
    }
    memcpy(snapshot, fb, bytes);
    annotate(track);
    // The final cleaned memory run precedes this entire tail of Boot. Stop at the EL1 boundary.
    if (setjmp(jump) == 0) {
#include "enter.inc"
        abort();
    }
    assert(entered == (extra ? 2u : 1u));
    assert(fb[-1] == Guard && fb[Height * pitch] == Guard);
    annotate(track);
    printf("%d %d %d %u\n", !memcmp(snapshot, fb, Width * sizeof(*fb)), padding_ok(),
           !memcmp(snapshot, fb, bytes), Flushes);
    return;
Fail:
    abort();
}

int main(int argc, char **argv)
{
    if (argc == 1) return early_cases();
    Services.HandleProtocol = protocol;
    Services.AllocatePages = pages;
    if (!strcmp(argv[1], "legacy")) {
        KERNEL kernel = {0};
        UINT64 size = DARWIN_WINDOW_FLOOR + BLOCK_SIZE, start;
        assert(AllocateWindowLegacy(&kernel, &size, &start) == EFI_SUCCESS);
        assert(size == DARWIN_WINDOW_FLOOR && start == BLOCK_SIZE && !live);
        // Refused window, with the same single descriptor. Preserve the failure status
        // and verify that diagnostic text no longer bypasses the console via GOP.
        UINT32 screen[128 * 128] = {0};
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {128, 128, PixelBlueGreenRedReserved8BitPerColor, 128};
        EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, sizeof(info), (UINTN)screen, sizeof(screen)};
        panel.Mode = &mode;
        Services.LocateProtocol = locate;
        refuse = 1;
        assert(AllocateWindowLegacy(&kernel, &size, &start) == EFI_OUT_OF_RESOURCES && !live);
        unsigned painted = 0;
        for (size_t i = 0; i < sizeof(screen) / sizeof(*screen); ++i) painted += screen[i] != 0;
        printf("%u %u\n", console, painted);
        return 0;
    }
    Fixture(atoi(argv[1]) ? Good : Missing, TRUE);
    pitch = Width + (atoi(argv[2]) ? Margin : 0);
    bytes = pitch * Height * sizeof(*fb);
    UINT32 *storage = malloc(bytes + 2 * sizeof(*fb));
    snapshot = malloc(bytes);
    assert(storage && snapshot);
    for (UINTN i = 0; i < pitch * Height + 2; ++i) storage[i] = Guard;
    fb = storage + 1;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {Width, Height, PixelBlueGreenRedReserved8BitPerColor, pitch};
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {&info, sizeof(info), (UINTN)fb, bytes};
    panel.Mode = &mode;
    handoff(atoi(argv[3]), atoi(argv[4]));
    free(snapshot);
    free(storage);
    return 0;
}
