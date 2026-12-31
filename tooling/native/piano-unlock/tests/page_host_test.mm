// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// The page's word as piano-unlockd holds it (PianoUnlockPage.h), with real Darwin notifications under names of this test alone and
// real processes as the page: what a piano-osk that starts whenever it likes reads.

#import <Foundation/Foundation.h>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <string>

#include "PianoUnlockPage.h"

using namespace piano_unlock_sys;

#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); _exit(1); } } while (0)

// As piano-osk: it registers, reads, and lets go.
static OskPage read(const char *name) {
    int token = 0;
    uint64_t state = 99;
    CHECK(notify_register_check(name, &token) == NOTIFY_STATUS_OK, "register");
    notify_get_state(token, &state);
    notify_cancel(token);
    return static_cast<OskPage>(state);
}

static bool comes(const char *name, OskPage page, double seconds) {
    const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + static_cast<uint64_t>(seconds * 1e9);
    while (read(name) != page && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end) usleep(5000);
    return read(name) == page;
}

static pid_t process() {
    pid_t pid = 0;
    const char *const argv[] = {"/bin/sleep", "60", nullptr};
    CHECK(posix_spawn(&pid, argv[0], nullptr, nullptr, const_cast<char *const *>(argv), nullptr) == 0, "spawn");
    return pid;
}
static void ends(pid_t pid) {
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}

int main() {
    @autoreleasepool {
        const std::string base = "com.unixnu.piano.test." + std::to_string(getpid());
        const int64_t kLogin = 400 * static_cast<int64_t>(NSEC_PER_MSEC);

        // 1. Said once with nobody there; read later, by one after the other.
        const std::string a = base + ".a";
        LoginPage *page = new LoginPage(a.c_str(), kLogin);
        CHECK(read(a.c_str()) == OSK_PAGE_NONE, "no page yet");
        const pid_t first = process(), second = process();
        CHECK(page->stands(OSK_PAGE_PAD, first), "the page comes up");
        CHECK(read(a.c_str()) == OSK_PAGE_PAD && read(a.c_str()) == OSK_PAGE_PAD, "and stays said");
        CHECK(!page->stands(OSK_PAGE_PAD, first), "the same again is nothing new");
        CHECK(page->stands(OSK_PAGE_PASSWORD, first) && read(a.c_str()) == OSK_PAGE_PASSWORD, "system password");
        CHECK(page->stands(OSK_PAGE_PAD, first) && read(a.c_str()) == OSK_PAGE_PAD, "back to the PIN");

        // 2. The page goes with its process, not with the one before it.
        CHECK(!page->stands(OSK_PAGE_PAD, second), "a second page, as after a refused login");
        ends(first);
        usleep(100000);
        CHECK(read(a.c_str()) == OSK_PAGE_PAD, "the first one's end is nobody's business");
        ends(second);
        CHECK(comes(a.c_str(), OSK_PAGE_NONE, 5), "a page that crashes is gone");
        (void)page->stands(OSK_PAGE_PAD, getpid());
        page->gone();
        CHECK(read(a.c_str()) == OSK_PAGE_NONE, "or says so");

        // 3. After an accepted secret no keyboard while the login goes on, though the page's process ends; then as without a page.
        const pid_t third = process();
        (void)page->stands(OSK_PAGE_PASSWORD, third);
        page->accepted();
        ends(third);
        usleep(150000);
        CHECK(read(a.c_str()) == OSK_PAGE_PAD, "the login goes on");
        CHECK(comes(a.c_str(), OSK_PAGE_NONE, 5), "and is over");
        // Locked again before that: the new page's word counts.
        page->accepted();
        (void)page->stands(OSK_PAGE_PAD, getpid());
        usleep(600000);
        CHECK(read(a.c_str()) == OSK_PAGE_PAD, "a new page outlives the wait of the login before it");

        // 4. The daemon starts again. piano-osk kept the word; the page repeats it, or it is gone.
        for (bool repeats : {true, false}) {
            const std::string name = base + (repeats ? ".b" : ".c");
            int osk = 0;
            CHECK(notify_register_check(name.c_str(), &osk) == NOTIFY_STATUS_OK, "piano-osk");
            notify_set_state(osk, OSK_PAGE_PAD);
            LoginPage *again = new LoginPage(name.c_str(), kLogin);
            CHECK(again->now() == OSK_PAGE_PAD, "the word is still there");
            if (repeats) (void)again->stands(OSK_PAGE_PAD, getpid());
            usleep(600000);
            CHECK(again->now() == (repeats ? OSK_PAGE_PAD : OSK_PAGE_NONE), "what the page says counts");
        }
        printf("PASS: piano-unlock page_host_test (said before anyone listens, its process ends, accepted, the daemon starts again)\n");
        fflush(stdout);
        _exit(0);
    }
}
