/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ane-control-probe: the PianoAne transport's own tablet test (docs/drivers/ane.md section 6), independent of the real
 * helper. Root; opening PianoAneControl makes this process THE helper while it runs (a second helper is refused with
 * kIOReturnExclusiveAccess). Client calls are forwarded to it only while it is ready (SetReady 1): ready, serve-refuse
 * and die-mid-request say so and thereby OFFER AN ENGINE to every application until they end. RAM boots only.
 *
 *   ane-control-probe hello                    attach, print the kext's ABI version and limits, detach
 *   ane-control-probe stats                    GetStats by name (machdep.piano_ane_state when a helper is attached)
 *   ane-control-probe ready TYPE ARCH SECONDS  SetReady(1, TYPE, ARCH), hold, SetReady(0): the rows appear and go
 *   ane-control-probe serve-refuse SECONDS     SetReady(1), then a WaitRequest loop: each header and its inline
 *                                              bytes in hex, CopyIn of every named range (first 64 bytes),
 *                                              MapCallerRange of named ranges
 *                                              above 64 KiB (first 16 bytes, the length, and the count of nonzero
 *                                              bytes the mapping shows outside the range: 0), then Complete with
 *                                              kIOReturnUnsupported
 *   ane-control-probe die-mid-request [SECONDS] SetReady(1), take one call and exit without completing it (the
 *                                              helper-death sweep)
 *   ane-control-probe open SERVICE TYPE        a client open of ANEDriver or H11ANEIn with TYPE: status and the user
 *                                              client's class (no helper needed; for the sandbox profile check)
 *   ane-control-probe self-test                host check: the wire layout and the range scanner (no kext needed)
 *
 * Built by run-ane-host.sh for arm64e and arm64; standalone (scripts/ci/self-tests.py):
 *   cc -std=c11 -Wall -Wextra -Werror -I.. ane-control-probe.c -framework IOKit -framework CoreFoundation -o /tmp/ane-control-probe && /tmp/ane-control-probe self-test
 */
#include "PianoAneControl.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define kProbeMaxTries 32u /* candidate ranges tried per request */
#define kProbeAddressMax 0x0000800000000000ull

static const char *const kStatNames[] = {
#define PROBE_STAT_NAME(name) #name,
    PIANO_ANE_STATS(PROBE_STAT_NAME)
#undef PROBE_STAT_NAME
};
_Static_assert(sizeof kStatNames / sizeof kStatNames[0] == kPianoAneStatCount, "one name per counter");

static uint64_t load64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* The kext's range rule (PianoAneTransport.h blobNamesRange): a u64 base and a u64 length at a 4-aligned offset. The
 * probe keeps the pairs that look like user ranges; the kext refuses or faults the rest. */
typedef struct {
    uint64_t base, length;
    uint32_t offset;
} Range;

static uint32_t scanRanges(const uint8_t *bytes, uint32_t size, Range *out, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t o = 0; size >= 16 && o <= size - 16 && n < max; o += 4) {
        const uint64_t base = load64(bytes + o), length = load64(bytes + o + 8);
        if (base < 0x1000 || base >= kProbeAddressMax || length == 0 || length > kPianoAneMaxCallerMapBytes ||
            base > UINT64_MAX - length) {
            continue;
        }
        out[n].base = base;
        out[n].length = length;
        out[n].offset = o;
        ++n;
    }
    return n;
}

static void hex(const char *label, const uint8_t *bytes, uint32_t size)
{
    for (uint32_t o = 0; o < size; o += 16) {
        printf("%s %04x:", label, o);
        for (uint32_t i = o; i < o + 16 && i < size; ++i) printf(" %02x", bytes[i]);
        printf("\n");
    }
}

static double nowSeconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static io_connect_t openControl(kern_return_t *status)
{
    io_connect_t c = IO_OBJECT_NULL;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kPianoAneControlClass));
    if (!s) {
        *status = kIOReturnNotFound;
        return IO_OBJECT_NULL;
    }
    *status = IOServiceOpen(s, mach_task_self(), 0, &c);
    IOObjectRelease(s);
    return *status == KERN_SUCCESS ? c : IO_OBJECT_NULL;
}

static io_connect_t helper(void)
{
    kern_return_t kr;
    io_connect_t c = openControl(&kr);
    if (!c) {
        fprintf(stderr, "ane-control-probe: open %s: 0x%x%s\n", kPianoAneControlClass, kr,
                kr == kIOReturnExclusiveAccess ? " (another helper is attached)" :
                kr == kIOReturnNotPrivileged ? " (needs root)" : "");
        exit(1);
    }
    uint64_t in = kPianoAneControlVersion, out[4] = {0};
    uint32_t outCount = 4;
    kr = IOConnectCallScalarMethod(c, kPianoAneSelHello, &in, 1, out, &outCount);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ane-control-probe: Hello: 0x%x\n", kr);
        exit(1);
    }
    printf("hello: kext_version=%" PRIu64 " max_in_flight=%" PRIu64 " max_copy=%" PRIu64 " max_caller_map=%" PRIu64
           "\n", out[0], out[1], out[2], out[3]);
    return c;
}

static int stats(void)
{
    kern_return_t kr;
    io_connect_t c = openControl(&kr);
    if (!c) {
        /* A helper is attached (or this is not root): the text readout instead. */
        size_t size = 0;
        if (sysctlbyname("machdep.piano_ane_state", NULL, &size, NULL, 0) != 0 || size == 0) {
            fprintf(stderr, "ane-control-probe: open 0x%x and no machdep.piano_ane_state\n", kr);
            return 1;
        }
        char *text = calloc(1, size + 1);
        if (!text || sysctlbyname("machdep.piano_ane_state", text, &size, NULL, 0) != 0) {
            free(text);
            return 1;
        }
        fputs(text, stdout);
        free(text);
        return 0;
    }
    PianoAneStats st;
    memset(&st, 0, sizeof st);
    size_t size = sizeof st;
    kr = IOConnectCallStructMethod(c, kPianoAneSelGetStats, NULL, 0, &st, &size);
    IOServiceClose(c);
    if (kr != KERN_SUCCESS || size != sizeof st || st.count != kPianoAneStatCount) {
        fprintf(stderr, "ane-control-probe: GetStats: 0x%x size=%zu count=%u\n", kr, size, st.count);
        return 1;
    }
    printf("stats_version=%u\n", st.version);
    for (uint32_t i = 0; i < kPianoAneStatCount; ++i) printf("%s=%" PRIu64 "\n", kStatNames[i], st.values[i]);
    return 0;
}

static int ready(uint32_t type, const char *arch, unsigned seconds)
{
    if (strlen(arch) >= kPianoAneArchBytes) {
        fprintf(stderr, "ane-control-probe: ARCH is at most %u characters\n", kPianoAneArchBytes - 1);
        return 2;
    }
    io_connect_t c = helper();
    uint64_t in[2] = {1, type};
    kern_return_t kr = IOConnectCallMethod(c, kPianoAneSelSetReady, in, 2, arch, strlen(arch) + 1, NULL, NULL, NULL,
                                           NULL);
    printf("SetReady(1, 0x%x, %s): 0x%x\n", type, arch, kr);
    if (kr == KERN_SUCCESS) {
        fflush(stdout);
        sleep(seconds);
        in[0] = 0;
        kr = IOConnectCallMethod(c, kPianoAneSelSetReady, in, 2, NULL, 0, NULL, NULL, NULL, NULL);
        printf("SetReady(0): 0x%x\n", kr);
    }
    IOServiceClose(c);
    return kr == KERN_SUCCESS ? 0 : 1;
}

static kern_return_t complete(io_connect_t c, uint64_t id, uint32_t status)
{
    const uint64_t in[5] = {id, status, 0, 0, 0};
    return IOConnectCallMethod(c, kPianoAneSelComplete, in, 5, NULL, 0, NULL, NULL, NULL, NULL);
}

/* One request's named ranges: CopyIn (first 64 bytes) and, above 64 KiB, MapCallerRange (first 16 bytes). */
static void tryRanges(io_connect_t c, const PianoAneRequestHeader *h, const uint8_t *bytes)
{
    Range ranges[kProbeMaxTries];
    const uint32_t n = scanRanges(bytes, h->inlineBytes, ranges, kProbeMaxTries);
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t first[64] = {0};
        size_t got = ranges[i].length < sizeof first ? (size_t)ranges[i].length : sizeof first;
        const uint64_t in[3] = {h->requestId, ranges[i].base, got};
        kern_return_t kr = IOConnectCallMethod(c, kPianoAneSelCopyIn, in, 3, NULL, 0, NULL, NULL, first, &got);
        printf("  range +0x%x base=0x%" PRIx64 " length=0x%" PRIx64 ": CopyIn 0x%x\n", ranges[i].offset,
               ranges[i].base, ranges[i].length, kr);
        if (kr == KERN_SUCCESS) hex("    copy", first, (uint32_t)got);
        if (ranges[i].length <= kPianoAneMaxAddressCopyBytes) continue;
        const uint64_t map[3] = {h->requestId, ranges[i].base, ranges[i].length};
        uint64_t out[3] = {0};
        uint32_t outCount = 3;
        kr = IOConnectCallMethod(c, kPianoAneSelMapCallerRange, map, 3, NULL, 0, out, &outCount, NULL, NULL);
        printf("    MapCallerRange 0x%x length=0x%" PRIx64 " token=0x%" PRIx64 "\n", kr, out[1], out[2]);
        if (kr == KERN_SUCCESS && out[0]) {
            hex("    map", (const uint8_t *)(uintptr_t)out[0], out[1] < 16 ? (uint32_t)out[1] : 16);
            /* The bytes the mapping shows outside the range (its first and last page): all zero (edge pages). */
            const uint64_t page = (uint64_t)getpagesize(), start = out[0] & ~(page - 1), end = out[0] + out[1];
            const uint64_t stop = (end + page - 1) & ~(page - 1);
            uint64_t outside = 0, nonzero = 0;
            for (uint64_t a = start; a < stop; ++a) {
                if (a >= out[0] && a < end) continue;
                ++outside;
                nonzero += *(const volatile uint8_t *)(uintptr_t)a != 0;
            }
            printf("    edges outside=0x%" PRIx64 " nonzero=%" PRIu64 "%s\n", outside, nonzero,
                   nonzero ? " (FAIL: caller bytes outside the range)" : "");
            const uint64_t token = out[2];
            printf("    Unmap 0x%x\n", IOConnectCallScalarMethod(c, kPianoAneSelUnmap, &token, 1, NULL, NULL));
        }
    }
}

static void printHeader(const PianoAneRequestHeader *h)
{
    printf("request kind=%u id=%" PRIu64 " client=%" PRIu64 " pid=%d process='%.31s' type=%u path=%s sel=%u flags=0x%x "
           "scalars=%u struct=0x%x/0x%x scalar_out_max=%u remaining_ms=%u inline=0x%x\n",
           h->kind, h->requestId, h->clientId, h->pid, h->process, h->openType,
           h->path == kPianoAnePathDirect ? "direct" : "regular", h->selector, h->flags, h->scalarInCount, h->structIn,
           h->structOut, h->scalarOutMax, h->remainingMs, h->inlineBytes);
    for (uint32_t i = 0; i < h->scalarInCount && i < kPianoAneMaxScalarIn; ++i) {
        printf("  scalar[%u]=0x%" PRIx64 "\n", i, h->scalarIn[i]);
    }
}

/* WaitRequest until a header arrives or the time is up; 1 = got one, 0 = time up, -1 = error. */
static int waitOne(io_connect_t c, double until, uint8_t *buffer)
{
    while (nowSeconds() < until) {
        const uint64_t timeout = 1000;
        size_t size = kPianoAneWaitBytes;
        kern_return_t kr = IOConnectCallMethod(c, kPianoAneSelWaitRequest, &timeout, 1, NULL, 0, NULL, NULL, buffer,
                                               &size);
        if (kr == kIOReturnTimeout) continue;
        if (kr != KERN_SUCCESS || size < sizeof(PianoAneRequestHeader)) {
            fprintf(stderr, "ane-control-probe: WaitRequest: 0x%x size=%zu\n", kr, size);
            return -1;
        }
        PianoAneRequestHeader h;
        memcpy(&h, buffer, sizeof h);
        if (h.inlineBytes > size - sizeof h) h.inlineBytes = (uint32_t)(size - sizeof h);
        memcpy(buffer, &h, sizeof h);
        return 1;
    }
    return 0;
}

static int serveRefuse(unsigned seconds, bool dieMidRequest)
{
    io_connect_t c = helper();
    uint8_t *buffer = calloc(1, kPianoAneWaitBytes);
    if (!buffer) return 1;
    const uint64_t yes[2] = {1, 0xd0};   /* h16, the kext's own defaults (PianoAneProperties.h) */
    const kern_return_t kr = IOConnectCallMethod(c, kPianoAneSelSetReady, yes, 2, NULL, 0, NULL, NULL, NULL, NULL);
    printf("SetReady(1, 0xd0): 0x%x\n", kr);
    if (kr != KERN_SUCCESS) {
        free(buffer);
        IOServiceClose(c);
        return 1;
    }
    const double until = nowSeconds() + seconds;
    unsigned calls = 0;
    int got;
    while ((got = waitOne(c, until, buffer)) == 1) {
        PianoAneRequestHeader h;
        memcpy(&h, buffer, sizeof h);
        const uint8_t *bytes = buffer + sizeof h;
        printHeader(&h);
        if (h.kind == kPianoAneKindCallCancelled) {
            printf("  cancelled: Complete 0x%x\n", complete(c, h.requestId, kIOReturnAborted));
            continue;
        }
        if (h.kind != kPianoAneKindCall) continue;
        if (h.flags & kPianoAneRequestAnnounce) {   /* an answered call's announcement: no work, its call comes later */
            printf("  announcement: no abort completion set\n");
            continue;
        }
        ++calls;
        hex("  in", bytes, h.inlineBytes);
        if (dieMidRequest) {
            printf("die-mid-request: exiting with request %" PRIu64 " not completed\n", h.requestId);
            fflush(stdout);
            _exit(0);
        }
        tryRanges(c, &h, bytes);
        printf("  Complete(kIOReturnUnsupported) 0x%x\n", complete(c, h.requestId, kIOReturnUnsupported));
        fflush(stdout);
    }
    printf("served %u calls\n", calls);
    free(buffer);
    IOServiceClose(c);
    return got < 0 ? 1 : (dieMidRequest && !calls ? 1 : 0);
}

/* The user client this process just opened: the service's child whose IOUserClientCreator names this pid (a connection
 * port does not answer IOObjectGetClass). */
static void userClientClass(io_service_t service, io_name_t name)
{
    char creator[32];
    snprintf(creator, sizeof creator, "pid %d,", getpid());
    strlcpy(name, "?", sizeof(io_name_t));
    io_iterator_t it = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(service, kIOServicePlane, &it) != KERN_SUCCESS) return;
    for (io_object_t child; (child = IOIteratorNext(it)); IOObjectRelease(child)) {
        CFTypeRef value = IORegistryEntryCreateCFProperty(child, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
        char text[128] = "";
        if (value && CFGetTypeID(value) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)value, text, sizeof text, kCFStringEncodingUTF8);
        }
        if (value) CFRelease(value);
        if (strncmp(text, creator, strlen(creator))) continue;
        IOObjectGetClass(child, name);
        /* The sandbox's iokit-user-client-class filter matches superclasses too. */
        printf("user client %s: conforms H11ANEInDirectPathClient=%d H11ANEInUserClient=%d\n", name,
               IOObjectConformsTo(child, "H11ANEInDirectPathClient"), IOObjectConformsTo(child, "H11ANEInUserClient"));
    }
    IOObjectRelease(it);
}

static int openClient(const char *service, uint32_t type)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(service));
    if (!s) {
        fprintf(stderr, "ane-control-probe: no %s\n", service);
        return 1;
    }
    io_connect_t c = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(s, mach_task_self(), type, &c);
    io_name_t name = "-";
    if (kr == KERN_SUCCESS) userClientClass(s, name);
    printf("open %s type=%u: 0x%x class=%s\n", service, type, kr, name);
    if (c) IOServiceClose(c);
    IOObjectRelease(s);
    return kr == KERN_SUCCESS ? 0 : 1;
}

static int selfTest(void)
{
    int failed = 0;
#define PROBE_CHECK(e) do { if (!(e)) { fprintf(stderr, "self-test: %s\n", #e); failed = 1; } } while (0)
    PROBE_CHECK(sizeof(PianoAneRequestHeader) == 136);
    PROBE_CHECK(kPianoAneWaitBytes == 136 + 0xc50);
    PROBE_CHECK(sizeof(PianoAneSurfaceInfo) == 56);
    PROBE_CHECK(sizeof(PianoAneStats) == 8 + 8 * kPianoAneStatCount);
    PROBE_CHECK(strcmp(kStatNames[0], "opens_regular") == 0);
    PROBE_CHECK(strcmp(kStatNames[kPianoAneStatCount - 1], "events_waiting") == 0);
    PROBE_CHECK(kPianoAneControlVersion == 2 && kPianoAneRequestAnswered == 2 && kPianoAneRequestAnnounce == 4);
    PROBE_CHECK(kPianoAneMaxHeld == kPianoAneMaxInFlight / 2 && kPianoAneMaxHeldPerClient == kPianoAneMaxInFlight / 4);
    uint8_t blob[0x40];
    memset(blob, 0xff, sizeof blob);
    const uint64_t base = 0x100004000ull, length = 0x180000ull;
    memcpy(blob + 12, &base, 8);
    memcpy(blob + 20, &length, 8);
    Range r[kProbeMaxTries];
    const uint32_t n = scanRanges(blob, sizeof blob, r, kProbeMaxTries);
    PROBE_CHECK(n == 1 && r[0].offset == 12 && r[0].base == base && r[0].length == length);
    PROBE_CHECK(scanRanges(blob, 15, r, kProbeMaxTries) == 0);
    memset(blob, 0, sizeof blob);
    PROBE_CHECK(scanRanges(blob, sizeof blob, r, kProbeMaxTries) == 0);
#undef PROBE_CHECK
    printf("ane-control-probe: self-test %s\n", failed ? "FAILED" : "passed");
    return failed;
}

static unsigned number(const char *s)
{
    char *end = NULL;
    const unsigned long v = strtoul(s, &end, 0);
    if (!*s || *end || v > 0xffffffffu) {
        fprintf(stderr, "ane-control-probe: not a number: %s\n", s);
        exit(2);
    }
    return (unsigned)v;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "self-test") && argc == 2) return selfTest();
    if (!strcmp(mode, "hello") && argc == 2) {
        IOServiceClose(helper());
        return 0;
    }
    if (!strcmp(mode, "stats") && argc == 2) return stats();
    if (!strcmp(mode, "ready") && argc == 5) return ready(number(argv[2]), argv[3], number(argv[4]));
    if (!strcmp(mode, "serve-refuse") && argc == 3) return serveRefuse(number(argv[2]), false);
    if (!strcmp(mode, "die-mid-request") && argc <= 3) return serveRefuse(argc == 3 ? number(argv[2]) : 60, true);
    if (!strcmp(mode, "open") && argc == 4) return openClient(argv[2], number(argv[3]));
    fprintf(stderr, "usage: ane-control-probe hello | stats | ready TYPE ARCH SECONDS | serve-refuse SECONDS |\n"
                    "       die-mid-request [SECONDS] | open SERVICE TYPE | self-test\n");
    return 2;
}
