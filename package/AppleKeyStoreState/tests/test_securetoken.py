# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""SecureTokens of two made-up accounts through the real driver (securetoken.cpp): enabling, the second account, a password change, a
restart in a new process, an interrupted migration, deletion, who may ask, unsupported ownership calls, the credentials the credential
manager gets, and damaged records. One verifier and token are written here with hashlib, independently of the driver. Built plain,
with ASan/UBSan and with TSan. --mutants also builds broken copies of the driver and fails if one passes.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import hmac
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # python3 -I
from host_build import PLAIN, SANITIZED, THREADS, check, shims, survives

PHASES = ("enable", "restart", "migration", "states", "denied", "credentials", "damage")


def records():
    """A verifier and its token as KeyStoreFileVault.h describes them, for the fixture's identity 1..8."""
    device = hashlib.sha256(b"UniXNU AppleKeyStore v1" + bytes(range(1, 9))).digest()

    def mac(key, *parts):
        return hmac.new(key, b"".join(parts), "sha256").digest()

    def seal(kind, magic, identity, key_id, salt, key, domain, secret):
        blob = magic + struct.pack("<3I", kind, 0, 1) + identity + key_id + salt
        blob += bytes(a ^ b for a, b in zip(secret, mac(key, b"FV-XOR", salt)))
        blob += mac(key, domain, blob)[:16]
        return blob + mac(device, b"FV-DMAC", blob)[:16]
    kek, user, token, salt = b"k" * 32, b"python's user id", b"python's tokenid", bytes(range(16))
    password_key = hashlib.pbkdf2_hmac("sha512", b"written by hashlib", mac(device, b"FV-SALT", user, salt), 100000, 32)
    token_key = mac(device, b"FV-BIND", kek, token, b"i" * 16)
    return {"python.verifier": seal(2, b"EFV1", user, b"v" * 16, salt, password_key, b"FV-VTAG", kek),
            "python.token": seal(1, b"EFT1", token, b"i" * 16, salt, token_key, b"FV-BTAG", b"n" * 32)}


FV, DRIVER, ACM = "KeyStoreFileVault.h", "NativeKeyStoreEvents.cpp", "KeyStoreAcm.h"
MUTANTS = [
    ("any password opens a verifier", FV, "if (!equalBytes(tag, blob.data + kFvTagAt, sizeof tag)) return kAksAuthError;", ""),
    ("any verifier opens a token", FV, "if (!equalBytes(tag, blob.data + kFvTagAt, sizeof tag)) return refused;", ""),
    ("the device tag is not checked", FV, "return equalBytes(tag, blob.data + kFvDeviceTagAt, sizeof tag);", "return true;"),
    ("a kind passes for the other", FV, "|| (type && kind != type) ", ""),
    ("an unbound token verifies", FV, "if (getLe32(blob.data + 8) != (kek ? 0 : kFvUnbound)) return refused;", "if (kek && getLe32(blob.data + 8)) return kIOReturnSuccess;"),
    ("no entitlement needed", DRIVER, "if (!may(kCapFileVault)) return kIOReturnNotPermitted;", ""),
    ("anyone names the console", DRIVER, "fvVerify(args, may(kCapConsoleDomain))", "fvVerify(args, true)"),
    ("the console without an administrator", DRIVER, '{"com.apple.keystore.domain.select", nullptr, true,', '{"com.apple.keystore.domain.select", nullptr, false,'),
    ("ownership reported granted", FV, "kFvOpOwnersExist) return kAksUnsupported;", "kFvOpOwnersExist) return kIOReturnSuccess;"),
    ("an unknown operation succeeds", FV, "if (operation != kFvOpBind) return kAksError;", "if (operation != kFvOpBind) return kIOReturnSuccess;"),
    ("a silent unbound token", FV, " || (!bound && request.item[1].length)", ""),
    ("credentials before the token is checked", FV, "if (rc == kIOReturnSuccess && context.length)", "if (context.length)"),
    ("a refused credential is success", ACM, "return rc == kIOReturnSuccess ? kIOReturnSuccess : kAksError;", "(void)rc; return kIOReturnSuccess;"),
    ("the credential manager leaks", ACM, "~AcmService() { if (fService) fService->release(); }", "~AcmService() {}"),
    ("the input stays wired", "KeyStoreCall.h", "in->complete(kIODirectionOut);", ""),
    ("a short input is accepted", "KeyStoreCall.h", "return got == fLength ? kIOReturnSuccess : kIOReturnIOError;", "(void)got; return kIOReturnSuccess;"),
    ("cheap verifiers", FV, "kFvIterations = 100000;", "kFvIterations = 1000;"),
    ("no owner", FV, "kFvStateOwner = 1u << 12;", "kFvStateOwner = 0;"),
    ("a rewrap makes a new key", FV, "fvMakeVerifier(request.device.bytes, request.item[3].data, request.item[4], kek.bytes, blob);",
     "read_random(kek.bytes, 32); fvMakeVerifier(request.device.bytes, request.item[3].data, request.item[4], kek.bytes, blob);"),
]


def main():
    extra = records()
    with tempfile.TemporaryDirectory() as temporary, ThreadPoolExecutor(4) as jobs:
        work = Path(temporary)
        shims(work)
        checks = [jobs.submit(check, work, ["securetoken.cpp"], *each, extra) for each in
                  (("plain", PLAIN, PHASES), ("sanitized", SANITIZED, PHASES), ("threads", THREADS, ("threads",)))]
        for each in checks:
            each.result()
        print(f"PASS: {len(PHASES)} SecureToken phases (plain and ASan/UBSan) and four callers at once (TSan)", flush=True)
        if "--mutants" not in sys.argv[1:]:
            return
        results = [jobs.submit(survives, work, ["securetoken.cpp"], PHASES, number, *mutant, extra) for number, mutant in enumerate(MUTANTS)]
        survivors = [mutant[0] for mutant, result in zip(MUTANTS, results) if result.result()]
        assert not survivors, f"mutants survived: {survivors}"
        print(f"PASS: {len(MUTANTS)} of {len(MUTANTS)} mutants killed")


main()
