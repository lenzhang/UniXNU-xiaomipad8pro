// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// The page for the PIN or the pattern says that it stands on the login window; piano-osk decides from that which keyboard there is
// (OSK_PAGE_NAME in ../piano-osk/OskPolicy.h). piano-unlockd holds the word here for as long as it runs, so neither the page nor a
// keyboard that starts later has to come first. The page repeats its word while it stands: a daemon that starts again learns it anew.

#pragma once

#include <dispatch/dispatch.h>
#include <notify.h>
#include <sys/types.h>
#include <unistd.h>
#include <mutex>

#include "../piano-osk/OskPolicy.h"

namespace piano_unlock_sys {

class LoginPage {
public:
    // The login after an accepted secret has no page and wants no keyboard either; it is over by then.
    static constexpr int64_t kLoginSeconds = 180;

    explicit LoginPage(const char *name = OSK_PAGE_NAME, int64_t loginNs = kLoginSeconds * static_cast<int64_t>(NSEC_PER_SEC))
        : name_(name), loginNs_(loginNs) {
        if (notify_register_check(name_, &token_) != NOTIFY_STATUS_OK) token_ = NOTIFY_TOKEN_INVALID;
        // From the daemon before this one, held by piano-osk: its page says so again, or is gone.
        if (now() != OSK_PAGE_NONE) goneAfter(loginNs_);
    }
    LoginPage(const LoginPage &) = delete;
    LoginPage &operator=(const LoginPage &) = delete;

    OskPage now() const {
        uint64_t state = OSK_PAGE_NONE;
        if (token_ != NOTIFY_TOKEN_INVALID) (void)notify_get_state(token_, &state);
        return static_cast<OskPage>(state);
    }

    // PAGE is up in the process PID, and gone with it. True: that is new.
    bool stands(OskPage page, pid_t pid) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++turn_;
        watch(pid);
        return set(page);
    }

    // A secret was accepted: no keyboard while the login goes on.
    void accepted() {
        std::lock_guard<std::mutex> lock(mutex_);
        watch(-1);
        (void)set(OSK_PAGE_PAD);
        goneAfter(loginNs_);
    }

    void gone() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++turn_;
        watch(-1);
        (void)set(OSK_PAGE_NONE);
    }

private:
    bool set(OskPage page) {
        if (now() == page) return false;
        (void)notify_set_state(token_, static_cast<uint64_t>(page));
        (void)notify_post(name_);
        return true;
    }

    void goneAfter(int64_t ns) {
        const unsigned mine = ++turn_;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ns), queue(), ^{ this->goneUnless(mine); });
    }

    void goneUnless(unsigned mine) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (mine != turn_) return;
        watch(-1);
        (void)set(OSK_PAGE_NONE);
    }

    void watch(pid_t pid) {
        if (pid == pid_) return;
        if (exit_) dispatch_source_cancel(exit_);
        exit_ = nullptr;
        pid_ = pid;
        if (pid <= 0) return;
        exit_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid), DISPATCH_PROC_EXIT, queue());
        if (!exit_) return;
        dispatch_source_set_event_handler(exit_, ^{ this->exited(pid); });
        dispatch_resume(exit_);
    }

    void exited(pid_t pid) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pid != pid_) return;
        ++turn_;
        watch(-1);
        (void)set(OSK_PAGE_NONE);
    }

    static dispatch_queue_t queue() { return dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0); }

    const char *const name_;
    const int64_t loginNs_;
    int token_ = NOTIFY_TOKEN_INVALID;
    std::mutex mutex_;
    unsigned turn_ = 0;   // counts what was said: a later word ends the wait of the one before
    pid_t pid_ = -1;
    dispatch_source_t exit_ = nullptr;
};

} // namespace piano_unlock_sys
