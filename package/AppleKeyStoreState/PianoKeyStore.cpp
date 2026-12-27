// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Piano's board side of AppleKeyStoreState (package/AppleKeyStoreState/UPSTREAM): the functions NativeKeyStoreEvents.cpp asks the
// platform for (KeyStoreBoard.h). Following UniXNU-sheng's KeyStoreProbe.cpp (NOTICE in UPSTREAM), as a kext of its own instead of
// kernel code. The file access is adapted from onepluspad-2pro-macos's KeyStoreStandIn.cpp (UPSTREAM).
//   piano-aks=1          the AppleKeyStore service and its user client (without it: no service, the state before this driver)
// The wrapping identity is /chosen unique-chip-id (the ADT's, tooling/adt/make-piano-adt.py --unique-chip-id): it must stay the same
// for the keychain's items to open after a rebuild. One console line per selector the first time it is called and whenever its
// answer changes between success and failure, with the calling process (externalMethod runs on the caller's thread): the census of
// what macOS asks and who asks it. Opens that the sandbox refuses (iokit-open-user-client AppleKeyStoreUserClient, e.g. linkd,
// ContextStoreAgent: their 27.3 profiles do not allow this class) never reach this driver; that is stock macOS behaviour.
#include "../include/PianoDriverDefaults.h"
#include "KeyStoreBoard.h"
#include "KeyStoreConfig.h"
#include "KeyStorePassword.h"
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
using namespace pianoaks;

namespace {
constexpr char kUsersDirectory[] = "/private/var/db/dslocal/nodes/Default/users";
constexpr char kConfigPath[] = "/private/var/db/piano-keystore-lock-delay.";   // and the uid
constexpr char kSecretPath[] = "/private/var/db/piano-keystore-secret";
constexpr size_t kMaxRecordBytes = 16u << 20;   // a record holds the account's picture; this only bounds the allocation
constexpr size_t kDirectoryChunk = 8192;
// The kernel's struct dirent (32-bit inode) and MNT_WAIT: sys/dirent.h and sys/mount.h are not in the kext SDK (tooling/k27).
struct DirectoryEntry { uint32_t inode; uint16_t length; uint8_t type, nameLength; char name[256]; };
constexpr size_t kNameAt = offsetof(DirectoryEntry, name);
static_assert(kNameAt == 8, "struct dirent");
constexpr int kSyncWait = 1;

// A regular file of root's with none of the permissions DENIED, and its size.
bool rootFileSize(vnode_t vp, uint32_t denied, uint64_t &size, vfs_context_t ctx) {
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) || !VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
        !VATTR_IS_SUPPORTED(&va, va_data_size) || !vnode_isreg(vp) || va.va_uid != 0 || (va.va_mode & denied)) return false;
    size = va.va_data_size;
    return true;
}
// All n bytes at offset, or none.
bool transfer(enum uio_rw direction, vnode_t vp, off_t offset, uint8_t *bytes, size_t n, vfs_context_t ctx) {
    int left = 0;
    return !vn_rdwr(direction, vp, reinterpret_cast<caddr_t>(bytes), (int)n, offset, UIO_SYSSPACE, IO_NOAUTH,
                    vfs_context_ucred(ctx), &left, vfs_context_proc(ctx)) && !left;
}
// Only a root-owned file no one else can write. Free with IOFreeData(buffer, length).
uint8_t *readRootFile(const char *path, size_t limit, size_t &length) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (vnode_open(path, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) return nullptr;
    uint64_t size = 0;
    uint8_t *buffer = nullptr;
    if (rootFileSize(vp, 022, size, ctx) && size > 0 && size <= limit) {
        length = (size_t)size;
        buffer = static_cast<uint8_t *>(IOMallocData(length));
        if (buffer && !transfer(UIO_READ, vp, 0, buffer, length, ctx)) {
            wipe(buffer, length);
            IOFreeData(buffer, length);
            buffer = nullptr;
        }
    }
    vnode_close(vp, FREAD, ctx);
    return buffer;
}
void configPath(uint32_t uid, char (&path)[sizeof kConfigPath + 10]) { snprintf(path, sizeof path, "%s%u", kConfigPath, uid); }
}  // namespace

extern "C" {
volatile uint32_t native_aks_opens, native_aks_calls, native_aks_refused_opens;
static constexpr unsigned kSelectors = 256;
static volatile uint8_t aks_seen[kSelectors];   // 0 never, 1 last answer succeeded, 2 last answer failed

bool native_aks_state_enabled(void) {
    static int cached = -1;
    int enabled = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (enabled < 0) {
        unsigned value = pianoboot::kDefaultAksLevel;
        PE_parse_boot_argn("piano-aks", &value, sizeof(value));
        enabled = value == 1;
        __atomic_store_n(&cached, enabled, __ATOMIC_RELAXED);
    }
    return enabled == 1;
}
void native_keyevents_open_refused(void) {
    __atomic_add_fetch(&native_aks_refused_opens, 1, __ATOMIC_RELAXED);
}
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) { out[i] = bytes[i]; nonzero |= bytes[i] != 0; }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    static bool reported;
    if (!__atomic_exchange_n(&reported, true, __ATOMIC_RELAXED)) IOLog("AppleKeyStoreState: wrapping identity %s (%u bytes)\n", n ? "unique-chip-id" : "MISSING", (unsigned)n);
    return n;
}
bool native_aks_session_user(uint32_t *uid) {
    audit_token_t token;
    vfs_context_t ctx = vfs_context_create(nullptr);
    const bool ok = ctx && !vfs_context_copy_audit_token(ctx, &token);
    if (ctx) vfs_context_rele(ctx);
    if (ok) *uid = token.val[0];
    return ok;
}
// Underscore-named service accounts are skipped; a uid on two records fails.
bool native_aks_password_record(uint32_t uid, ShadowHash *hash) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t dir = NULLVP;
    if (vnode_open(kUsersDirectory, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &dir, ctx)) return false;
    char *entries = static_cast<char *>(IOMallocData(kDirectoryChunk));
    bool ok = entries && vnode_isdir(dir);
    unsigned matches = 0;
    off_t offset = 0;
    for (int eof = 0; ok && !eof;) {
        uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
        int count = 0;
        ok = uio && !uio_addiov(uio, CAST_USER_ADDR_T(entries), kDirectoryChunk) && !VNOP_READDIR(dir, uio, 0, &eof, &count, ctx);
        const size_t got = ok ? kDirectoryChunk - (size_t)uio_resid(uio) : 0;
        ok = ok && (got || eof) && (eof || uio_offset(uio) != offset);
        offset = uio ? uio_offset(uio) : offset;
        if (uio) uio_free(uio);
        for (size_t at = 0; ok && at < got;) {
            const auto *entry = reinterpret_cast<const DirectoryEntry *>(entries + at);
            ok = got - at > kNameAt && entry->length > kNameAt && entry->length <= got - at;
            if (!ok) break;
            const size_t record = entry->length, name = strnlen(entry->name, record - kNameAt);
            ok = name < record - kNameAt && name <= 255;
            if (ok && name > 6 && entry->name[0] != '_' && entry->name[0] != '.' && !memcmp(entry->name + name - 6, ".plist", 6)) {
                char path[sizeof kUsersDirectory + 256];
                snprintf(path, sizeof path, "%s/%s", kUsersDirectory, entry->name);
                size_t length = 0;
                uint8_t *bytes = readRootFile(path, kMaxRecordBytes, length);
                PropertyList list;
                uint32_t owner = 0;
                if (bytes && list.open(bytes, length) && recordUid(list, owner) && owner == uid) {
                    ++matches;
                    ok = recordShadowHash(list, *hash);
                }
                if (bytes) { wipe(bytes, length); IOFreeData(bytes, length); }
            }
            at += record;
        }
    }
    if (entries) IOFreeData(entries, kDirectoryChunk);
    vnode_close(dir, FREAD, ctx);
    return ok && matches == 1;
}
size_t native_aks_config_read(uint32_t uid, uint8_t *out, size_t capacity) {
    char path[sizeof kConfigPath + 10];
    size_t length = 0;
    configPath(uid, path);
    uint8_t *bytes = readRootFile(path, capacity, length);
    if (!bytes) return 0;
    memcpy(out, bytes, length);
    IOFreeData(bytes, length);
    return length;
}
bool native_aks_config_write(uint32_t uid, size_t offset, const uint8_t *bytes, size_t n) {
    constexpr int kMode = FREAD | FWRITE;
    char path[sizeof kConfigPath + 10];
    uint8_t copy[kConfigSlotBytes];
    if (n > sizeof copy) return false;
    memcpy(copy, bytes, n);
    configPath(uid, path);
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int error = vnode_open(path, kMode | O_CREAT, 0600, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (error) {
        IOLog("AppleKeyStoreState: lock delay not saved: open %d\n", error);
        return false;
    }
    uint64_t size = 0;
    bool ok = rootFileSize(vp, 022, size, ctx) && transfer(UIO_WRITE, vp, (off_t)offset, copy, n, ctx) && !VNOP_FSYNC(vp, kSyncWait, ctx);
    error = vnode_close(vp, kMode, ctx);
    if (!ok || error) IOLog("AppleKeyStoreState: lock delay not saved: %s\n", ok ? "close" : "not a private file of root's, or write or sync");
    return ok && !error;
}
// A shorter file is one whose making was cut short, and no key was made with it: the value is given out only after it reached the volume.
bool native_aks_installation_secret(uint8_t secret[kInstallationSecretBytes]) {
    constexpr int kMode = FREAD | FWRITE;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int error = vnode_open(kSecretPath, kMode | O_CREAT, 0600, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (error) {
        IOLog("AppleKeyStoreState: installation secret: open %d\n", error);
        return false;
    }
    uint64_t size = 0;
    bool ok = rootFileSize(vp, 077, size, ctx) && size <= kInstallationSecretBytes;
    if (ok && size < kInstallationSecretBytes) {
        read_random(secret, kInstallationSecretBytes);
        ok = transfer(UIO_WRITE, vp, 0, secret, kInstallationSecretBytes, ctx);
    } else if (ok) {
        ok = transfer(UIO_READ, vp, 0, secret, kInstallationSecretBytes, ctx);
    }
    ok = ok && !VNOP_FSYNC(vp, kSyncWait, ctx);   // also after a read: an earlier attempt may have written without reaching the volume
    error = vnode_close(vp, kMode, ctx);
    if (!ok || error) IOLog("AppleKeyStoreState: installation secret: %s\n", ok ? "close" : "not a private file of root's, or read, write or sync");
    return ok && !error;
}
void native_aks_opened(void) {
    if (__atomic_add_fetch(&native_aks_opens, 1, __ATOMIC_RELAXED) == 1) IOLog("AppleKeyStoreState: first user client opened\n");
}
void native_aks_call(uint32_t selector, int32_t result) {
    __atomic_add_fetch(&native_aks_calls, 1, __ATOMIC_RELAXED);
    const uint8_t now = result ? 2 : 1;
    if (selector < kSelectors && __atomic_exchange_n(&aks_seen[selector], now, __ATOMIC_RELAXED) == now) return;
    char name[32] = {};
    proc_selfname(name, sizeof name);
    IOLog("AppleKeyStoreState: selector %u rc=0x%x (%s) by %s[%d]\n", selector, (unsigned)result, result ? "refused" : "answered",
          name, proc_selfpid());
}
}
