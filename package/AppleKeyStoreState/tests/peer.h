// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The other side of a reference key: an application that uses Security.framework (peer.cpp, a file of its own because the kernel
// double and the system's headers name the same types).
#pragma once
#include <cstdint>
#include <vector>
using Octets = std::vector<uint8_t>;
bool peerVerifies(const Octets &publicKey, const Octets &digest, const Octets &signature);
// Makes a key on the same curve and agrees with publicKey: the peer's public key and the secret it computes.
bool peerAgrees(const Octets &publicKey, Octets &own, Octets &secret);
