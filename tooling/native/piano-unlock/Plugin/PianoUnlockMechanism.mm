// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// PianoUnlockMechanism.mm — Native macOS 27.3.1 arm64e AuthorizationPlugin for
// Xiaomi Pad 8 Pro (piano, 11.2" 3200x2136 Retina display).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: PianoUnlock:pin, replacing loginwindow:login):
//   - Communicates with root LaunchDaemon piano-unlockd over /var/run/piano-unlock.sock
//   - Coordinates login-window piano-osk (PianoTouchKeyboard) visibility: hidden during large-button
//     PIN & 3x3 Pattern entry, raised immediately on one-tap "使用系统密码" fallback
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
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>
#include <vector>

#include "PianoUnlockCore.h"
#include "PianoUnlockBridge.h"

using namespace piano_unlock;

namespace {

static constexpr const char *kDaemonSockPath = "/var/run/piano-unlock.sock";
static constexpr const char *kDaemonCompatSockPath = "/var/run/com.unixnu.piano-unlock.sock";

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
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { timeoutSec, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        std::memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strlcpy(addr.sun_path, kDaemonCompatSockPath, sizeof(addr.sun_path));
        if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
            close(fd);
            return false;
        }
    }

    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) {
            secureZeroString(line);
            close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    secureZeroString(line);

    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));
    close(fd);
    return !respJson.empty();
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    return daemonRpcWithTimeout(reqJson, respJson, 4);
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

} // namespace

@interface PianoUnlockWindow : NSWindow
@end
@implementation PianoUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

struct PianoUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct PianoUnlockMechCtx {
    PianoUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    PianoUnlockWindow * __strong window;
    id __strong screenObserver;
    std::shared_ptr<std::atomic<bool>> alive;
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
        PianoUnlockWindow *win = m->window;
        id obs = m->screenObserver;
        m->window = nil;
        m->screenObserver = nil;
        if (obs) {
            [[NSNotificationCenter defaultCenter] removeObserver:obs];
        }
        if (win) {
            [win orderOut:nil];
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
    if (!m || m->completed.exchange(true, std::memory_order_acq_rel)) {
        secureZeroString(password);
        return;
    }

    // Ensure login-window piano-osk is tucked away on successful unlock transition
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        std::string resp;
        (void)daemonRpcWithTimeout("{\"cmd\":\"set_osk_visible\",\"visible\":false}", resp, 2);
    });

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

static OSStatus pianoMechInvoke(AuthorizationMechanismRef inMechanism) {
    PianoUnlockMechCtx *m = static_cast<PianoUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    // 0. Dev cold-boot auto-login fast path (active ONLY when boot-arg autologin=1 AND
    //    autoLoginUser + /etc/kcpassword are present, strictly once per cold boot).
    {
        std::string autoResp;
        bool rpcOk = false;
        for (int attempt = 0; attempt < 30; ++attempt) {
            if ((access(kDaemonSockPath, F_OK) == 0 || access(kDaemonCompatSockPath, F_OK) == 0) &&
                daemonRpc("{\"cmd\":\"try_boot_autologin\"}", autoResp)) {
                rpcOk = true;
                break;
            }
            usleep(100000);
        }
        if (rpcOk) {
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
    if (!daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"macos\",\"pinEnabled\":false,\"pinLength\":4,\"patternEnabled\":false,\"defaultMode\":\"pin\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true,\"oskAvailable\":false,\"keyboardCoverAttached\":false}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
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

    std::string fallbackUser = "macos";
    (void)json_detail::findJsonString(statusResp, "username", fallbackUser);
    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";
    std::shared_ptr<std::atomic<bool>> invokeAlive = m->alive;

    dispatch_async(dispatch_get_main_queue(), ^{
        if (!invokeAlive->load(std::memory_order_acquire) || m->completed.load(std::memory_order_acquire)) return;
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
                      styleMask:NSWindowStyleMaskBorderless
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
                std::string secStr = secret ? [secret UTF8String] : "";
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    if (!verifyAlive->load(std::memory_order_acquire)) return;
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(secStr) + "\"}";
                    std::string sCopy = secStr;
                    secureZeroString(sCopy);

                    std::string resp;
                    bool rpcOk = daemonRpc(req, resp);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = "macos";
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
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : "macos";
            std::string pStr = password ? [password UTF8String] : "";
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                if (!verifyAlive->load(std::memory_order_acquire)) return;
                std::string req = "{\"cmd\":\"verify_native\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                }
                secureZeroString(resp);

                // Fail-open to builtin:authenticate if piano-unlockd is unreachable so a stopped
                // daemon can NEVER lock the owner out of macOS.
                if (ok || !rpcOk) {
                    auto passPtr = makeSecureSecretPtr(std::string(pStr));
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (!verifyAlive->load(std::memory_order_acquire)) return;
                        if (done) done(YES, nil, 0, 0, kLockoutBaseFails, NO);
                        std::string pPass = passPtr ? *passPtr : std::string();
                        completeUnlock(m, uStr, pPass, rpcOk ? "native_password" : "native_direct_fallback");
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
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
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
        win.contentView = rootView;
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

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        uint32_t effScale = 0u;
        snapshotLiveScaleMilliAndHz(mainDisp, &effScale, nullptr);
        pluginLog("UI SHOWN scr=%s rot=%u effScale=%u",
                  [NSStringFromRect(scrFrame) UTF8String],
                  readLiveDisplayRotationDeg(mainDisp),
                  effScale);
        } @catch (NSException *ex) {
            pluginLog("UI exception (%s) -> pure-AppKit standard password fallback",
                      [[ex reason] UTF8String] ?: "unknown");
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                std::string resp;
                (void)daemonRpcWithTimeout("{\"cmd\":\"set_osk_visible\",\"visible\":true}", resp, 2);
            });
            NSAlert *alert = [[NSAlert alloc] init];
            alert.messageText = @"使用系统密码登录";
            alert.informativeText = [NSString stringWithFormat:@"账户：%s", fallbackUser.c_str()];
            [alert addButtonWithTitle:@"登录"];
            NSSecureTextField *pwField = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 280, 28)];
            pwField.placeholderString = @"输入 macOS 系统密码";
            alert.accessoryView = pwField;
            alert.window.level = NSScreenSaverWindowLevel + 10;
            alert.window.canBecomeVisibleWithoutLogin = YES;
            [NSApp activateIgnoringOtherApps:YES];
            [alert runModal];
            std::string pw = [[pwField stringValue] UTF8String] ?: "";
            pwField.stringValue = @"";
            completeUnlock(m, fallbackUser, pw, "appkit_emergency_fallback");
        }
    });

    return errAuthorizationSuccess;
}

static OSStatus pianoMechDeactivate(AuthorizationMechanismRef inMechanism) {
    PianoUnlockMechCtx *m = static_cast<PianoUnlockMechCtx *>(inMechanism);
    pluginLog("DEACTIVATE mech=%s", m->mechId);
    m->deactivated.store(true, std::memory_order_release);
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
