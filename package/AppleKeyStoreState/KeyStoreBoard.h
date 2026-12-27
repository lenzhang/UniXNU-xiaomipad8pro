// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// What NativeKeyStoreEvents.cpp asks of the platform (PianoKeyStore.cpp; the host tests bring their own).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianoaks {
struct ShadowHash;
constexpr size_t kInstallationSecretBytes = 32;
}

extern "C" {
void native_keyevents_open_refused(void);
bool native_aks_state_enabled(void);
void native_aks_call(uint32_t selector, int32_t result);
void native_aks_opened(void);
size_t native_aks_device_id(uint8_t *out, size_t capacity);
// The audit session user of the calling thread; false without one (a daemon, the login window).
bool native_aks_session_user(uint32_t *uid);
// The password record of a local account. False when there is no usable one.
bool native_aks_password_record(uint32_t uid, pianoaks::ShadowHash *hash);
// The lock-delay record of one account (KeyStoreConfig.h). read returns the bytes present, 0 without a file. write reports success
// only when the bytes have reached the volume.
size_t native_aks_config_read(uint32_t uid, uint8_t *out, size_t capacity);
bool native_aks_config_write(uint32_t uid, size_t offset, const uint8_t *bytes, size_t n);
// This installation's random value, made when there is none (KeyStoreSecret.h). False when it is not safely on the volume.
bool native_aks_installation_secret(uint8_t secret[pianoaks::kInstallationSecretBytes]);
}
