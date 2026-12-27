// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoHelper system task. The installed process holds the control connection without
// publishing an engine. It has no executor, model store or SetReady path. The proof
// program (anehelper_proof.c) is a separate executable and never staged here.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "PianoAneControl.h"

static volatile sig_atomic_t stopping;

static void on_stop(int sig)
{
    (void)sig;
    stopping = 1;
}

// PianoHelper opens stderr in append mode. We write only at startup and exit,
// so rotate here, including across repeated short-lived starts.
static void rotate_log(void)
{
    struct stat st;
    char path[PATH_MAX], old[PATH_MAX + 2];
    if (fstat(STDERR_FILENO, &st) || !S_ISREG(st.st_mode) || st.st_size <= (1 << 20) ||
        fcntl(STDERR_FILENO, F_GETPATH, path)) return;
    snprintf(old, sizeof old, "%s.1", path);
    if (rename(path, old)) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, st.st_mode & 0777);
    if (fd < 0) return;
    dup2(fd, STDERR_FILENO);
    close(fd);
}

// An older kext forwards on attach. Read this property on the very service
// we will open, before an open could affect clients.
static int forwards_when_ready(io_service_t service)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("ForwardsWhenReady"), kCFAllocatorDefault, 0);
    int yes = value == kCFBooleanTrue;
    if (value) CFRelease(value);
    return yes;
}

static int attached(io_connect_t conn)
{
    const uint64_t version = kPianoAneControlVersion;
    uint64_t hello[4] = {0};
    uint32_t n = 4;
    kern_return_t kr = IOConnectCallMethod(conn, kPianoAneSelHello, &version, 1, NULL, 0, hello, &n, NULL, NULL);
    if (kr || !n || hello[0] != version) {
        // PianoAneControlUserClient::hello returns Unsupported on an ABI mismatch.
        // Error replies carry no version. A missing result is not a refusal.
        const int incompatible = kr == kIOReturnUnsupported || (!kr && n && hello[0] != version);
        fprintf(stderr, "hello rc=0x%x kext-version=%llu helper-version=%u %s\n", kr,
                (unsigned long long)hello[0], kPianoAneControlVersion, incompatible ? "incompatible" : "retry");
        return incompatible ? 0 : 1;
    }
    fprintf(stderr, "attached pid=%d version=%u\n", getpid(), kPianoAneControlVersion);
    // Client-close notices can still arrive. Bound the wait even if TERM was
    // delivered just before entering the interruptible kernel call.
    while (!stopping) {
        const uint64_t ms = 2000;
        uint8_t buf[kPianoAneWaitBytes];
        size_t size = sizeof buf;
        kr = IOConnectCallMethod(conn, kPianoAneSelWaitRequest, &ms, 1, NULL, 0, NULL, NULL, buf, &size);
        if (kr == kIOReturnTimeout || kr == kIOReturnAborted) continue;
        if (kr || size < sizeof(PianoAneRequestHeader)) {
            fprintf(stderr, "wait rc=0x%x bytes=%zu\n", kr, size);
            return 1;
        }
        PianoAneRequestHeader header;
        memcpy(&header, buf, sizeof header);
        if (header.kind == kPianoAneKindCall) {
            fprintf(stderr, "unexpected client call while inert\n");
            return 1;
        }
    }
    return 0;
}

static int run(void)
{
    // Allow late publication at boot and an old process releasing the service.
    // If still missing or busy, PianoHelper retries on its normal throttle.
    const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 5000000000ull;
    while (!stopping) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kPianoAneControlClass));
        if (service) {
            if (!forwards_when_ready(service)) {
                IOObjectRelease(service);
                fprintf(stderr, "no ForwardsWhenReady, leaving control unopened\n");
                return 0;
            }
            if (stopping) {
                IOObjectRelease(service);
                return 0;
            }
            io_connect_t conn = IO_OBJECT_NULL;
            kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
            IOObjectRelease(service);
            if (!kr) {
                int result = stopping ? 0 : attached(conn);
                IOServiceClose(conn);
                return result;
            }
            if (kr != kIOReturnExclusiveAccess) {
                fprintf(stderr, "open rc=0x%x\n", kr);
                return 1;
            }
        }
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= end) {
            fprintf(stderr, "%s %s after 5 s\n", kPianoAneControlClass, service ? "busy" : "absent");
            return 1;
        }
        if (!stopping) usleep(100000);
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction action = {.sa_handler = on_stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL)) return 1;
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        printf("piano-aned-helper advertise=0 control=%u\n", kPianoAneControlVersion);
        return 0;
    }
    if (argc != 1) return 2;
    rotate_log();
    fprintf(stderr, "start pid=%d advertise=0 control=%u\n", getpid(), kPianoAneControlVersion);
    int result = run();
    fprintf(stderr, "exit handled=0 announced=0 stop=%d status=%d\n", (int)stopping, stopping ? 0 : result);
    return stopping ? 0 : result;
}
