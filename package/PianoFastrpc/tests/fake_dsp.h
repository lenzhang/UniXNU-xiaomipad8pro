/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// A CDSP for process_host.cpp: the GLINK bridge's four calls in front of one thread that answers as the firmware does.
// It keeps what the driver must respect: each process's fds, mappings, handles, pending messages and queue signals; and it
// reaches for all memory a process may still use until that process's end is answered (its caches are written back
// then), so memory that went back too early is a fault. What the driver may never send is counted in `broken`.
#ifndef PIANO_FASTRPC_TEST_FAKE_DSP_H
#define PIANO_FASTRPC_TEST_FAKE_DSP_H
#include <algorithm>
#include <deque>
#include <functional>
#include <future>
#include <utility>
#include <vector>
#include "process_shim.h"
extern "C" {
#include "PianoCdspGlink.h"
}
#include "../PianoFastrpcFiles.h"

namespace dsp {
using procshim::Clock;
using Bytes = std::vector<uint8_t>;

// ---- the files ----
constexpr uint32_t kShellBytes = 300000, kLibraryBytes = 70000;
inline uint8_t fileByte(uint32_t seed, uint64_t i) {return (uint8_t)(i * 7 + (i >> 8) + seed);}

// Method numbers of the fake modules' handles.
enum {ECHO = 2, HANG = 3, DIE = 4, SLOW = 5, WAIT_SIGNAL = 6, CANCEL_WAIT = 7, RUN = 8, GROW = 9};
enum {ANSWER = 1, CANCELLED = 2};                    // the bits of a queue's signal word

struct Arg {uint64_t at, bytes;};
struct Message {
    uint32_t client, tid;
    uint64_t context;
    uint32_t handle, sc;
    std::vector<Arg> args;
};
struct Reverse {
    uint32_t handle, sc;
    Bytes blob;
    std::function<void(int32_t, const Bytes &)> done;
};
struct Process {
    uint32_t id = 0;
    unsigned serial = 0;
    bool dead = false;                               // it ended by itself: known until its INIT_RELEASE
    Arg init{}, shell{};
    std::map<int32_t, Arg> fds;
    std::map<uint64_t, Arg> maps;                    // by the DSP's address
    std::set<uint32_t> handles;
    std::map<uint64_t, Message> pending;             // by context
    std::set<uint64_t> running;                      // graph runs, by context
    std::deque<Reverse> reverse;
    uint64_t next2 = 0;                              // the parked NEXT2's context
    uint32_t reverseContext = 0;                     // of the call that the host serves
    uint32_t signals = 0;                            // a queue's word; both bits stay until a waiter takes them
    uint64_t waiter = 0;
};

class Dsp {
    std::mutex mutex;
    std::condition_variable wake;
    std::multimap<Clock::time_point, std::function<void()>> jobs;   // equal times keep their order
    bool quit = false;
    std::atomic<int> senders{0};
    std::thread thread;
    // The DSP thread's own from here on.
    PianoCdspGlinkClient host{};
    void *hostContext = nullptr;
    unsigned serials = 0, boots = 0;
    uint64_t nextVa = 0x10000000;
    uint32_t nextHandle = 100;

public:
    std::atomic<bool> up{true}, channel{false};
    std::atomic<bool> wedged{false};                 // it takes messages and answers none, until it restarts
    std::map<uint32_t, Process> processes;           // by client id, the dead ones included
    std::set<uint32_t> tids;                         // that processes had: none may serve two of them
    std::atomic<unsigned> broken{0}, creates{0}, releases{0}, unknownReleases{0}, cancels{0}, most{0}, refused{0};
    // What goes differently, for the next message of its kind
    std::atomic<int> createDelay{0}, createRefuse{0}, createSilent{0}, releaseDelay{0}, releaseSilent{0}, releaseRefuse{0}, releaseUnsent{0}, next2Unsent{0}, registerSilent{0};
    std::atomic<bool> holdMap{false};
    std::function<void()> heldMap;
    std::atomic<bool> queryHeld{false};              // capability queries wait in heldQueries; everything else is answered
    std::vector<std::function<void()>> heldQueries;
    std::atomic<unsigned> capabilityQueries{0};
    std::atomic<uint64_t> echoNs{0};  // host model only, time inside the byte increment operation
    std::atomic<int> queryRefuse{0}, noticeDelay{0}, noticeHeld{0}, mapDelay{0}, unmapRefuse{0}, limit{64}, slowHeld{0};
    std::function<void()> heldCreate, heldRelease, heldNotice, heldSlow;   // what was not sent
    // Every message as it arrived while a case records: its 40 bytes, and a digest of its arguments' bytes. The DSP
    // thread's: read it with sync().
    struct Received {Bytes wire; uint64_t args;};
    std::atomic<bool> recording{false};
    std::vector<Received> received;

    Dsp() {thread = std::thread([this] {loop();});}
    ~Dsp() {
        {std::lock_guard<std::mutex> guard(mutex); quit = true;}
        wake.notify_all();
        thread.join();
    }
    void post(std::function<void()> job, int milliseconds = 0) {
        {
            std::lock_guard<std::mutex> guard(mutex);
            jobs.emplace(Clock::now() + std::chrono::milliseconds(milliseconds), std::move(job));
        }
        wake.notify_all();
    }
    // Runs job on the DSP's thread and waits for it.
    void sync(const std::function<void()> &job) {
        std::promise<void> done;
        post([&] {job(); done.set_value();});
        done.get_future().wait();
    }
    void violation(const char *what) {++broken; printf("fake DSP: %s\n", what);}

    // ---- the bridge ----
    int open(const PianoCdspGlinkClient *client, void *context) {
        if (!up) return -1;
        const PianoCdspGlinkClient copy = *client;
        post([=, this] {host = copy; hostContext = context; channel = true; host.state(hostContext, 1);}, 1);
        return 0;
    }
    int send(const void *data, uint32_t length) {
        procshim::mayBlock("sends under the innermost lock");
        if (senders++) violation("two senders at once: the bridge has a few slots and answers -2 without one");
        int rc = -2;
        if (up && channel) {
            Bytes wire((const uint8_t *)data, (const uint8_t *)data + length);
            const uint32_t handle = pf_get32(&wire[16]), method = pf_sc_method(pf_get32(&wire[20]));
            std::atomic<int> *const unsent = handle == PF_INIT_HANDLE && method == PF_RMID_INIT_RELEASE ? &releaseUnsent :
                                             handle == PF_LISTENER_HANDLE && method == 4 ? &next2Unsent : nullptr;
            if (unsent && *unsent > 0) {
                --*unsent;
                rc = -1;                             // the bridge's own limit
            } else {
                post([=, this] {receive(wire);});
                rc = 0;
            }
        }
        std::this_thread::yield();
        --senders;
        return rc;
    }
    void close() {if (std::this_thread::get_id() != thread.get_id()) sync([this] {channel = false; host = {};});}
    void answerQueries() {
        queryHeld = false;
        sync([this] {for (const auto &reply : std::exchange(heldQueries, {})) reply();});
    }
    // The DSP goes down and comes back without any of its processes.
    void restart() {
        sync([this] {
            up = false;
            channel = false;
            ++boots;
            wedged = false;
            heldMap = {};
            heldQueries.clear();
            processes.clear();
            tids.clear();
            const PianoCdspGlinkClient was = host;
            host = {};
            if (was.state) was.state(hostContext, 0);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        up = true;
    }

private:
    void loop() {
        std::unique_lock<std::mutex> guard(mutex);
        for (;;) {
            if (quit) return;
            if (jobs.empty()) {wake.wait(guard); continue;}
            const auto first = jobs.begin();
            const auto at = first->first;
            if (at > Clock::now()) {wake.wait_until(guard, at); continue;}
            const auto job = std::move(first->second);
            jobs.erase(first);
            guard.unlock();
            job();
            guard.lock();
        }
    }
    // Later on the DSP's thread, unless the DSP has restarted by then.
    void later(int milliseconds, std::function<void()> job) {
        post([this, boot = boots, job = std::move(job)] {if (boot == boots) job();}, milliseconds);
    }
    void answer(uint64_t context, uint32_t value) {
        uint8_t wire[PF_RSP_BYTES] = {};
        pf_put64(wire, context);
        pf_put32(wire + 8, value);
        if (channel && host.receive) host.receive(hostContext, wire, sizeof wire);
    }
    void notice(uint32_t id) {
        const auto send = [this, id] {
            uint8_t wire[20] = {};
            pf_put64(wire, PF_CTX_SENTINEL);
            pf_put32(wire + 8, 4);
            pf_put32(wire + 12, id);
            pf_put32(wire + 16, 1);
            if (channel && host.receive) host.receive(hostContext, wire, sizeof wire);
        };
        if (noticeHeld.exchange(0)) heldNotice = send;
        else later(noticeDelay.exchange(0), send);
    }
    static bool touch(Arg a) {return procshim::dspAccess(a.at, a.bytes, false, [](uint8_t *) {});}
    static Bytes fetch(Arg a) {
        Bytes bytes(a.bytes);
        procshim::dspRead(a.at, bytes.data(), a.bytes);
        return bytes;
    }
    Process *process(uint32_t id, unsigned serial) {
        const auto it = processes.find(id);
        return it == processes.end() || it->second.serial != serial || it->second.dead ? nullptr : &it->second;
    }
    // Answers a pending message of a process that still lives.
    void finish(uint32_t id, unsigned serial, uint64_t context, uint32_t value, const Bytes *out = nullptr) {
        Process *const p = process(id, serial);
        if (!p || !p->pending.count(context)) return;
        const Message m = p->pending[context];
        if (out) procshim::dspWrite(m.args.back().at, out->data(), std::min<uint64_t>(out->size(), m.args.back().bytes));
        p->pending.erase(context);
        answer(context, value);
    }

    void receive(const Bytes &wire) {
        if (!channel || wedged) return;
        if (wire.size() != PF_MSG_BYTES) return violation("a message that is not 40 bytes long");
        Message m = {pf_get32(&wire[0]), pf_get32(&wire[4]), pf_get64(&wire[8]), pf_get32(&wire[16]), pf_get32(&wire[20]), {}};
        const uint32_t n = pf_sc_length(m.sc);
        const uint64_t payload = pf_get64(&wire[24]), bytes = pf_get64(&wire[32]);
        Bytes meta(n * 40);
        if (bytes < meta.size() || !touch({pf_page_floor(payload), bytes}) || !procshim::dspRead(payload, meta.data(), meta.size()))
            return violation("a payload that is not mapped");
        for (uint32_t i = 0; i < n; ++i) m.args.push_back({pf_get64(&meta[i * 16]), pf_get64(&meta[i * 16 + 8])});
        for (const Arg &a : m.args) if (!touch(a)) return violation("an argument that is not mapped");
        if (recording) {
            uint64_t digest = 0xcbf29ce484222325ull;  // FNV-1a over the arguments' bytes, in their order
            for (const Arg &a : m.args) for (const uint8_t byte : fetch(a)) digest = (digest ^ byte) * 0x100000001b3ull;
            received.push_back({wire, digest});
        }
        if (m.client) return forProcess(m);
        if (m.handle == PF_INIT_HANDLE) return forRoot(m);
        if (m.handle == PF_DSP_UTILITIES_HANDLE) {
            ++capabilityQueries;
            if (const int why = queryRefuse.exchange(0)) return answer(m.context, (uint32_t)why);
            const auto reply = [this, m] {
                Bytes attributes(m.args[1].bytes);
                for (uint32_t i = 0; i * 4 < attributes.size(); ++i) pf_put32(&attributes[i * 4], 1000 + i + 1);
                procshim::dspWrite(m.args[1].at, attributes.data(), attributes.size());
                answer(m.context, 0);
            };
            if (queryHeld) return heldQueries.push_back(reply);
            return reply();
        }
        violation("the root process has no such handle");
    }

    // ---- the root process ----
    void forRoot(const Message &m) {
        const Bytes in = fetch(m.args[0]);
        const uint32_t id = pf_get32(in.data()), method = pf_sc_method(m.sc);
        const auto it = processes.find(id);
        if (method == PF_RMID_INIT_CREATE_ATTR) return create(m, id, in);
        if (method == PF_RMID_INIT_RELEASE) {
            if (m.args[0].bytes != 4) violation("INIT_RELEASE with a wrong request");
            return later(releaseDelay.exchange(0), [=, this] {release(m, id);});
        }
        if (it == processes.end()) return violation("a mapping for a process that is not there");
        Process &p = it->second;
        if (p.dead) return answer(m.context, PF_DSP_EXITING);
        if (holdMap.exchange(false)) {heldMap = [=, this] {map(m, id, method, in);}; return;}
        if (const int wait = mapDelay.exchange(0)) return later(wait, [=, this] {map(m, id, method, in);});
        map(m, id, method, in);
    }
    void map(const Message &m, uint32_t id, uint32_t method, const Bytes &in) {
        const auto it = processes.find(id);
        if (it == processes.end()) return violation("a process was ended while a mapping for it was on its way");
        Process &p = it->second;
        if (p.dead) return answer(m.context, PF_DSP_EXITING);
        if (method == PF_RMID_INIT_MMAP || method == PF_RMID_INIT_MEM_MAP) {
            const bool fd = method == PF_RMID_INIT_MEM_MAP;
            const Bytes page = fetch(m.args[1]);
            const Arg span = {pf_get64(page.data()), pf_get64(&page[8])};
            if (!touch(span)) return violation("a mapping of memory that is not there");
            const int32_t number = (int32_t)pf_get32(&in[4]);
            if (fd && p.fds.count(number)) return violation("one fd number for two mappings of a process");
            if (fd) p.fds[number] = span;
            const uint64_t va = nextVa += 0x1000000;
            p.maps[va] = span;
            Bytes out(8);
            pf_put64(out.data(), va);
            procshim::dspWrite(m.args.back().at, out.data(), 8);
            return answer(m.context, 0);
        }
        const bool fd = method == PF_RMID_INIT_MEM_UNMAP;
        const uint64_t va = pf_get64(&in[8]);
        if (!p.maps.count(va)) return answer(m.context, 0x4c);
        if (unmapRefuse.exchange(0)) return answer(m.context, 0x27);
        touch(p.maps[va]);
        p.maps.erase(va);
        if (fd) p.fds.erase((int32_t)pf_get32(&in[4]));
        answer(m.context, 0);
    }
    void create(const Message &m, uint32_t id, const Bytes &in) {
        ++creates;
        const Bytes page = fetch(m.args[3]);
        const Arg shell = m.args[2], init = {pf_get64(page.data()), pf_get64(&page[8])};
        if (id == 0 || id > PF_CLIENTS) violation("a process id out of range");
        if (pf_get32(&in[16]) != PF_MODE_UNSIGNED_MODULE || pf_get32(&in[8]) != shell.bytes) violation("INIT_CREATE's request");
        if (pf_get32(&in[4]) != m.args[1].bytes || init.bytes < pf_init_mem_bytes(shell.bytes)) violation("INIT_CREATE's sizes");
        const Bytes elf = fetch(shell);
        for (uint32_t i = 0; i < elf.size(); ++i) if (elf[i] != fileByte(0, i)) {violation("the shell's bytes"); break;}
        if (const int why = createRefuse.exchange(0)) return answer(m.context, (uint32_t)why);
        const bool silent = createSilent.exchange(0);
        later(createDelay.exchange(0), [=, this] {
            if (processes.count(id)) return violation("two processes with one id");
            if (processes.size() >= (size_t)limit.load()) {++refused; return answer(m.context, 0x8000040b);}
            if (!touch(shell) || !touch(init)) return violation("a process is made over memory that is not its own");
            Process &p = processes[id];
            p.id = id;
            p.serial = ++serials;
            p.shell = shell;
            p.init = init;
            if (processes.size() > most) most = (unsigned)processes.size();
            if (silent) heldCreate = [this, context = m.context] {answer(context, 0);};
            else answer(m.context, 0);
        });
    }
    // The process's threads stop and answer what they were asked, its cache lines are written back.
    void stop(Process &p) {
        const std::map<uint64_t, Message> pending = std::move(p.pending);
        p.pending.clear();
        for (const auto &[va, span] : p.maps) if (!touch(span)) violation("a mapped buffer went back before the end");
        if (!touch(p.init) || !touch(p.shell)) violation("a process's own memory went back before the end");
        for (const auto &[context, m] : pending)
            for (const Arg &a : m.args) if (!touch(a)) violation("a pending message's memory went back before the end");
        p.maps.clear();
        p.fds.clear();
        p.running.clear();
        p.waiter = p.next2 = 0;
        for (const auto &[context, m] : pending) answer(context, PF_DSP_EXITING);
        notice(p.id);
    }
    void release(const Message &m, uint32_t id) {
        if (releaseRefuse.exchange(0)) return answer(m.context, 0x27);
        ++releases;
        const auto it = processes.find(id);
        if (it == processes.end()) {
            ++unknownReleases;                       // the firmware answers 0 here, too
        } else {
            if (!it->second.dead) stop(it->second);
            processes.erase(it);
        }
        if (releaseSilent.exchange(0)) heldRelease = [this, context = m.context] {answer(context, 0);};
        else answer(m.context, 0);
    }

    // ---- a process's own messages ----
    void forProcess(const Message &m) {
        const auto it = processes.find(m.client);
        if (it == processes.end()) return violation("a message to a process that is not there");
        Process &p = it->second;
        if (p.dead) return answer(m.context, PF_DSP_EXITING);
        for (const auto &[context, other] : p.pending) if (other.tid == m.tid) violation("two messages in flight share a thread id");
        for (const auto &[id, other] : processes)
            for (const auto &[context, pending] : other.pending)
                if (id != p.id && pending.tid == m.tid) violation("two processes share a thread id");
        p.pending[m.context] = m;
        const uint32_t method = pf_sc_method(m.sc);
        const uint32_t id = p.id;
        const unsigned serial = p.serial;
        const auto done = [=, this](uint32_t value) {finish(id, serial, m.context, value);};
        if (m.handle == PF_LOCAL_REMOTECTL) return method ? closeModule(p, m) : openModule(p, m);
        if (m.handle == PF_LISTENER_HANDLE) return method == 4 ? next2(p, m) : done(0);
        if (!p.handles.count(m.handle)) return done(0x8000040e);
        const Bytes in = m.args.empty() ? Bytes() : fetch(m.args[0]);
        switch (method) {
        case 0:                                      // the listener's registration
            if (registerSilent.exchange(0)) return;
            return done(0);
        case ECHO: case SLOW: {
            const auto start = Clock::now();
            Bytes out = in;
            for (uint8_t &b : out) ++b;
            echoNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            if (method == ECHO) return finish(id, serial, m.context, 0, &out);
            if (slowHeld.exchange(0)) {heldSlow = [=, this] {finish(id, serial, m.context, 0, &out);}; return;}
            return later((int)pf_get32(in.data()), [=, this] {finish(id, serial, m.context, 0, &out);});
        }
        case HANG: return;
        case DIE:
            stop(p);
            p.dead = true;
            return;
        case WAIT_SIGNAL:
            if (p.waiter) violation("two waiters on one queue");
            p.waiter = m.context;
            return signal(p, 0);
        case CANCEL_WAIT:
            ++cancels;
            signal(p, CANCELLED);
            return done(0);
        case RUN: {                                  // {fd, value, milliseconds}
            p.running.insert(m.context);
            const uint64_t run = m.context;
            const uint32_t value = pf_get32(&in[4]);
            const int32_t fd = (int32_t)pf_get32(in.data());
            step(id, serial, run, fd, value, (int)pf_get32(&in[8]));
            return done(0);
        }
        case GROW:
            return grow(p, pf_get32(in.data()), done);
        }
        done(0x80000405);
    }
    // A graph run uses its buffer all the time, and signals the answer at its end.
    void step(uint32_t id, unsigned serial, uint64_t run, int32_t fd, uint32_t value, int left) {
        Process *const p = process(id, serial);
        if (!p || !p->running.count(run)) return;
        if (!p->fds.count(fd) || !touch(p->fds[fd])) return violation("a run's buffer is gone");
        if (left > 0) return later(1, [=, this] {step(id, serial, run, fd, value, left - 1);});
        uint8_t word[4];
        pf_put32(word, value);
        procshim::dspWrite(p->fds[fd].at, word, sizeof word);
        p->running.erase(run);
        signal(*p, ANSWER);
    }
    void signal(Process &p, uint32_t bits) {
        p.signals |= bits;
        if (!p.waiter || !p.signals) return;
        Bytes out(4);
        pf_put32(out.data(), p.signals);
        const uint64_t context = p.waiter;
        p.signals = 0;
        p.waiter = 0;
        finish(p.id, p.serial, context, 0, &out);
    }

    // ---- modules and reverse calls ----
    void openModule(Process &p, const Message &m) {
        const Bytes name = fetch(m.args[1]);
        const std::string text((const char *)name.data());
        const uint32_t id = p.id;
        const unsigned serial = p.serial;
        const auto opened = [=, this](uint32_t error) {
            Process *const q = process(id, serial);
            if (!q) return;
            const uint32_t handle = error ? 0 : nextHandle++;
            if (handle) q->handles.insert(handle);
            uint8_t out[8];
            pf_put32(out, handle);
            pf_put32(out + 4, error);
            procshim::dspWrite(m.args[2].at, out, sizeof out);
            finish(id, serial, m.context, 0);
        };
        if (text.compare(0, 3, "lib")) return opened(0);
        load(p, text, opened);
    }
    void closeModule(Process &p, const Message &m) {
        const Bytes in = fetch(m.args[0]);
        const bool known = p.handles.erase(pf_get32(in.data()));
        finish(p.id, p.serial, m.context, known ? 0 : 0x8000040e);
    }
    static void put32(Bytes &b, uint32_t v) {uint8_t w[4]; pf_put32(w, v); b.insert(b.end(), w, w + 4);}
    static void put64(Bytes &b, uint64_t v) {put32(b, (uint32_t)v); put32(b, (uint32_t)(v >> 32));}
    static void in(Bytes &blob, const Bytes &buffer) {
        put32(blob, (uint32_t)buffer.size());
        if (buffer.empty()) return;
        blob.resize((blob.size() + 7) & ~7u);
        blob.insert(blob.end(), buffer.begin(), buffer.end());
    }
    static Bytes text(const char *s) {return Bytes(s, s + strlen(s) + 1);}
    void call(Process &p, uint32_t handle, uint32_t method, uint32_t ins, const std::vector<uint32_t> &outs, Bytes blob,
              std::function<void(int32_t, const Bytes &)> done) {
        for (const uint32_t n : outs) put32(blob, n);
        p.reverse.push_back({handle, pf_sc(method, ins, (uint32_t)outs.size()), blob, std::move(done)});
        pull(p);
    }
    // The shell's loader: fopen_with_env_fd (36) maps the file, fclose_fd (35) unmaps it before the open is answered.
    void load(Process &p, const std::string &name, std::function<void(uint32_t)> done) {
        Bytes head, blob;
        for (const uint32_t v : {36u, 18u, 2u, (uint32_t)name.size() + 1, 2u}) put32(head, v);
        in(blob, head);
        in(blob, text("ADSP_LIBRARY_PATH"));
        in(blob, text(";"));
        in(blob, text(name.c_str()));
        in(blob, text("r"));
        const uint32_t id = p.id;
        const unsigned serial = p.serial;
        call(p, PF_LOCAL_STD, 31, 5, {8}, blob, [=, this](int32_t rc, const Bytes &out) {
            Process *const q = process(id, serial);
            if (!q) return;
            if (rc) return done(0x80000406);
            const int32_t fd = (int32_t)pf_get32(&out[8]);
            if (!q->fds.count(fd) || pf_get32(&out[12]) != kLibraryBytes) return violation("a file map without its fd");
            const Bytes file = fetch({q->fds[fd].at, kLibraryBytes});
            for (uint32_t i = 0; i < file.size(); ++i)
                if (file[i] != fileByte((uint8_t)name.back(), i)) {violation("a library's bytes"); break;}
            Bytes request, closing;
            put32(request, 35);
            put32(request, (uint32_t)fd);
            in(closing, request);
            call(*q, PF_LOCAL_STD, 31, 1, {}, closing, [=, this](int32_t, const Bytes &) {
                const Process *const r = process(id, serial);
                if (r && r->fds.count(fd) && !unmapsFail) violation("fclose_fd was answered before the unmap");
                done(0);
            });
        });
    }
    // The heap asks for memory (apps_mem.request_map64) and gives every second one back.
    void grow(Process &p, uint32_t bytes, std::function<void(uint32_t)> done) {
        Bytes head, blob;
        for (const uint32_t v : {0u, 0u, PF_MMAP_ADD_PAGES, 0u, 0u, 0u}) put32(head, v);
        put64(head, bytes);
        in(blob, head);
        const uint32_t id = p.id;
        const unsigned serial = p.serial;
        call(p, PF_LOCAL_MEM, 2, 1, {16}, blob, [=, this](int32_t rc, const Bytes &out) {
            Process *const q = process(id, serial);
            if (!q) return;
            if (rc) return done(0x80000402);
            const uint64_t va = pf_get64(&out[16]);
            if (!q->maps.count(va) || q->maps[va].bytes < bytes) return violation("a heap map without its memory");
            if (++grown % 2) return done(0);
            Bytes request, back;
            put64(request, va);
            put64(request, bytes);
            in(back, request);
            call(*q, PF_LOCAL_MEM, 3, 1, {}, back, [=](int32_t unmapped, const Bytes &) {done((uint32_t)unmapped);});
        });
    }
    void next2(Process &p, const Message &m) {
        if (p.next2) violation("two NEXT2 of one process");
        const Bytes head = fetch(m.args[0]);
        const uint32_t context = pf_get32(head.data()), length = pf_get32(&head[8]);
        if (context != p.reverseContext) violation("NEXT2 answers another reverse call");
        const bool answers = context && !p.reverse.empty();
        p.next2 = m.context;
        if (answers) {
            const Reverse served = std::move(p.reverse.front());
            p.reverse.pop_front();
            p.reverseContext = 0;
            const uint32_t id = p.id;
            const unsigned serial = p.serial;
            served.done((int32_t)pf_get32(&head[4]), fetch({m.args[1].at, length}));
            if (Process *const q = process(id, serial)) pull(*q);
            return;
        }
        pull(p);
    }
    void pull(Process &p) {
        if (!p.next2 || p.reverseContext || p.reverse.empty()) return;
        const Reverse &r = p.reverse.front();
        const Message m = p.pending[p.next2];
        p.reverseContext = ++reverseContexts;
        uint8_t head[16];
        pf_put32(head, p.reverseContext);
        pf_put32(head + 4, r.handle);
        pf_put32(head + 8, r.sc);
        pf_put32(head + 12, (uint32_t)r.blob.size());
        procshim::dspWrite(m.args[2].at, head, sizeof head);
        procshim::dspWrite(m.args[3].at, r.blob.data(), r.blob.size());
        const uint64_t context = p.next2;
        p.next2 = 0;
        finish(p.id, p.serial, context, 0);
    }
    uint32_t reverseContexts = 0x1000, grown = 0;
public:
    std::atomic<bool> unmapsFail{false};             // what a case expects
};
inline Dsp *cdsp;
inline std::atomic<uint32_t> activeClients;
}  // namespace dsp

extern "C" {
int piano_cdsp_glink_open(const char *, uint32_t, uint32_t, uint8_t *, const PianoCdspGlinkClient *client, void *context) {
    return dsp::cdsp->open(client, context);
}
int piano_cdsp_glink_send(const char *, const void *data, uint32_t length) {return dsp::cdsp->send(data, length);}
void piano_cdsp_glink_fastrpc_clients(uint32_t count) {dsp::activeClients = count;}
int piano_cdsp_glink_up(void) {return dsp::cdsp->up;}
int piano_cdsp_glink_close(const char *) {dsp::cdsp->close(); return 0;}
}
#endif
