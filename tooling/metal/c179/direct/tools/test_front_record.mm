/* SPDX-License-Identifier: MIT */
// Host unit test of the front-end recorder (DirectFrontRecord.inc), the cases of the 12-24 review (W-167):
//   1 trigger and output paths: FIFO / symlink / foreign-owner / writable trigger, planted output file, FIFO or
//     symlink, writable directory, output mode 0600;
//   2 re-triggering: one capture per token, the hard cap per capture, the budget per directory and boot;
//   3 command buffers and encoders of an earlier capture write nothing into a later one;
//   4 a capture ends at its time with no further command buffer, at the cap at once, and at exit() with its eof;
//   5 an Objective-C exception or std::bad_alloc inside the recorder ends the capture (eof ... error=1), never the call.
// Run by test-front-record.sh (plain and with ASan/UBSan). The trigger owner is this process's uid here (the host
// cannot create a root-owned file); everything else is the production code.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mach/mach_time.h>
#include <new>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <utility>

static uid_t gTestTriggerOwner = getuid();
#define DIRECT_RECORD_TRIGGER_OWNER (gTestTriggerOwner)
#include "../DirectFrontRecord.inc"

extern char** environ;

static void directRecordDescribeRenderPipeline(id, char* out, size_t size) { std::snprintf(out, size, "1 0 0 80"); }

@interface FakeCommandBuffer : NSObject
@end
@implementation FakeCommandBuffer
@end
@interface FakeQueue : NSObject
@end
@implementation FakeQueue
@end
@interface FakeBuffer : NSObject
@end
@implementation FakeBuffer
- (NSUInteger)length { return 4096; }
- (MTLResourceOptions)resourceOptions { return 0; }
- (id)heap { return nil; }
@end
@interface ThrowingBuffer : FakeBuffer
@end
@implementation ThrowingBuffer
- (NSUInteger)length { @throw [NSException exceptionWithName:NSMallocException reason:@"test" userInfo:nil]; }
@end
@interface BadAllocBuffer : FakeBuffer
@end
@implementation BadAllocBuffer
- (NSUInteger)length { throw std::bad_alloc(); }
@end

static int gFailures = 0;
#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            ++gFailures;                                                                                              \
            std::printf("FAIL %s:%d %s: ", __func__, __LINE__, #cond);                                               \
            std::printf(__VA_ARGS__);                                                                                 \
            std::printf("\n");                                                                                        \
        }                                                                                                             \
    } while (0)

static std::string makeDirectory(mode_t mode = 0700)
{
    const char* base = std::getenv("FRONT_RECORD_TEST_DIR");   // test-front-record.sh's own folder
    std::string path = std::string(base && *base ? base : "/tmp") + "/case.XXXXXX";
    const char* dir = mkdtemp(path.data());
    chmod(dir, mode);
    return dir;
}

static std::string slurp(const std::string& path)
{
    std::string text;
    if (FILE* f = std::fopen(path.c_str(), "r")) {
        char chunk[4096];
        size_t n;
        while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0)
            text.append(chunk, n);
        std::fclose(f);
    }
    return text;
}

static bool exists(const std::string& path)
{
    struct stat st {};
    return lstat(path.c_str(), &st) == 0;
}

static std::string lastLine(const std::string& text)
{
    if (text.empty())
        return "";
    const size_t end = text.back() == '\n' ? text.size() - 1 : text.size();
    const size_t start = text.rfind('\n', end - 1);
    return text.substr(start == std::string::npos ? 0 : start + 1, end - (start == std::string::npos ? 0 : start + 1));
}

static void writeTrigger(const std::string& dir, const std::string& content, mode_t mode = 0600)
{
    const std::string path = dir + "/piano-frontend-record.WindowServer";
    const std::string temp = path + ".new";
    FILE* f = std::fopen(temp.c_str(), "w");
    std::fputs(content.c_str(), f);
    std::fclose(f);
    chmod(temp.c_str(), mode);
    rename(temp.c_str(), path.c_str());
}

static std::string output(const std::string& dir, const char* token)
{
    return dir + "/piano-frontend-record.WindowServer." + token + ".pfr";
}

static directrecord::Recorder& recorder(const std::string& dir)
{
    directrecord::gGate.store(2);
    return *new directrecord::Recorder("WindowServer", dir.c_str());   // lives to the end (its timer refers to it)
}

// Writes `count` encoder-free lines through the hook helper the front end uses.
static void bufferOps(directrecord::Recorder& r, id cb, int count)
{
    for (int i = 0; i < count; ++i)
        directRecordBufferOp(cb, "waitdone", nil, {}, r);
}

static uint64_t milliseconds()
{
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t;
        mach_timebase_info(&t);
        return t;
    }();
    return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

// --- 1: trigger and output paths -------------------------------------------------------------------------------

static void testValidCapture()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1 seconds=5\n");
    FakeCommandBuffer* cb = [FakeCommandBuffer new];
    CHECK(r.attach(cb, [FakeQueue new]), "a root-owned (here: own-uid) trigger with a token starts a capture");
    bufferOps(r, cb, 3);
    r.closeAtExitForTest();
    const std::string text = slurp(output(dir, "t1"));
    CHECK(text.rfind("pfr 1 program=WindowServer seconds=5 source=record\n", 0) == 0, "header: %s", text.c_str());
    CHECK(lastLine(text) == "eof 7", "eof line: '%s'", lastLine(text).c_str());
    struct stat st {};
    lstat(output(dir, "t1").c_str(), &st);
    CHECK(S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600, "output mode %o", st.st_mode & 0777);
    std::printf("ok 1 valid capture: header, lines, eof, mode 0600\n");
}

static void testFifoTrigger()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    mkfifo((dir + "/piano-frontend-record.WindowServer").c_str(), 0600);
    const uint64_t t0 = milliseconds();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a FIFO trigger starts nothing");
    CHECK(milliseconds() - t0 < 500, "a FIFO trigger must not block (took %llu ms)", milliseconds() - t0);
    std::printf("ok 1 FIFO trigger: no stall, no capture\n");
}

static void testSymlinkTrigger()
{
    const std::string dir = makeDirectory();
    const std::string elsewhere = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(elsewhere, "token=t1\n");
    symlink((elsewhere + "/piano-frontend-record.WindowServer").c_str(), (dir + "/piano-frontend-record.WindowServer").c_str());
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a symlinked trigger starts nothing");
    CHECK(!exists(output(dir, "t1")), "no output");
    std::printf("ok 1 symlink trigger: refused\n");
}

static void testForeignAndWritableTrigger()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1\n");
    gTestTriggerOwner = getuid() + 1;   // stands for root: a trigger of any other owner does not count
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a trigger of another owner starts nothing");
    gTestTriggerOwner = getuid();
    writeTrigger(dir, "token=t2\n", 0666);
    r.pollSoonForTest();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a group/world-writable trigger starts nothing");
    writeTrigger(dir, "token=t3\n", 0200);
    r.pollSoonForTest();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a trigger the process cannot read starts nothing");
    writeTrigger(dir, "seconds=3\n");
    r.pollSoonForTest();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a trigger without token= starts nothing");
    CHECK(!exists(output(dir, "t1")) && !exists(output(dir, "t2")), "no output");
    std::printf("ok 1 foreign-owner, writable, unreadable and token-less triggers: refused\n");
}

static void testPlantedOutput()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    const std::string victim = dir + "/victim";
    FILE* f = std::fopen(victim.c_str(), "w");
    std::fputs("keep\n", f);
    std::fclose(f);
    symlink(victim.c_str(), output(dir, "t1").c_str());
    writeTrigger(dir, "token=t1\n");
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a planted output symlink: no capture");
    CHECK(slurp(victim) == "keep\n", "the symlink target is untouched: '%s'", slurp(victim).c_str());
    mkfifo(output(dir, "t2").c_str(), 0600);
    writeTrigger(dir, "token=t2\n");
    r.pollSoonForTest();
    const uint64_t t0 = milliseconds();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a planted output FIFO: no capture");
    CHECK(milliseconds() - t0 < 500, "a planted FIFO must not block");
    std::printf("ok 1 planted output symlink / FIFO: refused, target untouched, no stall\n");
}

static void testWritableDirectory()
{
    const std::string dir = makeDirectory(0777);
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1\n");
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "a world-writable directory: recorder off");
    CHECK(directrecord::gGate.load() == directrecord::kOff, "the gate is off for the process");
    CHECK(!exists(output(dir, "t1")), "no output");
    std::printf("ok 1 world-writable directory: recorder off\n");
}

// --- 2: re-triggering and budgets -------------------------------------------------------------------------------

static void testOneCapturePerToken()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1 seconds=1\n");
    FakeCommandBuffer* cb = [FakeCommandBuffer new];
    CHECK(r.attach(cb, [FakeQueue new]), "first capture");
    r.closeAtExitForTest();
    const std::string first = slurp(output(dir, "t1"));
    writeTrigger(dir, "token=t1 seconds=1\n");   // same token, new mtime
    r.pollSoonForTest();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "the same token again: no capture");
    CHECK(slurp(output(dir, "t1")) == first, "the first capture is not reopened");
    unlink((dir + "/piano-frontend-record.WindowServer").c_str());
    r.pollSoonForTest();
    r.attach([FakeCommandBuffer new], [FakeQueue new]);
    writeTrigger(dir, "token=t1\n");             // removed and recreated with the same token
    r.pollSoonForTest();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "recreating the trigger does not re-arm a token");
    // A new recorder (a restarted process) finds the token's file: no capture either.
    directrecord::Recorder& restarted = recorder(dir);
    CHECK(!restarted.attach([FakeCommandBuffer new], [FakeQueue new]), "a restarted process: the token is used");
    writeTrigger(dir, "token=t2\n");
    r.pollSoonForTest();
    CHECK(r.attach([FakeCommandBuffer new], [FakeQueue new]), "a new token: a new capture");
    r.closeAtExitForTest();
    std::printf("ok 2 one capture per token (same token, recreated trigger, restarted process)\n");
}

static void testCapCloses()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1 max_mb=1 seconds=60\n");
    FakeCommandBuffer* cb = [FakeCommandBuffer new];
    CHECK(r.attach(cb, [FakeQueue new]), "capture");
    bufferOps(r, cb, 200000);   // ~2.4 MB of lines
    CHECK(!r.activeForTest(), "the capture ends at the cap, not at a later command buffer");
    const std::string text = slurp(output(dir, "t1"));
    CHECK(text.size() <= (1u << 20), "file %zu bytes, cap 1 MiB", text.size());
    CHECK(lastLine(text).find(" truncated=1") != std::string::npos, "eof truncated: '%s'", lastLine(text).c_str());
    std::printf("ok 2 hard cap: %zu bytes <= 1 MiB, eof truncated=1, capture closed at once\n", text.size());
}

static void testBootBudget()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    const std::string big = dir + "/piano-frontend-record.Earlier.x.pfr";   // sparse: budget counts st_size
    int fd = open(big.c_str(), O_WRONLY | O_CREAT, 0600);
    ftruncate(fd, off_t(directrecord::kBootBudgetBytes - (2u << 20)));
    close(fd);
    writeTrigger(dir, "token=t1 max_mb=64 seconds=60\n");
    FakeCommandBuffer* cb = [FakeCommandBuffer new];
    CHECK(r.attach(cb, [FakeQueue new]), "2 MiB of budget left: a capture, cut to it");
    bufferOps(r, cb, 400000);
    const std::string text = slurp(output(dir, "t1"));
    CHECK(text.size() <= (2u << 20), "capture %zu bytes within the 2 MiB left", text.size());
    fd = open(big.c_str(), O_WRONLY);
    ftruncate(fd, off_t(directrecord::kBootBudgetBytes));
    close(fd);
    writeTrigger(dir, "token=t2\n");
    r.pollSoonForTest();
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "the boot budget is spent: no capture");
    CHECK(!exists(output(dir, "t2")), "no output");
    std::printf("ok 2 boot budget: the last capture cut to it (%zu bytes), then none\n", text.size());
}

// --- 3: objects of an earlier capture -------------------------------------------------------------------------

static void testEarlierCaptureObjects()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1 seconds=60\n");
    FakeCommandBuffer* a = [FakeCommandBuffer new];
    FakeCommandBuffer* before = [FakeCommandBuffer new];   // created before any capture: never attached
    CHECK(r.attach(a, [FakeQueue new]), "capture 1");
    const uint32_t oldEncoder = directRecordEncoder(a, "blit", -1, r);
    CHECK(oldEncoder != 0, "an encoder of capture 1");
    r.closeAtExitForTest();
    writeTrigger(dir, "token=t2 seconds=60\n");
    r.pollSoonForTest();
    FakeCommandBuffer* b = [FakeCommandBuffer new];
    CHECK(r.attach(b, [FakeQueue new]), "capture 2");
    directRecordBufferOp(a, "waitdone", nil, {}, r);               // late call on capture 1's buffer
    directRecordOp(oldEncoder, "fill", {directRecValue(1)}, r);    // late op on capture 1's encoder
    CHECK(directRecordEncoder(a, "blit", -1, r) == 0, "no new encoder for capture 1's buffer");
    directRecordBufferOp(before, "waitdone", nil, {}, r);          // a buffer from before any capture
    const uint32_t newEncoder = directRecordEncoder(b, "blit", -1, r);
    CHECK(newEncoder > oldEncoder, "encoder numbers keep counting (%u > %u)", newEncoder, oldEncoder);
    directRecordOp(newEncoder, "end", {}, r);
    r.closeAtExitForTest();
    const std::string text = slurp(output(dir, "t2"));
    CHECK(text.find("waitdone") == std::string::npos, "capture 2 has no waitdone: %s", text.c_str());
    CHECK(text.find(" fill ") == std::string::npos, "capture 2 has no op of capture 1's encoder");
    char expect[64];
    std::snprintf(expect, sizeof(expect), "blit %u ", newEncoder);
    CHECK(text.find(expect) != std::string::npos, "capture 2 has its own encoder: %s", text.c_str());
    std::printf("ok 3 earlier-capture and pre-capture buffers / encoders write nothing into capture 2\n");
}

// --- 4: expiry and exit -----------------------------------------------------------------------------------------

static void testExpiryWithoutTraffic()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    writeTrigger(dir, "token=t1 seconds=1\n");
    FakeCommandBuffer* cb = [FakeCommandBuffer new];
    CHECK(r.attach(cb, [FakeQueue new]), "capture");
    bufferOps(r, cb, 5);
    usleep(1700 * 1000);   // no command buffer, no call: only the capture timer runs
    CHECK(!r.activeForTest(), "the capture ended at its time");
    const std::string text = slurp(output(dir, "t1"));
    CHECK(lastLine(text) == "eof 9", "flushed with eof: '%s'", lastLine(text).c_str());
    bufferOps(r, cb, 5);   // a late call after the end writes nothing
    CHECK(slurp(output(dir, "t1")) == text, "nothing after the end");
    std::printf("ok 4 expiry with no further command buffer: closed and flushed by the timer\n");
}

static int childExit(const char* dir)
{
    directrecord::Recorder& r = recorder(dir);
    FakeCommandBuffer* cb = [FakeCommandBuffer new];
    if (!r.attach(cb, [FakeQueue new]))
        return 3;
    bufferOps(r, cb, 100);
    std::exit(0);   // the atexit hook ends the capture
}

static void testExitFlush(const char* self)
{
    const std::string dir = makeDirectory();
    writeTrigger(dir, "token=t1 seconds=60\n");
    pid_t pid = 0;
    const char* argv[] = {self, "--child-exit", dir.c_str(), nullptr};
    CHECK(posix_spawn(&pid, self, nullptr, nullptr, const_cast<char**>(argv), environ) == 0, "spawn");
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child exit status %d", status);
    const std::string text = slurp(output(dir, "t1"));
    CHECK(lastLine(text) == "eof 104", "exit wrote the tail and eof: '%s'", lastLine(text).c_str());
    std::printf("ok 4 exit(): all lines and the eof line written\n");
}

// --- 5: exceptions inside the recorder -------------------------------------------------------------------------

static void testExceptions()
{
    for (int kind = 0; kind < 2; ++kind) {
        const std::string dir = makeDirectory();
        directrecord::Recorder& r = recorder(dir);
        writeTrigger(dir, "token=t1 seconds=60\n");
        FakeCommandBuffer* cb = [FakeCommandBuffer new];
        CHECK(r.attach(cb, [FakeQueue new]), "capture");
        const uint32_t encoder = directRecordEncoder(cb, "blit", -1, r);
        id bad = kind == 0 ? (id)[ThrowingBuffer new] : (id)[BadAllocBuffer new];
        bool returned = false;
        try {
            directRecordOp(encoder, "fill", {directRecObject(bad), directRecValue(0), directRecValue(16)}, r);
            returned = true;
        } catch (...) {
        }
        CHECK(returned, "%s escaped the recorder", kind == 0 ? "an Objective-C exception" : "std::bad_alloc");
        CHECK(!r.activeForTest() && r.errorsForTest() == 1, "the capture ended with one counted error");
        const std::string text = slurp(output(dir, "t1"));
        CHECK(lastLine(text).find(" error=1") != std::string::npos, "eof error=1: '%s'", lastLine(text).c_str());
        CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "no new capture without a new token");
        std::printf("ok 5 %s inside a hook: caught, capture ended with error=1\n",
                    kind == 0 ? "Objective-C exception" : "std::bad_alloc");
    }
}

static void testIdle()
{
    const std::string dir = makeDirectory();
    directrecord::Recorder& r = recorder(dir);
    CHECK(!r.attach([FakeCommandBuffer new], [FakeQueue new]), "no trigger: idle");
    CHECK(directrecord::gGate.load() > 2, "the gate holds the next poll time");
    std::printf("ok idle: no trigger, no capture\n");
}

int main(int argc, char** argv)
{
    alarm(120);   // a blocking open or a lost wake-up fails the test instead of hanging it
    @autoreleasepool {
        class_addProtocol([FakeCommandBuffer class], @protocol(MTLCommandBuffer));
        class_addProtocol([FakeQueue class], @protocol(MTLCommandQueue));
        class_addProtocol([FakeBuffer class], @protocol(MTLBuffer));
        if (argc == 3 && std::strcmp(argv[1], "--child-exit") == 0)
            return childExit(argv[2]);
        testIdle();
        testValidCapture();
        testFifoTrigger();
        testSymlinkTrigger();
        testForeignAndWritableTrigger();
        testPlantedOutput();
        testWritableDirectory();
        testOneCapturePerToken();
        testCapCloses();
        testBootBudget();
        testEarlierCaptureObjects();
        testExpiryWithoutTraffic();
        testExitFlush(argv[0]);
        testExceptions();
    }
    std::printf(gFailures ? "FAIL front-record: %d checks failed\n" : "PASS front-record: all cases\n", gFailures);
    return gFailures ? 1 : 0;
}
