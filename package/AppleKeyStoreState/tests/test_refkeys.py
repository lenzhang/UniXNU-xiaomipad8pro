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
import hashlib
import hmac
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # python3 -I
from host_build import PLAIN, SANITIZED, THREADS, check, peer, shims, survives

PHASES = ("lifecycle", "owners", "restart", "interrupted", "refused", "damage")


def records():
    """P-256 keys of account 501 and of the system as KeyStoreRefKey.h describes them, for the fixture's identity 1..8 and the secret "s" * 32:
    the format may not change once an application keeps one. The key pair is RFC 6979's example (A.2.5)."""
    device, secret, nonce, identity = hashlib.sha256(b"UniXNU AppleKeyStore v1" + bytes(range(1, 9))).digest(), b"s" * 32, b"n" * 16, b"i" * 16
    public = bytes.fromhex("0460FED4BA255A9D31C961EB74C6356D68C049B8923B61FA6CE669622E60F29FB67903FE1008B8BC99A41AE9E95628BC64F2F1B20C2D7E9F5177A3C294D4462299")
    private = bytes.fromhex("C9AFA9D845BA75166B5C215767B1D6934E50C3DB36E89B127B8A622B120F6721")

    def sha(*parts):
        return hashlib.sha256(b"".join(parts)).digest()

    def mac(key, *parts):
        return hmac.new(key, b"".join(parts), "sha256").digest()

    def tlv(tag, content):
        n = len(content)
        return bytes([tag]) + (bytes([n]) if n < 0x80 else bytes([0x81, n]) if n < 0x100 else b"\x82" + n.to_bytes(2, "big")) + content

    def dictionary(**entries):
        return tlv(0x31, b"".join(sorted(tlv(0x30, tlv(0x0c, name.encode()) + value) for name, value in entries.items())))

    def blob(uid, key_class):
        user = struct.pack("<I", uid)
        bag = sha(device, b"K", user, sha(device, b"V", user)[:16], struct.pack("<I", key_class)) if uid else device
        base, scope = mac(secret, bag), struct.pack("<IQ", uid, key_class)
        stream, tag = (mac(base, domain, scope, nonce) for domain in (b"AKS-RK-ENC-v1", b"AKS-RK-MAC-v1"))
        plain = public + private
        pad = b"".join(sha(stream, nonce, struct.pack("<I", i)) for i in range(4))
        wrapped = bytes(a ^ b for a, b in zip(plain, pad))
        head = b"RK1\0" + struct.pack("<IQIBQ", uid, key_class, 4, 0, 0)
        seal = mac(tag, head, identity, struct.pack("<I", len(public)), public, struct.pack("<I", 0), wrapped)
        return dictionary(rk=dictionary(bc=tlv(2, bytes([key_class])), kid=tlv(4, identity), kt=tlv(2, b"\4"), kv=tlv(2, b"\1"),
                                        pd=tlv(4, nonce + wrapped + seal), pub=tlv(4, public)))
    return {"python.refkey": blob(501, 7), "python-system.refkey": blob(0, 7)}


KEY, DRIVER, BOARD = "KeyStoreRefKey.h", "NativeKeyStoreEvents.cpp", "PianoKeyStore.cpp"
MUTANTS = [
    ("the tag is not checked", KEY, "if (!equalBytes(tag, body + kind.bytes(), sizeof tag)) return kAksError;", ""),
    ("the external data is not covered", KEY, "{externalLength, 4}, key.external, wrapped};", "{externalLength, 4}, {}, wrapped};"),
    ("every key is the system's", DRIVER, "const IOReturn rc = keyOwner(args->scalarInput[0], owner.uid);", "uint32_t uid; const IOReturn rc = keyOwner(args->scalarInput[0], uid);"),
    ("the format changes", KEY, "putLe32(head + 4, uid);\n    putLe64(head + 8, (uint64_t)key.keyClass);", "putLe64(head + 8, 0);"),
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
        extra = records()
        sources = ["refkeys.cpp", peer(work)]
        checks = [jobs.submit(check, work, sources, *each, extra) for each in
                  (("plain", PLAIN, PHASES), ("sanitized", SANITIZED, PHASES), ("threads", THREADS, ("threads",)))]
        for each in checks:
            each.result()
        print(f"PASS: {len(PHASES)} reference-key phases (plain and ASan/UBSan) and four first keys at once (TSan)", flush=True)
        if "--mutants" not in sys.argv[1:]:
            return
        results = [jobs.submit(survives, work, sources, PHASES, number, *mutant, extra) for number, mutant in enumerate(MUTANTS)]
        survivors = [mutant[0] for mutant, result in zip(MUTANTS, results) if result.result()]
        assert not survivors, f"mutants survived: {survivors}"
        print(f"PASS: {len(MUTANTS)} of {len(MUTANTS)} mutants killed")


main()
