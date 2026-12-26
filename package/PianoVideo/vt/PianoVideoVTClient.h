// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <string.h>

namespace pianovideo { namespace vtclient {
enum class Kind { WebKitGpu, ChromeGpu, VtXpc, Other };
constexpr char GrantName[] = "com.apple.WebKit";
constexpr char ChromeGrantName[] = "Google Chrome He";
constexpr char GrantList[] = "com.apple.WebKit,Google Chrome He";
constexpr char GpuEntitlement[] = "com.apple.rootless.storage.WebKitGPUSandbox";

// 0090 compares whole GrantList members to a 16-character kernel name. GrantName
// remains the WebKit family prefix for initWithTask's credential check. Chrome's
// signing identifier, team and executable supply attribution, not a second gate.
inline bool grantName(const char *name) {
  return name && !strncmp(name, GrantName, sizeof GrantName - 1);
}
inline bool equals(const char *value, const char *expected) {
  return value && !strcmp(value, expected);
}
struct Identity {
  Kind kind = Kind::Other;
  bool webKitFamily = false;
  bool qualifiesForGrant() const {
    return webKitFamily && kind == Kind::WebKitGpu;
  }
  // A WebKit process other than the entitled GPU helper stays outside.
  bool authorized() const { return !webKitFamily || qualifiesForGrant(); }
  // The decoder is the same for every authorized client. The decode envelope
  // bounds the level and the picture at admission, never the codec's presence.
  bool offersHevc(bool /* wide */) const { return authorized(); }
  // WebKit reads VTMaxDecodeLevel as the limit of all HEVC playback, software
  // included (WebCore HEVCUtilitiesCocoa.mm, validateHEVCParameters). It is told
  // the core's own level, and a start above the envelope in force still declines
  // with kVTVideoDecoderNotAvailableNowErr.
  bool advertisesWideHevc(bool wide) const { return wide || kind == Kind::WebKitGpu; }
};
inline Identity identify(bool webKitFamily, bool gpuEntitled, bool platform,
                         const char *signingId, const char *team, const char *executable) {
  if (webKitFamily) {
    const bool gpu = platform && gpuEntitled && equals(signingId, "com.apple.WebKit.GPU");
    return {gpu ? Kind::WebKitGpu : Kind::Other, true};
  }
  if (platform && equals(signingId, "com.apple.coremedia.videodecoder"))
    return {Kind::VtXpc, false};
  // Attribution only. The executable basename is not a sandbox credential.
  if (equals(team, "EQHXZ8M8AV") && equals(signingId, "com.google.Chrome.helper") &&
      (equals(executable, "Google Chrome Helper (GPU)") ||
       equals(executable, "Google Chrome Helper (Aperitif GPU)")))
    return {Kind::ChromeGpu, false};
  return {};
}
}} // namespace pianovideo::vtclient
