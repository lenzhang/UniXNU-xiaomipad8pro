// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The lock delay ("require password after") of one account, kept across restarts. onepluspad-2pro-macos keeps it in NVRAM; piano's
// NVRAM lives in RAM on every unit without Path B (docs/identity.md section 11), so it is a small root-only file here.
// The file is two 64-byte slots. A save writes only the slot that is not current and counts one sequence number up, so a save cut
// short at any byte leaves the previous value readable. Only an account's own authorized change writes its file.
//   [0..3] "PKG1"  [4..7] uid  [8..15] sequence  [16..23] grace period, seconds  [24..31] zero  [32..63] SHA-256 of [0..31]
#pragma once
#include "KeyStoreBoard.h"
#include "KeyStoreCrypto.h"

namespace pianoaks {
constexpr int64_t kMaxGracePeriod = 0x7fffffff;   // MobileKeyBag reads this value as "screen lock off"
constexpr size_t kConfigSlotBytes = 64, kConfigBytes = 2 * kConfigSlotBytes;

struct ConfigSlot { uint64_t sequence; int64_t gracePeriod; };

inline void encodeConfigSlot(uint32_t uid, const ConfigSlot &slot, uint8_t out[kConfigSlotBytes]) {
    memset(out, 0, kConfigSlotBytes);
    memcpy(out, "PKG1", 4);
    putLe32(out + 4, uid);
    putLe64(out + 8, slot.sequence);
    putLe64(out + 16, (uint64_t)slot.gracePeriod);
    Sha256 hash;
    hash.update(out, 32);
    hash.final(out + 32);
}
inline bool decodeConfigSlot(uint32_t uid, const uint8_t in[kConfigSlotBytes], ConfigSlot &slot) {
    slot = {getLe64(in + 8), (int64_t)getLe64(in + 16)};
    if (!slot.sequence || slot.gracePeriod < 0 || slot.gracePeriod > kMaxGracePeriod) return false;
    uint8_t expected[kConfigSlotBytes];
    encodeConfigSlot(uid, slot, expected);
    return equalBytes(expected, in, sizeof expected);
}
// The current slot's index, or -1 when neither is whole.
inline int currentConfigSlot(uint32_t uid, const uint8_t bytes[kConfigBytes], size_t n, ConfigSlot &current) {
    int found = -1;
    for (size_t i = 0; i < 2; ++i) {
        ConfigSlot slot;
        if ((i + 1) * kConfigSlotBytes > n || !decodeConfigSlot(uid, bytes + i * kConfigSlotBytes, slot)) continue;
        if (found < 0 || slot.sequence > current.sequence) { current = slot; found = (int)i; }
    }
    return found;
}
// False without a saved value: the account keeps the default, "require the password immediately".
inline bool readGracePeriod(uint32_t uid, int64_t &seconds) {
    uint8_t bytes[kConfigBytes] = {};
    ConfigSlot current{};
    const size_t n = native_aks_config_read(uid, bytes, sizeof bytes);
    if (currentConfigSlot(uid, bytes, n, current) < 0) return false;
    seconds = current.gracePeriod;
    return true;
}
// Callers serialize saves (AppleKeyStore's configuration lock).
inline bool saveGracePeriod(uint32_t uid, int64_t seconds) {
    uint8_t bytes[kConfigBytes] = {}, slot[kConfigSlotBytes];
    ConfigSlot current{};
    const size_t n = native_aks_config_read(uid, bytes, sizeof bytes);
    const int at = currentConfigSlot(uid, bytes, n, current);
    if (at >= 0 && current.gracePeriod == seconds) return true;
    encodeConfigSlot(uid, {current.sequence + 1, seconds}, slot);
    return native_aks_config_write(uid, at == 0 ? kConfigSlotBytes : 0, slot, sizeof slot);
}
}  // namespace pianoaks
