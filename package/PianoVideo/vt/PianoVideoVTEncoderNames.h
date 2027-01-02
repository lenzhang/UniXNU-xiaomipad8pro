// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// The names of our two encoders. They are the names of a Mac's own hardware encoders, which is what Apple's virtual Macs publish too:
// VideoToolbox puts "paravirtualized:" in front of a host's name, and its low latency gate (EnableLowLatencyRateControl) opens only
// when the list of encoders has one of Apple's two names, with or without that prefix; otherwise VTCompressionSessionCreate answers
// -12902 (docs/drivers/video.md section 21).
// PianoVideoEncoders.bundle (tooling/native/piano-video-encoders) leads the names without the prefix here as well.
#define PIANO_VT_ENCODER_AVC "com.apple.videotoolbox.videoencoder.ave.avc"
#define PIANO_VT_ENCODER_HEVC "com.apple.videotoolbox.videoencoder.ave.hevc"
