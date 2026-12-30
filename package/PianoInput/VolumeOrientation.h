// SPDX-License-Identifier: GPL-2.0-or-later
// Dynamic orientation-aware volume key remapping for Xiaomi Pad 8 Pro (piano).
//
// Physical layout in native 0-degree docked landscape (3200x2136, camera top, USB-C right, Power top-left):
//   - Top long edge (y = 0) holds the volume rocker near the top-left corner:
//       physical kKeyVolumeUp   (PM8550 GPIO6)      is on the LEFT  (x1, closer to Power)
//       physical kKeyVolumeDown (PMK8550 PON RESIN) is on the RIGHT (x2 > x1)
// Across the four clockwise display rotations reported by CGDisplayRotation / piano-rotated:
//   -   0 deg (top edge up):    rocker on top edge    -> right button (raw Vol-) = Vol+, left button  (raw Vol+) = Vol- [SWAP]
//   -  90 deg (left edge up):   rocker on right edge  -> upper button (raw Vol+) = Vol+, lower button (raw Vol-) = Vol- [IDENTITY]
//   - 180 deg (bottom edge up): rocker on bottom edge -> right button (raw Vol+) = Vol+, left button  (raw Vol-) = Vol- [IDENTITY]
//   - 270 deg (right edge up):  rocker on left edge   -> upper button (raw Vol-) = Vol+, lower button (raw Vol+) = Vol- [SWAP]
//
// Hardware key combos (Power + physical PON RESIN screenshot / long-press in KeyCombo.h) run on physical debounced keys
// BEFORE this orientation remap so screenshot / force actions remain invariant across orientations.
#ifndef PIANO_INPUT_VOLUME_ORIENTATION_H
#define PIANO_INPUT_VOLUME_ORIENTATION_H
#include <stdint.h>
#include "HidReports.h"

namespace pianoinput {

constexpr const char *kInputRotationSysctl = "machdep.piano_input_rotation";
constexpr uint8_t kVolumeKeys = uint8_t(kKeyVolumeUp | kKeyVolumeDown);

constexpr bool validRotationDegrees(int degrees)
{
  return degrees == 0 || degrees == 90 || degrees == 180 || degrees == 270;
}

constexpr bool volumeSwappedForRotation(int degrees)
{
  return degrees == 0 || degrees == 270;
}

constexpr uint8_t remapVolumeKeys(uint8_t keys, int degrees)
{
  if (!volumeSwappedForRotation(degrees)) return keys;
  const uint8_t up = (keys & kKeyVolumeUp) ? kKeyVolumeDown : 0;
  const uint8_t down = (keys & kKeyVolumeDown) ? kKeyVolumeUp : 0;
  return uint8_t((keys & ~kVolumeKeys) | up | down);
}

// Press-latched orientation state: rotation updates take effect only while no physical volume button is held and no
// delayed <150 ms near-volume tap pulse is firing, preventing mid-hold volume reversal or stuck Consumer HID bits.
class VolumeOrientation {
 public:
  constexpr explicit VolumeOrientation(int initialDegrees = 0)
      : activeDegrees_(validRotationDegrees(initialDegrees) ? initialDegrees : 0) {}

  uint8_t mapReportKeys(uint8_t physicalDown, uint8_t comboKeys, bool pulseNear, int requestedDegrees,
                        uint8_t nearPhysicalKey, uint8_t *mappedNearOut = nullptr)
  {
    const int target = validRotationDegrees(requestedDegrees) ? requestedDegrees : activeDegrees_;
    if ((physicalDown & kVolumeKeys) == 0 && !pulseNear) activeDegrees_ = target;
    const uint8_t mapped = remapVolumeKeys(comboKeys, activeDegrees_);
    if (mappedNearOut) *mappedNearOut = remapVolumeKeys(nearPhysicalKey, activeDegrees_);
    if ((physicalDown & kVolumeKeys) == 0 && pulseNear) activeDegrees_ = target;
    return mapped;
  }

  void reset(int requestedDegrees)
  {
    if (validRotationDegrees(requestedDegrees)) activeDegrees_ = requestedDegrees;
  }

  int activeDegrees() const { return activeDegrees_; }

 private:
  int activeDegrees_ = 0;
};

}  // namespace pianoinput
#endif
