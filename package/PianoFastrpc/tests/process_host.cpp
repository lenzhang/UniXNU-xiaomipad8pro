// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// PianoFastrpcProcess.cpp against a DSP on a thread of its own (fake_dsp.h), with real concurrency (process_shim.h): one
// DSP process per client, its end in every state a client can die in, what goes back when, and what one client can never do
// to another. idle() closes every case: no process, thread, message or byte is left on either side.
//   usage: process_host [CASE...]    environment: PF_TEST_LOG=1 prints the driver's log, PF_TEST_SEED picks the storm's order
#define PF_PROCESS_HOST_TEST
#include "../PianoFastrpcProcess.cpp"
#include "fake_dsp.h"
#include "user_client_maps.h"
#include <memory>
#include <random>
#include <string>

static std::atomic<unsigned> checks, failures;
static void check(bool good, int line, const char *what) {
    ++checks;
    if (!good) {++failures; printf("FAIL line %d: %s\n", line, what);}
}
#define CHECK(x) check(x, __LINE__, #x)
#define CHECK_EQ(a, b) do { const long long va_ = (long long)(a), vb_ = (long long)(b); ++checks; if (va_ != vb_) { ++failures; \
    printf("FAIL line %d: %s == %s (%#llx != %#llx)\n", __LINE__, #a, #b, va_, vb_); } } while (0)

using dsp::cdsp;
using Clock = std::chrono::steady_clock;
static void nap(int ms) {std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
static int since(Clock::time_point t) {
    return (int)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}
constexpr int kTimeoutMs = PF_UC_INVOKE_MS / procshim::kSpeed;       // the driver's own limit, in this test's time
constexpr uint32_t kPatience = 4 * PF_UC_INVOKE_MS;     // for a call that waits for what the case does
template<class Condition> static bool eventually(Condition c, int ms = 4 * kTimeoutMs) {
    for (const auto start = Clock::now(); since(start) < ms; nap(1)) if (c()) return true;
    return c();
}

// ---- what PianoFastrpc.cpp gives ----
static std::atomic<int> openFiles, readDelay, missingFiles, readers;
static std::atomic<bool> readsHeld;                     // a library's file is read: the reverse call stays in service
static std::atomic<unsigned> traces, errorsLogged;
void pf_say(const char *format, ...) {
    if (!strncmp(format, "invoke: client ", 15)) ++traces;
    if (!strncmp(format, "invoke: error ", 14)) ++errorsLogged;
    static const bool print = getenv("PF_TEST_LOG");
    procshim::mayBlock("logs under the innermost lock");
    if (!print) return;
    char line[400];
    va_list list;
    va_start(list, format);
    vsnprintf(line, sizeof line, format, list);
    va_end(list);
    printf("  %s\n", line);
}
const char *pf_library_path() {return "/lib";}
int pf_file_open(const char *path, void **file, uint64_t *size) {
    if (missingFiles) return ENOENT;
    const bool shell = !strcmp(path, PF_DSPA_SHELL);
    if (!shell && strncmp(path, "/lib/lib", 8)) return ENOENT;
    ++openFiles;
    *size = shell ? dsp::kShellBytes : dsp::kLibraryBytes;
    *file = reinterpret_cast<void *>((uintptr_t)(shell ? 0 : (uint8_t)path[strlen(path) - 1]) + 1);
    return 0;
}
int pf_file_read(void *file, uint64_t offset, void *to, uint32_t bytes) {
    if (readDelay) nap(readDelay);
    ++readers;
    while (readsHeld) nap(1);
    --readers;
    for (uint32_t i = 0; i < bytes; ++i)
        static_cast<uint8_t *>(to)[i] = dsp::fileByte((uint32_t)((uintptr_t)file - 1), offset + i);
    return 0;
}
void pf_file_close(void *) {--openFiles;}

// ---- the driver's worker, as PianoFastrpc.cpp's runWorker ----
static std::atomic<bool> stopping;
static std::atomic<unsigned> channelOpens;
static std::thread worker;
static uint64_t idleBytes, idleRoot;
static int64_t idleObjects;
static void runWorker() {
    CHECK_EQ(pf_process_start(), 0);
    while (!stopping) {
        if (!cdsp->up) {nap(1); continue;}
        if (!pf_channel_open()) {
            ++channelOpens;
            pf_channel_serve();
            if (stopping) break;
        }
        pf_channel_close();
    }
    pf_process_stop();
}
static PfProcessFacts facts() {PfProcessFacts f; pf_process_facts(&f); return f;}
static unsigned lines() {
    PfProcessLine line;
    unsigned n = 0;
    for (uint32_t id = 0; pf_process_line(id, &line); id = line.id) ++n;
    return n;
}
static size_t dspProcesses() {
    size_t n = 0;
    cdsp->sync([&] {n = cdsp->processes.size();});
    return n;
}
// Nothing is left of any client, on both sides.
static void idleAt(int line) {
    const bool quiet = eventually([] {
        return !lines() && !procshim::kernelThreads && procshim::memoryBytes() == idleBytes && procshim::objects == idleObjects;
    });
    if (!quiet)
        printf("     left: %u processes, %d threads, %lld bytes, %lld objects\n", lines(), (int)procshim::kernelThreads,
               (long long)(procshim::memoryBytes() - idleBytes), (long long)(procshim::objects - idleObjects));
    check(quiet, line, "everything is back at idle");
    check(!dsp::activeClients, line, "no FastRPC DDR demand at idle");
    check(!dspProcesses(), line, "the DSP has no process left");
    check(!procshim::userDescriptors && !procshim::prepared, line, "all inline mappings released");
    check(!openFiles, line, "no file is open");
    check(!cdsp->broken, line, "the driver kept the DSP's rules");
    check(!procshim::memory.faults, line, "the DSP met no missing page");
    check(!procshim::errors, line, "the kernel's rules were kept");
    check(!facts().calls && !facts().stuck && !facts().live, line, "the counters agree");
    cdsp->broken = procshim::memory.faults = procshim::errors = 0;
    IOLockLock(gBigLock);
    unsigned messages = 0;
    for (const PfMessage *m : gMessages) messages += m != nullptr;
    const bool rootFree = !gRoot->tidSlots && gRoot->zones.payloads.used_bytes == idleRoot;
    IOLockUnlock(gBigLock);
    check(!messages && rootFree, line, "no message is left in the table");
}
#define IDLE() idleAt(__LINE__)

// ---- a client process ----
static PfOwner newOwner() {
    static std::atomic<uint64_t> processes{0};
    return {++processes, 7};
}
struct Client {
    procshim::Task task;
    const PfOwner owner;
    PfClient *uc;
    explicit Client(PfOwner o = newOwner()) : owner(o), uc(pf_uc_open(o)) {}   // another client's owner: a second connection of it
    std::mutex mutex;
    std::set<procshim::Thread *> threads;
    bool closed = false;

    // A call from one of the process's threads.
    struct Entry {
        Client &client;
        procshim::Thread thread;
        procshim::Thread *const before = procshim::current;
        explicit Entry(Client &c) : client(c) {
            thread.task = &c.task;
            procshim::current = &thread;
            std::lock_guard<std::mutex> guard(c.mutex);
            thread.aborted = c.task.exiting.load();
            c.threads.insert(&thread);
        }
        ~Entry() {
            std::lock_guard<std::mutex> guard(client.mutex);
            client.threads.erase(&thread);
            procshim::current = before;
        }
    };
    struct Data {void *bytes; uint64_t length; bool output; int32_t buffer = 0;};
    int invoke(uint32_t handle, uint32_t method, std::initializer_list<Data> data, int32_t *status,
               uint32_t timeoutMs = PF_UC_INVOKE_MS, uint64_t indirect = 0) {
        Entry entry(*this);
        PfKernArg args[4] = {};
        PfWireArg wire[4] = {};
        uint32_t n = 0, outs = 0;
        int rc = 0;
        for (const Data &d : data) {
            args[n] = {&task, (uintptr_t)d.bytes, d.length, 0, nullptr, (uint8_t)d.output};
            if (d.buffer) rc = pf_uc_buffer_pin(uc, d.buffer, d.length, &args[n].dsp, &args[n].memory);
            if (rc) break;
            outs += d.output;
            ++n;
        }
        if (!rc) rc = pf_uc_invoke(uc, handle, pf_sc(method, n - outs, outs), args, n, wire, status, timeoutMs, indirect);
        for (const PfKernArg &a : args) if (a.memory) a.memory->release();
        return rc;
    }
    // remote_handle_open: the module's handle, or a negative errno.
    int open(const char *name, uint32_t timeoutMs = PF_UC_INVOKE_MS) {
        uint8_t in[8], out[8] = {}, text[64];
        pf_put32(in, (uint32_t)strlen(name) + 1);
        pf_put32(in + 4, sizeof text);
        int32_t status = 0;
        const int rc = invoke(PF_LOCAL_REMOTECTL, 0, {{in, 8, false}, {const_cast<char *>(name), strlen(name) + 1, false},
                                                     {out, 8, true}, {text, sizeof text, true}}, &status, timeoutMs);
        return rc ? -rc : status || pf_get32(out + 4) ? -EIO : (int)pf_get32(out);
    }
    int closeModule(int handle) {
        uint8_t in[4], out[4], text[4];
        pf_put32(in, (uint32_t)handle);
        int32_t status = 0;
        const int rc = invoke(PF_LOCAL_REMOTECTL, 1, {{in, 4, false}, {out, 4, true}, {text, 4, true}}, &status);
        return rc ? rc : status;
    }
    // 0 when the DSP gave back every byte plus one.
    int echo(int handle, size_t bytes = 200, int delay = -1) {
        std::vector<uint8_t> in(bytes), out(bytes);
        for (size_t i = 0; i < bytes; ++i) in[i] = (uint8_t)(i * 3 + bytes + (uintptr_t)this / 64);
        if (delay >= 0) pf_put32(in.data(), (uint32_t)delay);
        int32_t status = 0;
        const int rc = invoke((uint32_t)handle, delay < 0 ? dsp::ECHO : dsp::SLOW,
                              {{in.data(), bytes, false}, {out.data(), bytes, true}}, &status);
        if (rc || status) return rc ? rc : status;
        for (size_t i = 0; i < bytes; ++i) if (out[i] != (uint8_t)(in[i] + 1)) return -1;
        return 0;
    }
    int plain(int handle, uint32_t method, uint32_t timeoutMs = PF_UC_INVOKE_MS, uint32_t value = 0) {
        uint8_t in[4];
        pf_put32(in, value);
        int32_t status = 0;
        const int rc = invoke((uint32_t)handle, method, {{in, 4, false}}, &status, timeoutMs);
        return rc ? rc : status;
    }
    int buffer(uint32_t bytes, uint64_t *va = nullptr) {
        Entry entry(*this);
        int32_t handle = 0, status = 0;
        if (pf_uc_alloc_buffer(uc, bytes, 0, &handle)) return 0;
        uint64_t mapped = 0;
        if (va && pf_uc_memmap(uc, handle, 2, 0, bytes, &mapped, &status)) return 0;
        if (va) *va = mapped;
        return handle;
    }
    uint32_t word(int buffer) {
        auto *memory = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(uc, buffer));
        if (!memory) return 0;
        const uint32_t value = pf_get32(memory->host);
        memory->release();
        return value;
    }
    uint32_t id() {return uc->process ? uc->process->id : 0;}

    // What XNU does when the process is killed: its threads' waits are aborted, then its ports go.
    void abort() {
        std::lock_guard<std::mutex> guard(mutex);
        task.exiting = true;
        for (procshim::Thread *t : threads) t->aborted = true;
    }
    void kill() {abort(); close();}
    void close() {
        if (closed) return;
        closed = true;
        pf_uc_close(uc);
    }
    ~Client() {
        close();
        CHECK(eventually([this] {std::lock_guard<std::mutex> guard(mutex); return threads.empty();}));
        pf_uc_destroy(uc);
    }
};

// The graph library's session: a buffer the DSP knows by its fd, a queue, and a thread that waits for "answer ready". The
// library's run looks for its answer again after the queue's 1 s timeout when no signal came.
struct Session {
    Client client;
    uint64_t va = 0;
    int module = 0, buffer = 0;
    std::thread receiver;
    std::mutex mutex;
    std::condition_variable ready;
    unsigned answers = 0, taken = 0;
    std::atomic<bool> receiving{false}, cancelled{false};
    static constexpr int kQueueTimeoutMs = 400;      // DSPQUEUE_TIMEOUT, well above every run here, also on a busy host

    bool open(const char *name = "libqueue.so") {
        module = client.open(name);
        if (module > 0) buffer = client.buffer(8192, &va);
        return module > 0 && buffer > 0;
    }
    void receive() {
        receiving = true;
        receiver = std::thread([this] {
            for (;;) {
                uint8_t out[4] = {};
                int32_t status = 0;
                if (client.invoke((uint32_t)module, dsp::WAIT_SIGNAL, {{out, 4, true}}, &status, 0) || status) break;
                if (pf_get32(out) & dsp::CANCELLED) {cancelled = true; break;}
                {std::lock_guard<std::mutex> guard(mutex); ++answers;}
                ready.notify_all();
            }
            receiving = false;
        });
    }
    bool submit(uint32_t value, int ms) {
        uint8_t in[12];
        pf_put32(in, (uint32_t)buffer);
        pf_put32(in + 4, value);
        pf_put32(in + 8, (uint32_t)ms);
        int32_t status = 0;
        return !client.invoke((uint32_t)module, dsp::RUN, {{in, 12, false}}, &status) && !status;
    }
    // The run's milliseconds, -1 without the right answer.
    int run(uint32_t value, int ms = 2) {
        const auto start = Clock::now();
        if (!submit(value, ms)) return -1;
        {
            std::unique_lock<std::mutex> guard(mutex);
            if (ready.wait_for(guard, std::chrono::milliseconds(kQueueTimeoutMs), [this] {return answers > taken;})) ++taken;
        }
        return client.word(buffer) == value ? since(start) : -1;
    }
    void end() {client.kill(); if (receiver.joinable()) receiver.join();}
    ~Session() {end();}
};

// ---- the cases ----
// The client's buffers may be retired while an earlier call is on the DSP. An independent
// call must finish first, without reclaiming that payload or confusing its completion.
static void directCopies() {
    Client a;
    const int module = a.open("echo");
    CHECK(module > 0);
    const unsigned before = traces, faults = procshim::faultChecks, timeouts = facts().timeouts;
    uint8_t in[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8}, out[9] = {};
    int32_t status = -1;
    const auto echo = [&] {
        return a.invoke(module, dsp::ECHO, {{in + 1, 7, false}, {out + 1, 7, true}}, &status);
    };
    const unsigned first = barriers;
    unsigned transfers = 0;
    procshim::onPrepare = [&] {CHECK_EQ(barriers, first + 2 * transfers++);};
    CHECK_EQ(echo(), 0);
    procshim::onPrepare = {};
    CHECK_EQ(transfers, 2);
    CHECK_EQ(barriers, first + 2);
    CHECK_EQ(status, 0);
    CHECK_EQ(out[0] | out[8], 0);
    for (int i = 1; i <= 7; ++i) CHECK_EQ(out[i], in[i] + 1);
    CHECK_EQ(traces, before);

    // A failed or short input publishes nothing. A failed output retires the already answered call.
    for (const auto direction : {kIODirectionOut, kIODirectionIn}) {
        const unsigned start = barriers;
        procshim::failPrepare = direction;
        CHECK_EQ(echo(), ETIMEDOUT);
        procshim::failPrepare = 0;
        procshim::shortCopy = direction;
        CHECK_EQ(echo(), EIO);
        procshim::shortCopy = 0;
        CHECK_EQ(barriers - start, direction == kIODirectionOut ? 0 : 4);
        CHECK_EQ(procshim::userDescriptors, 0);
        CHECK_EQ(procshim::prepared, 0);
    }
    CHECK_EQ(procshim::faultChecks, faults);
    CHECK_EQ(facts().timeouts, timeouts);
    cdsp->slowHeld = 1;
    std::atomic<int> slow{-1};
    std::thread call([&] {slow = a.echo(module, 129, 0);});
    CHECK(eventually([] {return !cdsp->slowHeld;}));
    CHECK_EQ(procshim::userDescriptors, 0);
    CHECK_EQ(echo(), 0);
    CHECK_EQ(slow, -1);
    cdsp->sync([] {if (cdsp->heldSlow) cdsp->heldSlow();});
    call.join();
    CHECK_EQ(slow, 0);

    // A task fault before send does not hold teardown open. Its old request cannot reach a reused id.
    std::atomic<bool> paused{false}, resume{false};
    std::thread staging([&] {
        procshim::onPrepare = [&] {paused = true; CHECK(eventually([&] {return resume.load();}));};
        CHECK_EQ(a.echo(module), ECONNRESET);
    });
    CHECK(eventually([&] {return paused.load();}));
    CHECK_EQ(pf_uc_end_process(a.uc), 0);
    const int next = a.open("echo");
    CHECK_EQ(a.echo(next), 0);
    resume = true;
    staging.join();
    CHECK_EQ(a.echo(next), 0);
}

// Hold a root MEM_MAP reply. Another handle on the same client must still be usable.
// On channel loss the registration stays uncertain until the DSP confirms the process end.
static void pendingMap() {
    Client a;
    const int module = a.open("echo");
    const int fd = a.buffer(4096), other = a.buffer(4096);
    CHECK(module > 0 && fd > 0 && other > 0);
    for (const bool restart : {false, true}) {
        cdsp->holdMap = true;
        std::atomic<int> result{-1};
        uint64_t va = 0;
        int32_t status = 0;
        std::thread mapping([&] {
            Client::Entry entry(a);
            result = pf_uc_memmap(a.uc, fd, 2, 0, 4096, &va, &status);
        });
        CHECK(eventually([] {return !cdsp->holdMap;}));
        if (restart) {
            a.abort();
            cdsp->restart();
            mapping.join();
            CHECK_EQ(result, EPIPE);
            CHECK(a.uc->buffers[fd - 1].registered);
            CHECK_EQ(pf_uc_free_buffer(a.uc, fd), 0);
            CHECK(a.uc->process->held[fd - 1] != nullptr);
            CHECK(eventually([] {return pf_process_serving();}));
            CHECK_EQ(pf_uc_end_process(a.uc), 0);
            cdsp->unknownReleases = 0;
        } else {
            uint8_t out[4] = {};
            int32_t answer = -1;
            CHECK_EQ(a.invoke(module, dsp::ECHO, {{nullptr, 4, false, other}, {out, 4, true}}, &answer), 0);
            CHECK_EQ(answer, 0);
            CHECK_EQ(pf_get32(out), 0x01010101);
            CHECK_EQ(result, -1);
            // A concurrent free must wait for the outcome. Observe its sleep under the same lock.
            std::atomic<int> freed{-1};
            std::thread retire([&] {freed = pf_uc_free_buffer(a.uc, fd);});
            CHECK(eventually([&] {
                IOLockLock(a.uc->lock);
                const bool asleep = a.uc->lock->wakeups.count(&a.uc->mapping);
                IOLockUnlock(a.uc->lock);
                return asleep;
            }));
            CHECK_EQ(freed, -1);
            cdsp->sync([] {if (cdsp->heldMap) std::exchange(cdsp->heldMap, {})();});
            mapping.join();
            retire.join();
            CHECK_EQ(result, 0);
            CHECK_EQ(freed, EBUSY);
            CHECK_EQ(pf_uc_memunmap(a.uc, fd, va, &status), 0);
        }
    }
}

// One deterministic graph with a mapped intermediate shared by two fake DSP nodes.
// Compare both stages against the same byte-wise reference, including wraparound.
static void transportGraph() {
    Client a;
    const int module = a.open("echo");
    constexpr uint32_t bytes = 4097;
    const int intermediate = a.buffer(bytes);
    CHECK(module > 0 && intermediate > 0);
    std::vector<uint8_t> in(bytes), out(bytes);
    for (unsigned i = 0; i < bytes; ++i) in[i] = (uint8_t)(i * 19 + 7);
    const auto before = facts();
    const uint64_t read = procshim::readBytes, written = procshim::writtenBytes, compute = cdsp->echoNs;
    const unsigned lines = traces, startBarriers = barriers;
    const auto start = Clock::now();
    int32_t status = -1;
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{in.data(), bytes, false}, {nullptr, bytes, true, intermediate}}, &status), 0);
    CHECK_EQ(status, 0);
    status = -1;
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{nullptr, bytes, false, intermediate}, {out.data(), bytes, true}}, &status), 0);
    CHECK_EQ(status, 0);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    const auto after = facts();
    auto *mid = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(a.uc, intermediate));
    CHECK(mid != nullptr);
    unsigned wrong = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        wrong += !mid || mid->host[i] != (uint8_t)(in[i] + 1);
        wrong += out[i] != (uint8_t)(in[i] + 2);
    }
    if (mid) mid->release();
    CHECK_EQ(wrong, 0);
    CHECK_EQ(barriers - startBarriers, 4);
    CHECK_EQ(after.times.samples - before.times.samples, 2);
    CHECK_EQ(after.copied_in - before.copied_in, bytes);
    CHECK_EQ(after.copied_out - before.copied_out, bytes);
    CHECK_EQ(after.mapped - before.mapped, 2 * bytes);
    CHECK_EQ(procshim::readBytes - read, bytes);
    CHECK_EQ(procshim::writtenBytes - written, bytes);
    CHECK_EQ(after.invoke_traces - before.invoke_traces, 0);
    CHECK_EQ(traces - lines, 0);
    printf("   host graph: compared=%u wrong=%u copied_in=%llu copied_out=%llu mapped=%llu invoke_traces=%u "
           "fake_compute_ns=%llu host_elapsed_ns=%lld\n", 2 * bytes, wrong,
           (unsigned long long)(procshim::readBytes - read), (unsigned long long)(procshim::writtenBytes - written),
           (unsigned long long)(after.mapped - before.mapped), traces - lines,
           (unsigned long long)(cdsp->echoNs - compute), (long long)ns);
}

static void lifecycle() {
    const PfProcessFacts before = facts();
    CHECK(pf_process_serving());
    Client a;
    CHECK(a.uc != nullptr);
    CHECK_EQ(a.plain(100, dsp::ECHO), ECONNRESET);      // a module's handle without its process names nothing
    CHECK_EQ(facts().created - before.created, 0);
    CHECK_EQ(a.plain(PF_INIT_HANDLE, 1), EPERM);
    const int module = a.open("libone.so");
    CHECK(module > 0);
    PfProcessLine line;
    CHECK(pf_process_line(0, &line));
    CHECK_EQ(line.id, 1);
    CHECK(!strcmp(line.state, "serving"));
    CHECK(eventually([&] {pf_process_line(0, &line); return line.next2_parked && line.waiting == 1;}));
    CHECK_EQ(line.files_used, 0);                       // the library's file went back before the open was answered
    CHECK(line.files_high >= dsp::kLibraryBytes);
    for (const size_t bytes : {1, 127, 128, 129, 4096, 70000, 1 << 20}) CHECK_EQ(a.echo(module, bytes), 0);
    CHECK_EQ(a.plain(module, 31), (int)0x80000405);     // the DSP's word comes back as it is
    CHECK_EQ(a.plain(module, dsp::GROW, PF_UC_INVOKE_MS, 3 << 20), 0);
    CHECK_EQ(a.plain(module, dsp::GROW, PF_UC_INVOKE_MS, 1 << 20), 0);
    CHECK_EQ(a.closeModule(module), 0);
    cdsp->unmapRefuse = 1;                              // the library's pages stay with the process, the open goes on
    cdsp->unmapsFail = true;
    CHECK(a.open("libtwo.so") > 0);
    cdsp->unmapsFail = false;
    CHECK(pf_process_line(0, &line) && line.files_used >= dsp::kLibraryBytes);
    CHECK_EQ(a.open("nolib"), a.open("nolib") - 1);     // a built-in one

    // The library's last close ends the process and keeps the client; the next open makes a new one.
    CHECK_EQ(pf_uc_end_process(a.uc), 0);
    CHECK_EQ(dspProcesses(), 0);
    CHECK_EQ(pf_uc_end_process(a.uc), 0);               // nothing to end is no error
    CHECK_EQ(a.plain(module, dsp::ECHO), ECONNRESET);
    const int again = a.open("libone.so");
    CHECK(again > 0 && a.echo(again) == 0);
    a.close();
    CHECK_EQ(a.echo(again), ENOTCONN);
    CHECK_EQ(a.buffer(4096), 0);
    CHECK_EQ(pf_uc_end_process(a.uc), ENOTCONN);
    const PfProcessFacts after = facts();
    CHECK_EQ(after.created - before.created, 2);
    CHECK_EQ(after.ended - before.ended, 2);
    CHECK_EQ(after.died - before.died, 0);
    CHECK(after.create_us_last > 0 && after.create_us_max >= after.create_us_last);
    // A process's own counts join the total when its listener has left it.
    CHECK(eventually([&] {
        const PfServeCounts n = facts().serve;
        return n.file_maps - before.serve.file_maps == 3 && n.file_unmaps - before.serve.file_unmaps == 2 &&
               n.file_unmaps_kept - before.serve.file_unmaps_kept == 1;
    }));
}

// The DSP's root process answers these, without a client's process. It is asked once per start, and again after a failure.
static void capabilities() {
    uint32_t value = 0;
    cdsp->restart();
    CHECK(eventually([] {return pf_process_serving();}));
    const unsigned asked = cdsp->capabilityQueries, creates = cdsp->creates;
    cdsp->queryRefuse = 0x27;
    CHECK_EQ(pf_uc_get_info(6, &value), EIO);
    CHECK_EQ(value, 0);
    CHECK_EQ(pf_uc_get_info(6, &value), 0);
    CHECK_EQ(value, 1006);
    CHECK_EQ(pf_uc_get_info(0, &value), 0);
    CHECK_EQ(value, 1);
    CHECK_EQ(pf_uc_get_info(PF_DSP_ATTRIBUTE_COUNT, &value), EOVERFLOW);
    CHECK_EQ(cdsp->capabilityQueries, asked + 2);
    cdsp->restart();
    CHECK(eventually([] {return pf_process_serving();}));
    CHECK_EQ(pf_uc_get_info(6, &value), 0);
    CHECK_EQ(cdsp->capabilityQueries, asked + 3);
    CHECK_EQ(cdsp->creates, creates);
}

static void buffers() {
    Client a;
    uint64_t va = 0, other = 0, dsp = 0;
    int32_t handle = 0, status = 0;
    const int plain = a.buffer(100000);
    CHECK(plain == 1 && a.id() == 0);                   // memory needs no process
    const int module = a.open("echo");
    std::vector<uint8_t> out(100000);
    CHECK_EQ(a.invoke((uint32_t)module, dsp::ECHO, {{nullptr, 100000, false, plain}, {out.data(), out.size(), true}}, &status), 0);
    CHECK(status == 0 && out[0] == 1 && out[99999] == 1);
    const int fd = a.buffer(8192, &va);
    CHECK(fd == 2 && va);
    CHECK_EQ(pf_uc_memmap(a.uc, fd, 2, 0, 8192, &other, &status), EALREADY);
    CHECK_EQ(pf_uc_free_buffer(a.uc, fd), EBUSY);
    CHECK_EQ(pf_uc_memunmap(a.uc, fd, va + 1, &status), EINVAL);
    cdsp->unmapRefuse = 1;
    CHECK_EQ(pf_uc_memunmap(a.uc, fd, va, &status), EIO);
    CHECK(status == 0x27 && pf_uc_free_buffer(a.uc, fd) == EBUSY);
    CHECK_EQ(pf_uc_memunmap(a.uc, fd, va, &status), 0);
    CHECK_EQ(pf_uc_free_buffer(a.uc, fd), 0);
    CHECK_EQ(pf_uc_free_buffer(a.uc, fd), EINVAL);
    CHECK_EQ(pf_uc_mmap(a.uc, PF_MMAP_ADD_PAGES, 0, 5000, &handle, &dsp), 0);
    CHECK_EQ(pf_uc_munmap(a.uc, dsp, 5001), EINVAL);
    CHECK_EQ(pf_uc_munmap(a.uc, dsp, 5000), 0);
    CHECK_EQ(pf_uc_munmap(a.uc, dsp, 5000), EINVAL);
    CHECK_EQ(pf_uc_mmap(a.uc, PF_MMAP_ADD_PAGES, 0, 5000, &handle, &dsp), 0);

    // The process ends: its registrations are gone, the client's buffers and their bytes are not.
    const int kept = a.buffer(4096, &va);
    auto *memory = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(a.uc, kept));
    pf_put32(memory->host, 0x1234);
    memory->release();
    CHECK_EQ(pf_uc_end_process(a.uc), 0);
    CHECK_EQ(a.word(kept), 0x1234);
    CHECK_EQ(pf_uc_munmap(a.uc, dsp, 5000), EINVAL);
    CHECK_EQ(pf_uc_memunmap(a.uc, kept, va, &status), EINVAL);
    CHECK_EQ(pf_uc_memmap(a.uc, kept, 2, 0, 4096, &other, &status), 0);   // this one makes the next process
    CHECK(other && other != va);
    CHECK_EQ(pf_uc_free_buffer(a.uc, plain), 0);
}

// Zero-copy imported buffers: the caller's aligned pages become a client handle; the DSP reads and writes them in place.
// The allocation's one flag reaches the memory; every other bit is accepted and means nothing.
static void allocFlags() {
    Client s;
    for (const uint32_t flags : {0u, 1u, ~0u & ~0x100u, 0x100u, ~0u}) {
        int32_t handle = 0;
        CHECK_EQ(pf_uc_alloc_buffer(s.uc, 3 << 20, flags, &handle), 0);
        auto *const memory = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(s.uc, handle));
        CHECK(memory && memory->ordinary == !!(flags & 0x100));
        if (memory) memory->release();
        CHECK_EQ(pf_uc_free_buffer(s.uc, handle), 0);
    }
}

// A buffer of large pieces is mapped through a view. IOConnectUnmapMemory64 asks for the descriptor again and finds the mapping
// only on the same one, so all mappings of a buffer share one view, and the last of them takes buffer, bytes and addresses along.
static void largeBufferMaps() {
    using Maps = UserClientMaps<IOMemoryDescriptor>;
    struct Program {
        Client client;
        Maps maps;
        uint8_t *map(int32_t handle) {
            return maps.map([&] {return pf_uc_buffer_memory(client.uc, handle);},
                            [](IOMemoryDescriptor &shown) {return shown.pages();});
        }
        int unmap(int32_t handle) {return maps.unmap([&] {return pf_uc_buffer_memory(client.uc, handle);});}
        int release(int32_t handle) {return pf_uc_free_buffer(client.uc, handle);}
    };
    struct State {                           // the byte count, every bank's addresses, and the views
        uint64_t bytes = procshim::memoryBytes();
        std::vector<uint8_t> spaces;
        int views = procshim::views;
        State() {
            std::lock_guard<std::mutex> guard(procshim::memory.mutex);
            const auto *const from = reinterpret_cast<const uint8_t *>(&procshim::memory.spaces);
            spaces.assign(from, from + sizeof procshim::memory.spaces);
        }
        bool operator==(const State &) const = default;
    };
    constexpr uint32_t kBytes = 352u << 20;
    procshim::largePages = true;
    const State idle;
    {
        Program a, b;
        // Another process has its own buffer mapped all the time, under the same handle number.
        const int32_t other = b.client.buffer(6 << 20);
        uint8_t *const theirs = b.map(other);
        CHECK(other == 1 && theirs);
        if (!theirs) return;
        memset(theirs, 0x5b, 6 << 20);
        const State before;
        uint64_t address = 0;
        for (int round = 0; round < 14; ++round) {
            const int32_t handle = a.client.buffer(kBytes);
            CHECK_EQ(handle, 1);
            if (!handle) break;
            const uint64_t at = a.client.uc->buffers[0].memory->iova;
            CHECK(!round || at == address);
            address = at;
            uint8_t *const mine = a.map(handle);
            CHECK(mine && mine == a.client.uc->buffers[0].memory->host);
            for (uint32_t o = 0; mine && o < kBytes; o += 4096) pf_put32(mine + o, o + (uint32_t)round);
            CHECK_EQ(a.unmap(handle), 0);
            CHECK_EQ(a.maps.count(), 0);
            CHECK_EQ(a.unmap(handle), Maps::kBadArgument);       // it is gone once
            CHECK_EQ(a.release(handle), 0);
            CHECK(State{} == before);
        }
        // The buffer lives on between its mappings, and a second mapping of it is the first one.
        int32_t handle = a.client.buffer(4 << 20);
        uint8_t *mine = a.map(handle);
        CHECK(mine && a.map(handle) == mine && a.maps.count() == 1 && procshim::views == before.views + 1);
        if (mine) mine[5] = 0x77;
        CHECK_EQ(a.unmap(handle), 0);
        CHECK_EQ(a.maps.count(), 0);
        mine = a.map(handle);
        CHECK(mine && mine[5] == 0x77);
        CHECK_EQ(a.unmap(handle), 0);
        CHECK_EQ(a.release(handle), 0);
        CHECK(State{} == before);

        // No memory for the view: no mapping, and the next try works.
        handle = a.client.buffer(4 << 20);
        procshim::failIn = 1;
        CHECK(!a.map(handle));
        procshim::failIn = 0;
        CHECK(a.map(handle));
        // Freed while it is mapped: pages and addresses stay with the mapping. The handle's next buffer is another one, and
        // its unmap leaves the first mapping alone.
        const uint64_t held = a.client.uc->buffers[0].memory->iova;
        CHECK_EQ(a.release(handle), 0);
        CHECK(procshim::memoryBytes() == before.bytes + (4 << 20) && a.maps.count() == 1);
        CHECK_EQ(a.unmap(handle), Maps::kBadArgument);
        const int32_t next = a.client.buffer(4 << 20);
        CHECK(next == handle && a.client.uc->buffers[0].memory->iova != held);
        CHECK(a.map(next) && a.maps.count() == 2);
        CHECK_EQ(a.unmap(next), 0);
        CHECK_EQ(a.release(next), 0);
        CHECK(a.maps.count() == 1 && procshim::memoryBytes() == before.bytes + (4 << 20));
        a.maps.close();
        CHECK(State{} == before);

        bool intact = true;
        for (uint32_t o = 0; o < 6 << 20; ++o) intact &= theirs[o] == 0x5b;
        CHECK(intact);
        CHECK_EQ(b.unmap(other), 0);
        CHECK_EQ(b.release(other), 0);
    }
    CHECK(State{} == idle);

    // A program dies with buffers mapped. Its driver side or its mappings can go first.
    for (const bool mapsFirst : {false, true}) {
        Program a;
        for (int i = 0; i < 3; ++i) CHECK(a.map(a.client.buffer(4 << 20)));
        CHECK_EQ(a.release(2), 0);
        if (mapsFirst) a.maps.close();
        a.client.kill();
        CHECK(!a.map(1) && a.unmap(1) == Maps::kBadArgument);
        a.maps.close();
        CHECK(State{} == idle);
    }

    // The DSP process's heap buffer is the process's: a mapping keeps it, the client's table does not. A registered buffer
    // stays the client's when the process ends, with its mapping.
    {
        Program a;
        CHECK(a.client.open("echo") > 0);
        uint64_t dsp = 0, va = 0;
        int32_t heap = 0;
        CHECK_EQ(pf_uc_mmap(a.client.uc, PF_MMAP_ADD_PAGES, 0, 4 << 20, &heap, &dsp), 0);
        const int32_t fd = a.client.buffer(4 << 20, &va);
        uint8_t *const mine = a.map(fd);
        CHECK(a.map(heap) && mine);
        CHECK_EQ(pf_uc_end_process(a.client.uc), 0);
        CHECK(a.maps.count() == 2 && procshim::views == 2);
        CHECK_EQ(a.unmap(heap), Maps::kBadArgument);
        CHECK(a.map(fd) == mine && a.maps.count() == 2);
        CHECK_EQ(a.unmap(fd), 0);
        CHECK_EQ(a.release(fd), 0);
        CHECK(a.maps.count() == 1 && procshim::views == 1);
        // The last mapping takes the heap buffer along while the client lives on.
        a.maps.close();
        CHECK(eventually([&] {return State{} == idle;}));
    }
    // A registered buffer of a process that died: its handle goes at once, the memory when the DSP is done with the process.
    {
        Program a;
        const int module = a.client.open("echo");
        uint64_t va = 0;
        const int32_t fd = a.client.buffer(4 << 20, &va);
        CHECK(module > 0 && a.map(fd));
        CHECK_EQ(a.release(fd), EBUSY);
        CHECK(a.map(fd) && a.maps.count() == 1);             // a refused free changes nothing
        CHECK_EQ(a.unmap(fd), 0);
        a.client.plain(module, dsp::DIE);
        CHECK(eventually([&] {return a.release(fd) == 0;}));
        CHECK(!procshim::views && a.unmap(fd) == Maps::kBadArgument);
        CHECK_EQ(pf_uc_end_process(a.client.uc), 0);
        CHECK(eventually([&] {return State{} == idle;}));
    }

    // Threads of one program map and unmap one buffer at once. Each ends with an unmap, so the free gives everything back.
    {
        Program a;
        for (int round = 0; round < 40; ++round) {
            const int32_t handle = a.client.buffer(2 << 20);
            std::vector<std::thread> threads;
            for (int t = 0; t < 4; ++t)
                threads.emplace_back([&] {
                    for (int i = 0; i < 50; ++i) {CHECK(a.map(handle)); a.unmap(handle);}
                });
            for (std::thread &t : threads) t.join();
            CHECK_EQ(a.maps.count(), 0);
            CHECK_EQ(a.release(handle), 0);
            CHECK(State{} == idle);
        }
        // And one frees it, and makes the next, in the middle of that. A mapping that lost its handle ends with the connection.
        std::atomic<bool> done{false};
        std::vector<std::thread> threads;
        for (int t = 0; t < 3; ++t) threads.emplace_back([&] {while (!done) {a.map(1); a.unmap(1);}});
        for (int i = 0; i < 400; ++i) {
            const int32_t handle = a.client.buffer(2 << 20);
            CHECK_EQ(handle, 1);
            a.map(1);
            CHECK_EQ(a.release(handle), 0);
        }
        done = true;
        for (std::thread &t : threads) t.join();
        a.client.close();
        a.maps.close();
        CHECK(State{} == idle);
    }
    procshim::largePages = false;
}

static void importBuffers() {
    Client a;
    const int module = a.open("echo");
    CHECK(module > 0);
    alignas(4096) uint8_t in[8192], out[8192];
    for (size_t i = 0; i < sizeof in; ++i) in[i] = (uint8_t)(i * 13 + 5);
    memset(out, 0, sizeof out);
    int32_t inFd = 0, outFd = 0, fd = 0;
    CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, reinterpret_cast<uintptr_t>(in), sizeof in, &inFd), 0);
    CHECK_EQ(inFd, 1);
    CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, reinterpret_cast<uintptr_t>(out), sizeof out, &outFd), 0);
    CHECK_EQ(outFd, 2);
    auto *memory = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(a.uc, inFd));
    CHECK(memory != nullptr);
    if (memory) {
        CHECK(memory->host == in);
        CHECK_EQ(memory->bytes(), sizeof in);
        CHECK_EQ(memory->dsp() >> 32, pf_compute_cb(memory->bank)->reg);
        memory->release();
    }
    CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, reinterpret_cast<uintptr_t>(in) + 1, sizeof in, &fd), EINVAL);
    CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, reinterpret_cast<uintptr_t>(in), sizeof in + 1, &fd), EINVAL);
    CHECK_EQ(pf_uc_import_buffer(a.uc, nullptr, reinterpret_cast<uintptr_t>(in), sizeof in, &fd), EINVAL);
    CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, 0, sizeof in, &fd), EINVAL);
    // The mock has separate CPU and DSP views. Change both after import, including a dirty output tail.
    auto *result = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(a.uc, outFd));
    CHECK(result != nullptr);
    if (!result) return;
    CHECK_EQ(result->cleans, 1);
    in[0] = 0x37;
    out[5000] = 0x8a;
    int32_t status = -1;
    CHECK_EQ(a.invoke((uint32_t)module, dsp::ECHO,
                      {{nullptr, 4096, false, inFd}, {nullptr, 4096, true, outFd}}, &status), 0);
    CHECK_EQ(status, 0);
    for (size_t i = 0; i < 4096; ++i) CHECK_EQ(out[i], (uint8_t)(in[i] + 1));
    CHECK_EQ(out[0], 0x38);
    CHECK_EQ(out[5000], 0x8a);
    CHECK_EQ(result->cleans, 2);
    CHECK_EQ(result->invalidations, 1);
    // Registration and indirect access also transfer ownership. A direct argument must not double-count it.
    uint64_t va = 0;
    CHECK_EQ(pf_uc_memmap(a.uc, outFd, 2, 0, sizeof out, &va, &status), 0);
    CHECK_EQ(result->invalidations, 2);
    // An unrelated call can overlap CPU stores to a registered import.
    cdsp->slowHeld = 1;
    std::thread unrelated([&] {CHECK_EQ(a.echo(module, 32, 0), 0);});
    CHECK(eventually([] {return !cdsp->slowHeld;}));
    out[8] = 0x91;
    cdsp->sync([] {cdsp->heldSlow();});
    unrelated.join();
    CHECK_EQ(out[8], 0x91);
    CHECK_EQ(result->invalidations, 2);
    CHECK_EQ(result->cleans, 3);
    const uint64_t mask = 1ull << (outFd - 1);
    uint8_t word[8], echo[8];
    pf_put64(word, va);
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{word, 8, false}, {echo, 8, true}}, &status, kPatience, mask), 0);
    CHECK_EQ(result->invalidations, 3);
    CHECK_EQ(result->device()[8], 0x91);
    in[0] = 0x61;
    CHECK_EQ(a.invoke((uint32_t)module, dsp::ECHO,
                      {{nullptr, 4096, false, inFd}, {nullptr, 4096, true, outFd}}, &status, kPatience, mask), 0);
    CHECK_EQ(out[0], 0x62);
    CHECK_EQ(result->invalidations, 4);
    CHECK_EQ(pf_uc_memunmap(a.uc, outFd, va, &status), 0);
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{word, 8, false}, {echo, 8, true}}, &status, kPatience, mask), EINVAL);
    CHECK_EQ(result->cleans, 6);
    CHECK_EQ(result->invalidations, 5);
    // A late response owns the last pin after FREE. No invalidate until the DSP actually writes the answer.
    in[0] = 0x72;
    cdsp->slowHeld = 1;
    CHECK_EQ(a.invoke((uint32_t)module, dsp::SLOW,
                      {{nullptr, 4096, false, inFd}, {nullptr, 4096, true, outFd}}, &status, 100), ETIMEDOUT);
    CHECK_EQ(result->cleans, 7);
    CHECK_EQ(result->invalidations, 5);
    CHECK_EQ(pf_uc_free_buffer(a.uc, inFd), 0);
    CHECK_EQ(pf_uc_free_buffer(a.uc, inFd), EINVAL);
    CHECK_EQ(pf_uc_free_buffer(a.uc, outFd), 0);
    cdsp->sync([] {cdsp->heldSlow();});
    CHECK(eventually([&] {return result->invalidations == 6;}));
    CHECK_EQ(out[0], 0x73);
    result->release();
    // The client still owns a handle after its process ends (as allocated buffers do).
    const int kept = a.buffer(4096);
    CHECK(kept > 0);
    CHECK_EQ(pf_uc_end_process(a.uc), 0);
    CHECK_EQ(pf_uc_free_buffer(a.uc, kept), 0);
    a.close();
    CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, reinterpret_cast<uintptr_t>(in), sizeof in, &fd), ENOTCONN);
}

// Read-only imports: wired once, with windows that the DSP gets and gives back.
alignas(4096) static uint8_t gFile[6 * 4096];
struct ReadClient : Client {
    int32_t file = 0;
    ReadClient() {
        for (size_t i = 0; i < sizeof gFile; ++i) gFile[i] = (uint8_t)(i / 4096 * 16 + i);
        CHECK_EQ(import(file), 0);
    }
    // Another connection of that one's process, which has made an import.
    explicit ReadClient(const ReadClient &first) : Client(first.owner), file(first.file) {}
    int import(int32_t &out, uint64_t bytes = sizeof gFile) {
        Entry entry(*this);
        uint32_t large = 9, tables = 0;
        const int rc = pf_uc_import_read(uc, &task, reinterpret_cast<uintptr_t>(gFile), bytes, &out, &large, &tables);
        if (!rc) CHECK(large == 0 && tables == 1);
        return rc;
    }
    // A window of whole pages of the file, registered with the DSP process when va is asked for.
    int32_t window(unsigned page, unsigned pages, uint64_t *va = nullptr) {
        int32_t fd = 0, status = 0;
        uint64_t at = 0;
        if (pf_uc_window_map(uc, file, page * 4096ull, pages * 4096ull, &fd, &at)) return 0;
        CHECK_EQ(at >> 32, pf_compute_cb((unsigned)uc->bank)->reg);
        if (va) CHECK_EQ(pf_uc_memmap(uc, fd, 2, 0, pages * 4096ull, va, &status), 0);
        return fd;
    }
    // The DSP reads the window's first page and answers each byte plus one.
    int first(int module, int32_t fd) {
        uint8_t out[4096] = {};
        int32_t status = 0;
        const int rc = invoke((uint32_t)module, dsp::ECHO, {{nullptr, 4096, false, fd}, {out, sizeof out, true}}, &status);
        for (size_t i = 1; !rc && !status && i < sizeof out; ++i) if (out[i] != (uint8_t)(out[0] + i)) return -2;
        return rc ? -1 : status ? -3 : (uint8_t)(out[0] - 1);
    }
};
static uint64_t importing(const Client &c) {
    uint64_t all = 0;
    if (c.uc->set) for (const uint64_t word : c.uc->set->importing) all |= word;
    return all;
}
static void readImports() {
    CHECK_EQ(procshim::readImports, 0);
    ReadClient a;
    int32_t fd = 0, status = 0;
    uint64_t va = 0, at = 0;
    CHECK(a.file >= PF_UC_IMPORT_BASE && a.id() == 0);      // no DSP process for it
    CHECK_EQ(procshim::readImports, 1);
    // An id is no buffer handle, and a handle no id.
    CHECK_EQ(pf_uc_free_buffer(a.uc, a.file), EINVAL);
    CHECK_EQ(pf_uc_memmap(a.uc, a.file, 2, 0, 4096, &va, &status), EINVAL);
    for (const int32_t id : {0, 1, -1, PF_UC_IMPORT_BASE - 1, PF_UC_IMPORT_BASE + 1, PF_UC_IMPORT_BASE + (int32_t)PF_UC_IMPORTS, INT32_MAX, INT32_MIN}) {
        CHECK_EQ(pf_uc_window_map(a.uc, id, 0, 4096, &fd, &at), EINVAL);
        CHECK_EQ(pf_uc_import_release(a.uc, id), EINVAL);
    }
    CHECK_EQ(pf_uc_window_map(a.uc, a.file, 0, sizeof gFile + 4096, &fd, &at), EINVAL);
    CHECK_EQ(pf_uc_window_map(a.uc, a.file, sizeof gFile, 4096, &fd, &at), EINVAL);

    const int module = a.open("echo");
    CHECK(module > 0);
    for (unsigned round = 0; round < 30; ++round) {         // blocks go through, as a model's do
        const unsigned page = round % 5;
        const int32_t w = a.window(page, 2, &va);
        CHECK(w > 0);
        CHECK_EQ(a.first(module, w), page * 16);
        CHECK_EQ(pf_uc_free_buffer(a.uc, w), EBUSY);        // the DSP process still has it
        CHECK_EQ(pf_uc_import_release(a.uc, a.file), EBUSY);
        CHECK_EQ(pf_uc_memunmap(a.uc, w, va, &status), 0);
        CHECK_EQ(pf_uc_import_release(a.uc, a.file), EBUSY);
        CHECK_EQ(pf_uc_free_buffer(a.uc, w), 0);
        CHECK_EQ(pf_uc_free_buffer(a.uc, w), EINVAL);
    }
    // Registered, and named only inside the call's bytes.
    const int32_t w = a.window(3, 1, &va);
    uint8_t word[8], echo[8];
    pf_put64(word, va);
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{word, 8, false}, {echo, 8, true}}, &status, kPatience, 1ull << (w - 1)), 0);
    // No way to write it: not as an output, and no CPU mapping from the handle.
    const unsigned faults = procshim::memory.faults;
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{word, 8, false}, {nullptr, 8, true, w}}, &status), EACCES);
    CHECK(!pf_uc_buffer_memory(a.uc, w));
    CHECK_EQ(procshim::memory.faults, faults);
    // The driver cleans once, at the import: no call takes ownership of these pages.
    gFile[3 * 4096] = 0x99;
    CHECK_EQ(a.invoke(module, dsp::ECHO, {{nullptr, 1, false, w}, {echo, 1, true}}, &status), 0);
    CHECK_EQ(echo[0], 3 * 16 + 1);
    CHECK_EQ(gFile[3 * 4096], 0x99);
    CHECK_EQ(a.uc->process->handoffs, 0);
    // Another process has its own ids.
    Client b;
    CHECK_EQ(pf_uc_window_map(b.uc, a.file, 0, 4096, &fd, &at), EINVAL);
    CHECK_EQ(pf_uc_import_release(b.uc, a.file), EINVAL);
    // Every place for a handle, and for an import. Then all of it back.
    std::vector<int32_t> windows, imports;
    while (const int32_t each = windows.size() < 99 ? a.window(0, 1) : 0) windows.push_back(each);
    CHECK_EQ(windows.size(), PF_UC_BUFFERS - 1);
    CHECK_EQ(pf_uc_window_map(a.uc, a.file, 0, 4096, &fd, &at), ENOMEM);
    for (const int32_t each : windows) CHECK_EQ(pf_uc_free_buffer(a.uc, each), 0);
    for (int32_t id = 0; imports.size() < 999 && !a.import(id);) imports.push_back(id);
    CHECK_EQ(imports.size(), PF_UC_IMPORTS - 1);
    CHECK_EQ(a.import(fd), ENOMEM);
    CHECK_EQ(a.import(fd, 4097), ENOMEM);
    for (const int32_t each : imports) CHECK_EQ(pf_uc_import_release(a.uc, each), 0);
    CHECK_EQ(a.import(fd, 4097), EINVAL);
    CHECK_EQ(importing(a), 0);
    procshim::noMemory = true;
    CHECK_EQ(a.import(fd), ENOMEM);
    CHECK_EQ(pf_uc_window_map(a.uc, a.file, 0, 4096, &fd, &at), ENOMEM);
    procshim::noMemory = false;
    CHECK_EQ(importing(a), 0);
    CHECK_EQ(procshim::readImports, 1);
    {   // no compute bank, no wired memory: as for every buffer
        procshim::banks = 1;
        Client none;
        Client::Entry entry(none);
        uint32_t large, tables;
        CHECK_EQ(pf_uc_import_read(none.uc, &none.task, reinterpret_cast<uintptr_t>(gFile), 4096, &fd, &large, &tables), EBUSY);
        procshim::banks = PF_CLIENTS;
    }
    // The process ends and a new one starts: the import and the window are the client's.
    CHECK_EQ(pf_uc_end_process(a.uc), 0);
    const int again = a.open("echo");
    CHECK_EQ(a.first(again, w), 3 * 16);
    CHECK_EQ(pf_uc_free_buffer(a.uc, w), 0);
    CHECK_EQ(pf_uc_import_release(a.uc, a.file), 0);
    CHECK_EQ(pf_uc_import_release(a.uc, a.file), EINVAL);
    CHECK(eventually([] {return !procshim::readImports;}));
    a.close();
    CHECK_EQ(a.import(fd), ENOTCONN);
    CHECK_EQ(pf_uc_window_map(a.uc, a.file, 0, 4096, &fd, &at), ENOTCONN);
    CHECK_EQ(pf_uc_import_release(a.uc, a.file), ENOTCONN);
}
// The pages stay wired exactly as long as the DSP can reach them.
static void readImportEnds() {
    int32_t fd = 0, status = 0;
    uint64_t va = 0;
    uint8_t out[4];
    {   // the caller gives up on a call, and lets the window and the import go: both stay until the answer
        ReadClient a;
        const int module = a.open("echo");
        const int32_t w = a.window(2, 1);
        cdsp->slowHeld = 1;
        CHECK_EQ(a.invoke(module, dsp::SLOW, {{nullptr, 4, false, w}, {out, 4, true}}, &status, 100), ETIMEDOUT);
        CHECK_EQ(pf_uc_free_buffer(a.uc, w), 0);
        CHECK_EQ(pf_uc_import_release(a.uc, a.file), 0);
        CHECK_EQ(procshim::readImports, 1);
        CHECK_EQ(procshim::memoryBytes(), idleBytes + PF_POOL_BYTES + 4096);
        cdsp->sync([] {cdsp->heldSlow();});
        CHECK(eventually([] {return !procshim::readImports;}));
        CHECK_EQ(procshim::memoryBytes(), idleBytes + PF_POOL_BYTES);
    }
    IDLE();
    for (const bool confirmed : {true, false}) {
        // The client is killed with a window registered and a call running in it. Without the DSP's word that the process is
        // gone, the pages stay.
        ReadClient a;
        const int module = a.open("echo");
        CHECK(a.window(1, 2, &va) > 0);
        const int32_t w = a.window(4, 1);
        cdsp->slowHeld = 1;
        std::thread call([&] {
            const int rc = a.invoke(module, dsp::SLOW, {{nullptr, 4, false, w}, {out, 4, true}}, &status);
            // The DSP can answer the call as it ends the process, before this thread's wait sees the kill.
            CHECK(rc == EINTR || rc == ECONNRESET || (!rc && status == (int32_t)PF_DSP_EXITING));
        });
        CHECK(eventually([] {return !cdsp->slowHeld;}));
        cdsp->releaseSilent = !confirmed;
        a.kill();
        call.join();
        if (!confirmed) {
            CHECK_EQ(procshim::readImports, 1);
            cdsp->sync([] {cdsp->heldRelease();});
        }
        CHECK(eventually([] {return !procshim::readImports;}));
    }
    IDLE();
    {   // wiring many GB takes seconds: the client's calls go on, and its close or death ends it with nothing left
        ReadClient a;
        const int module = a.open("echo");
        for (const int how : {0, 1, 2}) {
            std::atomic<bool> inside{false}, go{false};
            {
                std::lock_guard<std::mutex> guard(procshim::importLock);
                procshim::atImport = [&] {inside = true; while (!go) std::this_thread::yield();};
            }
            std::atomic<int> result{-1};
            std::thread import([&] {result = a.import(fd);});
            CHECK(eventually([&] {return inside.load();}));
            CHECK_EQ(a.echo(module), 0);
            const int32_t w = a.window(0, 1);
            CHECK(w > 0 && pf_uc_free_buffer(a.uc, w) == 0);
            if (how == 1) a.abort();
            if (how == 2) a.close();
            go = true;
            import.join();
            CHECK_EQ(result, how == 0 ? 0 : how == 1 ? EINTR : ENOTCONN);
            CHECK_EQ(importing(a), 0);
            if (!how) CHECK_EQ(pf_uc_import_release(a.uc, fd), 0);
            if (how == 1) a.task.exiting = false;            // the next round needs living threads
            CHECK_EQ(procshim::readImports, how == 2 ? 0 : 1);
        }
    }
    CHECK_EQ(procshim::readImports, 0);
}

// Several connections of one process ("sessions"): each has a bank and a DSP process of its own, and all share the imports.
static uint32_t windowsOf(const Client &c, int32_t id) {return c.uc->set->imports[id - PF_UC_IMPORT_BASE].windows;}
static void sharedImports() {
    int32_t fd = 0, status = 0;
    uint64_t va = 0, at = 0;
    uint8_t out[4];
    {   // one import, read through a window in each session's own bank
        ReadClient a;
        ReadClient b(a), c(a);
        ReadClient *const all[] = {&a, &b, &c};
        int module[3];
        int32_t w[3];
        for (int i = 0; i < 3; ++i) CHECK((module[i] = all[i]->open("echo")) > 0);
        for (int i = 0; i < 3; ++i) CHECK((w[i] = all[i]->window(i + 1, 2, &va)) > 0);
        CHECK(a.uc->bank != b.uc->bank && b.uc->bank != c.uc->bank && a.uc->bank != c.uc->bank);
        for (int i = 0; i < 3; ++i) CHECK_EQ(all[i]->first(module[i], w[i]), (i + 1) * 16);
        CHECK_EQ(procshim::readImports, 1);                  // wired once
        CHECK_EQ(windowsOf(a, a.file), 3);
        // A window's number is its session's: here all three are 1, and a sibling without one has none.
        CHECK(w[0] == w[1] && w[1] == w[2]);
        ReadClient d(a);
        CHECK_EQ(pf_uc_free_buffer(d.uc, w[0]), EINVAL);
        d.close();                                           // never had a window
        CHECK_EQ(windowsOf(a, a.file), 3);
        // Nobody can release it while any session has a window, registered or not.
        for (int i = 2; i >= 0; --i) {
            for (ReadClient *const each : all) CHECK_EQ(pf_uc_import_release(each->uc, a.file), EBUSY);
            CHECK_EQ(pf_uc_free_buffer(all[i]->uc, w[i]), EBUSY);
            CHECK_EQ(pf_uc_memunmap(all[i]->uc, w[i], all[i]->uc->buffers[w[i] - 1].mapVa, &status), 0);
            for (ReadClient *const each : all) CHECK_EQ(pf_uc_import_release(each->uc, a.file), EBUSY);
            CHECK_EQ(pf_uc_free_buffer(all[i]->uc, w[i]), 0);
            CHECK_EQ(windowsOf(a, a.file), i);
        }
        // A window that was refused leaves no count.
        CHECK_EQ(pf_uc_window_map(b.uc, a.file, sizeof gFile, 4096, &fd, &at), EINVAL);
        procshim::noMemory = true;
        CHECK_EQ(pf_uc_window_map(b.uc, a.file, 0, 4096, &fd, &at), ENOMEM);
        procshim::noMemory = false;
        CHECK_EQ(windowsOf(a, a.file), 0);
        // Any session can release it, and then it is gone for all of them.
        CHECK_EQ(pf_uc_import_release(c.uc, a.file), 0);
        CHECK(eventually([] {return !procshim::readImports;}));   // a call's hold ends on the DSP's thread, after its caller has the answer
        for (ReadClient *const each : all) {
            CHECK_EQ(pf_uc_import_release(each->uc, a.file), EINVAL);
            CHECK_EQ(pf_uc_window_map(each->uc, a.file, 0, 4096, &fd, &at), EINVAL);
        }
    }
    IDLE();
    {   // a sibling gives up on a call and frees the window: the release succeeds, and the pages stay until the answer
        ReadClient a;
        ReadClient b(a);
        const int module = b.open("echo");
        const int32_t w = b.window(2, 1);
        cdsp->slowHeld = 1;
        CHECK_EQ(b.invoke(module, dsp::SLOW, {{nullptr, 4, false, w}, {out, 4, true}}, &status, 100), ETIMEDOUT);
        CHECK_EQ(pf_uc_import_release(a.uc, a.file), EBUSY);
        CHECK_EQ(pf_uc_free_buffer(b.uc, w), 0);
        CHECK_EQ(pf_uc_import_release(a.uc, a.file), 0);
        CHECK_EQ(procshim::readImports, 1);
        cdsp->sync([] {cdsp->heldSlow();});
        CHECK(eventually([] {return !procshim::readImports;}));
    }
    IDLE();
    for (const bool killed : {false, true}) {
        // The session that made the import ends, then another one with a window still registered. The rest goes on.
        ReadClient a;
        ReadClient b(a), c(a);
        const int module = b.open("echo");
        CHECK(a.open("echo") > 0 && c.open("echo") > 0);
        const int32_t w = b.window(3, 1);
        CHECK(a.window(0, 1, &va) > 0 && c.window(1, 1, &va) > 0);
        if (killed) a.kill(); else a.close();
        CHECK_EQ(procshim::readImports, 1);
        CHECK_EQ(windowsOf(b, a.file), 2);
        CHECK_EQ(b.first(module, w), 3 * 16);
        CHECK_EQ(pf_uc_free_buffer(b.uc, w), 0);
        const int32_t later = b.window(4, 2);                // a new one from the same id
        CHECK_EQ(b.first(module, later), 4 * 16);
        if (killed) c.kill(); else c.close();
        CHECK_EQ(windowsOf(b, a.file), 1);
        CHECK_EQ(pf_uc_import_release(b.uc, a.file), EBUSY);
        CHECK_EQ(pf_uc_free_buffer(b.uc, later), 0);
        if (!killed) CHECK_EQ(pf_uc_import_release(b.uc, a.file), 0);
        CHECK(eventually([killed] {return procshim::readImports == killed;}));
        b.close();                                           // the last one: what nobody released goes too
        CHECK(eventually([] {return !procshim::readImports;}));
        CHECK(!gImportSets);
        ReadClient next(a);                                  // the same process opens again: nothing is left of the old set
        CHECK_EQ(pf_uc_window_map(next.uc, a.file, 0, 4096, &fd, &at), EINVAL);
    }
    IDLE();
    {   // another process, and the same one after an exec, see none of it
        ReadClient a;
        ReadClient sibling(a);
        Client other, after({a.owner.unique, a.owner.version + 1}), reused({a.owner.unique + 1000000, a.owner.version});
        for (Client *const each : {&other, &after, &reused}) {
            CHECK(each->uc->set != a.uc->set);
            CHECK_EQ(pf_uc_window_map(each->uc, a.file, 0, 4096, &fd, &at), EINVAL);
            CHECK_EQ(pf_uc_import_release(each->uc, a.file), EINVAL);
        }
        CHECK(sibling.uc->set == a.uc->set);
        CHECK(sibling.window(0, 1) > 0);
    }
    IDLE();
    {   // the places are the process's
        ReadClient a;
        ReadClient b(a);
        std::vector<int32_t> ids = {a.file};
        for (int32_t id = 0; ids.size() < 999 && !(ids.size() % 2 ? b : a).import(id);) ids.push_back(id);
        CHECK_EQ(ids.size(), 128);
        CHECK_EQ(PF_UC_IMPORTS, 128);
        CHECK_EQ(std::set<int32_t>(ids.begin(), ids.end()).size(), ids.size());
        CHECK_EQ(a.import(fd), ENOMEM);
        CHECK_EQ(b.import(fd), ENOMEM);
        CHECK_EQ(procshim::readImports, 128);
        for (const unsigned i : {0u, 63u, 64u, 127u}) {      // both words of the mask
            CHECK_EQ(pf_uc_window_map(b.uc, ids[i], 4096, 4096, &fd, &at), 0);
            CHECK_EQ(pf_uc_import_release(a.uc, ids[i]), EBUSY);
            CHECK_EQ(pf_uc_free_buffer(b.uc, fd), 0);
            CHECK_EQ(pf_uc_import_release(a.uc, ids[i]), 0);
            CHECK_EQ(b.import(fd), 0);
            CHECK_EQ(fd, ids[i]);
        }
        CHECK_EQ(importing(a), 0);
    }
    CHECK_EQ(procshim::readImports, 0);
    IDLE();
    for (const bool last : {false, true}) {
        // A session closes while its import is being wired: its siblings keep the set. When they have closed too, the import does.
        ReadClient a;
        ReadClient b(a);
        std::atomic<bool> inside{false}, go{false};
        {
            std::lock_guard<std::mutex> guard(procshim::importLock);
            procshim::atImport = [&] {inside = true; while (!go) std::this_thread::yield();};
        }
        std::atomic<int> result{-1};
        std::thread import([&] {int32_t id = 0; result = b.import(id);});
        CHECK(eventually([&] {return inside.load();}));
        CHECK_EQ(importing(a), 2);                           // the place after a's
        b.close();
        if (last) a.close();
        CHECK_EQ(procshim::readImports, 1);
        go = true;
        import.join();
        CHECK_EQ(result, ENOTCONN);
        CHECK_EQ(importing(a), 0);
        CHECK_EQ(procshim::readImports, !last);
        if (!last) {
            CHECK_EQ(a.import(fd), 0);                       // the place is free again
            CHECK_EQ(fd, a.file + 1);
        }
    }
    CHECK_EQ(procshim::readImports, 0);
    IDLE();
    {   // sessions open and give back windows while one releases the import and makes it again, and others come and go
        ReadClient a;
        ReadClient b(a), c(a);
        std::atomic<bool> enough{false};
        std::atomic<unsigned> opened{0}, wrong{0};
        std::vector<std::thread> threads;
        for (ReadClient *const each : {&b, &c}) threads.emplace_back([&, each] {
            while (!enough) {
                int32_t window = 0;
                uint64_t dsp = 0;
                const int rc = pf_uc_window_map(each->uc, a.file, 4096, 4096, &window, &dsp);
                if (rc) {wrong += rc != EINVAL; continue;}   // not there at the moment
                uint8_t byte = 0;
                wrong += !procshim::dspRead(dsp, &byte, 1) || byte != 16;
                wrong += pf_uc_free_buffer(each->uc, window) != 0;
                ++opened;
            }
        });
        threads.emplace_back([&] {
            while (!enough) {
                ReadClient short_lived(a);
                int32_t window = 0;
                uint64_t dsp = 0;
                pf_uc_window_map(short_lived.uc, a.file, 0, 4096, &window, &dsp);
            }
        });
        unsigned released = 0;
        for (const auto start = Clock::now(); since(start) < 2000 && (released < 200 || opened < 200);) {
            const int rc = pf_uc_import_release(a.uc, a.file);
            if (rc) {wrong += rc != EBUSY; continue;}
            ++released;
            int32_t again = 0;
            wrong += a.import(again) || again != a.file;
        }
        enough = true;
        for (std::thread &t : threads) t.join();
        CHECK(released > 0 && opened > 0);
        CHECK_EQ(wrong, 0);
        CHECK_EQ(windowsOf(a, a.file), 0);
        CHECK_EQ(pf_uc_import_release(a.uc, a.file), 0);
    }
    CHECK_EQ(procshim::readImports, 0);
}

// Hold the worker after dequeue, then queue a second reply behind it. END must drain both.
static void lateFence() {
    Client a;
    const int module = a.open("echo");
    alignas(4096) uint8_t pages[2][4096] = {};
    PfBufferMemory *pins[2] = {};
    uint8_t input[4] = {0x34};
    for (unsigned i = 0; i < 2; ++i) {
        int32_t fd = 0, status = 0;
        CHECK_EQ(pf_uc_import_buffer(a.uc, &a.task, uintptr_t(pages[i]), 4096, &fd), 0);
        pins[i] = static_cast<PfBufferMemory *>(pf_uc_buffer_memory(a.uc, fd));
        pins[i]->holdInvalidate = i == 0;
        cdsp->slowHeld = 1;
        CHECK_EQ(a.invoke(module, dsp::SLOW, {{input, 4, false}, {nullptr, 4, true, fd}}, &status, 100), ETIMEDOUT);
        cdsp->sync([] {cdsp->heldSlow();});
        if (!i) CHECK(eventually([&] {return pins[0]->invalidating.load();}));
    }
    std::atomic<int> ended{-1};
    std::atomic<bool> asleep{false};
    std::thread end([&] {
        observeSleep = &asleep;
        ended = pf_uc_end_process(a.uc);
    });
    CHECK(eventually([&] {return asleep || ended != -1;}));
    CHECK_EQ(ended, -1);
    pins[0]->holdInvalidate = false;
    end.join();
    CHECK_EQ(ended, 0);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK_EQ(pins[i]->invalidations, 1);
        CHECK(eventually([&] {return pins[i]->invalidations == 1;}));
        CHECK_EQ(pages[i][0], 0x35);
        pins[i]->release();
    }
}

// Every client has its own id, thread ids, fds and handles; the DSP model refuses what two of them share.
static void together() {
    {
        procshim::banks = 1;
        Client only, extra;
        const int module = only.open("libecho.so");
        CHECK(module > 0);
        CHECK_EQ(facts().limit, 1);
        CHECK_EQ(dsp::activeClients, 1);
        int32_t handle = 0;
        CHECK_EQ(pf_uc_alloc_buffer(extra.uc, 4096, 0, &handle), EBUSY);
        alignas(4096) uint8_t page[4096] = {};
        CHECK_EQ(pf_uc_import_buffer(extra.uc, &extra.task, uintptr_t(page), sizeof page, &handle), EBUSY);
        CHECK_EQ(extra.open("libecho.so"), -EBUSY);
        CHECK_EQ(extra.uc->bank, -1);
        CHECK_EQ(only.echo(module), 0);
        only.close();
        CHECK_EQ(dsp::activeClients, 0);
        CHECK(pf_process_serving());   // the transport stays open between clients
        CHECK(extra.open("libecho.so") > 0);
        CHECK_EQ(extra.uc->bank, 0);
        procshim::banks = PF_CLIENTS;
    }
    std::vector<std::unique_ptr<Client>> all;
    std::vector<int> modules;
    for (unsigned i = 0; i < PF_CLIENTS; ++i) {
        all.push_back(std::make_unique<Client>());
        modules.push_back(all[i]->open("libecho.so"));
        CHECK(modules[i] > 0);
        CHECK_EQ(all[i]->id(), i + 1);
        uint64_t va;
        CHECK_EQ(all[i]->buffer(4096, &va), 1);         // the same fd number in every process
    }
    CHECK_EQ(facts().live, PF_CLIENTS);
    CHECK_EQ(facts().most, PF_CLIENTS);
    Client extra;
    const unsigned refused = facts().refused;
    CHECK_EQ(extra.open("libecho.so"), -EBUSY);
    CHECK_EQ(facts().refused, refused + 1);
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < PF_CLIENTS; ++i) for (int t = 0; t < 2; ++t) threads.emplace_back([&, i] {
        for (int n = 0; n < 40; ++n) CHECK_EQ(all[i]->echo(modules[i], 100 + (size_t)n * 50), 0);
    });
    for (std::thread &t : threads) t.join();
    CHECK_EQ(all[0]->echo(modules[1]), (int)0x8000040e);   // another client's handle means nothing here
    all[4]->close();
    CHECK(extra.open("libecho.so") > 0);                // the free id serves the next one
    CHECK_EQ(extra.id(), 5);
}

// A client dies in every state, next to one that must not notice: its runs keep their results and their time.
static void deaths() {
    Session witness;
    CHECK(witness.open());
    witness.receive();
    CHECK(witness.run(1) >= 0);
    std::atomic<bool> done{false};
    std::atomic<unsigned> runs{0};
    std::thread runner([&] {
        for (uint32_t n = 100; !done; ++n, ++runs) {
            const int ms = witness.run(n, 1);
            CHECK(ms >= 0 && ms < Session::kQueueTimeoutMs);
        }
    });
    const auto killed = [&](const char *state, int most, const std::function<void(Session &)> &arrange,
                            const std::function<void(Session &)> &during) {
        for (int round = 0; round < 3; ++round) {
            Session s;
            if (arrange) arrange(s);
            std::thread call([&] {if (during) during(s);});
            nap(3 + round * 4);
            const auto start = Clock::now();
            s.end();
            const int ms = since(start);
            if (ms > most) printf("     killed %s: %d ms\n", state, ms);
            CHECK(ms <= most);
            call.join();
            CHECK(eventually([] {return lines() == 1 && dspProcesses() == 1;}));
        }
    };
    const auto opened = [](Session &s) {CHECK(s.open());};
    const auto receiving = [](Session &s) {CHECK(s.open()); s.receive(); CHECK(s.run(7) >= 0);};
    const int soon = kTimeoutMs / 2;                    // an end that waits for a limit takes all of it
    killed("before its first call", soon, nullptr, nullptr);
    killed("idle", soon, opened, nullptr);
    killed("in an invoke", soon, opened, [](Session &s) {CHECK(s.client.plain(s.module, dsp::HANG) != 0);});
    killed("in an invoke without a limit", soon, opened, [](Session &s) {CHECK(s.client.plain(s.module, dsp::HANG, 0) != 0);});
    killed("inside a queue read", soon, receiving, nullptr);
    killed("inside a queue read with a run on its way", soon, receiving, [](Session &s) {s.submit(9, 1000);});
    killed("in a run, not waiting for it", soon, opened, [](Session &s) {s.submit(9, 1000);});
    killed("while a library is mapped", soon, opened, [](Session &s) {cdsp->mapDelay = 25; s.client.open("libslow.so");});
    readDelay = 2;                                      // 18 reads of a library, 3 of the shell
    killed("while a library is read", soon, opened, [](Session &s) {s.client.open("libslow.so");});
    killed("while the shell is read", soon, nullptr, [](Session &s) {s.client.open("libone.so");});
    readDelay = 0;
    killed("while the heap grows", soon, opened, [](Session &s) {cdsp->mapDelay = 25; s.client.plain(s.module, dsp::GROW, 0, 1 << 20);});
    killed("while its process is made", soon, nullptr, [](Session &s) {cdsp->createDelay = 25; s.client.open("libone.so");});
    killed("while a buffer is registered", soon, opened, [](Session &s) {
        uint64_t va;
        cdsp->mapDelay = 25;
        s.client.buffer(1 << 20, &va);
    });
    cdsp->mapDelay = cdsp->createDelay = 0;
    done = true;
    runner.join();
    CHECK(runs > 50);
    CHECK_EQ(cdsp->cancels, 0);                         // the driver sends no queue message of its own
}

// W-128, a library from before W-081 on this driver: it never asks for END_PROCESS, and its last close is the module's close.
// What happens today: the process stays, with what its modules left in it (memory, power votes), until the client's
// connection closes, which is the app's exit. A process that died answers ECONNRESET until then, which that library reads
// as EIO. abi-match.py refuses that pair before flashing: the library's header and this driver's differ.
static void oldLibrary() {
    const PfProcessFacts before = facts();
    Client a;
    int module = a.open("libone.so");
    CHECK(module > 0 && a.echo(module) == 0);
    CHECK_EQ(a.closeModule(module), 0);                 // the old library's last close
    PfProcessLine line;
    CHECK(pf_process_line(0, &line) && !strcmp(line.state, "serving"));
    CHECK_EQ(dspProcesses(), 1);
    module = a.open("libone.so");                       // the next open finds the same process
    CHECK(module > 0 && a.echo(module) == 0);
    CHECK_EQ(a.closeModule(module), 0);
    CHECK_EQ(facts().created - before.created, 1);
    CHECK_EQ(facts().ended - before.ended, 0);
    CHECK(lines() == 1 && dspProcesses() == 1);
    // Its death: everything answers ECONNRESET, the next open too, until the connection closes.
    module = a.open("libtwo.so");
    CHECK(module > 0);
    const int last = a.plain(module, dsp::DIE);
    CHECK(last == (int)PF_DSP_EXITING || last == ECONNRESET);
    CHECK(eventually([&] {return facts().died == before.died + 1;}));
    CHECK_EQ(a.echo(module), ECONNRESET);
    CHECK_EQ(a.open("libone.so"), -ECONNRESET);
    CHECK_EQ(a.open("libone.so"), -ECONNRESET);
    CHECK_EQ(lines(), 1);
    a.close();
    CHECK(eventually([] {return !lines() && !dspProcesses();}));
    CHECK_EQ(facts().created - before.created, 1);
}

// Defect P1 (pad2, 12-23): a client is frozen in a run and killed, and every later run takes the queue's whole timeout.
static void frozenRun() {
    // The known positive: two clients of one process. The first one's queue is cancelled for it while nobody waits, the
    // cancel stays in the signal word, and the second client's receiver takes it for its own.
    {
        Session shared;
        CHECK(shared.open());
        CHECK(shared.submit(1, 3));
        CHECK_EQ(shared.client.plain(shared.module, dsp::CANCEL_WAIT), 0);
        nap(20);
        shared.receive();
        CHECK(eventually([&] {return shared.cancelled.load();}));
        for (uint32_t n = 2; n < 5; ++n) CHECK(shared.run(n) >= Session::kQueueTimeoutMs);
        cdsp->cancels = 0;
    }
    // The same death with a process per client.
    for (const int run : {1, 3, 300}) {
        Session next;
        {
            Session frozen;
            CHECK(frozen.open());
            CHECK(frozen.submit(1, run));
            nap(10);
            frozen.end();
        }
        CHECK(next.open());
        next.receive();
        for (uint32_t n = 2; n < 8; ++n) {
            const int ms = next.run(n);
            CHECK(ms >= 0 && ms < Session::kQueueTimeoutMs);
        }
        CHECK(!next.cancelled && next.receiving);
        CHECK_EQ(cdsp->cancels, 0);
    }
}

static void cycles() {
    uint64_t high = 0;
    const PfProcessFacts before = facts();
    for (int n = 0; n < 200; ++n) {
        Session s;
        CHECK(s.open());
        s.receive();
        CHECK(s.run((uint32_t)n + 1, 1) >= 0);
        CHECK_EQ(s.client.plain(s.module, dsp::GROW, PF_UC_INVOKE_MS, 2 << 20), 0);
        CHECK_EQ(s.client.id(), 1);
        if (n % 2) CHECK_EQ(pf_uc_end_process(s.client.uc), 0);
        s.end();
        // The listener's thread leaves after its client: only then is the next peak the same.
        CHECK(eventually([] {return !procshim::kernelThreads && procshim::memoryBytes() == idleBytes;}));
        if (n == 9) high = procshim::memory.high;
    }
    CHECK_EQ(procshim::memory.high, high);
    CHECK_EQ(facts().created - before.created, 200);
    CHECK_EQ(facts().ended - before.ended, 200);
}

static void replaced() {
    const PfProcessFacts before = facts();
    Session bystander;
    CHECK(bystander.open());
    bystander.receive();
    Session s;
    CHECK(s.open());
    s.receive();
    CHECK(s.run(1) >= 0);
    // The DSP answers this call and the listener's at the same time: the caller gets the one or the other word for it.
    const int last = s.client.plain(s.module, dsp::DIE);
    CHECK(last == (int)PF_DSP_EXITING || last == ECONNRESET);
    CHECK(eventually([&] {return facts().died == before.died + 1;}));
    CHECK(eventually([&] {return !s.receiving;}));
    PfProcessLine line;
    CHECK(pf_process_line(1, &line) && line.id == 2 && !strcmp(line.state, "dead"));
    CHECK_EQ(s.client.echo(s.module), ECONNRESET);
    CHECK_EQ(dsp::activeClients, 1);  // only the bystander remains
    CHECK_EQ(s.client.open("libone.so"), -ECONNRESET);  // the client's own handles are gone: it must learn that
    int32_t status;
    CHECK_EQ(pf_uc_memunmap(s.client.uc, s.buffer, s.va, &status), ECONNRESET);
    const uint64_t bytes = procshim::memoryBytes();
    CHECK_EQ(pf_uc_free_buffer(s.client.uc, s.buffer), 0);
    CHECK_EQ(procshim::memoryBytes(), bytes);           // the DSP has not confirmed the end yet
    CHECK_EQ(pf_uc_end_process(s.client.uc), 0);
    CHECK(eventually([&] {return procshim::memoryBytes() < bytes;}));
    s.receiver.join();
    CHECK(s.open());
    s.receive();
    CHECK(s.run(2) >= 0);
    CHECK(bystander.run(3) >= 0);
    CHECK_EQ(facts().died, before.died + 1);
    CHECK_EQ(cdsp->unknownReleases, 0);
}

// The DSP does not confirm an end: the id and the memory stay, and nothing else is held up.
static void unconfirmed() {
    const auto stuck = [](unsigned n) {return eventually([n] {return facts().stuck == n;});};
    // Even a second END must not claim a fence while the first release is outstanding.
    {
        Client s;
        CHECK(s.open("libone.so") > 0);
        cdsp->releaseSilent = 1;
        CHECK_EQ(pf_uc_end_process(s.uc), ETIMEDOUT);
        CHECK_EQ(pf_uc_end_process(s.uc), ETIMEDOUT);
        CHECK_EQ(s.open("libone.so"), -EBUSY);
        cdsp->sync([] {cdsp->heldRelease();});
        CHECK(stuck(0));
        CHECK_EQ(pf_uc_end_process(s.uc), 0);
        CHECK(s.open("libone.so") > 0);
    }
    IDLE();
    // It confirms late.
    {
        Session s;
        CHECK(s.open());
        cdsp->releaseSilent = 1;
        const auto start = Clock::now();
        s.end();
        CHECK(since(start) >= kTimeoutMs && since(start) < 3 * kTimeoutMs);
    }
    CHECK(stuck(1));
    CHECK(procshim::memoryBytes() > idleBytes + PF_POOL_BYTES);
    PfProcessLine line;
    CHECK(pf_process_line(0, &line) && line.id == 1 && !strcmp(line.state, "stuck"));
    {
        Client next;
        CHECK(next.open("libone.so") > 0);
        CHECK_EQ(next.id(), 2);
        CHECK_EQ(next.uc->bank, 1);  // bank zero still belongs to the stuck process
        cdsp->sync([] {cdsp->heldRelease();});
        CHECK(stuck(0));
        CHECK(eventually([] {return lines() == 1;}));
    }
    IDLE();
    // The message does not get out, twice: the driver asks until it does.
    {
        Client s;
        CHECK(s.open("libone.so") > 0);
        cdsp->releaseUnsent = 2;
    }
    CHECK(eventually([] {return !cdsp->releaseUnsent;}));
    IDLE();
    // It refuses, then the DSP restarts: the driver asks again.
    {
        Client s;
        CHECK(s.open("libone.so") > 0);
        cdsp->releaseRefuse = 1;
    }
    CHECK(stuck(1));
    cdsp->restart();
    IDLE();
    // It says nothing, and restarts.
    {
        Client s;
        CHECK(s.open("libone.so") > 0);
        cdsp->releaseSilent = 1;
    }
    CHECK(stuck(1));
    cdsp->restart();
    IDLE();
    cdsp->unknownReleases = 0;
}

// The DSP answers nothing any more. Nobody waits longer for it than the driver's own limit, and its restart clears it all.
static void wedged() {
    Session killed, ends;
    CHECK(killed.open() && ends.open());
    killed.receive();
    ends.receive();
    std::atomic<int> one{-1}, two{-1};
    std::thread first([&] {one = killed.client.plain(killed.module, dsp::HANG, 0);});
    std::thread second([&] {two = ends.client.plain(ends.module, dsp::HANG, 0);});
    CHECK(eventually([] {
        PfProcessLine a, b;
        return pf_process_line(0, &a) && pf_process_line(1, &b) && a.waiting == 3 && b.waiting == 3;
    }));
    cdsp->wedged = true;
    killed.client.abort();                              // XNU closes a client only after its threads have left
    CHECK(eventually([&] {return one == EINTR && !killed.receiving;}));
    const auto start = Clock::now();
    std::thread end([&] {CHECK_EQ(pf_uc_end_process(ends.client.uc), ETIMEDOUT);});
    CHECK(eventually([&] {return two == ECONNRESET && !ends.receiving;}));
    killed.client.close();
    end.join();
    CHECK(since(start) < 4 * kTimeoutMs);
    CHECK_EQ(facts().stuck, 2);
    Client next;
    CHECK_EQ(next.open("libone.so"), -ETIMEDOUT);
    CHECK_EQ(facts().stuck, 3);
    cdsp->restart();
    first.join();
    second.join();
    CHECK(eventually([] {return !facts().stuck && pf_process_serving();}));
    CHECK(next.open("libone.so") > 0);
    cdsp->unknownReleases = 0;
}

// INIT_CREATE without an answer: no INIT_RELEASE may pass it, or the process would be made over memory that went back.
static void lateCreate() {
    {
        Client s;
        cdsp->createSilent = 1;
        CHECK_EQ(s.open("libone.so"), -ETIMEDOUT);
        const unsigned released = cdsp->releases;
        CHECK_EQ(facts().stuck, 1);
        CHECK_EQ(facts().create_error, ETIMEDOUT);
        CHECK_EQ(pf_uc_end_process(s.uc), ETIMEDOUT);
        CHECK_EQ(s.open("libone.so"), -EBUSY);          // even with other banks available
        int32_t handle = 0;
        CHECK_EQ(pf_uc_alloc_buffer(s.uc, 4096, 0, &handle), EBUSY);
        CHECK_EQ(cdsp->releases, released);
        cdsp->sync([] {cdsp->heldCreate();});
        CHECK(eventually([] {return facts().stuck == 0;}));
        CHECK(eventually([&] {return cdsp->releases == released + 1;}));
        CHECK(s.open("libone.so") > 0);
    }
    IDLE();
    CHECK_EQ(cdsp->unknownReleases, 0);
    // The client dies meanwhile.
    {
        Client s;
        const unsigned creates = cdsp->creates;
        cdsp->createSilent = 1;
        std::thread call([&] {CHECK(s.open("libone.so") < 0);});
        CHECK(eventually([&] {return cdsp->creates > creates;}));
        s.kill();
        call.join();
        CHECK_EQ(facts().stuck, 1);
    }
    cdsp->sync([] {cdsp->heldCreate();});
    IDLE();
    cdsp->createSilent = 0;
    // The DSP does not answer the listener's registration. The thread's place stays with that call: no other follows it.
    {
        Client s;
        cdsp->registerSilent = 1;
        CHECK_EQ(s.open("libone.so", kPatience), -ETIMEDOUT);
        CHECK_EQ(facts().stuck, 0);
        CHECK(s.open("libone.so") > 0);
    }
    IDLE();
    // The DSP says no, and the driver has no shell.
    Client s;
    const unsigned failed = facts().failed;
    cdsp->createRefuse = 0x27;
    CHECK_EQ(s.open("libone.so"), -EIO);
    CHECK_EQ(facts().create_error, EIO);
    missingFiles = 1;
    CHECK_EQ(s.open("libone.so"), -ENOENT);
    missingFiles = 0;
    CHECK_EQ(facts().failed, failed + 2);
    cdsp->limit = 0;                                    // the firmware's own limit
    CHECK_EQ(s.open("libone.so"), -EIO);
    cdsp->limit = 64;
    CHECK(s.open("libone.so") > 0);
    cdsp->unknownReleases = 0;
}

// A caller that left: the DSP still writes the answer into the payload and the mapped buffers.
static void lateAnswers() {
    Client a;
    const int module = a.open("echo");
    const auto used = [&] {PfProcessLine line; pf_process_line(0, &line); return line.pool_used;};
    CHECK(eventually([] {PfProcessLine line; return pf_process_line(0, &line) && line.waiting == 1;}));   // the listener's
    const uint64_t quiet = used(), bytes = procshim::memoryBytes();
    const int buffer = a.buffer(1 << 20);
    std::vector<uint8_t> in(1 << 20);
    int32_t status = 0;
    const unsigned looked = procshim::faultChecks, logged = errorsLogged;
    cdsp->slowHeld = 1;                                 // the DSP answers when the case lets it, long after the caller left
    CHECK_EQ(a.invoke((uint32_t)module, dsp::SLOW, {{in.data(), in.size(), false}, {nullptr, 1 << 20, true, buffer}}, &status, 100),
             ETIMEDOUT);
    CHECK(errorsLogged > logged);
    CHECK(procshim::faultChecks > looked);              // a DSP fault can be behind it
    CHECK_EQ(pf_uc_free_buffer(a.uc, buffer), 0);
    CHECK(used() >= quiet + (1 << 20));
    CHECK(procshim::memoryBytes() >= bytes + (1 << 20));
    CHECK_EQ(a.echo(module), 0);                        // the client goes on
    cdsp->sync([] {cdsp->heldSlow();});
    CHECK(eventually([&] {return used() == quiet && procshim::memoryBytes() == bytes;}));
    // Those that are never answered fill the process, and only that one; its end needs nothing of its memory.
    int rc = 0;
    unsigned calls = 0;
    std::vector<uint8_t> big(1 << 20);
    for (const size_t size : {big.size(), big.size() / 16, big.size() / 256, (size_t)1}) {
        do rc = a.invoke((uint32_t)module, dsp::HANG, {{big.data(), size, false}}, &status, 1);
        while (rc == ETIMEDOUT && ++calls < 100);
        CHECK_EQ(rc, ENOMEM);
    }
    Client b;
    const int other = b.open("libone.so");
    CHECK_EQ(b.echo(other), 0);
}

// Every message id is taken. The end of a process has its own.
static void fullTable() {
    std::vector<std::unique_ptr<Client>> all;
    std::vector<int> modules;
    for (int i = 0; i < 5; ++i) {
        all.push_back(std::make_unique<Client>());
        modules.push_back(all[(size_t)i]->open("echo"));
    }
    int rc = 0;
    unsigned calls = 0;
    for (size_t i = 0; i < 5; ++i) {
        do rc = all[i]->plain(modules[i], dsp::HANG, 1); while (rc == ETIMEDOUT && ++calls < 300);
        CHECK_EQ(rc, EBUSY);
    }
    CHECK_EQ(calls, 255 - 2 * PF_CLIENTS - (2 * PF_CLIENTS + 1));   // the rest is for ends, listeners and requests
    all[2]->close();
    CHECK(eventually([] {return facts().live == 4;}));
    CHECK_EQ(all[0]->echo(modules[0]), 0 * calls + EBUSY);   // this one has used up its own thread ids
    CHECK_EQ(all[4]->echo(modules[4]), 0);
}

// The DSP's first capability answer takes long, many threads ask for it, and every client ends meanwhile.
static void manyQueries() {
    cdsp->restart();
    CHECK(eventually([] {return pf_process_serving();}));
    for (const bool busy : {false, true}) {             // the DSP answers only the query late, or is stuck in it
        std::vector<std::unique_ptr<Client>> all;
        for (unsigned i = 0; i < PF_CLIENTS; ++i) {
            all.push_back(std::make_unique<Client>());
            CHECK(all.back()->open("libone.so") > 0);
        }
        const unsigned asked = cdsp->capabilityQueries, releases = cdsp->releases;
        cdsp->sync([] {});
        cdsp->queryHeld = !busy;
        if (busy) cdsp->post([] {nap(60);});
        std::atomic<unsigned> bad{0}, begun{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 20; ++i) threads.emplace_back([&] {
            uint32_t value = 0;
            ++begun;
            if (pf_uc_get_info(6, &value) || value != 1006) ++bad;
        });
        CHECK(eventually([&] {return begun == 20 && (busy || cdsp->capabilityQueries > asked);}));
        nap(10);
        std::vector<std::thread> ends;
        for (auto &c : all) ends.emplace_back([&c, dies = ends.size() % 2 == 1] {if (dies) c->kill(); else c->close();});
        for (std::thread &t : ends) t.join();
        CHECK(eventually([&] {return !facts().stuck && !lines() && procshim::memoryBytes() == idleBytes;}, 2 * kTimeoutMs));
        CHECK_EQ(cdsp->releases, releases + PF_CLIENTS);     // each one once
        if (!busy) cdsp->answerQueries();
        for (std::thread &t : threads) t.join();
        CHECK_EQ(bad, 0);
        CHECK_EQ(cdsp->capabilityQueries, asked + 1);        // one answer for all of them
        cdsp->restart();
        CHECK(eventually([] {return pf_process_serving();}));
    }
    CHECK_EQ(cdsp->unknownReleases, 0);
    // One failure is everybody's too, and nobody waits for more than one limit.
    cdsp->queryHeld = true;
    std::vector<std::thread> threads;
    std::atomic<unsigned> late{0};
    const auto start = Clock::now();
    for (int i = 0; i < 8; ++i) threads.emplace_back([&] {uint32_t value; late += pf_uc_get_info(6, &value) == ETIMEDOUT;});
    for (std::thread &t : threads) t.join();
    CHECK_EQ(late, 8);
    CHECK(since(start) < 2 * kTimeoutMs);
    cdsp->answerQueries();
    uint32_t value = 0;
    CHECK(pf_uc_get_info(6, &value) == 0 && value == 1006);
}

// Queries that the DSP leaves unanswered fill the driver's own arena. No process depends on it.
static void fullDriver() {
    cdsp->restart();
    CHECK(eventually([] {return pf_process_serving();}));
    Client victim, ends;
    const int module = victim.open("libone.so");
    CHECK(module > 0 && ends.open("libone.so") > 0);
    cdsp->queryHeld = true;
    std::atomic<bool> full{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 20; ++i) threads.emplace_back([&] {
        uint32_t value;
        for (int n = 0; n < 12 && !full; ++n) if (pf_uc_get_info(6, &value) == ENOMEM) full = true;
    });
    CHECK(eventually([&] {return full.load();}, 10 * kTimeoutMs));
    readsHeld = true;
    std::atomic<int> opened{0};
    std::thread call([&] {opened = victim.open("libtwo.so", kPatience);});
    CHECK(eventually([] {return readers > 0;}));
    const unsigned releases = cdsp->releases, died = facts().died;
    ends.close();
    CHECK(eventually([] {return lines() == 1;}, 2 * kTimeoutMs));
    CHECK_EQ(facts().stuck, 0);
    CHECK_EQ(cdsp->releases, releases + 1);
    readsHeld = false;
    call.join();
    CHECK(opened > 0);
    CHECK_EQ(facts().died, died);
    CHECK_EQ(victim.echo(module), 0);
    for (std::thread &t : threads) t.join();
    cdsp->answerQueries();
}

// Holds all that a message without a place of its own can take: the ids, the thread ids of the DSP's root process, the driver's
// arena and the kernel's memory; and the thread ids and arenas of two processes, of which one ends meanwhile.
struct Siege {
    static inline PfMessage blocker;
    struct Span {PfPool *pool; uint64_t offset, bytes;};
    PfProcess *const p;
    uint64_t root = 0, own = 0;
    std::vector<Span> spans;
    Siege(PfProcess *stays, PfProcess *ends) : p(stays) {
        spans.reserve(3 * PF_POOL_MAX_BLOCKS);
        IOLockLock(gBigLock);
        blocker.process = gRoot;
        blocker.reply.done = true;                      // nobody waits for it
        for (uint32_t id = 2 * PF_CLIENTS + 1; id < 256; ++id) if (!gMessages[id]) gMessages[id] = &blocker;
        gRoot->tidSlots |= root = ~gRoot->tidSlots & ((1ull << (PF_TID_SLOTS - PF_CLIENTS)) - 1);
        p->tidSlots |= own = ~p->tidSlots & ~1ull;
        ends->tidSlots |= ~1ull;
        for (PfPool *pool : {&gRoot->zones.payloads, &p->zones.payloads, &ends->zones.payloads}) for (uint64_t size = 8 << 20; size >= PF_POOL_ALIGN; size /= 2) {
            uint64_t rounded = 0;
            for (int64_t at; (at = pf_pool_alloc(pool, size, &rounded)) >= 0;)
                if (pool != &ends->zones.payloads) spans.push_back({pool, (uint64_t)at, rounded});
        }
        IOLockUnlock(gBigLock);
        procshim::noMemory = true;
    }
    ~Siege() {
        procshim::noMemory = false;
        IOLockLock(gBigLock);
        for (PfMessage *&m : gMessages) if (m == &blocker) m = nullptr;
        gRoot->tidSlots &= ~root;
        p->tidSlots &= ~own;
        for (const Span &s : spans) pf_pool_free(s.pool, s.offset, s.bytes);
        IOLockUnlock(gBigLock);
    }
};
// The DSP can give the process with this id a reverse call.
static bool listening(uint32_t id) {
    bool parked = false;
    cdsp->sync([&] {const auto it = cdsp->processes.find(id); parked = it != cdsp->processes.end() && it->second.next2;});
    return parked;
}
// Nothing at all is left. A process still ends, and another one's listener still answers and takes the next call.
static void siege() {
    Client victim, ends;
    const int module = victim.open("libone.so");
    CHECK(module > 0 && ends.open("libone.so") > 0);
    const unsigned died = facts().died, releases = cdsp->releases;
    readsHeld = true;
    std::atomic<int> opened{0};
    std::thread call([&] {opened = victim.open("libtwo.so", 6 * kPatience);});
    CHECK(eventually([] {return readers > 0;}));
    CHECK(!listening(victim.id()));
    {
        Siege all(victim.uc->process, ends.uc->process);
        ends.close();
        CHECK(eventually([] {return lines() == 1;}, 10 * kTimeoutMs));
        CHECK_EQ(facts().stuck, 0);
        CHECK_EQ(cdsp->releases, releases + 1);
        CHECK_EQ(victim.echo(module), ENOMEM);
        readsHeld = false;
        CHECK(eventually([&] {return listening(victim.id());}, 10 * kTimeoutMs));
        CHECK(eventually([&] {return opened != 0;}, 10 * kTimeoutMs));
        CHECK(opened < 0);                              // the file could not be mapped, and the shell was told
    }
    call.join();
    CHECK_EQ(facts().died, died);
    CHECK_EQ(victim.echo(module), 0);
    CHECK(victim.open("libtwo.so") > 0);
}

// Other clients' unanswered calls take every place they can get while a process has a reverse call in service. The process
// goes on: it asks for its memory, answers, and takes the next reverse call. Its client's calls wait for room like all others.
static void busyTable() {
    Client victim;
    const int module = victim.open("libone.so");
    CHECK(module > 0 && victim.echo(module) == 0);
    std::vector<std::unique_ptr<Client>> all;
    std::vector<int> modules;
    for (int i = 0; i < 4; ++i) {
        all.push_back(std::make_unique<Client>());
        modules.push_back(all.back()->open("echo"));
    }
    const unsigned died = facts().died;
    readsHeld = true;
    std::atomic<int> opened{0};
    std::thread call([&] {opened = victim.open("libtwo.so", 6 * kPatience);});
    CHECK(eventually([] {return readers > 0;}));
    std::atomic<bool> enough{false};
    std::vector<std::thread> others;
    std::atomic<unsigned> refused{0};
    for (size_t i = 0; i < 4; ++i) others.emplace_back([&, i] {      // and they take what comes free at once
        while (!enough) if (all[i]->plain(modules[i], dsp::HANG, 1) == EBUSY) {++refused; nap(1);}
    });
    CHECK(eventually([&] {return refused > 40;}, 20 * kTimeoutMs));
    readsHeld = false;
    CHECK(eventually([&] {return opened != 0;}, 20 * kTimeoutMs));       // the table is still full
    CHECK(opened > 0);
    const unsigned before = refused;                    // until the others have the id of that call, too
    CHECK(eventually([&] {return refused > before + 8;}, 20 * kTimeoutMs));
    CHECK_EQ(victim.echo(module), EBUSY);
    nap(3 * kPauseMs / procshim::kSpeed);
    CHECK_EQ(facts().died, died);
    enough = true;
    for (std::thread &t : others) t.join();
    all.clear();
    call.join();
    CHECK_EQ(victim.echo(module), 0);
    CHECK(victim.open("libone.so") > 0);
    CHECK_EQ(facts().died, died);
}

// The same with the client's own calls: all of its thread ids, then all of its memory.
static void ownCalls() {
    for (const size_t largest : {(size_t)1, (size_t)1 << 20}) {
        Client a;
        const int module = a.open("libone.so");
        const unsigned died = facts().died;
        readsHeld = true;
        std::atomic<int> opened{0};
        std::thread call([&] {opened = a.open("libtwo.so", 6 * kPatience);});
        CHECK(eventually([] {return readers > 0;}));
        std::vector<uint8_t> big(largest);
        int rc = 0;
        for (size_t size = largest; size; size /= 16) {
            unsigned calls = 0;
            int32_t status = 0;
            do rc = a.invoke((uint32_t)module, dsp::HANG, {{big.data(), size, false}}, &status, 1);
            while (rc == ETIMEDOUT && ++calls < 100);
        }
        CHECK_EQ(rc, largest == 1 ? EBUSY : ENOMEM);
        readsHeld = false;
        CHECK(eventually([&] {return opened != 0;}, 20 * kTimeoutMs));
        if (largest == 1) CHECK(opened > 0);            // without memory the file cannot be mapped, and the shell is told so
        CHECK(eventually([&] {return listening(a.id());}, 10 * kTimeoutMs));
        nap(3 * kPauseMs / procshim::kSpeed);
        CHECK_EQ(facts().died, died);
        call.join();
    }
}

// The bridge does not hand a message over. It goes again after a pause, as often as it takes, whatever else wakes the worker.
static void unsent() {
    Client a;
    const int module = a.open("libone.so");
    const unsigned died = facts().died;
    cdsp->next2Unsent = 6;
    CHECK(a.open("libtwo.so", kPatience) > 0);
    CHECK_EQ(cdsp->next2Unsent, 0);
    CHECK_EQ(facts().died, died);
    CHECK(a.open("libtwo.so") > 0);
    const int pause = kPauseMs / (int)procshim::kSpeed;
    const auto start = Clock::now();
    cdsp->releaseUnsent = 1000000;
    {
        Client s;
        CHECK(s.open("libone.so") > 0);
    }
    CHECK_EQ(facts().stuck, 1);
    int tries = 0;
    while ((tries = 1000000 - cdsp->releaseUnsent) < 5 && since(start) < 100 * pause) {
        a.plain(module, dsp::SLOW, 1, 2);               // its late answer wakes the worker
        CHECK_EQ(a.echo(module, 200, 2), 0);
    }
    CHECK(tries >= 5 && tries <= since(start) / pause + 1);
    cdsp->releaseUnsent = 0;
    CHECK(eventually([] {return !facts().stuck && lines() == 1;}));
}

// The listener of an ended process gets the processor late, after the id has its next owner.
static void sameId() {
    Client next;
    {
        Client old;
        CHECK(old.open("libone.so") > 0);
        CHECK(eventually([] {PfProcessLine line; return pf_process_line(0, &line) && line.next2_parked && line.waiting == 1;}));
        IOLockLock(gBigLock);
        for (const PfMessage *m : gMessages) if (m) procshim::lateEvent = m;       // its NEXT2
        IOLockUnlock(gBigLock);
        procshim::lateHeld = true;
    }
    CHECK(next.open("libone.so") > 0);
    CHECK_EQ(next.id(), 1);
    CHECK_EQ(procshim::kernelThreads, 2);               // the old one is still held
    procshim::lateHeld = false;
    procshim::lateEvent = nullptr;
    CHECK(eventually([] {return procshim::kernelThreads == 1;}));
    CHECK(next.open("libtwo.so") > 0);
}

// The notice of an old process's end reaches the driver after its id has a new owner.
static void lateNotice() {
    const unsigned notices = facts().exit_notices;
    {
        Client old;
        CHECK(old.open("libone.so") > 0);
        cdsp->noticeHeld = 1;
    }
    Client s;
    const int module = s.open("libone.so");
    CHECK_EQ(s.id(), 1);
    CHECK_EQ(facts().exit_notices, notices);
    cdsp->sync([] {cdsp->heldNotice();});
    CHECK_EQ(facts().exit_notices, notices + 1);
    CHECK_EQ(s.echo(module), 0);
    CHECK_EQ(facts().live, 1);
}

// The DSP restarts while a message is ready and not sent: it belongs to a process that the new DSP does not have.
static void restartBeforeSend() {
    const auto restartFirst = [] {
        std::lock_guard<std::mutex> guard(barrierLock);
        atBarrier = [] {cdsp->restart(); CHECK(eventually([] {return pf_process_serving();}));};
    };
    Client s;
    const int module = s.open("libone.so");
    restartFirst();
    CHECK_EQ(s.echo(module), ECONNRESET);
    CHECK_EQ(pf_uc_end_process(s.uc), 0);
    const unsigned creates = cdsp->creates;
    restartFirst();                                     // the first message of a start is INIT_CREATE
    CHECK(s.open("libone.so") < 0);
    CHECK_EQ(cdsp->creates, creates);
    CHECK(s.open("libone.so") > 0);
    cdsp->unknownReleases = 0;
}

// The tablet's sleep stops the DSP. Every process is gone with it, and every client learns that.
static void restarts() {
    for (int round = 0; round < 5; ++round) {
        std::vector<std::unique_ptr<Session>> all;
        std::vector<std::thread> calls;
        for (int i = 0; i < 4; ++i) {
            all.push_back(std::make_unique<Session>());
            CHECK(all.back()->open());
            all.back()->receive();
        }
        for (auto &s : all) calls.emplace_back([&s] {
            const int rc = s->client.plain(s->module, dsp::HANG);
            CHECK(rc == ECONNRESET || rc == EPIPE);
        });
        nap(3 * round);
        const unsigned opens = channelOpens;
        cdsp->restart();
        for (std::thread &t : calls) t.join();
        CHECK(eventually([&] {return channelOpens > opens && pf_process_serving();}));
        for (auto &s : all) {
            CHECK_EQ(s->client.echo(s->module), ECONNRESET);
            CHECK_EQ(pf_uc_end_process(s->client.uc), 0);
            s->receiver.join();
        }
        for (auto &s : all) {
            CHECK(s->open());
            s->receive();
            CHECK(s->run(5) >= 0);
        }
    }
    cdsp->unknownReleases = 0;
}

// Any allocation or thread that is refused ends in an error, never in a leak.
static void shortages() {
    unsigned failed = 0;
    cdsp->unmapsFail = true;
    for (int n = 1; n < 60; ++n) {
        procshim::failIn = n;
        {
            Session s;
            if (s.client.uc) {
                failed += !s.open();
                if (s.module > 0) s.client.plain(s.module, dsp::GROW, PF_UC_INVOKE_MS, 1 << 20);
                pf_uc_end_process(s.client.uc);
            } else {
                ++failed;
                s.client.uc = nullptr;
            }
            procshim::failIn = 0;
            if (!s.client.uc) s.client.uc = pf_uc_open(s.client.owner);
        }
        if (n % 10 == 0) IDLE();
    }
    CHECK(failed > 5);
    cdsp->unmapsFail = false;
    procshim::refuseThreads = true;
    Client s;
    CHECK_EQ(s.open("libone.so"), -ENOMEM);
    procshim::refuseThreads = false;
    CHECK(s.open("libone.so") > 0);
}

// The DSP's address spaces are taken (all PF_CLIENTS banks). Who finds none is told so and leaves nothing; the others go on.
static void noAddress() {
    std::vector<std::pair<unsigned, uint64_t>> taken;
    const auto space = [&](uint64_t block, bool take) {
        std::lock_guard<std::mutex> guard(procshim::memory.mutex);
        if (take) {
            for (unsigned b = 0; b < PF_CLIENTS; ++b)
                while (const uint64_t at = pf_iova_alloc(&procshim::memory.spaces[b], block)) taken.push_back({b, at});
        } else {
            for (const auto &t : taken) pf_iova_free(&procshim::memory.spaces[t.first], t.second, block);
        }
        if (!take) taken.clear();
    };
    const auto refused = [] {return (unsigned)procshim::memory.noAddress;};
    Session other;
    CHECK(other.open());
    other.receive();
    CHECK(other.run(1) >= 0);
    // Counted at rest: the other's listener and its receiver both wait in the DSP. The run's answer frees the receiver's
    // message, and its next wait makes a new one a moment later.
    CHECK(eventually([] {PfProcessLine line; return pf_process_line(0, &line) && line.next2_parked && line.waiting == 2;}));
    const uint64_t bytes = procshim::memoryBytes();
    const int64_t objects = procshim::objects;
    const int threads = procshim::kernelThreads;        // the other's listener
    PfProcessFacts before = facts();
    unsigned count = refused();
    Client s;
    // No run is left for the arena, although much is free.
    space(PF_POOL_BYTES, true);
    for (unsigned n = 1; n <= 3; ++n) {
        CHECK_EQ(s.open("libone.so"), -ENOMEM);
        CHECK_EQ(facts().failed, before.failed + n);
        CHECK_EQ(facts().create_error, ENOMEM);
        CHECK_EQ(refused(), count + n);
        CHECK(eventually([&] {return procshim::memoryBytes() == bytes && lines() == 1;}));
    }
    CHECK_EQ(facts().created, before.created);
    CHECK_EQ(facts().stuck, 0);
    CHECK_EQ(s.id(), 0);
    // A refused process's thread lets go of it after its client has heard the refusal: what it held is back once that
    // thread has left.
    CHECK(eventually([&] {return procshim::kernelThreads == threads;}));
    CHECK_EQ(procshim::objects - objects, 2);           // the client and its import set (their locks are no IOMalloc objects)
    const int small = s.buffer(100000);                 // it still has memory of its own
    CHECK(small > 0);
    CHECK(other.run(2) >= 0);
    // Nothing at all is left: a buffer, a mapping and the heap are refused. A process that lives goes on.
    space(PF_POOL_BYTES, false);
    CHECK(s.open("libone.so") > 0);
    const int module = s.open("echo");
    space(PF_IOVA_BLOCK, true);
    count = refused();
    const uint64_t full = procshim::memoryBytes();
    int32_t handle = 0;
    uint64_t dsp = 0;
    CHECK_EQ(pf_uc_alloc_buffer(s.uc, 1, 0, &handle), ENOMEM);
    CHECK_EQ(pf_uc_mmap(s.uc, PF_MMAP_ADD_PAGES, 0, 5000, &handle, &dsp), ENOMEM);
    CHECK_EQ(s.plain(module, dsp::GROW, PF_UC_INVOKE_MS, 1 << 20), (int)0x80000402);
    CHECK_EQ(refused(), count + 3);
    CHECK(!handle && !dsp && procshim::memoryBytes() == full);
    CHECK_EQ(s.echo(module), 0);
    CHECK(other.run(3) >= 0);
    CHECK_EQ(pf_uc_free_buffer(s.uc, small), 0);        // what goes back serves the next one
    CHECK_EQ(pf_uc_alloc_buffer(s.uc, 1, 0, &handle), 0);
    space(PF_IOVA_BLOCK, false);
    CHECK_EQ(s.plain(module, dsp::GROW, PF_UC_INVOKE_MS, 1 << 20), 0);
}

// Many clients at random: runs, opens, deaths of either side, restarts.
static void storm() {
    const char *const chosen = getenv("PF_TEST_SEED");
    const unsigned seed = chosen ? (unsigned)atoi(chosen) : 1223;
    std::vector<std::thread> threads;
    std::atomic<unsigned> runs{0}, late{0};
    for (unsigned t = 0; t < 8; ++t) threads.emplace_back([&, t] {
        std::mt19937 random(seed * 100 + t);
        for (int life = 0; life < 25; ++life) {
            Session s;
            if (random() % 8 == 0) cdsp->createDelay = (int)(random() % 10);
            if (random() % 8 == 0) cdsp->mapDelay = (int)(random() % 10);
            if (random() % 8 == 0) cdsp->noticeDelay = (int)(random() % 30);
            if (random() % 8 == 0) cdsp->releaseDelay = (int)(random() % 10);
            if (!s.open()) continue;                    // a restart met it
            s.receive();
            std::thread killer;
            if (random() % 3 == 0) killer = std::thread([&, after = (int)(random() % 12)] {nap(after); s.client.kill();});
            for (int n = 1; n < 8; ++n) {
                const int ms = s.run((uint32_t)n * 1000 + t, (int)(random() % 3));
                if (ms < 0) break;
                ++runs;
                late += ms >= Session::kQueueTimeoutMs;
                if (random() % 40 == 0) s.client.plain(s.module, dsp::DIE);
                if (random() % 10 == 0) s.client.plain(s.module, dsp::GROW, PF_UC_INVOKE_MS, 1 << 20);
            }
            if (killer.joinable()) killer.join();
            if (t == 0 && life % 8 == 7) cdsp->restart();
        }
    });
    for (std::thread &t : threads) t.join();
    cdsp->createDelay = cdsp->mapDelay = cdsp->noticeDelay = cdsp->releaseDelay = 0;
    printf("   storm: %u runs, %u of them late\n", (unsigned)runs, (unsigned)late);
    CHECK(runs > 100 && late * 20 <= runs);             // a lost signal makes a run late: it would be most of them
    cdsp->unknownReleases = 0;
}

// The four kinds of message as the DSP gets them, byte for byte: INIT_CREATE, a client's call, NEXT2 and INIT_RELEASE (the
// 40 bytes of each, and a digest of its arguments' bytes). The values are those of the driver that pad2 ran on 2026-12-23
// (R8, cd29db9ac), taken with this case: the mainline context word, with the message id in bits 15:8, and the process's
// thread slot as thread id. The case runs first in its test process: the sequence numbers, the fake's module handles and
// the addresses are then the same in every run.
static void wireShape() {
    cdsp->recording = true;
    int module = 0;
    {
        Client a;
        module = a.open("echo");
        CHECK(module > 0);
        // The listener's first NEXT2 and this open race for a sequence number; what follows comes after both.
        CHECK(eventually([] {PfProcessLine line; return pf_process_line(0, &line) && line.next2_parked && line.waiting == 1;}));
        uint8_t in[16], out[16] = {};
        for (uint8_t i = 0; i < sizeof in; ++i) in[i] = (uint8_t)(i * 17 + 3);
        int32_t status = -1;
        CHECK_EQ(a.invoke((uint32_t)module, dsp::ECHO, {{in, sizeof in, false}, {out, sizeof out, true}}, &status), 0);
        CHECK(status == 0 && out[15] == (uint8_t)(in[15] + 1));
        CHECK(a.open("libone.so") > 0);                 // its file is read through NEXT2
        CHECK_EQ(pf_uc_end_process(a.uc), 0);
    }
    CHECK(eventually([] {return !lines();}));
    std::vector<dsp::Dsp::Received> got;
    cdsp->sync([&] {got.swap(cdsp->received); cdsp->recording = false;});
    size_t at[4] = {got.size(), got.size(), got.size(), got.size()};
    for (size_t i = 0; i < got.size(); ++i) {
        const uint32_t handle = pf_get32(&got[i].wire[16]), method = pf_sc_method(pf_get32(&got[i].wire[20]));
        if (handle == PF_INIT_HANDLE && method == PF_RMID_INIT_CREATE_ATTR && at[0] == got.size()) at[0] = i;
        if (handle == (uint32_t)module && method == dsp::ECHO) at[1] = i;
        if (handle == PF_LISTENER_HANDLE && method == 4 && at[1] < i && at[2] == got.size()) at[2] = i;
        if (handle == PF_INIT_HANDLE && method == PF_RMID_INIT_RELEASE) at[3] = i;
    }
    static const char *const names[4] = {"INIT_CREATE", "call", "NEXT2", "INIT_RELEASE"};
    static const char *const expected[4] = {
        "00000000e90300000115010000000000010000000000040700b026fe010000000010000000000000 457b27c7bad74560",
        "01000000d20700000115080000000000650000000001010200b026fe010000000010000000000000 52033d0b476d67b5",
        "01000000d1070000010b0b00000000000300000000020204000000fe010000000010000000000000 468d82d30af1a453",
        "00000000e903000001010e000000000001000000000001010000e0ff010000000010000000000000 ad2aca7747985764",
    };
    for (int k = 0; k < 4; ++k) {
        char text[128] = "missing";
        if (at[k] < got.size()) {
            for (size_t i = 0; i < PF_MSG_BYTES; ++i) snprintf(text + 2 * i, 3, "%02x", got[at[k]].wire[i]);
            snprintf(text + 2 * PF_MSG_BYTES, sizeof text - 2 * PF_MSG_BYTES, " %016llx", (unsigned long long)got[at[k]].args);
        }
        if (strcmp(text, expected[k])) printf("     %s: %s\n", names[k], text);
        CHECK(!strcmp(text, expected[k]));
    }
}

// The SMMU did not confirm an unmap: every process ends, and none starts again.
static void unconfirmedMemory() {
    Session s;
    CHECK(s.open());
    s.receive();
    const int buffer = s.client.buffer(4096);
    procshim::memory.unconfirmed = true;
    CHECK_EQ(pf_uc_free_buffer(s.client.uc, buffer), 0);
    CHECK_EQ(s.client.echo(s.module), ECONNRESET);
    CHECK(eventually([&] {return !s.receiving;}));
    CHECK(!pf_process_serving());
    CHECK_EQ(pf_uc_end_process(s.client.uc), 0);
    CHECK_EQ(s.client.open("libone.so"), -EPIPE);
    IOLockLock(gBigLock);
    gFacts.dma_uncertain = 0;
    IOLockUnlock(gBigLock);
}

// The driver stops with clients in every state.
static void stop() {
    auto idle = std::make_unique<Client>(), late = std::make_unique<Client>();
    Session busy, fresh;
    CHECK(idle->open("libone.so") > 0);
    CHECK(busy.open());
    busy.receive();
    std::thread call([&] {const int rc = busy.client.plain(busy.module, dsp::HANG, 0); CHECK(rc == ECONNRESET || rc == (int)PF_DSP_EXITING);});
    nap(5);
    stopping = true;
    pf_process_request_stop();
    call.join();
    worker.join();
    CHECK(!pf_process_serving());
    CHECK_EQ(lines(), 0);
    CHECK_EQ(late->open("libone.so"), -EPIPE);
    CHECK_EQ(idle->open("libone.so"), -ECONNRESET);
    busy.end();
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    for (unsigned b = 0; b < PF_CLIENTS; ++b) pf_iova_init(&procshim::memory.spaces[b]);
    dsp::Dsp chip;
    cdsp = &chip;
    {PfProcessLine line; CHECK(!pf_process_line(0, &line) && !pf_process_serving() && !facts().live);}   // before the start
    pf_process_request_stop();
    CHECK(pf_process_init(pf_knobs_default().trace));
    procshim::strict = gBigLock;
    worker = std::thread(runWorker);
    CHECK(eventually([] {return pf_process_serving();}));
    idleBytes = procshim::memoryBytes();
    idleObjects = procshim::objects;
    CHECK_EQ(idleBytes, PF_DRIVER_POOL_BYTES);
    idleRoot = gRoot->zones.payloads.used_bytes;
    const struct {const char *name; void (*run)();} cases[] = {
        {"wireShape", wireShape},                      // first: it pins sequence numbers, handles and addresses
        {"lifecycle", lifecycle}, {"capabilities", capabilities}, {"buffers", buffers}, {"allocFlags", allocFlags},
        {"largeBufferMaps", largeBufferMaps}, {"importBuffers", importBuffers},
        {"readImports", readImports}, {"readImportEnds", readImportEnds}, {"sharedImports", sharedImports}, {"together", together}, {"deaths", deaths}, {"frozenRun", frozenRun},
        {"cycles", cycles}, {"replaced", replaced}, {"unconfirmed", unconfirmed}, {"wedged", wedged}, {"lateCreate", lateCreate},
        {"lateAnswers", lateAnswers}, {"fullTable", fullTable}, {"manyQueries", manyQueries}, {"fullDriver", fullDriver},
        {"siege", siege}, {"busyTable", busyTable}, {"ownCalls", ownCalls}, {"unsent", unsent}, {"sameId", sameId}, {"oldLibrary", oldLibrary}, {"lateNotice", lateNotice}, {"restarts", restarts},
        {"restartBeforeSend", restartBeforeSend}, {"directCopies", directCopies}, {"pendingMap", pendingMap},
        {"lateFence", lateFence}, {"transportGraph", transportGraph},
        {"shortages", shortages}, {"storm", storm}, {"noAddress", noAddress}, {"unconfirmedMemory", unconfirmedMemory},
    };
    for (const auto &c : cases) {
        bool chosen = argc == 1;
        for (int i = 1; i < argc; ++i) chosen |= !strcmp(argv[i], c.name);
        if (!chosen) continue;
        const unsigned before = failures;
        const auto start = Clock::now();
        c.run();
        IDLE();
        printf("   %s: %s, %d ms\n", c.name, failures == before ? "ok" : "FAILED", since(start));
    }
    stop();
    IDLE();
    printf("PianoFastrpc process tests: %u checks, %u failures\n", (unsigned)checks, (unsigned)failures);
    return failures ? 1 : 0;
}
