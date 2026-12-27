# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Reference keys of two made-up accounts through the real driver, board file code and the system's corecrypto (refkeys.cpp): every kind
from creation to deletion, whose key it is, a locked account, a restart in a new process, a copied key on another installation, the
installation secret's making cut at every byte, damaged keys, and everything only a Secure Enclave could do. Signatures and shared
secrets are checked by Security.framework (peer.cpp). Built plain, with ASan/UBSan and with TSan. --mutants also builds broken copies of
the driver and fails if one passes. Nothing is read from or written to this computer's keychain.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # python3 -I
from host_build import PLAIN, SANITIZED, THREADS, check, peer, shims, survives

PHASES = ("lifecycle", "owners", "restart", "interrupted", "refused", "damage")

KEY, DRIVER, BOARD = "KeyStoreRefKey.h", "NativeKeyStoreEvents.cpp", "PianoKeyStore.cpp"
MUTANTS = [
    ("the tag is not checked", KEY, "if (!equalBytes(tag, body + kind.bytes(), sizeof tag)) return kAksError;", ""),
    ("the external data is not covered", KEY, "{externalLength, 4}, key.external, wrapped};", "{externalLength, 4}, {}, wrapped};"),
    ("the owner is not covered", KEY, "putLe32(head + 4, uid);\n    putLe64(head + 8, (uint64_t)key.keyClass);", "putLe64(head + 8, 0);"),
    ("a key without the installation's secret", KEY, "hmacSha256(secret.bytes, &bagKey, 1, base.bytes);", "memcpy(base.bytes, bagKey.data, 32);"),
    ("a missing secret reported as damage", KEY, "!owner.secret->copy(secret.bytes)) return kIOReturnNotReady;", "!owner.secret->copy(secret.bytes)) return kAksError;"),
    ("no entitlement needed", DRIVER, "if (!may(kCapRefKeys)) return kIOReturnNotPermitted;", ""),
    ("the system's bag for everyone", DRIVER, "if (handle == kAnyCallerDeviceHandle) return may(kCapKeys) ? kIOReturnSuccess : kIOReturnNotPermitted;", "if (handle == kAnyCallerDeviceHandle) return kIOReturnSuccess;"),
    ("a closed account's keys", DRIVER, "return fUsers->open(uid) ? kIOReturnSuccess : kIOReturnNotPermitted;\n    }\n    IOReturn refKey", "return kIOReturnSuccess;\n    }\n    IOReturn refKey"),
    ("an attestation succeeds", KEY, "!decapsulates && !reclasses) return kAksUnsupported;", "!decapsulates && !reclasses) return kIOReturnSuccess;"),
    ("the attested kind is P-256", KEY, "case 4: case 5: kind", "case 4: case 5: case 6: kind"),
    ("anonymous attestation accepted", KEY, "kRefAnonymousAttestation = 0x40;", "kRefAnonymousAttestation = 0;"),
    ("a constraint is dropped", KEY, "if (!refUnconstrained(external.whole)) return kAksUnsupported;", ""),
    ("a switched-off operation counts as allowed", KEY, " || !item.content.data[0]) return false;", ") return false;"),
    ("an unknown name passes", KEY, "else return kIOReturnBadArgument;\n    }\n    if (at != blob.length", "else continue;\n    }\n    if (at != blob.length"),
    ("reclass without a check", KEY, "return rc == kIOReturnSuccess ? refWriteKey(args, owner, kind, key) : rc;", "(void)rc; return refWriteKey(args, owner, kind, key);"),
    ("the secret is given out before it is kept", BOARD, "ok = ok && !VNOP_FSYNC(vp, kSyncWait, ctx);   // also", "VNOP_FSYNC(vp, kSyncWait, ctx);   // also"),
    ("only a new secret is synced", BOARD, "ok = ok && !VNOP_FSYNC(vp, kSyncWait, ctx);   // also", "ok = ok && (size == kInstallationSecretBytes || !VNOP_FSYNC(vp, kSyncWait, ctx));   // also"),
    ("a cut-short secret is final", BOARD, "if (ok && size < kInstallationSecretBytes) {", "if (ok && !size) {"),
    ("anyone's secret file", BOARD, "bool ok = rootFileSize(vp, 077, size, ctx) && size <= kInstallationSecretBytes;", "bool ok = (rootFileSize(vp, 022, size, ctx), true) && size <= kInstallationSecretBytes;"),
    ("unsorted dictionaries", "KeyStoreDer.h", "memcmp(entries[j].head, entries[least].head, sizeof entries[j].head) < 0)", "false)"),
]


def main():
    with tempfile.TemporaryDirectory() as temporary, ThreadPoolExecutor(4) as jobs:
        work = Path(temporary)
        shims(work)
        sources = ["refkeys.cpp", peer(work)]
        checks = [jobs.submit(check, work, sources, *each) for each in
                  (("plain", PLAIN, PHASES), ("sanitized", SANITIZED, PHASES), ("threads", THREADS, ("threads",)))]
        for each in checks:
            each.result()
        print(f"PASS: {len(PHASES)} reference-key phases (plain and ASan/UBSan) and four first keys at once (TSan)", flush=True)
        if "--mutants" not in sys.argv[1:]:
            return
        results = [jobs.submit(survives, work, sources, PHASES, number, *mutant) for number, mutant in enumerate(MUTANTS)]
        survivors = [mutant[0] for mutant, result in zip(MUTANTS, results) if result.result()]
        assert not survivors, f"mutants survived: {survivors}"
        print(f"PASS: {len(MUTANTS)} of {len(MUTANTS)} mutants killed")


main()
