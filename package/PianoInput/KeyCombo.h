// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Adapted from onepluspad-2pro-macos 99d2b9a1c38a434be5ad628b9edae93be050b299.
// The chord of power and the volume key beside it (Volume Down on Xiaomi Pad 8 Pro: PMK8550 PON RESIN bit 6), a screenshot.
// It works on the debounced physical keys before PowerKey.h.
//
// The two go down within kCombineKeyDelayMs. Pressed first, the near key is held back that long, and a shorter press of it is
// reported when it ends. Pressed first, power is held back by PowerKey anyway. The chord counts when one of the two comes up; held
// for kLongPressMs it is PowerKey's long press. The far key (Volume Up) ends any chord and is never late.
#ifndef PIANO_INPUT_KEY_COMBO_H
#define PIANO_INPUT_KEY_COMBO_H
#include <stdint.h>
#include "HidReports.h"
#include "PowerKey.h"

namespace pianoinput {

constexpr uint32_t kCombineKeyDelayMs = 150;   // Android KeyCombinationManager COMBINE_KEY_DELAY_MILLIS
constexpr uint8_t kKeyNearVolume = kKeyVolumeDown;
constexpr uint8_t kScreenshotKeys = kKeyPower | kKeyNearVolume;
constexpr const char *kScreenshotsProperty = "piano-input-screenshots";
static_assert(kKeyNearVolume == kKeyVolumeUp || kKeyNearVolume == kKeyVolumeDown, "near volume key is a bit of the buttons report");

struct ComboStep {
  uint8_t keys;      // what is left for the report and for PowerKey
  bool pulseNear;    // the near key was down for less than the delay: down and up now
  bool screenshot;   // and PowerKey forgets the press
};

class KeyCombo {
 public:
  // After a debounced sample at ms. enabled: PianoPolicy is there to hold power back and the screen is lit.
  // valid: the PON register read succeeded (a sustained bus fault releases debounced keys without firing a chord or pulse).
  ComboStep update(uint8_t down, bool enabled, uint64_t ms, bool valid = true)
  {
    ComboStep out{down, false, false};
    if (!valid) {
      if (!(down & kScreenshotKeys)) state_ = down ? State::passing : State::idle;
      if (state_ == State::nearFirst || state_ == State::chord || state_ == State::longPress) out.keys &= ~kKeyNearVolume;
      if (state_ == State::taken) out.keys &= ~kScreenshotKeys;
      return out;
    }
    const bool pair = down == kScreenshotKeys, inTime = ms - since_ <= kCombineKeyDelayMs;
    if (!enabled) state_ = State::passing;
    switch (state_) {
    case State::idle:
      if (!down) break;
      state_ = pair ? State::chord : down == kKeyNearVolume ? State::nearFirst : down == kKeyPower ? State::powerFirst : State::passing;
      since_ = ms;
      break;
    case State::nearFirst:
      if (down == kKeyNearVolume && ms - since_ < kCombineKeyDelayMs) break;
      out.pulseNear = !(down & kKeyNearVolume);
      state_ = pair && inTime ? State::chord : State::passing;
      since_ = ms;   // power's press
      break;
    case State::powerFirst:
      if (down != kKeyPower) state_ = pair && inTime ? State::chord : State::passing;
      break;
    case State::chord:
      if (down & ~kScreenshotKeys) {
        state_ = State::passing;
      } else if (!pair) {
        state_ = State::taken;
        out.screenshot = true;
      } else if (ms - since_ >= kLongPressMs) {
        state_ = State::longPress;
      }
      break;
    case State::longPress:
    case State::taken:
    case State::passing:
      break;
    }
    if (state_ == State::nearFirst || state_ == State::chord || state_ == State::longPress) out.keys &= ~kKeyNearVolume;
    if (state_ == State::taken) out.keys &= ~kScreenshotKeys;
    if (!down) state_ = State::idle;
    return out;
  }

  bool waiting() const { return state_ == State::nearFirst; }
  void reset() { state_ = State::idle; }

 private:
  // The last three until all keys are up.
  enum class State : uint8_t { idle, nearFirst, powerFirst, chord, longPress, taken, passing };
  State state_ = State::idle;
  uint64_t since_ = 0;
};

}  // namespace pianoinput
#endif
