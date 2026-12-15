/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>

#include "DirectMissingSelectorLog.inc"

int main()
{
    // Register before the logger is first used so its statics must outlive this call.
    if (std::atexit([] {
            logMissingDirectSelector(NSObject.class, @selector(pianoMissingSelectorTest));
            if (directMissingSelectorCount.load() != 1)
                std::abort();
        }))
        return 1;

    logMissingDirectSelector(NSObject.class, @selector(pianoMissingSelectorTest));
    return directMissingSelectorCount.load() != 1;
}
