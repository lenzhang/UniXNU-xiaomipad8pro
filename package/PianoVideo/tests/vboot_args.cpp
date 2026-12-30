// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the driver's readArgs, including the actual shared level default and raw duplicate tokens.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sstream>
#include "PianoDriverDefaults.h"
#include "VideoBringup.h"
#include "VideoDirectMode.h"

using namespace pianovideo;
static const char *arguments;
const char *PE_boot_args() { return arguments; }
bool PE_parse_boot_argn(const char *key, void *out, size_t bytes)
{
  std::istringstream words(arguments);
  for (std::string token; words >> token;) {
    if (!token.starts_with(std::string(key) + "=")) continue;
    assert(bytes == sizeof(uint32_t));
    *static_cast<uint32_t *>(out) = std::stoul(token.substr(strlen(key) + 1));
    return true;
  }
  return false;
}
volatile uint32_t piano_video_direct_mode, piano_video_vt_park_ms, piano_video_avc_wide, piano_video_aerials,
    piano_video_codecs_mask, piano_video_vp9_native, piano_video_av1_native;
#include "vboot_args.inc"

int main()
{
  unsigned cases = 0;
  auto expect = [&](const char *args, bool avc, bool hevc) {
    arguments = args;
    readArgs();
    assert((gArgs.enabled && gArgs.vt && gEnc.enabled && gEnc.vt) == avc);
    assert((gArgs.enabled && gArgs.vt && gEnc.hevc) == hevc);
    ++cases;
  };
  expect("", true, true);
  assert(gEnc.direct && decodeWide && decodeHevcL61 && piano_video_avc_wide && piano_video_aerials &&
         piano_video_codecs_mask == 3 && piano_video_av1_native && piano_video_vp9_native);
  expect("piano-video=6", true, true);
  expect("piano-video-enc=1 piano-video-enc=1 piano-video-vt-enc=1 piano-video-vt-enc=1 "
         "piano-video-enc-hevc=1\tpiano-video-enc-hevc=1", true, true);
  expect("xpiano-video-enc=0 piano-video-enc-other=0 piano-video-enc-direct=0", true, true);
  assert(!gEnc.direct);
  expect("piano-video-enc-hevc=0", true, false);
  expect("piano-video-enc-hevc=0 piano-video-enc-hevc=1", true, false);
  expect("piano-video-vt-enc=1 piano-video-vt-enc=0", false, false);
  expect("piano-video-enc=0 piano-video-enc=1", false, false);
  expect("piano-video-enc=1 piano-video-enc=0", false, false);
  expect("piano-video-enc=0", false, false);
  expect("piano-video-vt-enc=0", false, false);
  expect("piano-video-vt=0", false, false);
  expect("piano-video=0", false, false);
  expect("piano-video-enc-hevc", true, false);
  expect("piano-video-codecs=0 piano-video-vp9-native=0 piano-video-av1-native=0 "
         "piano-video-wide-decode=0 piano-video-hevc-l61=0 piano-video-avc-wide=0", true, true);
  assert(!piano_video_codecs_mask && !piano_video_vp9_native && !piano_video_av1_native &&
         !decodeWide && !decodeHevcL61 && !piano_video_avc_wide);
  std::printf("vboot readArgs PASS (%u cases)\n", cases);
}
