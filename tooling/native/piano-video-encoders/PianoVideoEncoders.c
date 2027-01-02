// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// PianoVideoEncoders.bundle, in /Library/Video/Plug-Ins: a Mac app that asks VideoToolbox for an encoder by Apple's name gets the
// tablet's (GitHub #65, docs/drivers/video.md section 21). The bundle encodes nothing. Info.plist gives VideoToolbox the names of
// Apple's two hardware encoders, and the one function behind them hands back the encoder PianoVideo publishes, which VideoToolbox
// lists as "paravirtualized:<name>". Apple's own record of these names needs Apple's encoder in the IORegistry, so it is dropped here.
// Version 2: of two records with one name the registry keeps the higher version, and the earlier one, Apple's, when they are equal.
// Rating -1: VideoToolbox never picks a record by itself, only by name.
//
// The third record is a decoder (GitHub #71, section 22): what stands behind the second HEVC decoder in PianoVideo's list, for streams the
// chip has no mode for. It hands back Apple's own software decoder. VTAllowSandboxedDecode: Apple's decoder service does the decoding, not
// the program. A program has to see this record for it, so the kernel shows this folder over the system's own plug-in folder (k27 0249).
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

#define APPLE_SOFTWARE_HEVC "com.apple.videotoolbox.videodecoder.hevc.vcp"   // VCPHEVC.bundle

extern OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codec, CFAllocatorRef allocator, CFDictionaryRef specification,
                                                      CFTypeRef *decoder);
extern const CFStringRef kVTVideoDecoderSpecification_DecoderID;

__attribute__((visibility("default")))
OSStatus PianoVideoDecoderCreate(CMVideoCodecType codec, CFAllocatorRef allocator, CFTypeRef *decoder)
{
  const void *key = kVTVideoDecoderSpecification_DecoderID, *name = CFSTR(APPLE_SOFTWARE_HEVC);
  CFDictionaryRef specification = CFDictionaryCreate(allocator, &key, &name, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (!specification) return kVTAllocationFailedErr;
  const OSStatus status = VTSelectAndCreateVideoDecoderInstance(codec, allocator, specification, decoder);
  CFRelease(specification);
  return status;
}
