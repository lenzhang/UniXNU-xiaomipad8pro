# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The software key state of made-up local accounts, from creation to a restart, through the real driver and board file code.

New account, lock and lock delay, authorized password and delay changes, logout, restart in a new process, a save cut at every byte,
two accounts and two connections, damaged records, the error codes secd acts on, and the password checks of the sign-in dialogs. The account records are built here with plistlib
and hashlib, independently of the driver. Built plain, with ASan/UBSan and with TSan. --mutants also builds broken copies of the
driver and fails if one passes. Every account, password and file here is made up; nothing of this computer is read.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # python3 -I
from host_build import PLAIN, SANITIZED, THREADS, check, shims, survives

PHASES = ("first", "restart", "interrupted", "isolation", "records", "answers", "verify", "finger")


# (name, file, text, replacement)
MUTANTS = [
    ("any password unlocks", "NativeKeyStoreEvents.cpp", "if (record.matches(password.bytes(), password.length())) {", "if (record.found) {"),
    ("unlock without an entitlement", "NativeKeyStoreEvents.cpp", "IOReturn unlockDevice(IOExternalMethodArguments *args) {\n        if (!may(kCapDevice))",
     "IOReturn unlockDevice(IOExternalMethodArguments *args) {\n        if (false)"),
    ("keys without an entitlement", "NativeKeyStoreEvents.cpp", "may(kCapKeys) ? keyOwner(args->scalarInput[0], uid) : kIOReturnNotPermitted;", "keyOwner(args->scalarInput[0], uid);"),
    ("another account's bag", "NativeKeyStoreEvents.cpp", "!handleUser(handle, uid) || uid != fUid", "!handleUser(handle, uid)"),
    ("closed bag reported undecryptable", "NativeKeyStoreEvents.cpp", "return fUsers->open(uid) ? kIOReturnSuccess : kIOReturnNotPermitted;",
     "return fUsers->open(uid) ? kIOReturnSuccess : kAksError;"),
    ("missing identity reported undecryptable", "NativeKeyStoreEvents.cpp", "if (!key.ok) return kIOReturnNotReady;\n    const uint8_t *blob", "if (!key.ok) return kAksError;\n    const uint8_t *blob"),
    ("a context counts as a password", "NativeKeyStoreEvents.cpp", "if (count == 4 && args->scalarInput[3]) return unlockWithFinger(uid ? uid : fUsers->console(), args);", ""),
    ("any context with a match", "NativeKeyStoreEvents.cpp", "return fUsers->unlock(uid, true);", "return fUsers->unlock(uid);"),
    ("a context without a match", "NativeKeyStoreEvents.cpp", " || !acmHasCredential(context.bytes(), kAcmBiometryMatched))", ")"),
    ("a finger before the password", "KeyStoreUsers.h", "const bool allowed = n && n->unlockedSinceBoot && n->fingerMisses < kFingerMisses;", "const bool allowed = n && n->fingerMisses < kFingerMisses;"),
    ("no end to wrong fingers", "KeyStoreUsers.h", "const bool allowed = n && n->unlockedSinceBoot && n->fingerMisses < kFingerMisses;", "const bool allowed = n && n->unlockedSinceBoot;"),
    ("a match stays good", "KeyStoreUsers.h", "n->fingerGrant && now < n->fingerGrant", "n->fingerGrant"),
    ("a match outlives the lock", "KeyStoreUsers.h", "if (delay < never) n->fingerGrant = 0;", ""),
    ("a match outlives a lock with a delay", "KeyStoreUsers.h", "if (delay < never) n->fingerGrant = 0;", "if (delay == 0) n->fingerGrant = 0;"),
    ("a match outlives the logout", "KeyStoreUsers.h", "n->deadline = n->fingerGrant = 0;", "n->deadline = 0;"),
    ("a match outlives the closed bag", "KeyStoreUsers.h", "{ n->open = false; n->fingerGrant = 0; }", "n->open = false;"),
    ("a lock between the check and the unlock", "KeyStoreUsers.h", "if (n && allowed) changed", "IOLockUnlock(fLock);\n        IOLockLock(fLock);\n        if (n && allowed) changed"),
    ("a lock between the match and the unlock", "KeyStoreUsers.h", "changed = opened(n, first);\n", "IOLockUnlock(fLock);\n                IOLockLock(fLock);\n                changed = opened(n, first);\n"),
    ("any match is the screen's", "KeyStoreUsers.h", "if (screen) {", "if (true) {"),
    ("change with any password", "NativeKeyStoreEvents.cpp", "&& !record.matches(before.bytes(), before.length())", "&& false"),
    ("delay change by any client", "NativeKeyStoreEvents.cpp", ": !may(kCapConfig) && !(change.hasContext && callerIsPlatformBinary()))", ": false)"),
    ("a context from any program", "NativeKeyStoreEvents.cpp", "return process && csproc_get_platform_binary(process);", "return process;"),
    ("an empty context counts", "KeyStoreDer.h", "if (item.content.length) change.hasContext = true;", "change.hasContext = true;"),
    ("a load reopens", "KeyStoreUsers.h", "{ n->registered = true; staging.uid = uid; }", "{ n->registered = n->open = true; staging.uid = uid; }"),
    ("a load closes an open account", "KeyStoreUsers.h", "{ n->registered = true; staging.uid = uid; }", "{ n->registered = true; n->open = staging.open; staging.uid = uid; }"),
    ("logout leaves the keys open", "KeyStoreUsers.h", "n->registered = n->open = false;", "n->registered = false;"),
    ("bag tag unchecked", "KeyStoreUsers.h", "&& equalBytes(expected, bag, sizeof expected)", "&& equalBytes(expected, bag, 8)"),
    ("sleep does not count", "KeyStoreUsers.h", "const bool changed = settle(mach_continuous_time(), next);\n        if (const Node", "const bool changed = settle(mach_absolute_time(), next);\n        if (const Node"),
    ("a lock request restarts the delay", "KeyStoreUsers.h", "else if (!n->locked && !n->deadline && delay < never)", "else if (!n->locked && delay < never)"),
    ("the current slot is overwritten", "KeyStoreConfig.h", "at == 0 ? kConfigSlotBytes : 0", "at == 1 ? kConfigSlotBytes : 0"),
    ("slot digest unchecked", "KeyStoreConfig.h", "return equalBytes(expected, in, sizeof expected);", "return equalBytes(expected, in, 32);"),
    ("save reported without a sync", "PianoKeyStore.cpp", "copy, n, ctx) && !VNOP_FSYNC(vp, kSyncWait, ctx)", "copy, n, ctx)"),
    ("short write reported saved", "PianoKeyStore.cpp", "&left, vfs_context_proc(ctx)) && !left;", "&left, vfs_context_proc(ctx));"),
    ("a foreign file is believed", "PianoKeyStore.cpp", "|| va.va_uid != 0 || (va.va_mode & denied)", ""),
    ("any password is the Mac's", "NativeKeyStoreEvents.cpp", "if (!record.matches(request.password.data, request.password.length)) return kAksAuthError;", ""),
    ("anyone asks about any account", "NativeKeyStoreEvents.cpp", "if (!may(kCapVerify | kCapDevice) && (!uid || uid != fUid)) return kIOReturnNotPermitted;", ""),
    ("a verifier may unlock", "NativeKeyStoreEvents.cpp", '{"com.apple.keystore.device.verify", nullptr, false, kCapVerify}',
     '{"com.apple.keystore.device.verify", nullptr, false, kCapVerify | kCapDevice}'),
    ("a memento is ignored", "NativeKeyStoreEvents.cpp", "if (args->scalarInput[1]) return kAksNotFound;", ""),
    ("no credential for the dialog", "NativeKeyStoreEvents.cpp", "if (!request.context.length) return kIOReturnSuccess;", "return kIOReturnSuccess;"),
    ("an item beyond the request", "KeyStoreVerify.h", "if (length > n - at) return false;", ""),
    ("any number of items", "KeyStoreVerify.h", "if (n < 4 || getLe32(in) != count) return false;", "if (n < 4) return false;"),
    ("an over-long password", "KeyStoreVerify.h", "password.length > kMaxSecretBytes ? kIOReturnBadArgument : kIOReturnSuccess", "kIOReturnSuccess"),
    ("any length is a context", "KeyStoreVerify.h", "if (context.length && context.length != kAcmHandleBytes) return kIOReturnBadArgument;", ""),
    ("the handle is the password", "KeyStoreVerify.h", "if (!passwordIsContext) return", "if (true) return"),
    ("only extractable passwords", "KeyStoreAcm.h", "kAcmPasswordData[] = {7, 5};", "kAcmPasswordData[] = {7};"),
    ("an unreadable context is an empty password", "KeyStoreAcm.h", "if (rc != kIOReturnSuccess) return rc;\n        length = n;", "if (rc != kIOReturnSuccess) return kIOReturnSuccess;\n        length = n;"),
    ("a password stays in freed memory", "KeyStoreCall.h", "if (fBytes) { wipe(fBytes, fLength); IOFreeData", "if (fBytes) { IOFreeData"),
    ("the first of two records wins", "PianoKeyStore.cpp", "return ok && matches == 1;", "return ok && matches;"),
]


def main():
    with tempfile.TemporaryDirectory() as temporary, ThreadPoolExecutor(4) as jobs:
        work = Path(temporary)
        shims(work)
        checks = [jobs.submit(check, work, ["lifecycle.cpp"], *each) for each in
                  (("plain", PLAIN, PHASES), ("sanitized", SANITIZED, PHASES), ("threads", THREADS, ("threads",)))]
        for each in checks:
            each.result()
        print(f"PASS: {len(PHASES)} lifecycle phases (plain and ASan/UBSan) and two accounts at once (TSan)", flush=True)
        if "--mutants" not in sys.argv[1:]:
            return
        results = [jobs.submit(survives, work, ["lifecycle.cpp"], PHASES, number, *mutant) for number, mutant in enumerate(MUTANTS)]
        survivors = [mutant[0] for mutant, result in zip(MUTANTS, results) if result.result()]
        assert not survivors, f"mutants survived: {survivors}"
        print(f"PASS: {len(MUTANTS)} of {len(MUTANTS)} mutants killed")


main()
