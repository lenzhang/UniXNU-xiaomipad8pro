// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/Case.h
// A case is a function that returns when the device behaves as Metal documents. Each runs in a process of its own, so it may leave
// anything behind, and it reports from any thread.
#pragma once
#import <Foundation/Foundation.h>
#include "Registry.h"

// Record the feature answer independently of the eventual output.
bool advertised(bool answer);
void optionalProbe();

// Ends the case.
[[noreturn]] void fail(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
// A verified negative query or a documented optional probe, never an exercised pass.
[[noreturn]] void unsupported(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
// A required or advertised operation was refused.
[[noreturn]] void refused(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
// Notes a mismatch and goes on; the case fails when it returns.
void mismatch(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
#define expect(condition, ...) ((condition) ? (void)0 : mismatch(__VA_ARGS__))
#define requireAPI(condition, ...) ((condition) ? (void)0 : refused(__VA_ARGS__))
#define require(condition, ...) ((condition) ? (void)0 : fail(__VA_ARGS__))

// The same program in another process, running one of the functions named by PARTNER. It has the ports it was given and a channel
// back; its failures are the case's.
struct Channel {
    int descriptor;
    void send(uint64_t value) const;
    uint64_t receive() const;
};
using Part = void (*)(Channel, const std::vector<mach_port_t> &ports);
struct Partner {
    Channel channel;
    pid_t process;
    Partner(const char *part, const std::vector<mach_port_t> &ports = {});
    void finish();                                         // waits until the part has returned
};
struct PartnerEntry {
    PartnerEntry(const char *name, Part part);
};
#define PARTNER(name)                                                     \
    static void name(Channel channel, const std::vector<mach_port_t> &ports); \
    static const PartnerEntry JOIN(partner, __LINE__)(#name, name);       \
    static void name(Channel channel, [[maybe_unused]] const std::vector<mach_port_t> &ports)
