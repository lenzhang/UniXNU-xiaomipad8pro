// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// PianoUnlockMechanism.mm — Native macOS 27.3.1 arm64e AuthorizationPlugin for
// Xiaomi Pad 8 Pro (piano, 11.2" 3200x2136 Retina display).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: PianoUnlock:pin, replacing loginwindow:login):
//   - Communicates with root LaunchDaemon piano-unlockd over /var/run/piano-unlock.sock
//   - Says over the same socket that the page stands, and whether it asks for the PIN or pattern or, after
//     "使用系统密码", for the system password: piano-osk raises PianoTouchKeyboard for the last alone
//   - Renders fullscreen Dark Clear Liquid Glass NSWindow (canBecomeVisibleWithoutLogin=YES)
//   - Injects kAuthorizationEnvironmentUsername + kAuthorizationEnvironmentPassword
//     (kAuthorizationContextFlagExtractable) into AuthorizationContext so builtin:authenticate
//     unlocks both the user session and the macOS Login Keychain with ZERO secondary popups,
//     wiping plaintext buffers immediately via secureZeroString()
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release OPDUnlockMechanism.mm (see NOTICE).

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <os/log.h>

#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <memory>
#include <unistd.h>
#include <string>
#include <vector>

#include "IslandStrip.h"
#include "PianoUnlockClient.h"
#include "PianoUnlockCore.h"
#include "PianoUnlockBridge.h"
#include "PianoFaceWait.h"

using namespace piano_unlock;

namespace {

void pluginLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pluginLog(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[PianoUnlock] %{public}s", msg);
}

bool daemonRpcWithTimeout(const std::string &reqJson, std::string &respJson, int timeoutSec) {
    return piano_unlock_client::rpc(reqJson, respJson, timeoutSec);
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    return daemonRpcWithTimeout(reqJson, respJson, 4);
}

// A guess takes PBKDF2 and OpenDirectory's answer, and may wait for the one before it.
constexpr int kVerifyTimeoutSec = 10;

// The UI is alive: piano-unlockd stops counting this start against it.
void reportUiAlive() {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        std::string resp;
        (void)daemonRpcWithTimeout("{\"cmd\":\"ui_ok\"}", resp, 2);
    });
}

// What the page says of itself goes in order, whichever thread says it.
dispatch_queue_t pageQueue() {
    static dispatch_queue_t queue = dispatch_queue_create("com.unixnu.piano-unlock.page",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    return queue;
}

void pageSays(const char *request) {
    dispatch_async(pageQueue(), ^{
        std::string resp;
        (void)daemonRpcWithTimeout(request, resp, 2);
    });
}

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);

CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = reinterpret_cast<SLSSetDisplayRotationFn>(dlsym(h, "SLSSetDisplayRotation"));
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

uint32_t readLiveDisplayRotationDeg(CGDirectDisplayID d) {
    return normalizeDisplayRotationDeg(static_cast<int>(llround(CGDisplayRotation(d))));
}

void snapshotLiveScaleMilliAndHz(CGDirectDisplayID d, uint32_t *outScaleMilli, double *outHz) {
    if (outScaleMilli) *outScaleMilli = 0u;
    if (outHz) *outHz = 0.0;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    double hz = CGDisplayModeGetRefreshRate(cur);
    CGDisplayModeRelease(cur);
    size_t shortSide = (w < h) ? w : h;
    if (outScaleMilli && shortSide > 0u) {
        double eff = static_cast<double>(kPianoNativeShortPx) / static_cast<double>(shortSide);
        *outScaleMilli = clampDisplayScaleMilli(static_cast<uint32_t>(llround(eff * 1000.0)));
    }
    if (outHz) *outHz = (hz > 0.0 && isfinite(hz)) ? hz : 0.0;
}

void applyHiDPIScaleForSession(CGDirectDisplayID d, uint32_t targetScaleMilli, double targetHz) {
    if (targetScaleMilli < 1000u) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    double curHz = CGDisplayModeGetRefreshRate(cur);
    bool landscape = (cw >= ch);
    CGDisplayModeRelease(cur);

    double desiredHz = (targetHz > 0.0 && isfinite(targetHz))
        ? targetHz
        : ((curHz > 0.0 && isfinite(curHz)) ? curHz : 0.0);

    double targetEff = static_cast<double>(targetScaleMilli) / 1000.0;
    size_t shortTarget = static_cast<size_t>(llround(static_cast<double>(kPianoNativeShortPx) / targetEff));
    size_t longTarget  = static_cast<size_t>(llround(static_cast<double>(kPianoNativeLongPx) / targetEff));
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    if (cw == tw && ch == th &&
        (targetHz <= 0.0 || !isfinite(targetHz) ||
         (curHz > 0.0 && isfinite(curHz) && fabs(curHz - targetHz) <= 0.5))) {
        return;
    }

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return;

    CGDisplayModeRef best = nullptr;
    double bestDiff = 1e9;
    double bestHzDiff = 1e9;
    double bestHz = -1.0;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = reinterpret_cast<CGDisplayModeRef>(
            const_cast<void *>(CFArrayGetValueAtIndex(modes, i)));
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2u) continue;
        if ((landscape && w < h) || (!landscape && h < w)) continue;
        double diff = fabs(static_cast<double>(w) - static_cast<double>(tw)) +
                      fabs(static_cast<double>(h) - static_cast<double>(th));
        double hz = CGDisplayModeGetRefreshRate(m);
        double hzDiff = (desiredHz > 0.0) ? fabs(hz - desiredHz) : 0.0;
        bool better = false;
        if (!best || diff < bestDiff - 0.01) {
            better = true;
        } else if (fabs(diff - bestDiff) <= 0.01) {
            if (desiredHz > 0.0) {
                if (hzDiff < bestHzDiff - 0.01 ||
                    (fabs(hzDiff - bestHzDiff) <= 0.01 && hz > bestHz)) {
                    better = true;
                }
            } else if (hz > bestHz) {
                better = true;
            }
        }
        if (better) {
            bestDiff = diff;
            bestHzDiff = hzDiff;
            bestHz = hz;
            best = m;
        }
    }
    if (best && bestDiff <= 4.0) {
        CGDisplayConfigRef cfg = nullptr;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, nullptr);
            CGError err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            pluginLog("Align HiDPI mode %zux%zu @ %.1f Hz (target=%u/1000) -> err=%d",
                      CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best),
                      CGDisplayModeGetRefreshRate(best),
                      targetScaleMilli, static_cast<int>(err));
        }
    }
    CFRelease(modes);
}

CGDirectDisplayID resolveBuiltinDisplayID(void) {
    CGDirectDisplayID ids[16] = {};
    uint32_t count = 0u;
    const CGDirectDisplayID mainId = CGMainDisplayID();
    if (CGGetOnlineDisplayList(16u, ids, &count) != kCGErrorSuccess || count == 0u) {
        return mainId;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        if (CGDisplayIsBuiltin(ids[i])) return ids[i];
    }
    // Fallback: match 3200x2136 (3:2) aspect panel if CGDisplayIsBuiltin is unset
    for (uint32_t i = 0u; i < count; ++i) {
        size_t w = CGDisplayPixelsWide(ids[i]);
        size_t h = CGDisplayPixelsHigh(ids[i]);
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(ids[i]);
        if (mode) {
            size_t pw = CGDisplayModeGetPixelWidth(mode);
            size_t ph = CGDisplayModeGetPixelHeight(mode);
            if (pw > 0 && ph > 0) { w = pw; h = ph; }
            CGDisplayModeRelease(mode);
        }
        size_t lo = (w < h) ? w : h;
        size_t hi = (w < h) ? h : w;
        if ((lo == kPianoNativeShortPx && hi == kPianoNativeLongPx) ||
            (lo > 0 && llabs(static_cast<long long>(hi * 200) - static_cast<long long>(lo * 300)) <= static_cast<long long>(lo * 2))) {
            return ids[i];
        }
    }
    return mainId;
}

NSRect currentBuiltinDisplayFrame(void) {
    CGDirectDisplayID d = resolveBuiltinDisplayID();
    for (NSScreen *scr in [NSScreen screens]) {
        NSNumber *num = scr.deviceDescription[@"NSScreenNumber"];
        if (num && num.unsignedIntValue == static_cast<uint32_t>(d)) {
            return scr.frame;
        }
    }
    CGRect b = CGDisplayBounds(d);
    if (b.size.width > 1.0 && b.size.height > 1.0) {
        return NSMakeRect(b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
    return scr ? scr.frame : NSMakeRect(0, 0, 1600, 1068);
}

// The face unlock hint: in the middle at the top of the page, below macOS's Dynamic Island when there is one.
NSRect hudFrame(NSSize hud, NSSize page) {
    const CGFloat top = piano_island_below(12, 6, page.width, page.height);
    return NSMakeRect(round((page.width - hud.width) / 2), page.height - hud.height - top, hud.width, hud.height);
}

} // namespace

// A panel that takes the keys while loginwindow is the front process, as it is for as long as the page stands (W-486).
@interface PianoUnlockWindow : NSPanel
@end
@implementation PianoUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

// WindowServer refuses the page the keys while Apple's installer progress is in front, the first second after a restart ("isn't
// permitted to be in front", 2026-12-31), and loginwindow takes them as it comes to the front some seconds later. This process hears of
// neither, so the page asks each second for as long as no window here has them. Main thread only; the caller cancels it.
static dispatch_source_t askForKeys(PianoUnlockWindow *win) {
    __weak PianoUnlockWindow *weakWin = win;
    __block BOOL had = win.keyWindow;
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 5);
    dispatch_source_set_event_handler(timer, ^{
        PianoUnlockWindow *w = weakWin;
        if (w && !NSApp.keyWindow) [w makeKeyWindow];
        if (w.keyWindow != had) {
            had = w.keyWindow;
            pluginLog("UI keys=%d", had);
        }
    });
    dispatch_resume(timer);
    return timer;
}

struct PianoUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct PianoUnlockMechCtx {
    PianoUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    PianoUnlockWindow * __strong window;
    dispatch_source_t __strong keys;
    id __strong screenObserver;
    std::shared_ptr<std::atomic<bool>> alive;
    std::shared_ptr<PianoFaceWait> face;   // main thread only
    std::atomic<bool> completed{false};
    std::atomic<bool> deactivated{false};
    DisplayAlignState targetDisplayState;
    uint32_t realignRetries = 0u;
    uint32_t scaleRealignRetries = 0u;
};

static std::shared_ptr<std::string> makeSecureSecretPtr(std::string &&secret) {
    auto *p = new std::string(std::move(secret));
    return std::shared_ptr<std::string>(p, [](std::string *s) {
        if (s) {
            secureZeroString(*s);
            delete s;
        }
    });
}

static void teardownUnlockWindow(PianoUnlockMechCtx *m) {
    if (!m) return;
    void (^closeBlock)(void) = ^{
        if (m->face) m->face->stop();
        m->face = nullptr;
        PianoUnlockWindow *win = m->window;
        id obs = m->screenObserver;
        m->window = nil;
        m->screenObserver = nil;
        if (m->keys) dispatch_source_cancel(m->keys);
        m->keys = nil;
        if (obs) {
            [[NSNotificationCenter defaultCenter] removeObserver:obs];
        }
        if (win) {
            [win orderOut:nil];
            win.contentView = nil;
            [win close];
        }
    };
    if ([NSThread isMainThread]) {
        closeBlock();
    } else {
        dispatch_async(dispatch_get_main_queue(), closeBlock);
    }
}

static void completeUnlock(PianoUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag) {
    if (!m || m->deactivated.load(std::memory_order_acquire) || m->completed.exchange(true, std::memory_order_acq_rel)) {
        secureZeroString(password);
        return;
    }

    reportUiAlive();
    pageSays("{\"cmd\":\"set_osk_visible\",\"visible\":false,\"accepted\":true}");

    AuthorizationValue uv = { username.size() + 1, const_cast<char *>(username.c_str()) };
    AuthorizationValue pv = { password.size() + 1, const_cast<char *>(password.c_str()) };
    OSStatus rcU = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
    OSStatus rcP = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);

    // Wipe decrypted password from heap immediately before returning control to authd
    secureZeroString(password);

    pluginLog("Unlock completed via provider=%s user=%s setUserRc=%d setPassRc=%d",
              providerTag, username.c_str(), (int)rcU, (int)rcP);
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
}

// The prompt of last resort, without SwiftUI: an account, a password, a button. Main thread only.
static void runPlainPasswordPrompt(PianoUnlockMechCtx *m, const std::string &user) {
    pageSays("{\"cmd\":\"set_osk_visible\",\"visible\":true}");
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = @"使用系统密码登录";
    alert.informativeText = @"PIN / 手势界面不可用，请输入 macOS 账户和系统密码。";
    [alert addButtonWithTitle:@"登录"];
    NSTextField *userField = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 36, 280, 28)];
    userField.stringValue = [NSString stringWithUTF8String:user.c_str()] ?: @"";
    NSSecureTextField *pwField = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 280, 28)];
    pwField.placeholderString = @"输入 macOS 系统密码";
    NSView *fields = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 280, 64)];
    [fields addSubview:userField];
    [fields addSubview:pwField];
    alert.accessoryView = fields;
    [alert layout];
    alert.window.level = NSScreenSaverWindowLevel + 10;
    alert.window.canBecomeVisibleWithoutLogin = YES;
    alert.window.initialFirstResponder = pwField;
    [NSApp activateIgnoringOtherApps:YES];
    reportUiAlive();
    [alert runModal];
    std::string pw = [[pwField stringValue] UTF8String] ?: "";
    const std::string who = [[userField stringValue] UTF8String] ?: "";
    pwField.stringValue = @"";
    [alert.window orderOut:nil];
    completeUnlock(m, who.empty() ? user : who, pw, "appkit_plain_prompt");
}

static OSStatus pianoMechInvoke(AuthorizationMechanismRef inMechanism) {
    PianoUnlockMechCtx *m = static_cast<PianoUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    // authd invokes the same mechanism again when a later one refuses the password (system.login.console has 10000 tries).
    // Left set from the time before, these would keep the UI from ever showing again.
    m->completed.store(false, std::memory_order_release);
    m->deactivated.store(false, std::memory_order_release);

    // 0. Dev cold-boot auto-login fast path (active ONLY when boot-arg autologin=1 AND
    //    autoLoginUser + /etc/kcpassword are present, strictly once per cold boot).
    //    It also waits for a daemon that is still starting, for 3 s in all: login must not hang on one that never answers.
    bool daemonUp = false;
    {
        std::string autoResp;
        const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 3ULL * NSEC_PER_SEC;
        while (!(daemonUp = daemonRpcWithTimeout("{\"cmd\":\"try_boot_autologin\"}", autoResp, 2)) &&
               clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) {
            usleep(100000);
        }
        if (daemonUp) {
            bool ok = false;
            std::string user, pass;
            (void)json_detail::findJsonBool(autoResp, "ok", ok);
            (void)json_detail::findJsonString(autoResp, "username", user);
            (void)json_detail::findJsonString(autoResp, "password", pass);
            secureZeroString(autoResp);
            if (ok && !user.empty() && !pass.empty()) {
                completeUnlock(m, user, pass, "boot_autologin");
                return noErr;
            }
            secureZeroString(pass);
        }
    }

    // 1. Fetch initial vault & lockout status (safe fallback to native password if daemon unreachable)
    std::string statusResp;
    if (!daemonUp || !daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        daemonUp = false;
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"" +
                     json_detail::escape(piano_unlock_client::defaultLoginUser()) +
                     "\",\"pinEnabled\":false,\"pinLength\":4,\"patternEnabled\":false,\"defaultMode\":\"pin\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true,\"oskAvailable\":false,\"keyboardCoverAttached\":false}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
    }
    // The system password logs in any account of this Mac, not only the one in the vault.
    const size_t brace = statusResp.rfind('}');
    if (brace != std::string::npos) {
        std::string accounts;
        for (const std::string &name : piano_unlock_client::loginAccounts()) {
            accounts += (accounts.empty() ? "\"" : ",\"") + json_detail::escape(name) + "\"";
        }
        statusResp.replace(brace, std::string::npos, ",\"accounts\":[" + accounts + "]}");
    }

    // 2. piano-unlockd counts UIs that start and never come up; after two it asks for the plain prompt.
    bool plainPrompt = false;
    if (daemonUp) {
        std::string guardResp;
        if (daemonRpcWithTimeout("{\"cmd\":\"ui_begin\"}", guardResp, 2)) {
            (void)json_detail::findJsonBool(guardResp, "plainPrompt", plainPrompt);
        }
    }

    DisplayAlignState savedDisplay;
    {
        bool hasDisp = false;
        uint64_t rot = 0, sc = kPianoDefaultScaleMilli;
        bool autoRot = true, locked = false;
        if (json_detail::findJsonBool(statusResp, "displayStatePresent", hasDisp) && hasDisp) {
            (void)json_detail::findJsonU64(statusResp, "displayRotationDeg", rot);
            (void)json_detail::findJsonU64(statusResp, "displayScaleMilli", sc);
            (void)json_detail::findJsonBool(statusResp, "autoRotateEnable", autoRot);
            (void)json_detail::findJsonBool(statusResp, "rotationLocked", locked);
            savedDisplay.hasSaved         = true;
            savedDisplay.rotationDeg      = normalizeDisplayRotationDeg(static_cast<int>(rot));
            savedDisplay.scaleMilli       = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
            savedDisplay.autoRotateEnable = autoRot;
            savedDisplay.rotationLocked   = locked;
        }
    }
    m->targetDisplayState = savedDisplay;
    m->realignRetries = 0u;
    m->scaleRealignRetries = 0u;

    std::string fallbackUser;
    if (!json_detail::findJsonString(statusResp, "username", fallbackUser) || fallbackUser.empty()) {
        fallbackUser = piano_unlock_client::defaultLoginUser();
    }
    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";
    std::shared_ptr<std::atomic<bool>> invokeAlive = m->alive;

    dispatch_async(dispatch_get_main_queue(), ^{
        if (!invokeAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
        teardownUnlockWindow(m);   // the one of an earlier invocation
        if (plainPrompt) {
            pluginLog("unlock UI did not come up before -> plain password prompt");
            runPlainPasswordPrompt(m, fallbackUser);
            return;
        }
        @try {

        CGDirectDisplayID mainDisp = resolveBuiltinDisplayID();
        uint32_t liveDeg = readLiveDisplayRotationDeg(mainDisp);
        uint32_t liveScaleMilli = 0u;
        double savedHz = 0.0;
        snapshotLiveScaleMilliAndHz(mainDisp, &liveScaleMilli, &savedHz);
        uint32_t targetDeg = computeLockscreenTargetRotation(savedDisplay, static_cast<int>(liveDeg));
        uint32_t targetScaleMilli = computeLockscreenTargetScaleMilli(savedDisplay, liveScaleMilli);

        if (savedDisplay.hasSaved) {
            bool rotated = false;
            if (targetDeg != liveDeg) {
                CGError rotErr = callSLSSetDisplayRotation(mainDisp, targetDeg);
                if (rotErr == 1014) m->realignRetries = 2u;
                rotated = (rotErr == kCGErrorSuccess);
            }
            uint32_t curScaleMilli = 0u;
            double curHz = 0.0;
            snapshotLiveScaleMilliAndHz(mainDisp, &curScaleMilli, &curHz);
            int32_t scaleDiff = static_cast<int32_t>(curScaleMilli) - static_cast<int32_t>(targetScaleMilli);
            bool hzDropped = rotated && savedHz > 0.0 && (curHz <= 0.0 || fabs(curHz - savedHz) > 0.5);
            if (targetScaleMilli >= 1000u && (scaleDiff > 25 || scaleDiff < -25 || hzDropped)) {
                applyHiDPIScaleForSession(mainDisp, targetScaleMilli, savedHz);
            }
        }

        NSRect scrFrame = currentBuiltinDisplayFrame();

        PianoUnlockWindow *win = [[PianoUnlockWindow alloc]
            initWithContentRect:scrFrame
                      styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.hasShadow = NO;
        win.releasedWhenClosed = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        std::shared_ptr<std::atomic<bool>> verifyAlive = m->alive;
        auto makeVerifyBlock = ^(const char *rpcCmd, const char *providerTag) {
            return ^(NSString *secret, PianoUnlockVerifyCallback done) {
                auto secPtr = makeSecureSecretPtr(std::string(secret ? [secret UTF8String] : ""));
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    if (!verifyAlive->load(std::memory_order_acquire)) return;
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(*secPtr) + "\"}";
                    std::string resp;
                    bool rpcOk = daemonRpcWithTimeout(req, resp, kVerifyTimeoutSec);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = fallbackUser;
                    std::string pass;
                    uint64_t failCnt = 0, cdRem = 0, triesLeft = 0;
                    bool forceNative = !rpcOk;

                    if (rpcOk) {
                        (void)json_detail::findJsonBool(resp, "ok", ok);
                        (void)json_detail::findJsonString(resp, "error", errCode);
                        (void)json_detail::findJsonString(resp, "username", user);
                        (void)json_detail::findJsonString(resp, "password", pass);
                        (void)json_detail::findJsonU64(resp, "failCount", failCnt);
                        (void)json_detail::findJsonU64(resp, "cooldownRemaining", cdRem);
                        (void)json_detail::findJsonU64(resp, "triesUntilNextLock", triesLeft);
                        (void)json_detail::findJsonBool(resp, "forceNativePassword", forceNative);
                    }
                    secureZeroString(resp);

                    if (ok && !pass.empty()) {
                        auto passPtr = makeSecureSecretPtr(std::move(pass));
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!verifyAlive->load(std::memory_order_acquire)) return;
                            if (done) done(YES, nil, 0, 0, kLockoutBaseFails, NO);
                            std::string pLocal = passPtr ? *passPtr : std::string();
                            completeUnlock(m, user, pLocal, providerTag);
                        });
                    } else {
                        secureZeroString(pass);
                        NSString *nsErr = [NSString stringWithUTF8String:errCode.c_str()];
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!verifyAlive->load(std::memory_order_acquire)) return;
                            if (done) {
                                done(NO, nsErr,
                                     static_cast<uint32_t>(failCnt),
                                     static_cast<uint32_t>(cdRem),
                                     static_cast<uint32_t>(triesLeft),
                                     forceNative ? YES : NO);
                            }
                        });
                    }
                });
            };
        };

        auto onVerifyPin = makeVerifyBlock("verify_pin", "pin");
        auto onVerifyPattern = makeVerifyBlock("verify_pattern", "pattern");

        auto onVerifyNative = ^(NSString *username, NSString *password, PianoUnlockVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? std::string([username UTF8String]) : fallbackUser;
            auto passPtr = makeSecureSecretPtr(std::string(password ? [password UTF8String] : ""));
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                if (!verifyAlive->load(std::memory_order_acquire)) return;
                std::string escaped = json_detail::escape(*passPtr);
                std::string req;
                req.reserve(escaped.size() + 6u * uStr.size() + 80u);
                req += "{\"cmd\":\"verify_native\",\"username\":\"" + json_detail::escape(uStr) + "\",\"password\":\"";
                req += escaped;
                req += "\"}";
                secureZeroString(escaped);
                std::string resp;
                const bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                std::string err;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                    (void)json_detail::findJsonString(resp, "error", err);
                }
                secureZeroString(resp);

                // Fail open to builtin:authenticate unless the daemon says the password is wrong: neither a stopped daemon nor
                // one that cannot judge may keep the owner out of macOS.
                if (!nativePasswordRejected(rpcOk, ok, err)) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(YES, nil, 0, 0, kLockoutBaseFails, NO);
                        std::string pPass = *passPtr;
                        completeUnlock(m, uStr, pPass, ok ? "native_password" : "native_direct_fallback");
                    });
                } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
                    });
                }
            });
        };

        auto onUpdatePrefs = ^(NSString *defaultMode, NSString *handedness, BOOL hidePattern) {
            std::string dm = defaultMode ? [defaultMode UTF8String] : "pin";
            std::string hd = handedness ? [handedness UTF8String] : "center";
            bool hp = hidePattern ? true : false;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string req = "{\"cmd\":\"set_prefs\",\"defaultMode\":\"" +
                                  json_detail::escape(dm) + "\",\"handedness\":\"" +
                                  json_detail::escape(hd) + "\",\"hidePattern\":" +
                                  (hp ? "true" : "false") + "}";
                std::string resp;
                (void)daemonRpc(req, resp);
            });
        };

        auto onFetchStatus = ^(PianoUnlockStatusCallback done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                if (!daemonRpc("{\"cmd\":\"status\"}", resp)) resp = "{}";
                NSString *ns = [NSString stringWithUTF8String:resp.c_str()] ?: @"{}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (done) done(ns);
                });
            });
        };

        auto onSetOskVisible = ^(BOOL visible, PianoUnlockOskCallback _Nullable done) {
            bool wantVis = visible ? true : false;
            if (m->completed.load(std::memory_order_acquire) || m->deactivated.load(std::memory_order_acquire)) return;
            dispatch_async(pageQueue(), ^{
                if (!verifyAlive->load(std::memory_order_acquire)) return;
                std::string req = std::string("{\"cmd\":\"set_osk_visible\",\"visible\":") +
                                  (wantVis ? "true" : "false") + "}";
                std::string resp;
                bool rpcOk = daemonRpcWithTimeout(req, resp, 2);
                bool oskActive = false, oskAvail = false, cover = false;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "oskActive", oskActive);
                    (void)json_detail::findJsonBool(resp, "oskAvailable", oskAvail);
                    (void)json_detail::findJsonBool(resp, "keyboardCoverAttached", cover);
                }
                if (done) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        done(oskActive ? YES : NO, oskAvail ? YES : NO, cover ? YES : NO);
                    });
                }
            });
        };

        NSView *rootView = PianoCreateUnlockRootView(
            initialJson, onVerifyPin, onVerifyPattern, onVerifyNative,
            onUpdatePrefs, onFetchStatus, onSetOskVisible);
        rootView.frame = NSMakeRect(0, 0, scrFrame.size.width, scrFrame.size.height);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        NSView *content = [[NSView alloc] initWithFrame:rootView.frame];
        [content addSubview:rootView];
        win.contentView = content;
        m->window = win;

        std::shared_ptr<std::atomic<bool>> mechAlive = m->alive;
        __weak PianoUnlockWindow *weakWin = win;
        m->screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull) {
            if (!mechAlive->load(std::memory_order_acquire)) return;
            PianoUnlockWindow *w = weakWin;
            if (!w || m->completed.load(std::memory_order_acquire)) return;
            NSRect f = currentBuiltinDisplayFrame();
            [w setFrame:f display:YES];
            w.contentView.frame = NSMakeRect(0, 0, f.size.width, f.size.height);
        }];

        // Face unlock, beside the PIN and the pattern: the service looks, and answers with the credentials.
        __block std::weak_ptr<PianoFaceWait> looker;
        NSView *hud = PianoCreateFaceHud(^{
            if (auto face = looker.lock()) face->look();
        });
        hud.frame = hudFrame(hud.frame.size, scrFrame.size);
        hud.autoresizingMask = NSViewMinXMargin | NSViewMaxXMargin | NSViewMinYMargin;
        [content addSubview:hud];
        m->face = PianoFaceWait::start(^(int32_t state) { PianoSetFaceHud(hud, state); },
                                       ^(const std::string &user, std::string &password) { completeUnlock(m, user, password, "face"); });
        looker = m->face;

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];
        m->keys = askForKeys(win);

        // Three seconds of a running main loop with the window up: it did not crash and it does not hang.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ reportUiAlive(); });

        uint32_t effScale = 0u;
        snapshotLiveScaleMilliAndHz(mainDisp, &effScale, nullptr);
        pluginLog("UI SHOWN scr=%s rot=%u effScale=%u key=%d active=%d",
                  [NSStringFromRect(scrFrame) UTF8String],
                  readLiveDisplayRotationDeg(mainDisp),
                  effScale, win.keyWindow, NSApp.active);
        } @catch (NSException *ex) {
            pluginLog("UI exception (%s) -> plain password prompt", [[ex reason] UTF8String] ?: "unknown");
            runPlainPasswordPrompt(m, fallbackUser);
        }
    });

    return errAuthorizationSuccess;
}

static OSStatus pianoMechDeactivate(AuthorizationMechanismRef inMechanism) {
    PianoUnlockMechCtx *m = static_cast<PianoUnlockMechCtx *>(inMechanism);
    pluginLog("DEACTIVATE mech=%s", m->mechId);
    m->deactivated.store(true, std::memory_order_release);
    reportUiAlive();
    if (!m->completed.load(std::memory_order_acquire)) pageSays("{\"cmd\":\"page_gone\"}");
    dispatch_async(dispatch_get_main_queue(), ^{
        teardownUnlockWindow(m);
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus pianoMechDestroy(AuthorizationMechanismRef inMechanism) {
    PianoUnlockMechCtx *m = static_cast<PianoUnlockMechCtx *>(inMechanism);
    pluginLog("DESTROY mech=%s", m->mechId);
    if (m->alive) m->alive->store(false, std::memory_order_release);
    teardownUnlockWindow(m);
    dispatch_async(dispatch_get_main_queue(), ^{
        delete m;
    });
    return errAuthorizationSuccess;
}

static OSStatus pianoMechCreate(AuthorizationPluginRef inPlugin,
                                AuthorizationEngineRef inEngine,
                                AuthorizationMechanismId mechanismId,
                                AuthorizationMechanismRef *outMechanism) {
    PianoUnlockMechCtx *m = new PianoUnlockMechCtx();
    m->plugin = static_cast<PianoUnlockPluginCtx *>(inPlugin);
    m->engine = inEngine;
    m->alive = std::make_shared<std::atomic<bool>>(true);
    m->completed.store(false, std::memory_order_relaxed);
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus pianoPluginDestroy(AuthorizationPluginRef inPlugin) {
    delete static_cast<PianoUnlockPluginCtx *>(inPlugin);
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gPianoPluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    pianoPluginDestroy,
    pianoMechCreate,
    pianoMechInvoke,
    pianoMechDeactivate,
    pianoMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    PianoUnlockPluginCtx *p = new PianoUnlockPluginCtx();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gPianoPluginInterface;
    pluginLog("AuthorizationPluginCreate OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
