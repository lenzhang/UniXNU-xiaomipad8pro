// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// piano-unlockd's face unlock. The decision is made here and nowhere else: this starts the camera helper, compares its numbers with the
// templates only root can read, and gives the password to the login window's plug-in, which waits on a connection of its own.
//
//   {"cmd":"face_wait"}                      SecurityAgentHelper only. One JSON line per event until either side closes:
//        {"event":"off"}                     no face unlock now (none enrolled, paused, or no password in memory); the service closes
//        {"event":"ready"} / "looking"       the camera is off / on
//        {"event":"match","ok":true,"username":..,"password":..}
//      A line sent by the plug-in asks for another look.
//   {"cmd":"face_enroll","password":..}      Piano Monitor, the console's user, and that user's Mac password:
//        {"event":"preview","bytes":N,"width":..,"height":..,"look":..,"x":..,"y":..,"w":..,"h":..} and N bytes of RGB
//        {"event":"kept","count":N} / "another" / "done" / "error" with "error":..
//   {"cmd":"face_delete"}
//
// The Mac password is never written for this. It is kept in locked memory from the last PIN, pattern or password on, and wiped when face
// unlock pauses, when the face is deleted, when it stops being the account's password and when the service ends.
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

#include "FaceCore.h"

namespace piano_face {

inline uint64_t nowMs() { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000u; }   // goes on while the system sleeps

// The password, in one page that is not swapped out.
class LockedSecret {
public:
    LockedSecret() {
        void *p = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) return;
        if (mlock(p, kSize) == 0) page_ = static_cast<char *>(p);
        else munmap(p, kSize);
    }
    ~LockedSecret() {
        wipe();
        if (page_) munmap(page_, kSize);
    }
    LockedSecret(const LockedSecret &) = delete;
    LockedSecret &operator=(const LockedSecret &) = delete;

    bool set(const std::string &s) {
        wipe();
        if (!page_ || s.empty() || s.size() > kSize) return false;
        memcpy(page_, s.data(), s.size());
        size_ = s.size();
        return true;
    }
    std::string copy() const { return std::string(page_ ? page_ : "", size_); }
    void wipe() {
        if (page_) piano_unlock::secureZero(page_, kSize);
        size_ = 0;
    }
    bool empty() const { return !size_; }

private:
    static constexpr size_t kSize = 16384;
    char *page_ = nullptr;
    size_t size_ = 0;
};

enum class PasswordIs { Right, Wrong, Unknown };

// What the service supplies. None of these may call back into FaceService.
struct Hooks {
    std::string helper;                                                   // piano-facecam's path
    std::function<bool(std::string &json)> load;
    std::function<bool(const std::string &json)> save;                    // root only, 0600
    std::function<void()> remove;
    std::function<PasswordIs(const std::string &user, const std::string &password)> verify;
    std::function<bool()> lockedOut;                                      // the PIN's lock-out is on
    std::function<bool(std::string &user)> vaultUser;                     // false without a PIN or pattern
    std::function<void()> changed;                                        // the status is another one
};

struct Caller {
    piano_unlock::PeerRights may;
    bool consoleUser = false;
    std::string username;   // of the peer's uid
};

class FaceService {
public:
    explicit FaceService(Hooks hooks) : hooks_(std::move(hooks)) {
        std::string json;
        if (hooks_.load(json) && parseTemplates(json, templates_)) policy_.enrolled = centre(templates_.faces, centre_);
        piano_unlock::secureZeroString(json);
    }
    ~FaceService() { stop(); }

    // The commands above. True: this was one of them, and FD is finished with.
    bool serve(int fd, const std::string &request, const Caller &caller) {
        using namespace piano_unlock::json_detail;
        std::string cmd;
        if (!findJsonString(request, "cmd", cmd)) return false;
        if (cmd == "face_wait") {
            if (mayAsk(Ask::Wait, caller.may, caller.consoleUser, false)) wait(fd);
            else refuse(fd, "unauthorized");
        } else if (cmd == "face_enroll") {
            std::string password;
            (void)findJsonString(request, "password", password);
            enroll(fd, caller, password);
            piano_unlock::secureZeroString(password);
        } else if (cmd == "face_delete") {
            if (!mayAsk(Ask::Delete, caller.may, caller.consoleUser, false)) return refuse(fd, "unauthorized"), true;
            forget();
            (void)event(fd, "done");
        } else {
            return false;
        }
        return true;
    }

    // A PIN, a pattern or the Mac password was right, whoever asked.
    void secretAccepted(const std::string &user, const std::string &password) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!policy_.enrolled || user != templates_.username) return;
        if (password_.set(password)) policy_.secretAccepted();
    }

    // The panel went on or off. Off ends the camera at once.
    void displayWent(bool on) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (on == policy_.displayOn) return;
        policy_.displayWent(on, nowMs());
        if (!on) cancel(lock);
        else if (waiter_ >= 0) maybeLook(false);
    }

    void willSleep() {
        std::unique_lock<std::mutex> lock(mutex_);
        cancel(lock);
    }

    void stop() {
        std::unique_lock<std::mutex> lock(mutex_);
        policy_.armed = false;
        password_.wipe();
        cancel(lock);
        idle_.wait_for(lock, std::chrono::seconds(3), [&] { return !busy_; });
    }

    std::string statusJson() {
        std::lock_guard<std::mutex> lock(mutex_);
        auto b = [](bool v) { return v ? "true" : "false"; };
        return std::string(",\"faceEnrolled\":") + b(policy_.enrolled) + ",\"faceReady\":" + b(policy_.ready()) + ",\"facePaused\":" + b(policy_.paused());
    }

private:
    static bool send(int fd, const void *data, size_t size) {
        for (const char *p = static_cast<const char *>(data); size;) {
            const ssize_t n = write(fd, p, size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            p += n, size -= size_t(n);
        }
        return true;
    }
    static bool event(int fd, const char *name, const std::string &more = "") {
        const std::string line = "{\"ok\":true,\"event\":\"" + std::string(name) + "\"" + more + "}\n";
        return send(fd, line.data(), line.size());
    }
    static void refuse(int fd, const char *error) {
        const std::string line = "{\"ok\":false,\"event\":\"error\",\"error\":\"" + std::string(error) + "\"}\n";
        (void)send(fd, line.data(), line.size());
    }

    // ---- the camera helper: one at a time ------------------------------------------------------------------------------------------
    // Before allowing the panel or the system to go down: the helper is gone, or a second has passed.
    void cancel(std::unique_lock<std::mutex> &lock) {
        if (!busy_) return;
        cancelled_ = true;
        if (helper_ > 0) (void)kill(helper_, SIGKILL);
        idle_.wait_for(lock, std::chrono::seconds(1), [&] { return helper_ <= 0; });
    }

    static bool receive(int fd, void *data, size_t size, uint64_t deadline) {
        for (char *p = static_cast<char *>(data); size;) {
            const uint64_t now = nowMs();
            if (now >= deadline) return false;
            struct pollfd pf = {fd, POLLIN, 0};
            const int ready = poll(&pf, 1, int(deadline - now));
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) return false;
            const ssize_t n = read(fd, p, size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            p += n, size -= size_t(n);
        }
        return true;
    }

    // busy_ is set by the caller. EACH gets every packet with the time since the camera's start and returns false when it has seen enough.
    // The helper is dead when this returns, whatever happened. The answer: did the camera run?
    template <class Each> bool runHelper(const char *mode, uint32_t limitMs, Each &&each) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return false;
        (void)fcntl(pair[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pair[1], F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_t files;
        posix_spawnattr_t attr;
        posix_spawn_file_actions_init(&files);
        posix_spawnattr_init(&attr);
        posix_spawn_file_actions_adddup2(&files, pair[1], 0);
        posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
        sigset_t none, all;
        sigemptyset(&none), sigfillset(&all);
        posix_spawnattr_setsigmask(&attr, &none);
        posix_spawnattr_setsigdefault(&attr, &all);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
        std::string quarters;
        pid_t pid = -1;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            quarters = std::to_string(quarters_ & 3);
            char *argv[] = {const_cast<char *>(hooks_.helper.c_str()), const_cast<char *>(mode), quarters.data(), nullptr};
            char *env[] = {nullptr};
            if (!cancelled_ && posix_spawn(&pid, hooks_.helper.c_str(), &files, &attr, argv, env) == 0) helper_ = pid;
            else pid = -1;
        }
        posix_spawn_file_actions_destroy(&files);
        posix_spawnattr_destroy(&attr);
        close(pair[1]);

        bool camera = false;
        if (pid > 0) {
            uint64_t started = 0, deadline = nowMs() + kStartMs;
            std::vector<uint8_t> body;
            for (PacketHead head; receive(pair[0], &head, sizeof(head), deadline) && packetFits(head);) {
                body.resize(head.bytes);
                if (!receive(pair[0], body.data(), body.size(), deadline)) break;
                if (head.kind == kPacketError) {
                    uint32_t code;
                    memcpy(&code, body.data(), sizeof(code));
                    os_log(OS_LOG_DEFAULT, "[piano-unlockd] face: the camera helper stopped (%u)", code);
                    break;
                }
                if (head.kind == kPacketStarted) {
                    if (!started) started = nowMs(), deadline = started + limitMs, camera = true;
                    continue;
                }
                if (!started || !each(head.kind, body, nowMs() - started)) break;
            }
            piano_unlock::secureZero(body.data(), body.size());
            std::lock_guard<std::mutex> lock(mutex_);   // so cancel() never signals a pid that is somebody else's by then
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            helper_ = -1;
            idle_.notify_all();
        }
        close(pair[0]);
        return camera;
    }

    void rest() {   // mutex_ held
        busy_ = cancelled_ = false;
        idle_.notify_all();
    }

    // ---- the login window -----------------------------------------------------------------------------------------------------------
    void wait(int fd) {
        struct timeval never = {0, 0}, second = {1, 0};   // the plug-in reads at once or is gone
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &never, sizeof(never));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &second, sizeof(second));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!policy_.ready()) {
                (void)event(fd, "off");
                return;
            }
            if (waiter_ >= 0) (void)shutdown(waiter_, SHUT_RDWR);   // authd started the mechanism again: the new one counts
            waiter_ = fd;
            if (busy_) (void)event(fd, "looking");
            else maybeLook(false);
        }
        release();   // a match that came just before
        char buf[64];
        for (ssize_t n; (n = read(fd, buf, sizeof(buf))) != 0;) {
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) break;
            std::lock_guard<std::mutex> lock(mutex_);
            if (waiter_ != fd) break;
            if (memchr(buf, '\n', size_t(n)) && !busy_) maybeLook(true);
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (waiter_ != fd) return;
        waiter_ = -1;
        if (checking_) cancel(lock);   // the login window is gone: nobody needs the camera
    }

    // mutex_ held, nothing running. A tap, or the display that just went on; locking alone does not start it, or it would unlock again.
    void maybeLook(bool asked) {
        if (busy_ || !policy_.mayStart(hooks_.lockedOut()) || !(asked || policy_.wakePending(nowMs()))) {
            if (!busy_) (void)event(waiter_, policy_.ready() ? "ready" : "off");
            return;
        }
        policy_.started();
        busy_ = checking_ = true;
        try {
            std::thread(&FaceService::check, this, centre_).detach();
        } catch (const std::system_error &) {
            busy_ = checking_ = false;
            return;
        }
        (void)event(waiter_, "looking");
    }

    void check(Embedding enrolled) {
        const uint64_t begun = nowMs();
        Check check(enrolled);
        Verdict verdict = Verdict::Going;
        uint32_t quarters = 0;
        const bool camera = runHelper("check", kCheckMs, [&](uint32_t kind, const std::vector<uint8_t> &body, uint64_t ms) {
            if (kind != kPacketLook) return false;
            LookPacket look;
            memcpy(&look, body.data(), sizeof(look));
            if (Look(look.look) == Look::Good && !normalise(look.embedding)) return true;
            if (Look(look.look) == Look::Good) quarters = look.quarters | 4;
            verdict = check.feed(Look(look.look), look.embedding, ms);
            return verdict == Verdict::Going;
        });
        if (verdict == Verdict::Going) verdict = check.end();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // A check that was cut short opens nothing. Its wrong faces count: the power button must not make them free.
            if (cancelled_ && verdict == Verdict::Match) verdict = Verdict::Nobody;
            if (quarters) quarters_ = quarters & 3;
            if (policy_.finished(verdict, nowMs())) {
                password_.wipe();
                os_log(OS_LOG_DEFAULT, "[piano-unlockd] face: paused until the next PIN, pattern or password");
                hooks_.changed();
            }
            os_log(OS_LOG_DEFAULT, "[piano-unlockd] face: %{public}s after %llu ms",
                   !camera ? "no camera" : verdict == Verdict::Match ? "match" : verdict == Verdict::Wrong ? "not the enrolled face" : "no clear face",
                   nowMs() - begun);
            checking_ = false;
            rest();
            if (verdict != Verdict::Match && waiter_ >= 0) (void)event(waiter_, policy_.ready() ? "ready" : "off");
        }
        release();
    }

    // A fresh match, a login window that waits, and a password that still is the account's.
    void release() {
        std::string user, password;
        int to;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (waiter_ < 0 || hooks_.lockedOut() || !policy_.takeMatch(nowMs())) return;
            user = templates_.username, password = password_.copy(), to = waiter_;
        }
        const PasswordIs is = hooks_.verify(user, password);   // OpenDirectory takes its time: not under the lock
        std::string line;
        if (is == PasswordIs::Right) {
            std::string escaped = piano_unlock::json_detail::escape(password);
            line.reserve(escaped.size() + 6 * user.size() + 96);
            line += "{\"ok\":true,\"event\":\"match\",\"username\":\"" + piano_unlock::json_detail::escape(user) + "\",\"password\":\"";
            line += escaped;
            line += "\"}\n";
            piano_unlock::secureZeroString(escaped);
        }
        piano_unlock::secureZeroString(password);
        std::lock_guard<std::mutex> lock(mutex_);
        if (is == PasswordIs::Wrong) policy_.armed = false, password_.wipe();
        // policy_.ready(): the face was not deleted, and nothing paused it, while OpenDirectory looked.
        if (waiter_ >= 0 && waiter_ == to) {
            if (is == PasswordIs::Right && policy_.ready() && policy_.displayOn) (void)send(waiter_, line.data(), line.size());
            else (void)event(waiter_, policy_.ready() ? "ready" : "off");
        }
        piano_unlock::secureZeroString(line);
    }

    // ---- recording and deleting ----------------------------------------------------------------------------------------------------
    void enroll(int fd, const Caller &caller, const std::string &password) {
        // The cheap questions first: a stranger's process does not even get its guess at the password looked at.
        if (!mayAsk(Ask::Enroll, caller.may, caller.consoleUser, true)) return refuse(fd, "unauthorized");
        std::string vault;
        if (!hooks_.vaultUser(vault) || vault != caller.username) return refuse(fd, "pin_first");
        if (!mayAsk(Ask::Enroll, caller.may, caller.consoleUser, hooks_.verify(caller.username, password) == PasswordIs::Right))
            return refuse(fd, "invalid_macos_password");
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (busy_ || !policy_.displayOn) return refuse(fd, "busy");
            busy_ = true;
        }
        Enrolment enrolment;
        bool done = false, open = event(fd, "looking");
        const bool camera = open && runHelper("enroll", kEnrollMs, [&](uint32_t kind, const std::vector<uint8_t> &body, uint64_t ms) {
            if (kind == kPacketPreview) {
                PreviewPacket p;
                memcpy(&p, body.data(), sizeof(p));
                if (!previewFits(p, uint32_t(body.size()))) return false;
                char line[256];
                snprintf(line, sizeof(line), ",\"bytes\":%u,\"width\":%u,\"height\":%u,\"look\":%u,\"x\":%.4f,\"y\":%.4f,\"w\":%.4f,\"h\":%.4f",
                         p.width * p.height * 3, p.width, p.height, p.look, double(p.x), double(p.y), double(p.w), double(p.h));
                open = event(fd, "preview", line) && send(fd, body.data() + sizeof(p), body.size() - sizeof(p));
                return open && !done;
            }
            LookPacket look;
            memcpy(&look, body.data(), sizeof(look));
            if (Look(look.look) == Look::Good && !normalise(look.embedding)) return true;
            const Enrolment::Step step = enrolment.feed(Look(look.look), look.embedding, ms);
            done = step == Enrolment::Step::Done;
            if (step == Enrolment::Step::Another) open = event(fd, "another");
            else if (step != Enrolment::Step::Wait) open = event(fd, "kept", ",\"count\":" + std::to_string(enrolment.faces().size()));
            return open;
        });
        const char *error = !camera ? "camera" : !done ? "not_seen" : nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cancelled_) error = "cancelled";
            Templates next = {caller.username, enrolment.faces()};
            Embedding mean;
            if (!error && !(centre(next.faces, mean) && hooks_.save(serializeTemplates(next)))) error = "not_saved";
            if (!error) {
                templates_ = std::move(next), centre_ = mean;
                policy_.enrolled = true;
                if (password_.set(password)) policy_.secretAccepted();
            }
            rest();
        }
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] face: %{public}s", error ? "recording ended without a face" : "a face was recorded");
        if (error) return refuse(fd, error);
        hooks_.changed();
        (void)event(fd, "done");
    }

    void forget() {
        std::unique_lock<std::mutex> lock(mutex_);
        cancel(lock);
        hooks_.remove();
        templates_ = {}, centre_ = {};
        policy_.enrolled = policy_.armed = false;
        policy_.failures = 0, policy_.matchedAt = 0;
        password_.wipe();
        if (waiter_ >= 0) (void)event(waiter_, "off");
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] face: deleted");
        hooks_.changed();
    }

    const Hooks hooks_;
    std::mutex mutex_;
    std::condition_variable idle_;
    Policy policy_;
    Templates templates_;
    Embedding centre_{};
    LockedSecret password_;
    int waiter_ = -1;              // the login window's connection; its own thread closes it
    pid_t helper_ = -1;
    bool busy_ = false;            // a check or a recording runs
    bool checking_ = false;
    bool cancelled_ = false;       // it was told to stop
    uint32_t quarters_ = 0;
};

} // namespace piano_face
