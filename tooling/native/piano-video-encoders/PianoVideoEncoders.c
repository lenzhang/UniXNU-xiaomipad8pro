// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// PianoVideoEncoders.bundle, in /Library/Video/Plug-Ins: a Mac app that asks VideoToolbox for an encoder by Apple's name gets the
// tablet's (GitHub #65, docs/drivers/video.md section 21). The bundle encodes nothing. Info.plist gives VideoToolbox four names, and the
// one function behind them hands back the encoder PianoVideo publishes, which VideoToolbox lists as "paravirtualized:<name>":
//   ...videoencoder.ave.avc, .ave.hevc     the hardware encoder by name. Apple's own record of these names needs Apple's encoder in the
//                                          IORegistry, so VideoToolbox drops it here.
//   ...videoencoder.h264.rtvc, .hevc.rtvc  the low latency encoder (EnableLowLatencyRateControl). Apple's drives each slice of an Apple
//                                          encoder by private frame options no other encoder has; ours has a higher version and takes its place.
// Rating -1 (Apple's for rtvc): VideoToolbox never picks a record by itself, only by name.
#include <VideoToolbox/VideoToolbox.h>

#include "../../../package/PianoVideo/vt/PianoVideoVTEncoderNames.h"

#ifndef TARGET_PREFIX   // -DTARGET_PREFIX='""' makes a Mac's own encoders the target, for a test on a Mac
#define TARGET_PREFIX "paravirtualized:"
#endif

// Exported by VideoToolbox, not in its headers. An encoder instance is a CMBaseObject, a CF type.
extern OSStatus VTSelectAndCreateVideoEncoderInstance(CMVideoCodecType codec, CFAllocatorRef allocator, CFDictionaryRef specification,
                                                      CFTypeRef *encoder);

__attribute__((visibility("default")))
OSStatus PianoVideoEncoderCreate(CMVideoCodecType codec, CFAllocatorRef allocator, CFTypeRef *encoder)
{
  const void *key = kVTVideoEncoderSpecification_EncoderID;
  const void *name = codec == kCMVideoCodecType_HEVC ? CFSTR(TARGET_PREFIX PIANO_VT_ENCODER_HEVC) : CFSTR(TARGET_PREFIX PIANO_VT_ENCODER_AVC);
  CFDictionaryRef specification = CFDictionaryCreate(allocator, &key, &name, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (!specification) return kVTAllocationFailedErr;
  const OSStatus status = VTSelectAndCreateVideoEncoderInstance(codec, allocator, specification, encoder);
  CFRelease(specification);
  return status;
}
