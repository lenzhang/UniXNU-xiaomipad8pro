// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// piano-unlockd — Privileged Root LaunchDaemon for Xiaomi Pad 8 Pro (piano)
// Liquid Glass Large-Button PIN & 3x3 Pattern Gesture Lock Screen.
// Owns 0600 root:wheel vault.json + lockout.json under /private/var/db/piano-unlock,
// holds the unlock page's word for the login window's piano-osk, and serves Unix domain socket IPC
// (/var/run/piano-unlock.sock + /var/run/com.unixnu.piano-unlock.sock) gated by LOCAL_PEERCRED + LOCAL_PEERTOKEN.
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release opd-unlockd.mm (see NOTICE).

#import <Foundation/Foundation.h>
#import <os/log.h>

#include <bsm/libbsm.h>
#include <libproc.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "PianoUnlockCore.h"
#include "PianoUnlockPage.h"
#include "PianoUnlockSystem.h"
#include "Face/FaceWatch.h"

using namespace piano_unlock;
using namespace piano_unlock_sys;

namespace {

std::mutex gStateMutex;
volatile sig_atomic_t gRunning = 1;

void onSignal(int) {
    gRunning = 0;
}

// The failure count outlives a write that failed (a full disk must not make guesses free): it is kept here until one succeeds.
std::mutex gLockoutMutex;
bool gLockoutUnsaved = false;
LockoutState gLockoutKept;

LockoutState currentLockout() {
    std::lock_guard<std::mutex> lock(gLockoutMutex);
    return gLockoutUnsaved ? gLockoutKept : loadLockout();
}

void storeLockout(const LockoutState &st) {
    std::lock_guard<std::mutex> lock(gLockoutMutex);
    gLockoutUnsaved = !saveLockout(st);
    gLockoutKept = st;
    if (gLockoutUnsaved) os_log_error(OS_LOG_DEFAULT, "[piano-unlockd] lockout.json could not be written; kept in memory");
}

// Face unlock (Face/FaceService.h). Made in main before the first client; it is never destroyed.
piano_face::FaceService *gFace = nullptr;
constexpr char kFacePath[] = "/private/var/db/piano-unlock/face.json";

std::string accountName(uid_t uid) {
    struct passwd pw = {}, *found = nullptr;
    char names[4096];
    return getpwuid_r(uid, &pw, names, sizeof(names), &found) == 0 && found ? pw.pw_name : "";
}

piano_face::Hooks faceHooks() {
    using piano_face::PasswordIs;
    piano_face::Hooks h;
    h.helper = "/usr/local/libexec/piano-unlock/piano-facecam";
    h.load = [](std::string &json) { return readTextFile(kFacePath, json); };
    h.save = [](const std::string &json) { return writeTextFileAtomic(kFacePath, json, 0600); };
    h.remove = [] { (void)unlink(kFacePath); };
    h.verify = [](const std::string &user, const std::string &password) {
        const PasswordCheck is = checkMacOSPassword(user, password);
        return is == PasswordCheck::Match ? PasswordIs::Right : is == PasswordCheck::Mismatch ? PasswordIs::Wrong : PasswordIs::Unknown;
    };
    h.lockedOut = [] { return !evaluateLockout(currentLockout(), static_cast<int64_t>(std::time(nullptr))).allowed; };
    h.vault = [](piano_face::VaultState &now) {
        VaultEnvelope env;
        if (!loadVault(env) || !(env.pinSlot.enabled || env.patternSlot.enabled)) return false;
        now = {env.username, json_detail::serializeSlot(env.pinSlot) + json_detail::serializeSlot(env.patternSlot)};
        return true;
    };
    h.consoleUser = []() -> std::string {
        struct stat st = {};
        return stat("/dev/console", &st) == 0 && st.st_uid >= kFirstPersonUid ? accountName(st.st_uid) : "";
    };
    h.changed = [] { (void)notify_post(kChangedNotifyName); };
    return h;
}

// The page on the login window. Made in main before the first client; it is never destroyed.
LoginPage *gPage = nullptr;

// The stock login window comes back when the plugin cannot do its work, and with it its touch keyboard.
void restoreStockLogin(const char *why) {
    std::lock_guard<std::mutex> lock(gStateMutex);
    if (!isAuthDbEnabled()) return;
    std::string err;
    const bool ok = disableAuthDb(false, err);
    if (ok) gPage->gone();
    os_log_error(OS_LOG_DEFAULT, "[piano-unlockd] stock login restored (%{public}s): ok=%d %{public}s", why, (int)ok, err.c_str());
}

// An installer that takes the plugin away while its mechanism is still in the login rule leaves a login window with no way in.
// Older kits' installers know nothing of the rule, so the daemon watches the plugin's directory itself.
void watchPluginDir() {
    static std::atomic<bool> watching{false};
    if (watching.exchange(true)) return;
    const int fd = open(kPluginProgramDir, O_EVTONLY | O_CLOEXEC);
    if (fd < 0) {
        watching = false;
        return;
    }
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, static_cast<uintptr_t>(fd),
        DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME, queue);
    if (!source) {
        close(fd);
        watching = false;
        return;
    }
    dispatch_source_set_event_handler(source, ^{ dispatch_source_cancel(source); });
    dispatch_source_set_cancel_handler(source, ^{
        close(fd);
        // An update renames the new file over the old one; five seconds later it is there.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), queue, ^{
            watching = false;
            watchPluginDir();
            if (access(kPluginProgram, F_OK) != 0) restoreStockLogin("the plugin is gone");
        });
    });
    dispatch_resume(source);
}

// Once at start: the rule names the plugin, so the plugin must load on this kernel.
void checkPluginAtStart() {
    if (!isAuthDbEnabled()) return;
    // A minute: right after boot the first SwiftUI load competes with everything else.
    if (pluginUsable(60)) return;
    sleep(2);
    if (!pluginUsable(60)) restoreStockLogin("the plugin does not load");
}

struct PeerInfo {
    pid_t pid = -1;
    uid_t uid = 65534;
    uint32_t audit = 0;
    bool isConsoleUser = false;
    std::string program; // Verified via kernel audit token (proc_pidpath_audittoken)
    PeerRights may;
};

bool isActiveConsoleUid(uid_t uid) {
    if (uid < kFirstPersonUid) return false;
    struct stat st = {};
    return (stat("/dev/console", &st) == 0 && st.st_uid == uid);
}

PeerInfo inspectPeer(int fd) {
    PeerInfo p;
    pid_t pid = -1;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) == 0) {
        p.pid = pid;
    }
    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 &&
        cred.cr_version == XUCRED_VERSION) {
        p.uid = cred.cr_uid;
    }
    audit_token_t token{};
    socklen_t tokenLen = sizeof(token);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &tokenLen) == 0 &&
        tokenLen == sizeof(token) && audit_token_to_pid(token) == pid &&
        audit_token_to_euid(token) == p.uid) {
        p.audit = static_cast<uint32_t>(audit_token_to_asid(token));
        char program[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath_audittoken(&token, program, sizeof(program)) > 0) {
            p.program = program;
        }
    }
    p.isConsoleUser = isActiveConsoleUid(p.uid);
    p.may = peerRights(p.uid, p.program);
    return p;
}

std::string jsonBool(bool b) { return b ? "true" : "false"; }

std::string buildStatusJson() {
    VaultEnvelope env;
    const bool vaultExists = (access(kVaultPath, F_OK) == 0);
    const bool vaultOk = vaultExists && loadVault(env);
    const bool vaultCorrupt = vaultExists && !vaultOk;
    const int64_t nowEpoch = static_cast<int64_t>(std::time(nullptr));
    const std::string activeUser = (vaultOk && !env.username.empty())
                                       ? env.username
                                       : defaultConsoleUsername();
    const LockoutState lst = currentLockout();
    const LockoutDecision dec = evaluateLockout(lst, nowEpoch);
    DisplayAlignState dst;
    const bool dstPresent = loadDisplayState(dst);
    const bool authEnabled = isAuthDbEnabled();
    const LoginKeyboard keyboard = loginKeyboard();

    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"authdbEnabled\":" + jsonBool(authEnabled);
    resp += ",\"autoLoginEnabled\":" + jsonBool(isAutoLoginEnabled());
    resp += ",\"devAutoLoginBootArg\":" + jsonBool(isDevAutoLoginBootArgEnabled());
    resp += ",\"bootAutoLoginDone\":" + jsonBool(hasBootAutoLoginMarker());
    resp += ",\"vaultPresent\":" + jsonBool(vaultOk);
    resp += ",\"vaultCorrupt\":" + jsonBool(vaultCorrupt);
    resp += ",\"username\":\"" + json_detail::escape(activeUser) + "\"";
    resp += ",\"pinEnabled\":" + jsonBool(vaultOk && env.pinSlot.enabled);
    resp += ",\"pinLength\":" + std::to_string(vaultOk && env.pinSlot.enabled ? env.pinSlot.pinLength : 4u);
    resp += ",\"patternEnabled\":" + jsonBool(vaultOk && env.patternSlot.enabled);
    resp += ",\"defaultMode\":\"" + json_detail::escape(vaultOk ? env.defaultMode : "pin") + "\"";
    resp += ",\"handedness\":\"" + json_detail::escape(vaultOk ? env.handedness : "center") + "\"";
    resp += ",\"hidePattern\":" + jsonBool(vaultOk && env.hidePattern);
    resp += ",\"failCount\":" + std::to_string(dec.failCount);
    resp += ",\"cooldownRemaining\":" + std::to_string(dec.cooldownRemaining);
    resp += ",\"triesUntilNextLock\":" + std::to_string(dec.triesUntilNextLock);
    resp += ",\"forceNativePassword\":" + jsonBool(dec.forceNativePassword);
    resp += ",\"oskAvailable\":" + jsonBool(keyboard.available);
    resp += ",\"keyboardCoverAttached\":" + jsonBool(keyboard.hardware);
    resp += ",\"displayStatePresent\":" + jsonBool(dstPresent);
    resp += ",\"displayRotationDeg\":" + std::to_string(dstPresent ? dst.rotationDeg : 0u);
    resp += ",\"displayScaleMilli\":" + std::to_string(dstPresent ? dst.scaleMilli : kPianoDefaultScaleMilli);
    resp += ",\"autoRotateEnable\":" + jsonBool(dstPresent ? dst.autoRotateEnable : true);
    resp += ",\"rotationLocked\":" + jsonBool(dstPresent ? dst.rotationLocked : false);
    resp += gFace->statusJson();
    resp += "}";
    return resp;
}

std::string buildDisplayStateJson() {
    DisplayAlignState dst;
    bool present = loadDisplayState(dst);
    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"present\":" + jsonBool(present);
    resp += ",\"rotationDeg\":" + std::to_string(present ? dst.rotationDeg : 0u);
    resp += ",\"scaleMilli\":" + std::to_string(present ? dst.scaleMilli : kPianoDefaultScaleMilli);
    resp += ",\"autoRotateEnable\":" + jsonBool(present ? dst.autoRotateEnable : true);
    resp += ",\"rotationLocked\":" + jsonBool(present ? dst.rotationLocked : false);
    resp += "}";
    return resp;
}

std::string errJson(const std::string &code, const std::string &detail = "") {
    std::string r = "{\"ok\":false,\"error\":\"" + json_detail::escape(code) + "\"";
    if (!detail.empty()) r += ",\"detail\":\"" + json_detail::escape(detail) + "\"";
    r += "}";
    return r;
}

// The one reply that can carry the password. It wipes PASSWORD, and everything it writes stays in the returned string.
std::string credentialJson(const std::string &username, std::string &password, bool release) {
    std::string escaped = release ? json_detail::escape(password) : std::string();
    secureZeroString(password);
    std::string resp;
    resp.reserve(escaped.size() + 6u * username.size() + 64u);
    resp += "{\"ok\":true,\"username\":\"" + json_detail::escape(username) + "\"";
    if (release) {
        resp += ",\"password\":\"";
        resp += escaped;
        resp += "\"";
    }
    resp += "}";
    secureZeroString(escaped);
    return resp;
}

// The automatic login's password, for the first PIN or pattern of its own user (mayEnrollWithAutoLogin). The caller checks it against
// OpenDirectory like a typed one, and wipes it.
bool takeAutoLoginPassword(const PeerInfo &peer, const std::string &user, std::string &pass) {
    std::string autoUser;
    return getAutoLoginUser(autoUser) &&
           mayEnrollWithAutoLogin(peer.may, peer.isConsoleUser, accountName(peer.uid), user, autoUser, vaultNeverWritten()) &&
           readKcPasswordFile(pass);
}

std::string handleRequest(const std::string &req, const PeerInfo &peer) {
    std::string cmd;
    if (!json_detail::findJsonString(req, "cmd", cmd) &&
        !json_detail::findJsonString(req, "action", cmd) &&
        !json_detail::findJsonString(req, "op", cmd)) {
        return errJson("bad_request", "missing cmd");
    }

    const int64_t now = static_cast<int64_t>(std::time(nullptr));

    // Outside the lock: a verification holds it for as long as PBKDF2 and OpenDirectory take, and the files change by rename.
    if (cmd == "status" || cmd == "get_status") {
        return buildStatusJson();
    }

    if (cmd == "get_display_state") {
        return buildDisplayStateJson();
    }

    // The page's word, also outside the lock: VISIBLE says whether it asks for the system password, which wants a keyboard.
    if (cmd == "set_osk_visible" || cmd == "page_gone") {
        if (!peer.may.lockScreen && !peer.may.root) {
            return errJson("unauthorized");
        }
        bool visible = false, accepted = false;
        (void)json_detail::findJsonBool(req, "visible", visible);
        (void)json_detail::findJsonBool(req, "accepted", accepted);
        if (cmd == "page_gone") {
            gPage->gone();
        } else if (accepted) {
            gPage->accepted();
        } else if (gPage->stands(visible ? OSK_PAGE_PASSWORD : OSK_PAGE_PAD, peer.pid) && visible) {
            // piano-osk answers in milliseconds, if it is there.
            for (int i = 0; i < 25 && loginKeyboardMode() == OSK_MANUAL; ++i) usleep(20000);
        }
        const LoginKeyboard keyboard = loginKeyboard();
        return "{\"ok\":true,\"oskActive\":" + jsonBool(keyboard.active) +
               ",\"oskAvailable\":" + jsonBool(keyboard.available) +
               ",\"keyboardCoverAttached\":" + jsonBool(keyboard.hardware) + "}";
    }

    std::lock_guard<std::mutex> lock(gStateMutex);

    if (cmd == "ui_begin" || cmd == "ui_ok") {
        if (!peer.may.lockScreen) {
            return errJson("unauthorized");
        }
        const uint32_t unfinished = loadUiGuard();
        if (cmd == "ui_ok") {
            if (unfinished > 0u) (void)saveUiGuard(0u);
            return "{\"ok\":true}";
        }
        const bool tripped = uiGuardTripped(unfinished);
        (void)saveUiGuard(unfinished + 1u);
        if (tripped) {
            // After the answer: authd is in the middle of this very rule.
            std::thread(restoreStockLogin, "the unlock UI did not come up").detach();
        } else {
            (void)gPage->stands(OSK_PAGE_PAD, peer.pid);   // it comes up now; a page with another wish says so itself
        }
        return "{\"ok\":true,\"plainPrompt\":" + jsonBool(tripped) + "}";
    }

    if (cmd == "sync_display_state") {
        if (!peer.may.root && !peer.may.pianoMonitor && !peer.isConsoleUser) {
            return errJson("unauthorized");
        }
        DisplayAlignState prev;
        bool hadPrev = loadDisplayState(prev);
        DisplayAlignState next = hadPrev ? prev : DisplayAlignState{};

        uint64_t u64 = 0;
        bool b = false;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            next.rotationDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        if (json_detail::findJsonU64(req, "scaleMilli", u64)) {
            next.scaleMilli = clampDisplayScaleMilli(static_cast<uint32_t>(u64));
        }
        if (json_detail::findJsonBool(req, "autoRotateEnable", b)) {
            next.autoRotateEnable = b;
        }
        if (json_detail::findJsonBool(req, "rotationLocked", b)) {
            next.rotationLocked = b;
        }
        std::string builtinUuid;
        if (json_detail::findJsonString(req, "builtinDisplayUuid", builtinUuid) && !builtinUuid.empty()) {
            next.builtinDisplayUuid = builtinUuid;
        } else if (next.builtinDisplayUuid.empty()) {
            next.builtinDisplayUuid = resolveBuiltinDisplayUuidFromIORegistry();
        }
        next.hasSaved = true;

        if (!hadPrev || !displayAlignStatesEqual(prev, next)) {
            if (!saveDisplayState(next)) {
                return errJson("display_state_save_failed");
            }
        }
        bool wsChanged = false;
        (void)syncSystemWindowServerDisplayRotation(next.rotationDeg, next.scaleMilli, &wsChanged, next.builtinDisplayUuid);
        return buildDisplayStateJson();
    }

    if (cmd == "try_boot_autologin") {
        if (!peer.may.lockScreen) {
            return errJson("unauthorized");
        }
        const bool bootArgOn = isDevAutoLoginBootArgEnabled();
        const bool autoLoginOn = isAutoLoginEnabled();
        const bool markerDone = hasBootAutoLoginMarker();
        if (!shouldAllowColdBootAutoLogin(bootArgOn, autoLoginOn, markerDone, peer.may.lockScreen)) {
            const char *why = !bootArgOn ? "boot_arg_disabled"
                            : !autoLoginOn ? "autologin_disabled"
                            : "already_used_this_boot";
            return errJson(why);
        }
        std::string user;
        if (!getAutoLoginUser(user)) {
            return errJson("autologin_user_missing");
        }
        std::string plainPass;
        if (!readKcPasswordFile(plainPass)) {
            return errJson("kcpassword_missing");
        }
        if (!verifyMacOSPassword(user, plainPass)) {
            secureZeroString(plainPass);
            return errJson("kcpassword_mismatch");
        }
        // Once per boot: without the mark the next lock would open by itself.
        if (!markBootAutoLoginDone()) {
            secureZeroString(plainPass);
            return errJson("marker_failed");
        }
        LockoutState lst = currentLockout();
        recordSuccessfulAuth(lst, now);
        storeLockout(lst);
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] try_boot_autologin OK for user=%{public}s", user.c_str());
        gFace->consoleIs(user);

        return credentialJson(user, plainPass, true);
    }

    if (cmd == "verify_pin" || cmd == "verify_pattern") {
        std::string rawSecret;
        if (!json_detail::findJsonString(req, "secret", rawSecret) &&
            !json_detail::findJsonString(req, cmd == "verify_pin" ? "pin" : "pattern", rawSecret)) {
            return errJson("bad_request", "missing secret");
        }
        if (!mayTrySecret(peer.may)) {
            secureZeroString(rawSecret);
            os_log(OS_LOG_DEFAULT, "[piano-unlockd] %{public}s refused: uid=%u program=%{public}s",
                   cmd.c_str(), peer.uid, peer.program.c_str());
            return "{\"ok\":false,\"error\":\"helper_unrecognised\",\"forceNativePassword\":true}";
        }
        LockoutState lst = currentLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            secureZeroString(rawSecret);
            std::string r = "{\"ok\":false,\"error\":\"locked_out\"";
            r += ",\"failCount\":" + std::to_string(pre.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(pre.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(pre.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(pre.forceNativePassword) + "}";
            return r;
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"vault_corrupt\",\"forceNativePassword\":true}";
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"hw_uuid_missing\",\"forceNativePassword\":true}";
        }

        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify_pin") {
            if (!normalizePin(rawSecret, canonical)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pin_format");
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pattern_format");
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        secureZeroString(rawSecret);

        std::string plainPass;
        bool decOk = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);

        if (!decOk) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            storeLockout(lst);
            os_log(OS_LOG_DEFAULT, "[piano-unlockd] %{public}s failed (failCount=%u cooldown=%us forceNative=%d)",
                   cmd.c_str(), after.failCount, after.cooldownRemaining, (int)after.forceNativePassword);
            std::string r = "{\"ok\":false,\"error\":\"wrong_secret\"";
            r += ",\"failCount\":" + std::to_string(after.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(after.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(after.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(after.forceNativePassword) + "}";
            return r;
        }

        if (!verifyMacOSPassword(env.username, plainPass)) {
            secureZeroString(plainPass);
            gFace->passwordChanged();
            os_log(OS_LOG_DEFAULT, "[piano-unlockd] Vault decrypted OK but macOS password has changed");
            return "{\"ok\":false,\"error\":\"system_password_changed\",\"forceNativePassword\":true}";
        }

        recordSuccessfulAuth(lst, now);
        storeLockout(lst);
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] %{public}s OK for user=%{public}s", cmd.c_str(), env.username.c_str());

        // Someone is in now: a cold-boot login that was not used by this moment must not open a later lock.
        (void)markBootAutoLoginDone();
        gFace->secretAccepted(env.username, plainPass);
        // The password goes to the verified SecurityAgentHelper alone; root's ctl only learns that the secret is right.
        return credentialJson(env.username, plainPass, peer.may.lockScreen);
    }

    if (cmd == "verify_native") {
        if (!peer.may.lockScreen && !peer.may.root) {
            return errJson("unauthorized");
        }
        std::string user, pass;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass)) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        const PasswordCheck verdict = checkMacOSPassword(user, pass);
        if (verdict == PasswordCheck::Match) gFace->secretAccepted(user, pass);
        secureZeroString(pass);
        if (verdict == PasswordCheck::Unavailable) return errJson("verify_unavailable");
        if (verdict == PasswordCheck::Match) {
            (void)markBootAutoLoginDone();
            LockoutState lst = currentLockout();
            recordSuccessfulAuth(lst, now);
            storeLockout(lst);
            os_log(OS_LOG_DEFAULT, "[piano-unlockd] verify_native OK for user=%{public}s; lockout cleared", user.c_str());
            return "{\"ok\":true}";
        }
        return errJson("wrong_password");
    }

    if (cmd == "setup_pin" || cmd == "enroll_pin" || cmd == "set_pin" ||
        cmd == "setup_pattern" || cmd == "enroll_pattern" || cmd == "set_pattern") {
        const bool isPinCmd = (cmd == "setup_pin" || cmd == "enroll_pin" || cmd == "set_pin");
        std::string user, pass, secret;
        if (!json_detail::findJsonString(req, "username", user) || user.empty()) {
            user = defaultConsoleUsername();
        }
        const bool typed = json_detail::findJsonString(req, "password", pass);
        if (!json_detail::findJsonString(req, "secret", secret) &&
            !json_detail::findJsonString(req, isPinCmd ? "pin" : "pattern", secret)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("bad_request");
        }
        if (!typed && !takeAutoLoginPassword(peer, user, pass)) {
            secureZeroString(secret);
            return errJson("invalid_macos_password");   // the window asks for it
        }
        const bool passOk = verifyMacOSPassword(user, pass);
        const bool canEnroll = passOk && (peer.may.root || peer.may.pianoMonitor || peer.isConsoleUser);
        if (!canEnroll) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson(passOk ? "unauthorized" : "invalid_macos_password");
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("hw_uuid_missing");
        }

        uint64_t reqIters = kDefaultPbkdf2Iters;
        (void)json_detail::findJsonU64(req, "iterations", reqIters);
        if (reqIters == 0ULL) reqIters = kDefaultPbkdf2Iters;
        const uint32_t iters = static_cast<uint32_t>(reqIters);
        if (!validateEnrollIterations(iters)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("iterations_too_low");
        }

        VaultEnvelope env;
        if (!loadVault(env)) env = VaultEnvelope{};
        setVaultUser(env, user);

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("rng_failed");
        }

        bool encOk = false;
        if (isPinCmd) {
            std::string normPin;
            if (!normalizePin(secret, normPin)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pin_format");
            }
            encOk = encryptSlot(normPin, pass, user, hwUuid, "pin", salt, iv, iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(normPin.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(normPin);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(secret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pattern_format");
            }
            std::string canonical = patternToCanonicalString(normNodes);
            if (newPatternShowsFirst(env)) env.defaultMode = "pattern";
            encOk = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, iters, env.patternSlot);
            secureZeroString(canonical);
        }
        const bool publicPassword = pass == kPublicPassword;
        secureZeroString(pass);
        secureZeroString(secret);

        if (!encOk || !saveVault(env)) {
            return errJson("vault_save_failed");
        }
        gFace->vaultChanged();
        LockoutState lst = currentLockout();
        recordSuccessfulAuth(lst, now);
        storeLockout(lst);

        bool autoEnable = true;
        (void)json_detail::findJsonBool(req, "autoEnableAuthDb", autoEnable);
        if (autoEnable) {
            std::string err;
            if (!enableAuthDb(err)) {
                return errJson("enable_authdb_failed", err);
            }
        }
        watchPluginDir();
        (void)notify_post(kChangedNotifyName);
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] %{public}s saved for user=%{public}s (password typed=%d)", cmd.c_str(), user.c_str(), (int)typed);
        // Only to whoever had the right password or is logged in by it: that it is still the one the installer shows.
        std::string resp = buildStatusJson();
        resp.insert(resp.size() - 1u, ",\"publicPassword\":" + jsonBool(publicPassword));
        return resp;
    }

    if (cmd == "set_prefs") {
        if (!peer.may.root && !peer.may.lockScreen && !peer.may.pianoMonitor && !peer.isConsoleUser) {
            return errJson("unauthorized");
        }
        VaultEnvelope env;
        if (!loadVault(env)) {
            return errJson("vault_missing");
        }
        std::string dm, hand;
        bool hp = false;
        if (json_detail::findJsonString(req, "defaultMode", dm)) {
            if ((dm == "pin" && env.pinSlot.enabled) || (dm == "pattern" && env.patternSlot.enabled)) {
                env.defaultMode = dm;
            }
        }
        if (json_detail::findJsonString(req, "handedness", hand)) {
            if (hand == "center" || hand == "left" || hand == "right") {
                env.handedness = hand;
            }
        }
        if (json_detail::findJsonBool(req, "hidePattern", hp)) {
            env.hidePattern = hp;
        }
        if (!saveVault(env)) return errJson("vault_save_failed");
        (void)notify_post(kChangedNotifyName);
        return buildStatusJson();
    }

    if (cmd == "enable_authdb") {
        if (!peer.may.root) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) || user.empty()) {
                user = defaultConsoleUsername();
            }
            const bool hasPass = json_detail::findJsonString(req, "password", pass);
            const bool passOk = hasPass && verifyMacOSPassword(user, pass);
            secureZeroString(pass);
            const bool monitorToggle = !hasPass && peer.may.pianoMonitor && peer.isConsoleUser;
            if (!monitorToggle && !(passOk && (peer.may.pianoMonitor || peer.isConsoleUser))) {
                return errJson(passOk ? "unauthorized" : "invalid_macos_password");
            }
        }
        bool keepAuto = false;
        (void)json_detail::findJsonBool(req, "keepAutoLogin", keepAuto);
        std::string err;
        if (!enableAuthDb(err, keepAuto)) return errJson("enable_authdb_failed", err);
        watchPluginDir();
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] enable_authdb OK");
        return buildStatusJson();
    }

    if (cmd == "disable_authdb") {
        bool reAuto = false;
        (void)json_detail::findJsonBool(req, "reenableAutoLogin", reAuto);
        if (!peer.may.root && !peer.may.pianoMonitor && !peer.isConsoleUser) {
            return errJson("unauthorized");
        }
        bool passwordOk = false;
        std::string user;
        if (!peer.may.root) {
            if (!json_detail::findJsonString(req, "username", user) || user.empty()) {
                user = defaultConsoleUsername();
            }
            std::string pass;
            const bool hasPass = json_detail::findJsonString(req, "password", pass);
            passwordOk = hasPass && verifyMacOSPassword(user, pass);
            secureZeroString(pass);
            const bool safeFallbackToggle = !reAuto && !hasPass && peer.may.pianoMonitor && peer.isConsoleUser;
            if (!safeFallbackToggle && !passwordOk) {
                return errJson("invalid_macos_password");
            }
        }
        std::string err;
        if (!disableAuthDb(reAuto, err, user)) return errJson("disable_authdb_failed", err);
        gPage->gone();
        os_log(OS_LOG_DEFAULT, "[piano-unlockd] disable_authdb OK (autoLogin=%d)", (int)reAuto);
        return buildStatusJson();
    }

    if (cmd == "reset_lockout") {
        if (!peer.may.root) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) || user.empty()) {
                user = defaultConsoleUsername();
            }
            const bool passOk = json_detail::findJsonString(req, "password", pass) &&
                                verifyMacOSPassword(user, pass);
            secureZeroString(pass);
            if (!(passOk && (peer.may.pianoMonitor || peer.isConsoleUser))) {
                return errJson(passOk ? "unauthorized" : "invalid_macos_password");
            }
        }
        LockoutState lst;
        recordSuccessfulAuth(lst, now);
        storeLockout(lst);
        return buildStatusJson();
    }

    return errJson("unknown_cmd", cmd);
}

// Anyone on the Mac may connect. These many at a time are served; root and the login screen always are.
constexpr int kMaxClients = 32;
constexpr size_t kMaxRequest = 65536u;
std::atomic<int> gClients{0};

void handleClient(int cfd, PeerInfo peer) {
    std::string req;
    req.reserve(8192u);
    char buf[4096];
    const time_t deadline = time(nullptr) + 5;
    while (req.size() < kMaxRequest && time(nullptr) <= deadline) {
        const ssize_t n = read(cfd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        if (std::memchr(buf, '\n', static_cast<size_t>(n))) break;
    }
    secureZero(buf, sizeof(buf));

    const piano_face::Caller caller = {peer.may, peer.isConsoleUser, peer.isConsoleUser ? accountName(peer.uid) : ""};
    if (gFace->serve(cfd, req, caller)) {
        secureZeroString(req);
        close(cfd);
        --gClients;
        return;
    }

    std::string resp = handleRequest(req, peer);
    secureZeroString(req);

    size_t off = 0;
    while (off < resp.size()) {
        const ssize_t w = write(cfd, resp.data() + off, resp.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    if (off == resp.size()) (void)write(cfd, "\n", 1);
    secureZeroString(resp);
    close(cfd);
    --gClients;
}

} // namespace

int main(int argc, char **argv) {
    // The daemon takes no options. Anything else must not start a second one, which would take the first one's sockets.
    if (argc > 1) {
        const bool help = argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"));
        fprintf(help ? stdout : stderr, "usage: piano-unlockd\n"
                "The PIN and pattern login's daemon: launchd starts it as root. For the state and settings: piano-unlock-ctl.\n");
        return help ? 0 : 2;
    }
    if (getuid() != 0) {
        fprintf(stderr, "piano-unlockd must run as root\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    ensureBaseDir();
    gPage = new LoginPage;
    gFace = new piano_face::FaceService(faceHooks());
    (new piano_face::FaceWatch(*gFace))->start();
    {
        DisplayAlignState bootDst;
        if (loadDisplayState(bootDst)) {
            bool wsChanged = false;
            (void)syncSystemWindowServerDisplayRotation(bootDst.rotationDeg, bootDst.scaleMilli,
                                                        &wsChanged, bootDst.builtinDisplayUuid);
        }
    }
    publishUnlockNotifyState(isAuthDbEnabled());

    unlink(kSockPath);
    unlink(kCompatSockPath);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kSockPath, sizeof(addr.sun_path));
    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(sfd);
        return 1;
    }
    chmod(kSockPath, 0666);
    (void)symlink("piano-unlock.sock", kCompatSockPath);
    if (listen(sfd, SOMAXCONN) != 0) {
        perror("listen");
        close(sfd);
        unlink(kCompatSockPath);
        unlink(kSockPath);
        return 1;
    }

    os_log(OS_LOG_DEFAULT, "[piano-unlockd] Listening on %{public}s (+ compat %{public}s, pid=%d)",
           kSockPath, kCompatSockPath, getpid());

    watchPluginDir();
    std::thread(checkPluginAtStart).detach();

    while (gRunning) {
        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
                usleep(50000);
                continue;
            }
            break;
        }
        int one = 1;
        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        struct timeval tv = { 5, 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        const PeerInfo peer = inspectPeer(cfd);
        if (gClients.load() >= kMaxClients && !peer.may.root && !peer.may.lockScreen) {
            close(cfd);
            continue;
        }
        ++gClients;
        try {
            std::thread(handleClient, cfd, peer).detach();
        } catch (const std::system_error &) {
            --gClients;
            close(cfd);
        }
    }

    gFace->stop();   // the camera is off and the password wiped
    close(sfd);
    unlink(kCompatSockPath);
    unlink(kSockPath);
    return 0;
}
