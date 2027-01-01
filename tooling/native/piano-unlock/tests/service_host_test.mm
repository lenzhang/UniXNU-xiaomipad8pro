// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// The service's own request handler (piano-unlockd.mm, included below) on this Mac: who may set the first PIN or pattern without typing
// the Mac password (W-536), and what a changed Mac password does to a stored one. Only the system's answers are played: the accounts,
// the automatic login, its password file, OpenDirectory, the vault's file and the login rule. Every log line and every reply is searched
// for the password and the secret.

#include "PianoUnlockSystem.h"
#include "PianoUnlockPage.h"
#include "Face/FaceWatch.h"

#include <functional>
#include <iostream>
#include <sstream>

namespace played {

using piano_unlock::VaultEnvelope;

struct System {
    std::string macPassword = "p\"a\\ss 密码 7";        // what OpenDirectory takes for "leo"
    bool autoLogin = true;
    std::string autoLoginUser = "leo";
    bool kcThere = true;
    std::string kcContent = "p\"a\\ss 密码 7";
    bool vaultWritten = false, vaultReadable = true, ruleOn = false, pluginLoads = true;
    VaultEnvelope vault;
    int judged = 0;                                     // how often OpenDirectory was asked
};
System sys;
std::string log;

template <class T> void say(const T &v) { std::ostringstream o; o << v << '\n'; log += o.str(); }
template <class... A> void logged(const char *format, const A &...args) { say(format); (say(args), ...); }

bool getAutoLoginUser(std::string &user) {
    user = sys.autoLogin ? sys.autoLoginUser : "";
    return sys.autoLogin;
}
bool isAutoLoginEnabled() { return sys.autoLogin; }
// The real file's bytes through the real decoder.
bool readKcPasswordFile(std::string &out) {
    static const uint8_t key[11] = {0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F};
    if (!sys.kcThere) return false;
    std::string raw = sys.kcContent + '\0';
    raw.resize((raw.size() + 11u) / 12u * 12u, '\0');
    for (size_t i = 0; i < raw.size(); ++i) raw[i] = static_cast<char>(static_cast<uint8_t>(raw[i]) ^ key[i % sizeof(key)]);
    return piano_unlock::decodeKcPassword(reinterpret_cast<const uint8_t *>(raw.data()), raw.size(), out);
}
piano_unlock_sys::PasswordCheck checkMacOSPassword(const std::string &user, const std::string &password) {
    ++sys.judged;
    return user == "leo" && password == sys.macPassword ? piano_unlock_sys::PasswordCheck::Match : piano_unlock_sys::PasswordCheck::Mismatch;
}
bool verifyMacOSPassword(const std::string &user, const std::string &password) {
    return played::checkMacOSPassword(user, password) == piano_unlock_sys::PasswordCheck::Match;
}
bool vaultNeverWritten() { return !sys.vaultWritten; }
bool loadVault(VaultEnvelope &out) {
    if (!sys.vaultWritten || !sys.vaultReadable) return false;
    return piano_unlock::parseVaultJson(piano_unlock::serializeVaultJson(sys.vault), out);
}
bool saveVault(const VaultEnvelope &v) { sys.vault = v; return sys.vaultWritten = sys.vaultReadable = true; }
piano_unlock::LockoutState lockout;
piano_unlock::LockoutState loadLockout() { return lockout; }
bool saveLockout(const piano_unlock::LockoutState &s) { lockout = s; return true; }
bool isAuthDbEnabled() { return sys.ruleOn; }
bool enableAuthDb(std::string &why, bool keepAutoLogin = false) {
    if (!sys.pluginLoads) { why = "does not load"; return false; }
    if (!keepAutoLogin) sys.autoLogin = false;
    return sys.ruleOn = true;
}
bool disableAuthDb(bool, std::string &, const std::string & = "") { sys.ruleOn = false; return true; }
bool markBootAutoLoginDone() { return true; }
std::string getHardwareUuid() { return "00000000-HOST"; }
int getpwuid_r(uid_t uid, struct passwd *pw, char *, size_t, struct passwd **found) {
    static char leo[] = "leo", other[] = "other";
    pw->pw_name = uid == 501 ? leo : other;
    *found = uid == 501 || uid == 502 ? pw : nullptr;
    return 0;
}
int access(const char *, int) { return sys.vaultWritten ? 0 : -1; }
uint32_t notify_post(const char *) { return 0; }

} // namespace played

#undef os_log
#undef os_log_error
#define os_log(where, ...) played::logged(__VA_ARGS__)
#define os_log_error(where, ...) played::logged(__VA_ARGS__)
#define getAutoLoginUser played::getAutoLoginUser
#define isAutoLoginEnabled played::isAutoLoginEnabled
#define readKcPasswordFile played::readKcPasswordFile
#define checkMacOSPassword played::checkMacOSPassword
#define verifyMacOSPassword played::verifyMacOSPassword
#define vaultNeverWritten played::vaultNeverWritten
#define loadVault played::loadVault
#define saveVault played::saveVault
#define loadLockout played::loadLockout
#define saveLockout played::saveLockout
#define isAuthDbEnabled played::isAuthDbEnabled
#define enableAuthDb played::enableAuthDb
#define disableAuthDb played::disableAuthDb
#define markBootAutoLoginDone played::markBootAutoLoginDone
#define getHardwareUuid played::getHardwareUuid
#define access played::access
#define notify_post played::notify_post
#define getpwuid_r played::getpwuid_r
#define main unlockd_main
#include "../piano-unlockd.mm"
#undef main

static int gChecks = 0;
#define CHECK(ok, ...) do { ++gChecks; if (!(ok)) { std::cerr << "FAIL line " << __LINE__ << ": " << __VA_ARGS__ << "\n"; return 1; } } while (0)

static const std::string kPattern = "0-1-2-5-8", kMonitor = kMonitorProgram;
static std::string gReplies;

static PeerInfo peer(uid_t uid = 501, const std::string &program = kMonitor, bool console = true) {
    PeerInfo p;
    p.pid = getpid();
    p.uid = uid;
    p.program = program;
    p.isConsoleUser = console;
    p.may = peerRights(uid, program);
    return p;
}

// Without a password unless one is given.
static std::string setup(const PeerInfo &from, const std::string &user = "leo", const char *password = nullptr,
                         const std::string &cmd = "setup_pattern", const std::string &secret = kPattern) {
    std::string req = "{\"cmd\":\"" + cmd + "\",\"username\":\"" + user + "\",\"secret\":\"" + secret + "\"";
    if (password) req += ",\"password\":\"" + json_detail::escape(password) + "\"";
    const std::string resp = handleRequest(req + "}", from);
    gReplies += resp + "\n";
    return resp;
}
static bool ok(const std::string &resp) { bool yes = false; return json_detail::findJsonBool(resp, "ok", yes) && yes; }
static std::string error(const std::string &resp) { std::string e; (void)json_detail::findJsonString(resp, "error", e); return e; }
static bool flag(const std::string &resp, const char *key) { bool yes = false; (void)json_detail::findJsonBool(resp, key, yes); return yes; }
static void fresh() { played::sys = played::System{}; played::lockout = LockoutState{}; }
static bool untouched() { return !played::sys.vaultWritten && !played::sys.ruleOn && played::sys.autoLogin; }

int main() {
    using played::sys;
    gPage = new LoginPage("com.unixnu.piano.unlock.page.host-test");
    gFace = new piano_face::FaceService(faceHooks());
    const std::string secretPassword = sys.macPassword;

    // The tablet as installed: a pattern, no password typed. The lock screen is ours, shows the pattern first, and the automatic login is over.
    fresh();
    std::string r = setup(peer());
    CHECK(ok(r) && sys.vaultWritten && sys.ruleOn && !sys.autoLogin, r);
    CHECK(sys.vault.defaultMode == "pattern" && sys.vault.username == "leo" && !flag(r, "autoLoginEnabled") && flag(r, "patternEnabled"), r);
    CHECK(!flag(r, "publicPassword") && r.find("publicPassword") != std::string::npos, r);
    std::string stored;
    CHECK(decryptSlot(sys.vault.patternSlot, kPattern, "leo", "00000000-HOST", sys.vault.version, "pattern", stored) && stored == secretPassword,
          "the vault holds the Mac password");
    // The lock page opens it, and no one else learns the password
    const PeerInfo page = peer(92, "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/XPCServices/"
                                   "SecurityAgentHelper-arm64.xpc/Contents/MacOS/SecurityAgentHelper-arm64", false);
    const std::string draw = "{\"cmd\":\"verify_pattern\",\"secret\":\"" + kPattern + "\"}";
    std::string given;
    CHECK(json_detail::findJsonString(handleRequest(draw, page), "password", given) && given == secretPassword, "the pattern unlocks");
    // From now on a second one needs the password, also with the automatic login back
    sys.autoLogin = true;
    CHECK(error(setup(peer(), "leo", nullptr, "setup_pin", "2580")) == "invalid_macos_password" && !sys.vault.pinSlot.enabled, "a secret is set already");
    CHECK(ok(setup(peer(), "leo", secretPassword.c_str(), "setup_pin", "2580")) && sys.vault.pinSlot.enabled, "typed: as before");

    // A PIN instead
    fresh();
    r = setup(peer(), "leo", nullptr, "setup_pin", "2580");
    CHECK(ok(r) && sys.vault.defaultMode == "pin" && sys.vault.pinSlot.enabled && !sys.vault.patternSlot.enabled && !sys.autoLogin, r);

    // Each thing that is missing, alone: nothing changes, and the window asks for the password. OpenDirectory is asked only about the last three.
    struct Case { const char *what; std::function<void()> change; PeerInfo from; std::string user; int judged; };
    const Case cases[] = {
        {"automatic login off", [] { sys.autoLogin = false; }, peer(), "leo", 0},
        {"automatic login of another user", [] { sys.autoLoginUser = "other"; }, peer(), "leo", 0},
        {"another user asks, for the automatic login's", [] {}, peer(502), "leo", 0},
        {"another user asks, for itself", [] {}, peer(502), "other", 0},
        {"this user asks for another one", [] { sys.autoLoginUser = "other"; }, peer(), "other", 0},
        {"not at the screen", [] {}, peer(501, kMonitor, false), "leo", 0},
        {"another program of this user", [] {}, peer(501, "/tmp/PianoMonitor.app/Contents/MacOS/PianoMonitor"), "leo", 0},
        {"a program without a name", [] {}, peer(501, ""), "leo", 0},
        {"root types it", [] {}, peer(0, "/usr/local/bin/piano-unlock-ctl", false), "leo", 0},
        {"a vault that cannot be read", [] { sys.vaultWritten = true; sys.vaultReadable = false; }, peer(), "leo", 0},
        {"no password file", [] { sys.kcThere = false; }, peer(), "leo", 0},
        {"an empty password file", [] { sys.kcContent = ""; }, peer(), "leo", 0},
        {"an old password in the file", [] { sys.kcContent = "before"; }, peer(), "leo", 1},
        {"rubbish in the file", [] { sys.kcContent = "\xff\xfe\x01"; }, peer(), "leo", 1},
        {"the password was changed since", [] { sys.macPassword = "after"; }, peer(), "leo", 1},
    };
    for (const Case &c : cases) {
        fresh();
        c.change();
        const played::System before = sys;
        r = setup(c.from, c.user);
        CHECK(error(r) == "invalid_macos_password", c.what << ": " << r);
        CHECK(sys.vaultWritten == before.vaultWritten && !sys.ruleOn && sys.autoLogin == before.autoLogin && sys.judged == c.judged, c.what << " changed something");
    }

    // Another way to send none, or a wrong one, is not "none": the automatic login's is not taken instead
    fresh();
    CHECK(error(setup(peer(), "leo", "")) == "invalid_macos_password" && untouched(), "an empty password");
    CHECK(error(setup(peer(), "leo", "wrong")) == "invalid_macos_password" && untouched(), "a wrong password");
    CHECK(error(handleRequest("{\"cmd\":\"setup_pattern\",\"username\":\"leo\"}", peer())) == "bad_request" && untouched(), "no pattern");
    CHECK(error(setup(peer(), "leo", nullptr, "setup_pattern", "0-1-2")) == "invalid_pattern_format" && untouched(), "three dots");
    // The other commands never take it
    for (const char *cmd : {"reset_lockout", "disable_authdb"}) {
        CHECK(error(handleRequest(std::string("{\"cmd\":\"") + cmd + "\",\"username\":\"leo\",\"reenableAutoLogin\":true}", peer())) == "invalid_macos_password", cmd);
    }
    // The login plug-in does not load: said, the tablet still logs in by itself
    sys.pluginLoads = false;
    CHECK(error(setup(peer())) == "enable_authdb_failed" && !sys.ruleOn && sys.autoLogin, "no plug-in");

    // The password the installer shows is named to whoever set the lock with it, and in no status
    fresh();
    sys.macPassword = sys.kcContent = kPublicPassword;
    r = setup(peer());
    CHECK(ok(r) && flag(r, "publicPassword"), r);
    CHECK(handleRequest("{\"cmd\":\"status\"}", peer(502, "")).find("publicPassword") == std::string::npos, "a status tells nobody");

    // The Mac password is changed later in System Settings: the right pattern says so, counts as no wrong try, and hands out nothing; the
    // new password gets in and the pattern works again once it was set again.
    fresh();
    CHECK(ok(setup(peer())), "set");
    sys.macPassword = "a new one";
    for (int i = 0; i < 12; ++i) {
        r = handleRequest(draw, page);
        gReplies += r + "\n";
        CHECK(error(r) == "system_password_changed" && flag(r, "forceNativePassword"), r);
    }
    CHECK(played::lockout.failCount == 0 && !played::lockout.forceNativePassword, "no lock-out");
    CHECK(ok(handleRequest("{\"cmd\":\"verify_native\",\"username\":\"leo\",\"password\":\"a new one\"}", page)), "the new password logs in");
    CHECK(error(setup(peer())) == "invalid_macos_password", "set again: the password is asked");
    CHECK(ok(setup(peer(), "leo", "a new one")) && ok(handleRequest(draw, page)), "and the pattern opens the tablet again");

    // Neither a log line nor a reply to anyone but the lock page had the password or the pattern
    CHECK(played::log.find("saved for user") != std::string::npos, "the log was caught");
    for (const std::string &text : {played::log, gReplies}) {
        for (const std::string &no : {secretPassword, json_detail::escape(secretPassword), std::string("密码 7"), std::string("a new one"), kPattern, std::string("2580")}) {
            CHECK(text.find(no) == std::string::npos, "a secret in: " << text);
        }
    }
    std::cout << "PASS: service_host_test (" << gChecks << " checks: the first pattern or PIN without a typed password, " << std::size(cases)
              << " refused cases, a changed Mac password, nothing in a log or a reply)\n";
    return 0;
}
