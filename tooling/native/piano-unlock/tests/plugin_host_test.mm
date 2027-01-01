// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// The real PianoUnlockMechanism.mm on the host, between a fake authd and a fake piano-unlockd: whatever the daemon does, the
// mechanism must show a way to log in, in bounded time, as often as authd asks. The SwiftUI view is a stub that keeps the
// callbacks; no window is ordered in and no display is touched.

#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#import <Security/AuthorizationPlugin.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "PianoUnlockBridge.h"
#include "PianoUnlockClient.h"

extern "C" OSStatus AuthorizationPluginCreate(const AuthorizationCallbacks *, AuthorizationPluginRef *, const AuthorizationPluginInterface **);

static int gViews, gModals, gAllowed, gDeactivated, gKeysAsked;
static std::string gUser, gPassword, gStatus;
static void (^gVerifyPin)(NSString *, PianoUnlockVerifyCallback);
static void (^gVerifyNative)(NSString *, NSString *, PianoUnlockVerifyCallback);
static void (^gOsk)(BOOL, PianoUnlockOskCallback);

NSView *PianoCreateUnlockRootView(NSString *status, void (^pin)(NSString *, PianoUnlockVerifyCallback),
                                  void (^)(NSString *, PianoUnlockVerifyCallback),
                                  void (^native)(NSString *, NSString *, PianoUnlockVerifyCallback),
                                  void (^)(NSString *, NSString *, BOOL), void (^)(PianoUnlockStatusCallback),
                                  void (^osk)(BOOL, PianoUnlockOskCallback)) {
    ++gViews;
    gOsk = osk;
    gStatus = status.UTF8String;
    gVerifyPin = pin;
    gVerifyNative = native;
    return [[NSView alloc] init];
}

static std::vector<int32_t> gFace;   // what the pill was told
static void (^gLook)(void);
bool piano_island_host_shown;        // macOS's Dynamic Island
static __weak NSView *gHud;
NSView *PianoCreateFaceHud(void (^look)(void)) {
    gLook = look;
    NSView *hud = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 160, 44)];   // PianoFaceHudView.size
    gHud = hud;
    return hud;
}
// How far its top is below the page's.
static CGFloat hudTop() { return NSHeight(gHud.superview.bounds) - NSMaxY(gHud.frame); }
void PianoSetFaceHud(NSView *, int32_t state) { gFace.push_back(state); }

// The fake daemon
static std::mutex gServerMutex;
static std::function<std::string(const std::string &)> gAnswer;   // an empty answer: silence until the client gives up
static std::atomic<int> gUiOk{0};
static std::string gPageWords;   // what the page said of itself: p PIN or pattern, s system password, a accepted, g gone
static std::atomic<int> gFaceConnection{-1}, gFaceLooks{0};   // while the plug-in waits for a face
static std::atomic<bool> gFaceService{false};                 // false: a service from before face unlock

static void serve() {
    const int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, piano_unlock_client::kSocketPaths[0], sizeof(addr.sun_path));
    unlink(addr.sun_path);
    // On the listener, for every connection to inherit: a connection whose peer has already gone refuses the option, and the answer to it
    // then ended the whole test by SIGPIPE, without a word (GitHub's busy machines).
    int one = 1;
    if (setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0) abort();
    if (bind(s, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 || listen(s, 16) != 0) abort();
    std::thread([s] {
        for (;;) {
            const int c = accept(s, nullptr, nullptr);
            if (c < 0) continue;
            std::thread([c] {
                char buf[4096];
                const ssize_t n = read(c, buf, sizeof(buf));
                const std::string req(buf, n > 0 ? static_cast<size_t>(n) : 0u);
                std::string cmd, reply;
                (void)piano_unlock::json_detail::findJsonString(req, "cmd", cmd);
                if (cmd == "ui_ok") ++gUiOk;
                if (cmd == "face_wait") {
                    if (!gFaceService) {
                        (void)write(c, "{\"ok\":false,\"error\":\"unknown_cmd\"}\n", 36);
                    } else {
                        gFaceConnection = c;
                        while (read(c, buf, sizeof(buf)) > 0) ++gFaceLooks;
                        gFaceConnection = -1;
                    }
                    close(c);
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(gServerMutex);
                    bool visible = false, accepted = false;
                    (void)piano_unlock::json_detail::findJsonBool(req, "visible", visible);
                    (void)piano_unlock::json_detail::findJsonBool(req, "accepted", accepted);
                    if (cmd == "set_osk_visible") gPageWords += accepted ? 'a' : visible ? 's' : 'p';
                    if (cmd == "page_gone") gPageWords += 'g';
                    reply = gAnswer(cmd);
                }
                if (reply.empty()) {
                    while (read(c, buf, sizeof(buf)) > 0) {}
                    sleep(12);
                } else {
                    (void)write(c, reply.data(), reply.size());
                }
                close(c);
            }).detach();
        }
    }).detach();
}

static void answer(std::function<std::string(const std::string &)> f) {
    std::lock_guard<std::mutex> lock(gServerMutex);
    gAnswer = std::move(f);
}

static std::string pageWords() {
    std::lock_guard<std::mutex> lock(gServerMutex);
    return gPageWords;
}

static bool pump(double seconds, bool (^until)(void)) {
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while (!until() && end.timeIntervalSinceNow > 0) {
        [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    }
    return until();
}

#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); _exit(1); } } while (0)

static OSStatus setResult(AuthorizationEngineRef, AuthorizationResult r) {
    if (r == kAuthorizationResultAllow) ++gAllowed;
    return noErr;
}
static OSStatus setContext(AuthorizationEngineRef, AuthorizationString key, AuthorizationContextFlags, const AuthorizationValue *v) {
    const std::string value(static_cast<const char *>(v->data), v->length ? v->length - 1 : 0);
    if (strcmp(key, kAuthorizationEnvironmentUsername) == 0) gUser = value;
    if (strcmp(key, kAuthorizationEnvironmentPassword) == 0) gPassword = value;
    return noErr;
}
static OSStatus didDeactivate(AuthorizationEngineRef) { ++gDeactivated; return noErr; }

static const AuthorizationPluginInterface *gPlugin;
static AuthorizationMechanismRef gMech;

// authd's call comes on a thread that is not the main one. The seconds it took.
static double invoke() {
    static std::atomic<bool> done;
    done = false;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        gPlugin->MechanismInvoke(gMech);
        done = true;
    });
    pump(60, ^{ return done.load(); });
    return static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9;
}

static std::string kStatus = "{\"ok\":true,\"username\":\"alice\",\"pinEnabled\":true,\"pinLength\":4}\n";

static std::string healthy(const std::string &cmd) {
    if (cmd == "status") return kStatus;
    if (cmd == "ui_begin") return "{\"ok\":true,\"plainPrompt\":false}\n";
    if (cmd == "verify_pin") return "{\"ok\":true,\"username\":\"alice\",\"password\":\"p\\\"w\\u0001\"}\n";
    if (cmd == "try_boot_autologin") return "{\"ok\":false,\"error\":\"boot_arg_disabled\"}\n";
    return "{\"ok\":true}\n";
}

int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        for (SEL sel : {@selector(makeKeyAndOrderFront:), @selector(orderFrontRegardless), @selector(orderFront:)}) {
            method_setImplementation(class_getInstanceMethod([NSWindow class], sel), imp_implementationWithBlock(^(id, id) {}));
        }
        // never the real one: the page's panel would take the keyboard of whoever works on this Mac
        method_setImplementation(class_getInstanceMethod([NSWindow class], @selector(makeKeyWindow)), imp_implementationWithBlock(^(id) { ++gKeysAsked; }));
        method_setImplementation(class_getInstanceMethod([NSApplication class], @selector(activateIgnoringOtherApps:)),
                                 imp_implementationWithBlock(^(id, BOOL) {}));
        method_setImplementation(class_getInstanceMethod([NSAlert class], @selector(runModal)), imp_implementationWithBlock(^NSModalResponse(NSAlert *a) {
            ++gModals;
            for (NSView *v in a.accessoryView.subviews) {
                if ([v isKindOfClass:[NSSecureTextField class]]) static_cast<NSTextField *>(v).stringValue = @"typed";
            }
            return NSAlertFirstButtonReturn;
        }));

        AuthorizationCallbacks callbacks = {};
        callbacks.version = kAuthorizationCallbacksVersion;
        callbacks.SetResult = setResult;
        callbacks.SetContextValue = setContext;
        callbacks.DidDeactivate = didDeactivate;
        AuthorizationPluginRef plugin = nullptr;
        CHECK(AuthorizationPluginCreate(&callbacks, &plugin, &gPlugin) == noErr, "plugin create");
        CHECK(gPlugin->MechanismCreate(plugin, reinterpret_cast<AuthorizationEngineRef>(&callbacks), "pin", &gMech) == noErr, "mechanism create");

        // 1. No daemon at all
        unlink(piano_unlock_client::kSocketPaths[0]);
        double took = invoke();
        CHECK(took < 5.0, "no daemon: invoke must not hold the login window");
        CHECK(pump(5, ^{ return gViews == 1; }), "no daemon: the UI comes up");
        bool force = false;
        std::string user;
        CHECK(piano_unlock::json_detail::findJsonBool(gStatus, "forceNativePassword", force) && force, "no daemon: system password");
        CHECK(piano_unlock::json_detail::findJsonString(gStatus, "username", user) && getpwnam(user.c_str()),
              "no daemon: a real account of this Mac, not a fixed name");
        CHECK(gStatus.find("\"" + std::string(getpwuid(getuid())->pw_name) + "\"", gStatus.find("\"accounts\"")) != std::string::npos,
              "the accounts are offered");
        gVerifyNative(@(user.c_str()), @"typo", nil);
        CHECK(pump(10, ^{ return gAllowed == 1; }) && gUser == user && gPassword == "typo", "no daemon: builtin:authenticate decides");

        // 2. It refuses, and authd invokes the same mechanism again
        (void)invoke();
        CHECK(pump(5, ^{ return gViews == 2; }), "a second invocation shows the UI again");
        gVerifyNative(@(user.c_str()), @"right", nil);
        CHECK(pump(10, ^{ return gAllowed == 2; }) && gPassword == "right", "and accepts a password again");

        // 3. A daemon that takes the connection and never answers
        answer([](const std::string &) { return std::string(); });
        serve();
        took = invoke();
        CHECK(took < 6.0, "wedged daemon: invoke must not hold the login window");
        CHECK(pump(5, ^{ return gViews == 3; }), "wedged daemon: the UI comes up");

        // 4. A healthy one: the PIN gives the exact password, and the UI reports itself alive
        answer(healthy);
        CHECK(invoke() < 1.0 && pump(5, ^{ return gViews == 4; }), "healthy daemon: the UI at once");
        CHECK(pump(6, ^{ return gUiOk.load() > 0; }), "the UI reports itself alive");

        // The window takes keys while another application is the active one, and Escape does not close it
        NSPanel *page = nil;
        for (NSWindow *w in NSApp.windows) {
            if ([NSStringFromClass(w.class) isEqualToString:@"PianoUnlockWindow"]) page = (NSPanel *)w;
        }
        CHECK([page isKindOfClass:[NSPanel class]] && (page.styleMask & NSWindowStyleMaskNonactivatingPanel) && page.canBecomeKeyWindow &&
              !page.becomesKeyOnlyIfNeeded && !page.hidesOnDeactivate, "the window can be the key window of an application that is not active");
        __block int closed = 0;
        id closing = [NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillCloseNotification object:page queue:nil
                                                                 usingBlock:^(NSNotification *) { ++closed; }];
        for (NSEventType type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
            [page sendEvent:[NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:page.windowNumber
                                              context:nil characters:@"\u001b" charactersIgnoringModifiers:@"\u001b" isARepeat:NO keyCode:53]];
        }
        [page cancelOperation:nil];
        (void)pump(0.3, ^{ return false; });
        CHECK(closed == 0 && page.contentView, "Escape does not close it");
        gKeysAsked = 0;
        CHECK(pump(4, ^{ return gKeysAsked >= 2; }), "without the keys the page asks for them again and again");
        [NSNotificationCenter.defaultCenter removeObserver:closing];
        gVerifyPin(@"1234", nil);
        CHECK(pump(5, ^{ return gAllowed == 3; }) && gUser == "alice" && gPassword == "p\"w\x01", "PIN: exact credentials");

        // 4b. The page's words for the keyboard, in their order, and none after the secret was accepted.
        {
            // The words go out one after another, and on a slow Mac the first secrets' own (1, 2) can still be on their way: until it is quiet.
            CHECK(pump(5, ^{ return !pageWords().empty() && pageWords().back() == 'a'; }), "accepted is said");
            for (int i = 0; i < 10; ++i) {
                const size_t heard = pageWords().size();
                if (!pump(1, ^{ return pageWords().size() != heard; })) break;
            }
            std::lock_guard<std::mutex> lock(gServerMutex);
            gPageWords.clear();
        }
        answer([](const std::string &cmd) {
            return cmd == "set_osk_visible" ? std::string("{\"ok\":true,\"oskActive\":true,\"oskAvailable\":true,\"keyboardCoverAttached\":false}\n") : healthy(cmd);
        });
        gOsk(NO, nil);
        (void)pump(0.2, ^{ return false; });
        CHECK(pageWords().empty(), "a page whose secret was accepted says no more");
        (void)invoke();
        CHECK(pump(5, ^{ return gViews == 5; }), "UI");
        __block int heard = 0;
        for (BOOL wanted : {NO, YES, NO, YES}) gOsk(wanted, ^(BOOL active, BOOL there, BOOL cover) { heard += active && there && !cover; });
        CHECK(pump(5, ^{ return heard == 4; }) && pageWords() == "psps", "PIN and system password, each in its turn");
        gPlugin->MechanismDeactivate(gMech);
        CHECK(pump(5, ^{ return pageWords() == "pspsg"; }), "a page that is taken away says so");
        CHECK(pump(5, ^{ return gDeactivated == 1; }), "DidDeactivate");
        gDeactivated = 0;

        // 4c. The face unlock hint: where it always was without macOS's Dynamic Island, clear of its strip with one, also after a turn
        for (bool island : {false, true}) {
            const int views = gViews;
            piano_island_host_shown = island;
            (void)invoke();
            CHECK(pump(5, ^{ return gViews == views + 1 && gHud.superview; }), "UI");
            NSView *content = gHud.superview;
            const NSSize s = content.bounds.size;
            const CGFloat top = island ? ceil(45 * fmax(s.width, s.height) / 1600) + 6 : 12;
            CHECK(hudTop() == top && fabs(NSMidX(gHud.frame) - NSMidX(content.bounds)) <= 1, "the hint is in the middle, below the island's strip");
            [content setFrameSize:NSMakeSize(s.height, s.width)];
            CHECK(hudTop() == top && fabs(NSMidX(gHud.frame) - NSMidX(content.bounds)) <= 1, "and after a turn");
            gPlugin->MechanismDeactivate(gMech);
            CHECK(pump(5, ^{ return gDeactivated == 1; }), "DidDeactivate");
            gDeactivated = 0;
        }
        piano_island_host_shown = false;

        // 5. Only "wrong_password" holds a system password back
        for (const char *err : {"unauthorized", "verify_unavailable", "wrong_password"}) {
            answer([err](const std::string &cmd) {
                return cmd == "verify_native" ? "{\"ok\":false,\"error\":\"" + std::string(err) + "\"}\n" : healthy(cmd);
            });
            const int views = gViews, allowed = gAllowed;
            (void)invoke();
            CHECK(pump(5, ^{ return gViews == views + 1; }), "UI");
            __block int refused = 0;
            gVerifyNative(@"bob", @"pw", ^(BOOL ok, NSString *, uint32_t, uint32_t, uint32_t, BOOL) { refused += !ok; });
            const bool wrong = strcmp(err, "wrong_password") == 0;
            CHECK(pump(5, ^{ return gAllowed + refused > allowed; }) && refused == (wrong ? 1 : 0) && gAllowed == allowed + (wrong ? 0 : 1), err);
        }

        // 6. After a deactivation a late answer goes nowhere
        const int before = gAllowed;
        answer([](const std::string &cmd) { if (cmd == "verify_pin") usleep(500000); return healthy(cmd); });
        gVerifyPin(@"1234", nil);
        gPlugin->MechanismDeactivate(gMech);
        CHECK(pump(5, ^{ return gDeactivated == 1; }), "DidDeactivate");
        gKeysAsked = 0;
        (void)pump(1.5, ^{ return false; });
        CHECK(gKeysAsked == 0, "a page that is gone asks for no keys");
        CHECK(gAllowed == before, "no result for a deactivated mechanism");

        // 7. Face unlock beside the PIN: the pill follows the service, a tap asks for another look, and a match logs in with exactly what the
        //    service sent, in pieces as it may come. When the login window goes, so does the connection (and with it the camera).
        answer(healthy);
        gFaceService = true;
        auto say = [](const std::string &text) { (void)write(gFaceConnection, text.data(), text.size()); };
        gFace.clear();
        (void)invoke();
        CHECK(pump(5, ^{ return gFaceConnection.load() >= 0; }), "the plug-in waits for a face");
        say("{\"ok\":true,\"event\":\"ready\"}\n{\"ok\":true,\"event\":\"looking\"}\n");
        CHECK(pump(2, ^{ return gFace == std::vector<int32_t>({1, 2}); }), "ready, looking");
        say("{\"ok\":true,\"event\":\"ready\"}\n");
        CHECK(pump(2, ^{ return gFace.size() == 3 && gFace[2] == 1; }) && gAllowed == before, "a wrong face changes nothing");
        gLook();
        CHECK(pump(2, ^{ return gFaceLooks == 1; }), "a tap asks for another look");
        say("{\"ok\":true,\"event\":\"match\",\"username\":\"alice\",\"pass");
        (void)pump(0.2, ^{ return false; });
        CHECK(gAllowed == before, "half a line is nothing");
        say("word\":\"f\\\"p\\u0001\"}\n");
        CHECK(pump(2, ^{ return gAllowed == before + 1; }) && gUser == "alice" && gPassword == "f\"p\x01" && gFace.back() == 3, "a face: exact credentials");
        CHECK(pump(2, ^{ return gFaceConnection.load() < 0; }), "one match ends the wait");

        (void)invoke();
        CHECK(pump(5, ^{ return gFaceConnection.load() >= 0; }), "invoked again: it waits again");
        gPlugin->MechanismDeactivate(gMech);
        CHECK(pump(5, ^{ return gDeactivated == 2 && gFaceConnection.load() < 0; }), "deactivated: the connection ends");
        // A match without a password, or a refusal, is no login.
        for (const char *odd : {"{\"ok\":true,\"event\":\"match\",\"username\":\"alice\"}\n", "{\"ok\":false,\"event\":\"match\",\"username\":\"alice\",\"password\":\"x\"}\n",
                                "{\"ok\":false,\"event\":\"error\",\"error\":\"unauthorized\"}\n", "not json\n"}) {
            (void)invoke();
            CHECK(pump(5, ^{ return gFaceConnection.load() >= 0; }), "wait");
            gFace.clear();
            say(odd);
            CHECK(pump(2, ^{ return gFace == std::vector<int32_t>({0}); }) && gAllowed == before + 1, odd);
        }
        gFaceService = false;
        const int faces = gAllowed;

        // 8. The crash guard tripped: the plain prompt, no SwiftUI
        answer([](const std::string &cmd) { return cmd == "ui_begin" ? std::string("{\"ok\":true,\"plainPrompt\":true}\n") : healthy(cmd); });
        const int views = gViews;
        (void)invoke();
        CHECK(pump(5, ^{ return gModals == 1 && gAllowed == faces + 1; }) && gViews == views && gUser == "alice" && gPassword == "typed",
              "plain prompt logs in without the SwiftUI view");

        gPlugin->MechanismDestroy(gMech);
        (void)pump(0.2, ^{ return false; });
        unlink(piano_unlock_client::kSocketPaths[0]);
        printf("PASS: piano-unlock plugin_host_test (8/8: no daemon, invoked again, wedged daemon, PIN, fail-open, deactivated, face, crash guard)\n");
        fflush(stdout);
        _exit(0);
    }
}
