// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#import <Foundation/Foundation.h>

enum Reply { Real, CompileFailure, BadMetallib };
NSData *stitchHostLastRequest();
void stitchHostSetReply(Reply reply);
