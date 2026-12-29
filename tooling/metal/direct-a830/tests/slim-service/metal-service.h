/* SPDX-License-Identifier: MIT */
#pragma once

// Metal's compiler service, in this process: see metal-service.mm.
#import <Foundation/Foundation.h>
#include <atomic>
#include <map>
#include <mutex>
#include <string>

struct DirectServiceStandIn {
    std::mutex mutex;
    std::map<std::string, NSData*> cache;       // identity and key -> reply; a file stands for Metal's on disk
    std::atomic<unsigned> compilers{0}, pipelines{0}, builds{0}, sources{0};
    std::atomic<bool> dies{false};              // the service ends during a request
    std::string plugin;
    NSUInteger flags = 0;
    int bitcode = 0;
    NSString* function = nil;
};
DirectServiceStandIn& directServiceStandIn();
