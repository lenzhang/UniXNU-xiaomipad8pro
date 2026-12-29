/* SPDX-License-Identifier: MIT */
// The production compiler behind the production messages, without a service: the driver's requests go to the plugin's
// four functions as Metal's service calls them, and Metal's cache is a map from identity and key to reply.
#include "loopback.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
void* MTLCompilerCreate(const void* target, size_t bytes);
void MTLCompilerDelete(void* plugin);
int MTLCompilerBuildRequestWithSerializedBitcode(void* plugin, const void* key, size_t key_bytes, uint32_t flags,
                                                 const void* bitcode, size_t bitcode_bytes, const void** binary,
                                                 size_t* binary_bytes, const void** statistics, size_t* statistics_bytes,
                                                 const void** compile_time, size_t* compile_time_bytes,
                                                 const char** error);
void MTLCompilerReleaseReply(void* plugin);
}

namespace {

using Bytes = std::vector<uint8_t>;

struct Service {
    std::mutex mutex;
    std::map<std::pair<std::array<uint8_t, 32>, Bytes>, Bytes> cache;
    std::atomic<uint64_t> requests{0}, builds{0}, request_bytes{0}, reply_bytes{0};
    std::atomic<piano_loopback_intercept> intercept{nullptr};
};
Service& service()
{
    static auto* value = new Service; // compiles may outlive main
    return *value;
}

bool transport(void*, const void* request, size_t bytes, piano_target_receiver receive, void* receiver, char* error,
               size_t capacity)
{
    auto& self = service();
    ++self.requests;
    self.request_bytes += bytes;
    const auto* first = static_cast<const uint8_t*>(request);
    Bytes key(first, first + bytes);
    if (const auto intercept = self.intercept.load(); intercept && !intercept(&key, error, capacity))
        return false;
    std::array<uint8_t, 32> identity;
    piano_target_identity(identity.data());
    std::unique_lock lock(self.mutex);
    if (const auto hit = self.cache.find({identity, key}); hit != self.cache.end()) {
        const Bytes reply = hit->second;
        lock.unlock();
        receive(receiver, reply.data(), reply.size());
        return true;
    }
    lock.unlock();
    ++self.builds;
    void* plugin = MTLCompilerCreate(identity.data(), identity.size());
    const void *binary = nullptr, *statistics = nullptr, *times = nullptr;
    size_t binary_bytes = 0, statistics_bytes = 0, times_bytes = 0;
    const char* why = nullptr;
    const int status = MTLCompilerBuildRequestWithSerializedBitcode(
        plugin, key.data(), key.size(), 0, nullptr, 0, &binary, &binary_bytes, &statistics, &statistics_bytes, &times,
        &times_bytes, &why);
    if (status) {
        std::snprintf(error, capacity, "%s", why ? why : "");
        MTLCompilerDelete(plugin);
        return false;
    }
    const auto* answer = static_cast<const uint8_t*>(binary);
    const Bytes reply(answer, answer + binary_bytes);
    MTLCompilerReleaseReply(plugin);
    MTLCompilerDelete(plugin);
    self.reply_bytes += reply.size();
    lock.lock();
    self.cache.emplace(std::pair{identity, std::move(key)}, reply);
    lock.unlock();
    receive(receiver, reply.data(), reply.size());
    return true;
}

__attribute__((constructor)) void connect() { piano_target_connect(transport, nullptr); }

} // namespace

extern "C" piano_loopback_counts piano_loopback_stats()
{
    auto& self = service();
    return {self.requests, self.builds, self.request_bytes, self.reply_bytes};
}
extern "C" void piano_loopback_forget()
{
    auto& self = service();
    std::lock_guard lock(self.mutex);
    self.cache.clear();
}
extern "C" void piano_loopback_set_intercept(piano_loopback_intercept intercept) { service().intercept = intercept; }
