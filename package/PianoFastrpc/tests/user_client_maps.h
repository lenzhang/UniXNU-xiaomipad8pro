// Copyright (c) 2027, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// user_client_maps.h: what XNU does with the descriptors of clientMemoryForType when a program maps and unmaps memory, for the
// host tests. As IOUserClient.cpp and IOMemoryDescriptor.cpp do it:
//   map     asks for the descriptor. A mapping that THIS descriptor already has in the task is used again, else a new one is made.
//           The mapping holds the descriptor, and the connection holds the mapping (IOUserClient::mappings).
//   unmap   asks for the descriptor again and looks for the mapping on what it gets, nowhere else (kIOMapReference). None there:
//           kIOReturnBadArgument, and the connection keeps the old one.
//   close   the connection lets go of all its mappings.
#pragma once
#include <algorithm>
#include <mutex>
#include <set>
#include <vector>

// The mappings of one process through one connection.
template <class Descriptor> class UserClientMaps {
    struct Map {Descriptor *memory; int references;};
    std::mutex lock;                         // gIOMemoryLock and gIOObjectPortLock
    std::vector<Map *> live;                 // what the descriptors' _mappings hold for this task
    std::set<Map *> kept;                    // IOUserClient::mappings
    Map *findLocked(const Descriptor *memory) {
        for (Map *m : live) if (m->memory == memory) {++m->references; return m;}
        return nullptr;
    }
    void release(Map *map) {
        {
            std::lock_guard<std::mutex> guard(lock);
            if (--map->references) return;
            live.erase(std::find(live.begin(), live.end(), map));
        }
        map->memory->release();              // IOMemoryMap::free(): after the lock
        delete map;
    }
public:
    static constexpr int kBadArgument = (int)0xe00002c2;
    ~UserClientMaps() {close();}
    // look: what the caller wants to know of the descriptor, read before another thread can unmap it. Zero without a mapping.
    template <class Ask, class Look> auto map(Ask ask, Look look) -> decltype(look(*ask())) {
        Descriptor *const memory = ask();
        if (!memory) return {};
        Map *map;
        bool first;
        {
            std::lock_guard<std::mutex> guard(lock);
            map = findLocked(memory);
            if (!map) {
                memory->retain();
                live.push_back(map = new Map{memory, 1});
            }
            first = kept.insert(map).second;
        }
        if (!first) release(map);            // the connection holds a mapping once, however often it was asked for
        const auto seen = look(*memory);
        memory->release();
        return seen;
    }
    template <class Ask> int unmap(Ask ask) {
        Descriptor *const memory = ask();
        if (!memory) return kBadArgument;
        Map *map;
        bool held = false;
        {
            std::lock_guard<std::mutex> guard(lock);
            map = findLocked(memory);
            if (map) held = kept.erase(map);
        }
        memory->release();
        if (!map) return kBadArgument;
        if (held) release(map);
        release(map);
        return 0;
    }
    void close() {
        std::set<Map *> all;
        {std::lock_guard<std::mutex> guard(lock); all.swap(kept);}
        for (Map *m : all) release(m);
    }
    size_t count() {std::lock_guard<std::mutex> guard(lock); return live.size();}
};
