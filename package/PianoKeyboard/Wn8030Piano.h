// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Nanosic WN8030 keyboard-cover controller as piano (Xiaomi Pad 8 Pro) wires it: the message codec only (no I/O, no waits), so
// tests/keyboard_host.cpp runs all of it on the host.
//
// The controller is an MCU on I2C (client 0x4c on i2c@a98000, QUP1 SE6) whose boot ROM takes a RAM image (MCU_Upgrade.bin) over I2C at
// every power-up; the firmware then raises GPIO97 for each 68-byte frame it has and the host reads it from register 0x4c. Facts and
// their sources (package/PianoKeyboard/UPSTREAM):
//   boot ROM: commands {0x5c, cmd} (0x04 id, 0x05 state, 0x08 verify, 0x09 boot), the id/state read back from register 0x5c; id 0xc8,
//     states 0 idle, 1 header taken, 3 image verified; the header {0x5c, 0x06, ...65 bytes} and 503-byte data blocks
//     {0x5c, 0x07, offset BE32, length BE32, data, zero padding to 512}            (UniXNU-sheng Wn8030.c, Project-SunUEFI PianoPogoMcu.c)
//   runtime commands: 66 bytes {0x32, 0, 0x4e, 0x31, 0x80, 0x38, cmd, 1, value, sum8 of bytes 2..8, zeros} written to register 0x4c on
//     piano (0x5c on sheng)                                                       (SunUEFI PianoPogoMcu.c; the v1.1.0 Linux module, spec)
//   piano frames: byte 0 & 0x7f = 0x57, byte 2 a frame type (0 = nothing; 0x39, 0x4a, 0x5b or 0x6c), then reports packed from byte 3,
//     each sized by its ID: 0x02 mouse 8, 0x05 keyboard 9, 0x06 consumer 5, 0x19 touchpad 27, 0x22 vendor 16, 0x23 vendor 32, 0x24 and
//     0x26 vendor to the end of the frame; ID 0 ends the frame. A frame with reports means "read again".  (the v1.1.0 Linux module, spec)
//   frame trailer: byte 67 = the byte sum of bytes 2..66, and a vendor message {id, ?, 0x38, 0x80, kind, length, payload} ends in the
//     byte sum of its bytes 0..5+length (both seen on every captured frame, 2026-11-11; Linux checks neither, nor does this driver:
//     a mismatch is only counted, frameSumOk)
//   reports: keyboard {5, modifiers, 0, six usages}; consumer {6, usage LE16, 2 more bytes}; mouse {2, buttons, X, Y, wheel: LE16
//     relative}; touchpad {0x19, buttons (bit 0 left, 1 right), three fingers of {flags (bit 0 tip, 1 in range, 2 confidence), contact
//     id, 2 unused bytes, X LE16 0..3199, Y LE16 0..2135}, contact count}   (the module's piano HID descriptors, decoded; spec)
//   vendor messages: {id, ?, 0x38, 0x80, kind, length, payload...}, at least 12 bytes: kind 0xa2 attach (byte 9 bit 0: the cover is
//     on, as the v1.1.0 module reads it; captured 0x23), 0x64 accelerometer, 0x24 / 0x31 / 0x32 authentication (0x24's byte 6: 0x00
//     or 0x01 a first request, 0x64 a repeated one; unanswered by default, as piano's Ubuntu and UniXNU-sheng run; authInit/authS3t1
//     below on request). Seen on piano 2026-11-11 (logs/usb-console/20261111-084701-port0.txt), meaning inferred: after each
//     command the cover sends kind 0xf0 {command, 0} (an acknowledgement) and then the command's own kind {value} (its state:
//     0x21 01, 0x25 01, 0x2e fc); 0x28 {01} with each keyboard-power command; 0xa4 and 0x01 (byte 1 0x30) before and after attach
//   the keyboard report goes to the host as the controller sends it, except: an ErrorRollOver report (a key slot 1..3) keeps the
//     previous keys (what Linux's HID core does with it), and piano-keyboard-fnrow=1 makes Right Ctrl + 1..0 - = into F1..F12 (the
//     newer Linux port's "missing Fn layer"; v1.1.0 passes the keys through, also available with fnrow=0)
#ifndef PIANO_KEYBOARD_WN8030_H
#define PIANO_KEYBOARD_WN8030_H
#include <stddef.h>
#include "KeyState.h"
#include <stdint.h>

#include "../include/PianoContactBoost.h"
#include "../PianoTouch/MtHid.h"   // the multitouch frame and feature-answer model (piano-keyboard-mt=1; the same relative
                                   // cross-package include as PianoKeyboard.cpp's PianoTouchClient.h)

namespace pianokeyboard {

constexpr uint8_t kAddress = 0x4c, kRegBoot = 0x5c, kRegRuntime = 0x4c;
constexpr unsigned kFrameBytes = 68;
constexpr uint8_t kBootId = 0xc8;
enum : uint8_t { kRomId = 0x04, kRomState = 0x05, kRomHeader = 0x06, kRomData = 0x07, kRomVerify = 0x08, kRomBoot = 0x09 };
enum : uint8_t { kStateIdle = 0, kStateHeader = 1, kStateVerified = 3 };

// The RAM image: "NANO IC" header at 0x7fc0 (code size LE32 at +48, its byte sum LE32 at +52), the code from 0x8000.
constexpr uint32_t kImageHeader = 0x7fc0, kImageCode = 0x8000, kImageMaxCode = 0x10000;
constexpr unsigned kHeaderWire = 66, kDataWire = 513, kDataChunk = 503, kCommandWire = 67;   // the register byte included

enum : uint8_t { kCmdQueryVersion = 0x01, kCmdTouchpad = 0x21, kCmdBacklight = 0x23, kCmdKeyboardPower = 0x25,
                 kCmdIndicator = 0x2e, kCmdEdgeFilter = 0x52, kCmdQueryAttach = 0xa1 };
enum : uint8_t { kLedCapsOn = 0xfd, kLedCapsOff = 0xfc, kLedMicOn = 0xf7, kLedMicOff = 0xf3 };

enum : uint8_t { kIdMouse = 0x02, kIdKeyboard = 0x05, kIdConsumer = 0x06, kIdTouchpad = 0x19 };
constexpr unsigned kKeyboardBytes = 9, kConsumerBytes = 3, kMouseBytes = 8, kTouchpadBytes = 27, kFingers = 3;
constexpr unsigned kTouchXMax = 3199, kTouchYMax = 2135;

inline uint8_t sum8(const uint8_t *p, unsigned n)
{
  uint8_t s = 0;
  for (unsigned i = 0; i < n; ++i) s = uint8_t(s + p[i]);
  return s;
}
inline uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline void putLe16(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void putLe32(uint8_t *p, uint32_t v) { putLe16(p, v); putLe16(p + 2, v >> 16); }
inline void putBe32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
inline void zero(uint8_t *p, unsigned n) { for (unsigned i = 0; i < n; ++i) p[i] = 0; }

// ---------------------------------------------------------------------------------------------------------------- the RAM image
// 0 and the code size, or the failed check: -1 size, -2 magic, -3 code size (zero, over 64 KiB, not a whole word, past the file),
// -4 the header's byte sum of the code.
inline int imageCheck(const uint8_t *image, uint32_t size, uint32_t *codeBytes)
{
  static const uint8_t magic[7] = {'N', 'A', 'N', 'O', ' ', 'I', 'C'};
  if (!image || size < kImageCode + 4) return -1;
  const uint8_t *h = image + kImageHeader;
  for (unsigned i = 0; i < 7; ++i)
    if (h[i] != magic[i]) return -2;
  const uint32_t code = le32(h + 48);
  if (!code || code > kImageMaxCode || (code & 3) || code > size - kImageCode) return -3;
  uint32_t sum = 0;
  for (uint32_t i = 0; i < code; ++i) sum += image[kImageCode + i];
  if (sum != le32(h + 52)) return -4;
  *codeBytes = code;
  return 0;
}

// {0x5c, 0x06, magic[7], chip 0x8140, source 0x2345, destination 0x40, code size, entry, pid/vid, version, ..., the code's word sum
// at +53, the byte sum of bytes 1..63 at +64}: 66 bytes.
inline void headerCommand(uint8_t out[kHeaderWire], const uint8_t *image, uint32_t codeBytes)
{
  const uint8_t *h = image + kImageHeader;
  zero(out, kHeaderWire);
  out[0] = kRegBoot;
  uint8_t *c = out + 1;
  c[0] = kRomHeader;
  for (unsigned i = 0; i < 7; ++i) c[1 + i] = h[i];
  putLe16(c + 8, 0x8140);
  putLe32(c + 10, 0x2345);
  putLe32(c + 14, 0x40);
  putLe32(c + 18, codeBytes);
  for (unsigned i = 0; i < 4; ++i) c[22 + i] = h[21 + i];   // entry point
  for (unsigned i = 0; i < 4; ++i) c[26 + i] = h[25 + i];   // product and vendor id
  c[30] = h[29];
  c[31] = h[30];                                            // version
  uint32_t words = 0;
  for (uint32_t i = 0; i < codeBytes; i += 4) words += le32(image + kImageCode + i);
  putLe32(c + 53, words);
  c[64] = sum8(c + 1, 63);
}

// The data block for the code at offset: 513 bytes to write; returns the code bytes it carries (0: offset past the end).
inline unsigned dataCommand(uint8_t out[kDataWire], const uint8_t *image, uint32_t codeBytes, uint32_t offset)
{
  if (offset >= codeBytes) return 0;
  const unsigned n = codeBytes - offset < kDataChunk ? codeBytes - offset : kDataChunk;
  zero(out, kDataWire);
  out[0] = kRegBoot;
  out[1] = kRomData;
  putBe32(out + 2, offset);
  putBe32(out + 6, n);
  for (unsigned i = 0; i < n; ++i) out[10 + i] = image[kImageCode + offset + i];
  return n;
}

// A runtime message with its register byte, 67 bytes to write: {0x32, 0, channel, source, 0x80, destination, cmd, length, payload, the byte
// sum of bytes 2.. up to the payload's end}. Channel 0x4e carries the control commands, 0x4f the authentication messages. Returns
// false for a payload over 57 bytes.
constexpr uint8_t kChannelControl = 0x4e, kChannelAuth = 0x4f;
inline bool message(uint8_t out[kCommandWire], uint8_t channel, uint8_t cmd, const uint8_t *payload, unsigned length,
                    uint8_t source = 0x31, uint8_t destination = 0x38)
{
  if (length > kCommandWire - 10) return false;
  zero(out, kCommandWire);
  out[0] = kRegRuntime;
  uint8_t *f = out + 1;
  f[0] = 0x32; f[2] = channel; f[3] = source; f[4] = 0x80; f[5] = destination;
  f[6] = cmd; f[7] = uint8_t(length);
  for (unsigned i = 0; i < length; ++i) f[8 + i] = payload[i];
  f[8 + length] = sum8(f + 2, 6 + length);
  return true;
}
// A control command of one value byte.
inline void command(uint8_t out[kCommandWire], uint8_t cmd, uint8_t value) { message(out, kChannelControl, cmd, &value, 1); }

// Authentication (CoverAuth.h), the frames of the Linux driver: the cover's request (vendor kind 0x24) gets the init {0x31, "MIAUTH"};
// the cover's init reply (0x31, its 16-byte UID at +8) gets s3t1 {0x32: key meta 00 00 00 02, a fixed 16-byte host challenge} ("offline
// auth"); the cover's challenge (0x32, 16 bytes at +22) gets s5t1 {0x33: a 16-byte token}, made by the tablet's devauth application.
enum : uint8_t { kAuthInit = 0x31, kAuthS3t1 = 0x32, kAuthS5t1 = 0x33 };
inline void authInit(uint8_t out[kCommandWire])
{
  static const uint8_t miauth[6] = {'M', 'I', 'A', 'U', 'T', 'H'};
  message(out, kChannelAuth, kAuthInit, miauth, sizeof miauth);
}
inline void authS3t1(uint8_t out[kCommandWire])
{
  static const uint8_t payload[20] = {0x00, 0x00, 0x00, 0x02, 0x80, 0x3d, 0x84, 0x36, 0x29, 0x82, 0xde, 0x6a,
                                      0x0e, 0x68, 0x1d, 0x3d, 0x6b, 0x32, 0xa5, 0xa6};
  message(out, kChannelAuth, kAuthS3t1, payload, sizeof payload);
}

inline void authS5t1(uint8_t out[kCommandWire], const uint8_t token[16]) { message(out, kChannelAuth, kAuthS5t1, token, 16); }

struct Command {
  uint8_t cmd, value;
  const char *what;
  uint8_t destination = 0x38;

  void encode(uint8_t wire[kCommandWire]) const
  {
    switch (cmd) {
    case kCmdQueryVersion:
      message(wire, kChannelControl, cmd, &value, 1, 0x30, destination);
      break;
    case kCmdEdgeFilter: {
      static constexpr uint8_t params[] = {0x20, 0x34, 0x62, 0xa0, 0x09, 0xbe};
      message(wire, kChannelControl, cmd, params, sizeof params);
      break;
    }
    case kAuthInit: authInit(wire); break;
    default: command(wire, cmd, value); break;
    }
  }
};

// Keep the power-on and attach refresh first for 0x43, then use the additional steps from the stock Android attach capture
// (android-ref-20261120, 01-dmesg.txt:11138-11161). Other states keep the usual LED, touchpad and backlight order.
constexpr uint8_t kAndroidAttachState = 0x43;
constexpr unsigned kMaxAttachCommands = 10;
inline unsigned attachCommands(bool caps, uint32_t touchpad, uint32_t backlight, Command (&out)[kMaxAttachCommands],
                               uint8_t attachState = 0)
{
  const bool android = attachState == kAndroidAttachState;
  unsigned n = 0;
  out[n++] = {kCmdKeyboardPower, 1, "keyboard power"};
  if (android) {
    out[n++] = {kCmdQueryAttach, 1, "refresh cover attach state (0x43)"};
    out[n++] = {kCmdQueryVersion, 0, "MCU version query", 0x18};
    if (touchpad != 2) out[n++] = {kCmdTouchpad, uint8_t(touchpad), "touchpad"};
    out[n++] = {kCmdEdgeFilter, 0, "edge-filter parameters"};
  }
  out[n++] = {kCmdIndicator, caps ? kLedCapsOn : kLedCapsOff, "caps lock LED"};
  if (android) {
    out[n++] = {kAuthInit, 0, "proactive MIAUTH init"};
    out[n++] = {kCmdQueryVersion, 0, "keyboard identity query"};
  } else if (touchpad != 2) {
    out[n++] = {kCmdTouchpad, uint8_t(touchpad), "touchpad"};
  }
  out[n++] = {kCmdIndicator, kLedMicOff, "mic LED"};
  if (backlight <= 100) out[n++] = {kCmdBacklight, uint8_t(backlight), "backlight"};
  return n;
}

// ---------------------------------------------------------------------------------------------------------------------- frames
struct Report {
  uint8_t id, length;   // length in the frame, ID included
  const uint8_t *bytes;
};
enum class Frame : uint8_t { empty, reports, badMagic, badType, unknownId, overrun };
inline const char *frameName(Frame f)
{
  switch (f) {
  case Frame::empty: return "empty";
  case Frame::reports: return "reports";
  case Frame::badMagic: return "bad magic";
  case Frame::badType: return "bad frame type";
  case Frame::unknownId: return "unknown report id";
  case Frame::overrun: return "report past the frame";
  }
  return "?";
}

// The size of a report in a piano frame by its ID (0: not a known ID); rest is what is left of the frame.
inline unsigned reportSize(uint8_t id, unsigned rest)
{
  switch (id) {
  case kIdMouse: return kMouseBytes;
  case kIdKeyboard: return kKeyboardBytes;
  case kIdConsumer: return 5;
  case kIdTouchpad: return kTouchpadBytes;
  case 0x22: return 16;
  case 0x23: return 32;
  case 0x24: case 0x26: return rest;
  default: return 0;
  }
}

// The frame's trailer checksum (byte 67 = sum8 of bytes 2..66), seen on the captured frames; not a condition for anything.
inline bool frameSumOk(const uint8_t frame[kFrameBytes]) { return sum8(frame + 2, kFrameBytes - 3) == frame[kFrameBytes - 1]; }

// Splits one frame into its reports (at most capacity). The last byte belongs to the transport checksum.
inline Frame unpackFrame(const uint8_t frame[kFrameBytes], Report *out, unsigned capacity, unsigned *count)
{
  *count = 0;
  if (frame[0] == 0x00 || frame[0] == 0xff) return Frame::empty;   // nothing pending (a read without an edge)
  if ((frame[0] & 0x7f) != 0x57) return Frame::badMagic;
  const uint8_t type = frame[2];
  if (!type) return Frame::empty;
  if (type != 0x39 && type != 0x4a && type != 0x5b && type != 0x6c) return Frame::badType;
  constexpr unsigned end = kFrameBytes - 1;
  for (unsigned at = 3; at < end && frame[at];) {
    const unsigned size = reportSize(frame[at], end - at);
    if (!size) return Frame::unknownId;
    if (size > end - at) return Frame::overrun;
    if (*count < capacity) out[(*count)++] = {frame[at], uint8_t(size), frame + at};
    at += size;
  }
  return *count ? Frame::reports : Frame::empty;
}

enum class Vendor : uint8_t { none, attach, accel, authRequest, authInit, authChallenge, ack, state, other };
inline const char *vendorName(Vendor v)
{
  switch (v) {
  case Vendor::none: return "-";
  case Vendor::attach: return "attach";
  case Vendor::accel: return "accelerometer";
  case Vendor::authRequest: return "auth request";
  case Vendor::authInit: return "auth init";
  case Vendor::authChallenge: return "auth challenge";
  case Vendor::ack: return "command ack";
  case Vendor::state: return "command state";
  case Vendor::other: return "other";
  }
  return "?";
}
// A vendor message (IDs 0x22, 0x23, 0x24, 0x26): its kind and, for an attach message, the state (1 on, 0 off). Under 12 bytes or
// without the 0x38 0x80 route it is "other" (Linux ignores those). Ubuntu's WN8030 driver calls byte 9 bit 0 the MCU connected
// bit; SW_TABLET_MODE is its inverse.
inline bool connectedBit(uint8_t state) { return (state & 1u) != 0; }
// Only a2 carries the attach verdict. 0x03 is still probing and the 0x28 hello
// alone says nothing about whether this cover remains usable.
enum class KeyboardLink : uint8_t { detached, ok, failed };
inline KeyboardLink keyboardLink(uint8_t state)
{
  if (!connectedBit(state)) return KeyboardLink::detached;
  if (state & 0x30) return KeyboardLink::ok;
  return state & 0x40 ? KeyboardLink::failed : KeyboardLink::detached;
}
inline const char *linkName(KeyboardLink link)
{
  return link == KeyboardLink::ok ? "ok" : link == KeyboardLink::failed ? "failed" : "detached";
}
inline bool tabletMode(uint8_t state) { return !connectedBit(state); }
// The Ubuntu DT describes the folio switch as GPIO_ACTIVE_LOW: the idle/open level is high.
// Keep this conversion in the portable header so the host tests cover the polarity used by the
// MMIO driver as well as the WN8030 report decoder.
inline bool hallOpenFromRaw(uint32_t raw, bool activeLow) { return activeLow ? (raw & 1u) != 0 : (raw & 1u) == 0; }
// The Android queries come back with the same 0x30 route and kind 0x01.
inline const char *versionReply(const Report &r)
{
  if (r.id != 0x22 && r.id != 0x23 && r.id != 0x24 && r.id != 0x26) return nullptr;
  if (r.length < 7 || r.bytes[1] != 0x30 || r.bytes[3] != 0x80 || r.bytes[4] != kCmdQueryVersion) return nullptr;
  if (r.bytes[2] == 0x18) return "MCU version";
  if (r.bytes[2] == 0x38) return "keyboard identity";
  return nullptr;
}

inline Vendor vendorKind(const Report &r, int *attached)
{
  *attached = -1;
  if (r.id != 0x22 && r.id != 0x23 && r.id != 0x24 && r.id != 0x26) return Vendor::none;
  if (r.length < 12 || r.bytes[2] != 0x38 || r.bytes[3] != 0x80) return Vendor::other;
  switch (r.bytes[4]) {
  case 0xa2: *attached = connectedBit(r.bytes[9]) ? 1 : 0; return Vendor::attach;
  case 0x64: return Vendor::accel;
  case 0x24: return Vendor::authRequest;
  case 0x31: return Vendor::authInit;
  case 0x32: return Vendor::authChallenge;
  case 0xf0: return Vendor::ack;
  case kCmdTouchpad: case kCmdBacklight: case kCmdKeyboardPower: case kCmdIndicator: return Vendor::state;
  default: return Vendor::other;
  }
}
// The 16 bytes an authentication message carries: the UID of an init reply (at +8), the challenge (at +22). Null when the report is too
// short for them, and for any other message.
inline const uint8_t *authPayload(Vendor v, const Report &r)
{
  const unsigned at = v == Vendor::authInit ? 8 : v == Vendor::authChallenge ? 22 : 0;
  return at && r.length >= at + 16 ? r.bytes + at : nullptr;
}

// ---------------------------------------------------------------------------------------------------------- the keyboard report
// What goes to macOS for each controller keyboard report {5, modifiers, 0, six usages}: the same 9 bytes, except
//   - a report with ErrorRollOver (or POST Fail / Undefined: usages 1..3) in a key slot keeps the keys last sent, with the new
//     modifiers: the controller has more keys down than it can list, and the previous set is the best known state (Linux's HID core
//     ignores such an array the same way; macOS would see every held key released and pressed again);
//   - with fnRow: Right Ctrl (modifier bit 4) held makes 1..0, -, = (usages 0x1e..0x27, 0x2d, 0x2e) into F1..F12 (0x3a..0x45). A key
//     so made stays an F key until it is released, whatever Ctrl does meanwhile, and Right Ctrl is not reported while any is held
//     (no stray digit, no stuck F key, no Ctrl+F chord).
constexpr uint8_t kModLeftCtrl = 1u << 0, kModRightCtrl = 1u << 4;
class Keys {
 public:
  bool fnRow = false;
  // Returns true on rollover, when the input key slots cannot be used to detect new presses.
  bool filter(const uint8_t *in, uint8_t out[kKeyboardBytes] = nullptr)
  {
    bool rollover = false;
    for (unsigned i = 3; i < kKeyboardBytes; ++i) rollover |= in[i] >= 1 && in[i] <= 3;
    if (rollover) ++rollovers_;
    state_.keyboard(in + 1, rollover, fnRow);
    state_.reports(keys_, media_);
    if (out) for (unsigned i = 0; i < kKeyboardBytes; ++i) out[i] = keys_[i];
    return rollover;
  }
  bool consumer(uint16_t usage)
  {
    const bool changed = state_.consumer(usage, fnRow);
    state_.reports(keys_, media_);
    return changed;
  }
  uint16_t consumerUsage() const { return state_.mediaAsConsumer; }
  // A single WN8030 report can change both HID collections. A repeated
  // snapshot has no new press. Commit each collection only on delivery.
  template<class Send> void deliver(Send send)
  {
    publish(keys_, lastKeys_, send);
    publish(media_, lastMedia_, send);
  }
  // A shortcut, Left Control + usage, on top of what is held: Control down, the key down, the key up, Control up (four reports,
  // so the system sees the modifier before the key). Leave a full array or an already held arrow alone.
  unsigned shortcut(uint8_t usage, uint8_t out[4][kKeyboardBytes]) const
  {
    for (unsigned r = 0; r < 4; ++r) {
      out[r][0] = kIdKeyboard;
      out[r][1] = r < 3 ? uint8_t(keys_[1] | kModLeftCtrl) : keys_[1];
      out[r][2] = keys_[2];
      for (unsigned i = 0; i < 6; ++i) out[r][3 + i] = keys_[3 + i];
    }
    unsigned slot = 0;
    while (slot < 6 && keys_[3 + slot]) {
      if (keys_[3 + slot] == usage) return 0;
      ++slot;
    }
    if (slot == 6) return 0;
    out[1][3 + slot] = usage;
    return 4;
  }
  // Whether a report puts a key down that was not down before (a modifier alone does not count), for the typing guard.
  static bool newKey(const uint8_t *before, const uint8_t *now)
  {
    for (unsigned i = 3; i < kKeyboardBytes; ++i) {
      if (now[i] <= 3) continue;
      bool held = false;
      for (unsigned j = 3; j < kKeyboardBytes && !held; ++j) held = before[j] == now[i];
      if (!held) return true;
    }
    return false;
  }
  // Forget physical state immediately. A refused release leaves the last
  // delivered collection dirty until the next real report reconciles it.
  void reset(bool keysUp = true, bool mediaUp = true)
  {
    state_ = {};
    state_.reports(keys_, media_);
    if (keysUp) for (unsigned i = 0; i < kKeyboardBytes; ++i) lastKeys_[i] = keys_[i];
    if (mediaUp) for (unsigned i = 0; i < kConsumerBytes; ++i) lastMedia_[i] = media_[i];
  }
  const uint8_t *sent() const { return keys_ + 3; }
  uint32_t rollovers() const { return rollovers_; }
  uint16_t fnHeld() const { return state_.fnHeld(); }

 private:
  template<size_t N, class Send>
  static void publish(const uint8_t (&now)[N], uint8_t (&last)[N], Send send)
  {
    for (unsigned i = 0; i < N; ++i) {
      if (now[i] == last[i]) continue;
      if (send(now, N))
        for (unsigned j = 0; j < N; ++j) last[j] = now[j];
      break;
    }
  }
  KeyState state_;
  uint8_t keys_[kKeyboardBytes] = {kIdKeyboard}, lastKeys_[kKeyboardBytes] = {kIdKeyboard};
  uint8_t media_[kConsumerBytes] = {kIdConsumer}, lastMedia_[kConsumerBytes] = {kIdConsumer};
  uint32_t rollovers_ = 0;
};

// ----------------------------------------------------------------------------------------------- the multitouch route
// The cover trackpad's Apple-multitouch publication (piano-keyboard-mt=1, the default; =0 the byte-identical plain wheel
// + Control+arrow fallback): what the counted contacts become on MtHid.h's trackpad device (PianoKeyboard.cpp publishes
// it with an Apple identity at our location 0x504b4d00 'PKM' and the 94 x 42 mm surface answers, and PianoKeyboard.json's
// codeless "PianoCoverMultitouch" personality binds TopCase's AppleMultitouchTrackpadHIDEventDriver), so momentum scrolling,
// pinch, rotate, secondary click and three-finger swipes are native. The split is the former panel router's (RAM-proven):
//   - only counted contacts (Wn8030Piano.h Pointer: palms, the resting thumb and a typing-ignored touch are out before
//     this sees them, so the 250 ms disable-while-typing guard gates the MT frames too - the plugin does no
//     disable-while-typing for an external trackpad);
//   - two or more counted fingers claim the frame: every counted finger is tracked start -> touching, a missing one is
//     lifted once and left out, and when fewer than two remain the gesture ends (the end sequence: everything tracked
//     lifts, gone 10 ms later with the type undefined, empty 20 ms later - TouchMt's mtEnd); a finger still counted
//     afterwards moves nothing until every finger is up (no cursor jump);
//   - physical buttons are the plain pointer's, claimed or not (a press with two fingers together is its right button):
//     the header's left-press bit (still written, as a claimed tap's header pulse is) reaches nothing under TopCase's
//     trackpad class, whose pointer call skips it while header byte 7 bit 1 is set and which strips the header (W-176);
//   - one finger plus taps of a touch that was never claimed stay the plain pointer: no double cursor move;
//   - except one finger that lands while macOS may still hold the button of a three-finger drag (kDragHoldMs): its strokes go out here.
// The coordinate map (Part 2 of COVER-TRACKPAD-APPLE-MT-REA.md): the pad is X 0..3199 over 94 mm, Y 0..2135 over 42 mm;
// the MT frame is fixed X -4067..4067, Y -2603..2603 with y UP (the pad's y points down), so per axis, centred, clamped:
//   xUnit = (x - 1599) * 8134 / 3199  and  yUnit = (1067 - y) * 5206 / 2135;
// the surface answers (9400 x 4200, 0.01 mm) are what the plugin converts the units back with.
constexpr uint32_t kMtCoverLocationId = 0x504b4d00;                              // 'PKM'
constexpr uint32_t kMtCoverSurfaceWidth = 9400, kMtCoverSurfaceHeight = 4200;    // 0.01 mm
// Accessibility's three-finger drag (MultitouchHID of 27.3, MTTapDragManager): after the lift the button stays down for 625 ms
// (_gTimingPrefs + 0x58), so that the hand can be set down again, looked at every 25 ms (MTChordCyclingParameters + 4). The first
// movement of one finger on the same trackpad ends it: the button goes up before the pointer moves. A finger that macOS sees on another
// device, our plain pointer, drags the window on until the time is over (W-539). With the 20 ms of the end sequence, and a pad report:
constexpr uint32_t kDragHoldMs = 700;
constexpr unsigned kDragFingers = 3;
constexpr unsigned kCoverMtFrames = 4;   // a claimed tap's pulse and lift, then gone and empty
constexpr unsigned kMtFrameFingers = 2 * kFingers;   // a transition frame: kFingers lifts + kFingers starts
                                                     // (MtHid.h's mtFrame takes up to 10 fingers a frame)

struct CoverMtFrame {
  pianotouch::MtFinger f[kMtFrameFingers] = {};
  unsigned n = 0;
  uint8_t button = 0;   // the header's left-press bit (mtFrame carries bit 0 only)
  uint32_t dtMs = 0;    // after the frame that triggered it (the end sequence's later frames)
};
struct CoverMtOut {
  bool claimed = false;   // the frame is the multitouch path's: the plain pointer engine emits nothing
  CoverMtFrame frames[kCoverMtFrames];
  unsigned frameCount = 0;
};

inline int32_t mtCoverX(int32_t x)
{
  const int64_t v = (int64_t(x) - int64_t(kTouchXMax) / 2) * (pianotouch::kMtMaxX - pianotouch::kMtMinX) / int64_t(kTouchXMax);
  return v < pianotouch::kMtMinX ? pianotouch::kMtMinX : v > pianotouch::kMtMaxX ? pianotouch::kMtMaxX : int32_t(v);
}
inline int32_t mtCoverY(int32_t y)   // the pad's y points down, the MT surface's up
{
  const int64_t v = (int64_t(kTouchYMax) / 2 - int64_t(y)) * (pianotouch::kMtMaxY - pianotouch::kMtMinY) / int64_t(kTouchYMax);
  return v < pianotouch::kMtMinY ? pianotouch::kMtMinY : v > pianotouch::kMtMaxY ? pianotouch::kMtMaxY : int32_t(v);
}

// How far a finger of a multitouch frame goes before its movement counts as user activity (PianoHidActivity.h, W-186), in the frame's
// units: 4.4 mm, the travel that still is a tap (PointerConfig::tapTravel, 150 X counts at 34 a mm; Y has 51).
constexpr int32_t kMtActivityMoveX = 150 * (pianotouch::kMtMaxX - pianotouch::kMtMinX) / int32_t(kTouchXMax);
constexpr int32_t kMtActivityMoveY = 225 * (pianotouch::kMtMaxY - pianotouch::kMtMinY) / int32_t(kTouchYMax);

// One multitouch tracker (Pointer owns one, gated by PointerConfig::mt). Integer only, no allocation, no I/O:
// tests/cover_mt_host.cpp runs it with the frame encoding on the host.
class CoverMt {
 public:
  bool active() const { return mode_ != Mode::idle; }
  unsigned gestures() const { return gestures_; }
  unsigned frames() const { return framesSent_; }
  // macOS may still hold the button of a three-finger drag.
  bool mayDrag(uint64_t ms) const { return mayDrag_ && ms - endMs_ < kDragHoldMs; }

  // The counted fingers of a touch this device does not have yet: the plain pointer's; kept back while they may still become something
  // else (a tap, a scroll whose lower finger is undecided: no device moves); or this device's.
  enum class Lone : uint8_t { plain, wait, take };

  // This frame's counted contacts (ids with their pad positions, desktop orientation), the left-press bit and the
  // typing verdict: what to send into `o`. A touch the typing guard ignored claims nothing.
  void update(const uint8_t *ids, const int32_t *xs, const int32_t *ys, unsigned fingers, bool press, bool ignored, Lone lone,
              CoverMtOut *o)
  {
    o->claimed = false;
    o->frameCount = 0;
    switch (mode_) {
    case Mode::idle:
      if (ignored || !fingers || lone == Lone::plain) return;
      if (lone == Lone::wait) {
        o->claimed = true;
        return;
      }
      count_ = most_ = 0;
      least_ = fingers < 2 ? 1 : 2;
      ++gestures_;
      mode_ = Mode::multi;
      refresh(ids, xs, ys, fingers);
      emit(o, press);
      o->claimed = true;
      return;
    case Mode::multi: {
      pianotouch::MtFinger before[kFingers];
      const unsigned beforeN = count_;
      for (unsigned i = 0; i < count_; ++i) before[i] = tracked_[i];
      refresh(ids, xs, ys, fingers);
      if (count_ >= 2) least_ = 2;
      if (count_ >= least_) {
        emit(o, press);
        o->claimed = true;
        return;
      }
      // Fewer than two left (none, of one finger's): the gesture ends. The end covers what was tracked before this frame's refresh (TouchMt's
      // mtEnd lifts the still-down finger too); it waits for the tap decision in finalize(), in this same touch().
      pendingN_ = beforeN;
      for (unsigned i = 0; i < beforeN; ++i) pending_[i] = before[i];
      count_ = 0;
      mode_ = Mode::pending;
      o->claimed = true;
      return;
    }
    case Mode::pending:   // finalize() resolves it within the same touch(); a stray one just stays held
    case Mode::inert:
      o->claimed = true;
      if (mode_ == Mode::inert && !fingers) mode_ = Mode::idle;   // the hold ends when every finger is up
      return;
    }
  }

  // The pending end of a claimed gesture, once the tap decision is in: a tap is the header's pulse (the fingers touching
  // with the button down, then lifting with it clear), gone 10 ms later, empty 20 ms later. A finger still counted keeps
  // the hold (inert) until every finger is up. At most kCoverMtFrames frames (4: pulse, lift, gone, empty). Returns
  // whether the tap's pulse went out: false when a finger had already ended the gesture before the last one lifted
  // (the staggered lift, whose tap the plain device then sends), so the caller never double-sends a tap.
  // `still`: the touch went no farther than a tap may, so if macOS held a drag's button, its time starts again.
  bool finalize(uint8_t tap, bool anyDown, uint64_t ms, bool still, CoverMtOut *o)
  {
    if (mode_ != Mode::pending) return false;
    mayDrag_ = most_ >= kDragFingers || (still && mayDrag_);
    endMs_ = ms;
    unsigned at = o->frameCount;   // update() put nothing there while pending
    bool pulsed = false;
    if (tap && at < kCoverMtFrames) {
      CoverMtFrame &fr = o->frames[at++];
      fr.button = 1;
      for (unsigned i = 0; i < pendingN_; ++i) {
        pianotouch::MtFinger f = pending_[i];
        f.state = pianotouch::kMtStateTouching;
        fr.f[fr.n++] = f;
      }
      ++framesSent_;
      pulsed = true;
    }
    if (at < kCoverMtFrames) {
      CoverMtFrame &fr = o->frames[at++];
      for (unsigned i = 0; i < pendingN_; ++i) {
        pianotouch::MtFinger f = pending_[i];
        lifted(f);
        fr.f[fr.n++] = f;
      }
      ++framesSent_;
    }
    if (at < kCoverMtFrames) {
      CoverMtFrame &fr = o->frames[at++];
      fr.dtMs = 10;
      for (unsigned i = 0; i < pendingN_; ++i) {
        pianotouch::MtFinger f = pending_[i];
        lifted(f);
        f.state = pianotouch::kMtStateGone;
        f.type = pianotouch::kMtTypeUndefined;
        fr.f[fr.n++] = f;
      }
      ++framesSent_;
    }
    if (at < kCoverMtFrames) o->frames[at++].dtMs = 20;   // empty: no fingers, the gesture is over
    o->frameCount = at;
    o->claimed = true;
    mode_ = anyDown ? Mode::inert : Mode::idle;
    pendingN_ = 0;
    return pulsed;
  }

  // A detach or a blank: everything tracked lifts, gone, empty; nothing is claimed.
  void release(CoverMtOut *o)
  {
    o->claimed = false;
    o->frameCount = 0;
    const pianotouch::MtFinger *set = mode_ == Mode::pending ? pending_ : tracked_;
    const unsigned n = mode_ == Mode::pending ? pendingN_ : count_;
    const bool had = mode_ == Mode::multi || mode_ == Mode::pending;
    mode_ = Mode::idle;
    count_ = pendingN_ = 0;
    if (!had || !n) return;
    end(set, n, o);
    framesSent_ += o->frameCount;
  }

  static void end(const pianotouch::MtFinger *set, unsigned n, CoverMtOut *o)
  {
    unsigned at = 0;
    {
      CoverMtFrame &fr = o->frames[at++];
      for (unsigned i = 0; i < n; ++i) {
        pianotouch::MtFinger f = set[i];
        lifted(f);
        fr.f[fr.n++] = f;
      }
    }
    {
      CoverMtFrame &fr = o->frames[at++];
      fr.dtMs = 10;
      for (unsigned i = 0; i < n; ++i) {
        pianotouch::MtFinger f = set[i];
        lifted(f);
        f.state = pianotouch::kMtStateGone;
        f.type = pianotouch::kMtTypeUndefined;
        fr.f[fr.n++] = f;
      }
    }
    o->frames[at++].dtMs = 20;   // empty
    o->frameCount = at;
  }

 private:
  enum class Mode : uint8_t { idle, multi, pending, inert };

  static void lifted(pianotouch::MtFinger &f)
  {
    f.state = pianotouch::kMtStateLift;
    f.major = f.minor = f.size = f.pressure = 0;
  }
  // This frame's counted contacts against the tracked ones: the missing ones kept (their last state, for emit's lift,
  // which heads the frame), the rest touching at their new place, new ones started (the lowest finger number and the
  // first finger type not in use, as TouchMt assigns).
  void refresh(const uint8_t *ids, const int32_t *xs, const int32_t *ys, unsigned fingers)
  {
    bool missing[kFingers] = {};
    liftedN_ = 0;
    for (unsigned i = 0; i < count_; ++i) {
      bool present = false;
      for (unsigned j = 0; j < fingers; ++j) present = present || ids[j] == trackedIds_[i];
      if (!present) lifted_[liftedN_++] = tracked_[i];
      missing[i] = !present;
    }
    pianotouch::MtFinger next[kFingers];
    uint8_t nextIds[kFingers] = {};
    unsigned nn = 0;
    for (unsigned j = 0; j < fingers && nn < kFingers; ++j) {
      int at = -1;
      for (unsigned i = 0; i < count_; ++i)
        if (!missing[i] && trackedIds_[i] == ids[j]) { at = int(i); break; }
      if (at >= 0) {
        next[nn] = tracked_[at];
        next[nn].state = pianotouch::kMtStateTouching;
      } else {
        next[nn] = newFinger(next, nn);
      }
      next[nn].x = mtCoverX(xs[j]);
      next[nn].y = mtCoverY(ys[j]);
      nextIds[nn] = ids[j];
      ++nn;
    }
    count_ = nn;
    if (nn > most_) most_ = nn;
    for (unsigned i = 0; i < nn; ++i) {
      trackedIds_[i] = nextIds[i];
      tracked_[i] = next[i];
    }
  }
  pianotouch::MtFinger newFinger(const pianotouch::MtFinger *sent, unsigned sentN) const
  {
    pianotouch::MtFinger f = {};
    for (uint8_t s = 1; s <= 15; ++s) {
      bool used = false;
      for (unsigned i = 0; i < count_; ++i) used = used || tracked_[i].id == s;
      for (unsigned i = 0; i < sentN; ++i) used = used || sent[i].id == s;
      if (!used) { f.id = s; break; }
    }
    static const uint8_t kTypes[5] = {pianotouch::kMtTypeIndex, pianotouch::kMtTypeMiddle, pianotouch::kMtTypeRing,
                                      pianotouch::kMtTypeLittle, pianotouch::kMtTypeThumb};
    f.type = pianotouch::kMtTypeUndefined;
    for (uint8_t t : kTypes) {
      bool used = false;
      for (unsigned i = 0; i < count_; ++i) used = used || tracked_[i].type == t;
      for (unsigned i = 0; i < sentN; ++i) used = used || sent[i].type == t;
      if (!used) { f.type = t; break; }
    }
    f.state = pianotouch::kMtStateStart;
    f.major = pianotouch::kMtMajor;
    f.minor = pianotouch::kMtMinor;
    f.size = pianotouch::kMtSize;
    f.pressure = pianotouch::kMtPressure;
    return f;
  }
  // One frame: the tracked ones missing from this frame's list lifted first, then the tracked ones (start or touching).
  // Every record fits: kFingers lifts + kFingers starts is what kMtFrameFingers reserves, so a replaced finger's
  // start is never dropped off its first frame (it would surface as touching without a start).
  void emit(CoverMtOut *o, bool press)
  {
    if (o->frameCount >= kCoverMtFrames) return;
    CoverMtFrame &fr = o->frames[o->frameCount++];
    fr.button = press ? 1 : 0;
    for (unsigned i = 0; i < liftedN_ && fr.n < kMtFrameFingers; ++i) {
      pianotouch::MtFinger f = lifted_[i];
      lifted(f);
      fr.f[fr.n++] = f;
    }
    for (unsigned i = 0; i < count_ && fr.n < kMtFrameFingers; ++i) fr.f[fr.n++] = tracked_[i];
    ++framesSent_;
  }

  Mode mode_ = Mode::idle;
  uint8_t trackedIds_[kFingers] = {};
  pianotouch::MtFinger tracked_[kFingers] = {}, pending_[kFingers] = {}, lifted_[kFingers] = {};
  unsigned count_ = 0, pendingN_ = 0, liftedN_ = 0;
  unsigned least_ = 2, most_ = 0;   // the fingers that keep this gesture going; the most it has had
  bool mayDrag_ = false;            // it ended at endMs_ in a way that macOS may hold a drag's button
  uint64_t endMs_ = 0;
  unsigned gestures_ = 0, framesSent_ = 0;
};

// When the pad took a frame: macOS takes a finger's speed from these times (TrackpadMT.h FrameClock,
// onepluspad-2pro-macos f5622223824700cae9069e023ca75560da193cf3). The WN8030 I2C link gives no scan time,
// packs up to two 0x19 reports into one 68-byte frame, and serve() drains up to eight frames in one go;
// Xiaomi Touch scans every 6 to 8 ms (mean 7.89 ms over 846 active intervals), so frames read together
// after a pause keep 6 ms between them and the lead falls back to the time of reading within half a second.
struct MtFrameClock {
  static constexpr uint64_t kMinScanMs = 6;
  bool started = false;
  uint64_t lastMs = 0;
  int64_t ahead = 0;   // of the time of reading, in 100 us

  void reset() { *this = {}; }

  void paced(uint64_t nowMs)
  {
    const uint64_t earliest = lastMs + kMinScanMs;
    ahead = started && earliest > nowMs ? int64_t(10 * (earliest - nowMs)) : 0;
  }

  uint64_t next(uint64_t nowMs)
  {
    const uint64_t ms = uint64_t(int64_t(10 * nowMs) + ahead) / 10;
    lastMs = started && ms <= lastMs ? lastMs + 1 : ms;
    started = true;
    return lastMs;
  }
};

// ------------------------------------------------------------------------------------------------------- the pointer for macOS
// macOS's HID event driver makes no pointer events of a touchpad's finger collections (UniXNU-sheng KeyboardCover.cpp: only Apple's
// own trackpads have a driver), so the touchpad becomes a relative mouse (HidDescriptors.h makeTouchpadDescriptor, 7 bytes, no
// report ID): {buttons (bit 0 left, 1 right, 2 middle), X LE16, Y LE16, wheel, AC pan}. macOS then accelerates it as a mouse of the
// declared resolution (HIDPointerResolution) and scrolls by the declared scroll resolution. Design from UniXNU-sheng Wn8030.c
// wn8030_pointer_report (one finger moves, two scroll, no jump when fingers change, palms lifted), for piano's 8-byte fingers, with:
//   - contacts: the first `contact count` (byte 26) of the three slots, as Linux's hid-multitouch reads this Windows-8 digitizer (a
//     contact not reported is lifted); a count of 0 right after one over three is that frame's continuation and changes nothing;
//     until the touchpad has sent a non-zero count the tip flags alone decide. A touching contact without confidence is a palm.
//   - scale: Y counts are scaled by 2/3 into X counts (the touchpad's HID descriptor: X 0..3199 over 94 mm, Y 0..2135 over 42 mm),
//     so a millimetre is the same on both axes; X counts per pointer count `divide` (1: 865 counts per inch of finger travel).
//   - scrolling: two fingers (three without gestures), one wheel / AC Pan count per `scrollCounts` X counts (5: ~0.15 mm, ten per
//     former line step), the direction of macOS's "natural" setting like a Mac trackpad (with natural on, the default, content
//     follows the fingers: fingers up = wheel up), `scrollInvert` flips both axes. The axis locks once 1.2 mm of travel shows one
//     dominant (twice the other), as Mac trackpads scroll straight; a diagonal start stays free. No inertia.
//   - the press (button 1): the left button, or the right one when it starts with two fingers down (kept until the press ends);
//     the second button is the right one; for `pressSettleMs` after the press changes the fingers move nothing (a clickpad's press
//     moves the contact). Two fingers more than `secondaryMm` apart press the left button (a finger resting elsewhere, not a
//     two-finger click).
//   - a resting thumb (`restingThumb`, 2026-11-12; decided once per contact since W-582, RestJudge below): a contact that came down in
//     the pad's bottom fifth (Y past `kRestY`, the edge nearest the user) and lies still beside a finger is not counted at all: it
//     neither makes a press a right click, nor turns one finger's motion into scrolling, nor moves the fingers' mean. In attend4 9 of
//     31 presses had two fingers down, all without motion and several with one at Y 1800-1914: right clicks where left ones were meant.
//   - taps (`tap`): a touch of at most `tapMs` (220; 180 before 2026-11-12), `tapTravel` X counts of travel (150, ~4.4 mm; 85
//     before) and no press is a click: one finger left, two right, three middle. A tap the `tapVeto` hook refuses (the kext's:
//     a finger on the touch screen meanwhile, PianoTouchClient.h) sends nothing: attend1's three cover taps (33-56 ms) each came
//     inside a screen tap, 11-16 ms before the screen's own click (two clicks for one).
//   - typing (`typingMs`): a touch that starts within that time after a key went down is ignored (no motion, scroll, tap or
//     gesture; the press still works), as libinput's disable-while-typing.
//   - gestures (`gestures`): three fingers moving 9 mm, mostly along one axis, once per three-finger touch: up = Mission Control,
//     down = App Exposé, left = the Space to the right, right = the Space to the left (a Mac trackpad's three-finger swipes; the
//     kext sends Control + arrow through the keyboard device). Off: three fingers scroll; the swipe is still recognised for the log.
//   - multitouch (`mt`, piano-keyboard-mt=1): two or more counted fingers are the multitouch device's (CoverMt below): momentum
//     scrolling, pinch, rotate, two-finger-tap secondary click and three-finger swipes from macOS's own stack. While a touch is
//     claimed the plain engine moves and scrolls nothing (no wheel, no Control+arrow; a claimed tap is a header pulse) but keeps
//     every physical button (press, two fingers pressing = right, the right bit): the header's bit reaches nothing under TopCase's
//     trackpad class (W-176). One finger plus unclaimed taps keep this device, a finger left over from a claimed gesture moves
//     nothing until every finger is up (it would jump), and a claimed tap whose gesture an earlier lift already ended is the plain
//     device's tap (never lost, never doubled). mt=0 is byte-identical legacy behavior.
//   - one finger within kDragHoldMs of a three-finger touch (W-539) is the multitouch device's too, as on a Mac's own trackpad, once it is
//     no tap any more (tapMs, tapTravel); until then the pointer waits, and a tap is the plain device's click, once, whatever "Tap to
//     click" says. Pressed before that, it stays the plain pointer's.
//   - one finger within kTapDragMs of a one-finger tap, where the tap was (W-618), holds the left button until every finger is up, once it
//     is no tap any more; until then the pointer waits, so a drag begins where the tap was. A second tap is a second click. macOS's own
//     drag ("Use trackpad for dragging") cannot do it here: its plug-in never sees one finger.
//   - a tap is one only when the fingers have really left (W-618, GitHub #49): about when a second finger lands the pad sends one report
//     without any contact, and the next has them again 4 to 11 ms later. The report that would end a tap therefore waits kLiftWaitMs (the
//     caller asks liftDue and calls lift); contacts that come back first go on with the touch, and the pointer does not jump to them.
constexpr unsigned kPointerBytes = 7;
constexpr int32_t kYNum = 2, kYDen = 3;
constexpr int32_t kRestY = int32_t(kTouchYMax) * 4 / 5;   // the bottom fifth (after invertY): where a resting thumb comes down

// Which contacts are a resting thumb, decided once per contact (W-582, GitHub #49; before, every frame asked only where it was: a scroll
// lost its lower finger on the way into the bottom fifth, and one that started there was a pointer move first).
//   - A contact that comes down above the zone is a finger until it lifts, wherever it goes.
//   - One that comes down in the zone is open. With nothing above it, it counts (alone, or several together), and leaving the zone makes
//     it, and the open ones counted with it, fingers.
//   - Beside a finger an open one is left out until it is decided: a finger once it has gone kRestMove itself; a thumb at a press, once
//     a finger has gone kRestOther, or kRestTogetherMs after a finger has gone kRestMove. Movement counts from the last landing or lift.
//   - A thumb stays one until it lifts, also when it is dragged along. Left alone it counts, and is a finger once it leaves the zone.
//   - An open one and a finger that came down within kRestTogetherMs of each other are the start of a scroll as well as a thumb and a
//     pointer: `hold()` keeps the pointer still meanwhile. What the finger went in that time is dropped, not made up for by a jump.
// Numbers and ideas from libinput 1.29.0 (MIT; nothing copied, see UPSTREAM): a second touch is a thumb when the other has gone 4.0 mm and
// it has not gone 1.5 (tp_gesture_detect_motion_gestures), its verdict stays (THUMB_STATE_SUPPRESSED), a lone one in the zone is freed by
// leaving it (tp_thumb_needs_jail), fingers landing within 100 ms belong together (THUMB_TIMEOUT). They are a hand's millimetres, not the
// pad's, so they are not scaled; its zone is the pad's (its lines at 85 and 92 %), and ours stays the fifth: thumbs lay at Y 1800-1914 in
// attend4, and 85 % is 1815. libinput uses the 100 ms for landing only; waiting that long for the movement too is ours, so that a short
// movement beside a thumb is not lost. It looks for no thumb at all on a pad under 50 mm high; attend4 needs one on this 42 mm pad.
constexpr int32_t kXPerMm = 34;                        // X counts; Y comes to them by kYNum / kYDen
constexpr int32_t kRestMove = kXPerMm * 3 / 2;         // 1.5 mm
constexpr int32_t kRestOther = kXPerMm * 4;            // 4.0 mm
constexpr uint32_t kRestTogetherMs = 100;
class RestJudge {
 public:
  // The touching contacts of a frame, and whether the pad is pressed.
  void frame(const uint8_t *ids, const int32_t *xs, const int32_t *ys, unsigned n, bool press, uint64_t ms)
  {
    Contact now[kFingers];
    bool changed = n != n_, finger = false, open = false;
    for (unsigned i = 0; i < n; ++i) {
      const Contact *was = nullptr;
      for (unsigned j = 0; j < n_ && !was; ++j)
        if (c_[j].id == ids[i]) was = &c_[j];
      changed = changed || !was;
      now[i] = was ? *was : Contact{ids[i], ys[i] < kRestY ? Kind::finger : Kind::open, xs[i], ys[i], ms};
      finger = finger || now[i].kind == Kind::finger;
      open = open || now[i].kind == Kind::open;
    }
    n_ = n;
    freed_ = false;
    if (changed) movedMs_ = 0;
    for (unsigned i = 0; i < n; ++i) {
      c_[i] = now[i];
      if (changed) { c_[i].x0 = xs[i]; c_[i].y0 = ys[i]; }
    }
    if (!finger) {
      const Kind counted = open ? Kind::open : Kind::thumb;
      bool left = false;
      for (unsigned i = 0; i < n; ++i) left = left || (c_[i].kind == counted && ys[i] < kRestY);
      for (unsigned i = 0; i < n && left; ++i)
        if (c_[i].kind == counted) c_[i].kind = Kind::finger;
      return;
    }
    bool moved = false, far = false;
    for (unsigned i = 0; i < n; ++i) {
      if (c_[i].kind != Kind::finger) continue;
      moved = moved || gone(c_[i], xs[i], ys[i], kRestMove);
      far = far || gone(c_[i], xs[i], ys[i], kRestOther);
    }
    if (moved && !movedMs_) movedMs_ = ms;
    const bool decide = press || far || (moved && ms - movedMs_ >= kRestTogetherMs);
    for (unsigned i = 0; i < n; ++i) {
      if (c_[i].kind != Kind::open) continue;
      if (gone(c_[i], xs[i], ys[i], kRestMove)) {
        c_[i].kind = Kind::finger;
        freed_ = true;
      } else if (decide) {
        c_[i].kind = Kind::thumb;
      }
    }
  }
  // Contact i of that frame is not counted: an open one beside a finger, a thumb beside anything else.
  bool out(unsigned i) const
  {
    for (unsigned j = 0; j < n_; ++j)
      if (c_[j].kind < c_[i].kind && (c_[i].kind == Kind::thumb || c_[j].kind == Kind::finger)) return true;
    return false;
  }
  bool hold() const
  {
    for (unsigned i = 0; i < n_; ++i)
      for (unsigned j = 0; j < n_; ++j)
        if (c_[i].kind == Kind::open && c_[j].kind == Kind::finger &&
            (c_[i].downMs > c_[j].downMs ? c_[i].downMs - c_[j].downMs : c_[j].downMs - c_[i].downMs) < kRestTogetherMs)
          return true;
    return false;
  }
  bool freed() const { return freed_; }   // that frame made a finger of one that was left out

 private:
  enum class Kind : uint8_t { finger, open, thumb };
  struct Contact {
    uint8_t id;
    Kind kind;
    int32_t x0, y0;    // where it was at the last landing or lift
    uint64_t downMs;
  };
  static bool gone(const Contact &c, int32_t x, int32_t y, int32_t far)
  {
    const int64_t dx = x - c.x0, dy = int64_t(y - c.y0) * kYNum / kYDen;
    return dx * dx + dy * dy >= int64_t(far) * far;
  }
  Contact c_[kFingers] = {};
  unsigned n_ = 0;
  uint64_t movedMs_ = 0;   // when a finger had gone kRestMove (0: none yet)
  bool freed_ = false;
};
struct PointerConfig {
  int32_t divide = 1;          // touchpad X counts per pointer count
  int32_t scrollCounts = 5;    // X counts of finger travel per wheel / AC Pan count
  bool tap = true;
  bool invertX = false, invertY = false, scrollInvert = false, axisLock = true, gestures = false;
  bool mt = false;             // piano-keyboard-mt: two or more counted fingers are the multitouch device's (CoverMt below)
  bool restingThumb = true;    // a thumb lying in the bottom fifth beside a finger is not counted (RestJudge)
  uint32_t typingMs = 250, pressSettleMs = 50;
  uint32_t tapMs = 220;        // a tap: at most this long ...
  uint32_t tapTravel = 150;    // ... and this much travel (X counts)
  uint32_t secondaryMm = 45;   // two fingers pressing farther apart than this: the left button
  // Asked before a tap is sent (the tap's duration in ms); true drops it. The kext's: a finger on the touch screen meanwhile.
  bool (*tapVeto)(void *context, uint32_t tapMs) = nullptr;
  void *tapVetoContext = nullptr;
};
enum class Swipe : uint8_t { none, up, down, left, right };
inline const char *swipeName(Swipe s)
{
  switch (s) {
  case Swipe::none: return "none";
  case Swipe::up: return "up (Mission Control, Control+Up)";
  case Swipe::down: return "down (App Expose, Control+Down)";
  case Swipe::left: return "left (the Space to the right, Control+Right)";
  case Swipe::right: return "right (the Space to the left, Control+Left)";
  }
  return "?";
}
// The keyboard usage (with Left Control) a swipe sends.
inline uint8_t swipeUsage(Swipe s)
{
  switch (s) {
  case Swipe::up: return 0x52;      // Up Arrow
  case Swipe::down: return 0x51;    // Down Arrow
  case Swipe::left: return 0x4f;    // Right Arrow: the next Space
  case Swipe::right: return 0x50;   // Left Arrow
  default: return 0;
  }
}
// One touch from the first finger down to the last one up, for the log.
struct Gesture {
  uint32_t ms, travel, moves, scrolls;   // duration; finger travel in X counts; pointer reports that moved, that scrolled
  int32_t x0, y0, x1, y1;                // where it started and ended (touchpad counts; the fingers' mean)
  uint8_t most, tap;                     // most fingers at once; the tap's button (1 left, 2 right, 4 middle; 0 none)
  bool pressed, typing;                  // the pad was pressed; ignored as typing
  uint8_t pressButton;                   // the press's button (1 left, 2 right; 0 no press)
  bool vetoed, rested;                   // a tap dropped by tapVeto; a resting thumb was left out
  bool dragged;                          // it held the button after a tap
  uint8_t gaps, gapCount, gapFlags[kFingers];   // reports without a contact it went on over; the last one's contact count and flags
  uint32_t gapMs;                        // and how long until the contacts were back
  Swipe swipe;                           // a three-finger swipe recognised (sent only with gestures on)
};
// Two of the pad's scans (6 to 8 ms, MtFrameClock): the report without a contact and the one that must have them again.
constexpr uint32_t kLiftWaitMs = 16;
constexpr uint32_t kTapDragMs = 300;   // the glass trackpad's (TouchTrackpad.h kDragGapMs)
class Pointer {
 public:
  explicit Pointer(const PointerConfig &c = PointerConfig()) : cfg_(c) {}
  void configure(const PointerConfig &c) { cfg_ = c; }
  // The multitouch route (piano-keyboard-mt): the detach/blank end sequence for whatever is still tracked, and its counters.
  void mtRelease(CoverMtOut *o) { mt_.release(o); }
  // If HID missed a transition the next delivered set needs fresh starts.
  void mtRestart() { mt_ = CoverMt(); frameClaim_ = false; tapDisqualified_ = true; }
  unsigned mtFrames() const { return mt_.frames(); }
  unsigned mtGestures() const { return mt_.gestures(); }
  // After each touch(): whether the counted fingers and the buttons as they are now ask for the GPU's touch floor. 10 X counts and 15 Y
  // counts are 0.3 mm. A touch the typing guard ignored has no fingers here; its press counts. A palm cancellation asks for nothing.
  bool gpuBoost(uint64_t ms)
  {
    if (palmBlocked_) {
      boost_.ended();
      boostButtons_ = buttons_;
      return false;
    }
    pianohid::ActivityContact down[kFingers];
    const unsigned n = ignored_ ? 0 : fingers_;
    for (unsigned i = 0; i < n; ++i) down[i] = {contacts_[i], contactX_[i], contactY_[i]};
    const bool button = buttons_ != boostButtons_;
    boostButtons_ = buttons_;
    return boost_.frame(down, n, 10, 15, ms, button);
  }
  // Relative mouse report (kIdMouse): pre-wake and 607 MHz input boost on button change, movement or wheel, throttled to 64 ms.
  bool mouseGpuBoost(const uint8_t out[kPointerBytes], uint64_t ms)
  {
    const uint8_t buttons = out[0] & 7;
    const bool button = buttons != mouseBoostButtons_;
    mouseBoostButtons_ = buttons;
    const bool moved = out[1] || out[2] || out[3] || out[4] || out[5] || out[6];
    if (!button && !moved) return false;
    if (mouseBoostBooked_ && ms - mouseBoostMs_ < pianogpuboost::ContactBoost<kFingers>::kRefreshMs && !button) return false;
    mouseBoostBooked_ = true;
    mouseBoostMs_ = ms;
    return true;
  }
  bool occupied() const { return fingers_ != 0 || pressing_ || second_ || mt_.active(); }
  // A key went down (not a modifier alone): touches starting within typingMs are ignored.
  void keyTyped(uint64_t ms) { lastKeyMs_ = ms; typed_ = true; }
  // When the lift that waits is one (0: none waits). The caller then calls lift, which gives what touch gives; also before a later report.
  uint64_t liftDue() const { return liftMs_ ? liftMs_ + kLiftWaitMs : 0; }
  unsigned lift(uint8_t out[2][kPointerBytes], CoverMtOut *mt = nullptr)
  {
    const uint8_t up[kTouchpadBytes] = {kIdTouchpad};
    const uint64_t ms = liftMs_;
    left_ = true;
    const unsigned n = touch(up, ms, out, mt);
    left_ = false;
    return n;
  }
  // A touchpad report: up to two pointer reports (a tap: press, then release) into out; returns how many. A recognised
  // three-finger swipe (gestures on) is left for takeSwipe(). With `mt` (and mt on in the config) the multitouch path's
  // frames of this frame are put there: a claimed frame (two or more counted fingers, until the end sequence is done)
  // emits nothing on the plain pointer device.
  unsigned touch(const uint8_t *tp, uint64_t ms, uint8_t out[2][kPointerBytes], CoverMtOut *mt = nullptr)
  {
    CoverMtOut mo;
    const bool claimedBefore = mt_.active();   // the claim as the previous frame left it (a finishing touch's verdict)
    bool claimedTap = false;                   // the tap of a claimed touch: the MT header pulses it, the plain device is silent
    const uint8_t count = tp[26];
    if (!count && continuation_) {
      continuation_ = false;
      ++continuations_;
      return 0;
    }
    continuation_ = count > kFingers;
    if (count) countSeen_ = true;
    const unsigned slots = count ? (count < kFingers ? count : kFingers) : (countSeen_ ? 0 : kFingers);
    // The touching contacts (lifted ones and palms out), in desktop orientation (invertX / invertY first).
    unsigned seen = 0;
    uint8_t ids[kFingers] = {};
    int32_t xs[kFingers] = {}, ys[kFingers] = {};
    bool palmFollowed = false, occupied = (tp[1] & 3) != 0;
    unsigned lifted = 0;
    for (unsigned f = 0; f < slots; ++f) {
      const uint8_t *p = tp + 2 + 8 * f;
      if ((p[0] & 1) == 0) {
        // With no count, an empty slot is padding, even when its ID matches.
        if (count || (p[0] & 4))
          for (unsigned i = 0; i < fingers_; ++i)
            if (contacts_[i] == p[1]) lifted |= 1u << i;
        continue;
      }
      occupied = true;
      if ((p[0] & 4) == 0) {   // a palm: if it was a finger, its disappearance cannot finish a tap
        for (unsigned i = 0; i < fingers_; ++i) palmFollowed = palmFollowed || contacts_[i] == p[1];
        continue;
      }
      // A repeated slot updates one contact, it cannot claim a second
      // finger on the native device. Preserve the latest coordinates.
      unsigned index = 0;
      while (index < seen && ids[index] != p[1]) ++index;
      if (index == seen) ids[seen++] = p[1];
      xs[index] = cfg_.invertX ? int32_t(kTouchXMax) - int32_t(le16(p + 4)) : int32_t(le16(p + 4));
      ys[index] = cfg_.invertY ? int32_t(kTouchYMax) - int32_t(le16(p + 6)) : int32_t(le16(p + 6));
    }
    // Both HID routes share cancellation. Once a followed finger loses
    // confidence, lift the delivered set without a tap and wait for all
    // tips and buttons to clear. A resting palm alone never cancels it.
    if (palmBlocked_) {
      if (!occupied) palmBlocked_ = false;
      return 0;
    }
    if (palmFollowed && !ignored_) {
      seen = 0;   // use the normal end sequence on both devices
      palmBlocked_ = true;
    }
    const uint8_t switches = palmBlocked_ ? 0 : tp[1];
    if (!occupied && !left_ && touching_ && (liftMs_ || tapStill(ms))) {
      if (!liftMs_) {
        liftMs_ = ms;
        gapCount_ = count;
        for (unsigned f = 0; f < kFingers; ++f) gapFlags_[f] = tp[2 + 8 * f];
      }
      if (mt) *mt = mo;
      return 0;
    }
    // Back after such a report: more than one contact, or one where a finger was. One alone elsewhere is another finger, and that was a tap.
    const uint64_t gapMs = left_ ? 0 : liftMs_;
    liftMs_ = 0;
    const bool back = gapMs && (seen > 1 || (seen && wasNear(xs[0], ys[0]))), other = gapMs && seen && !back;
    const uint64_t upMs = gapMs && !back ? gapMs : ms;   // when the fingers of a touch that ends here left
    const uint32_t lateMs = left_ ? kLiftWaitMs : uint32_t(ms - upMs);
    // A resting thumb is left out of everything below.
    if (cfg_.restingThumb) rest_.frame(ids, xs, ys, seen, (switches & 3) != 0, ms);
    const bool held = rest_.hold();
    uint8_t resting[kFingers];
    unsigned fingers = 0, restCount = 0, continued = 0;
    bool restoredThumb = false;
    int32_t x = 0, y = 0, fx[2] = {}, fy[2] = {}, mtx[kFingers] = {}, mty[kFingers] = {};
    for (unsigned f = 0; f < seen; ++f) {
      const uint8_t id = ids[f];
      if (cfg_.restingThumb && rest_.out(f)) {
        resting[restCount++] = id;
        continue;
      }
      ids[fingers] = id;
      bool known = false;
      for (unsigned i = 0; i < fingers_; ++i) known = known || contacts_[i] == id;
      continued += known;
      for (unsigned i = 0; i < restCount_; ++i) restoredThumb = restoredThumb || restingIds_[i] == id;
      if (fingers < 2) { fx[fingers] = xs[f]; fy[fingers] = ys[f]; }
      if (fingers < kFingers) { mtx[fingers] = xs[f]; mty[fingers] = ys[f]; }   // the MT path's copy (CoverMt::update)
      x += xs[f];
      y += ys[f];
      ++fingers;
    }
    if (fingers) { x /= int32_t(fingers); y /= int32_t(fingers); }
    if (other) continued = 0;
    const bool replaced = back || (continued < fingers && continued < fingers_);
    uint8_t tapButton = 0;
    // A new set starts its own gesture. An explicit lift can also finish the outgoing tap.
    if (fingers && !continued && !back) {
      if (touching_ && !palmFollowed && (other || lifted == (1u << fingers_) - 1)) {
        tapButton = finishTouch(upMs, switches & 3, lateMs);
        if (tapButton && claimedBefore) claimedTap = true;   // the outgoing touch was claimed: the MT header pulses its tap
      }
      touching_ = true;
      downMs_ = ms;
      travel_ = 0;
      most_ = 0;
      pressed_ = pressing_ || second_;
      tapDisqualified_ = restoredThumb;
      swipeDone_ = false;
      afterTap_ = tapped_ && !restoredThumb && ms > tapMs_ && ms - tapMs_ <= kTapDragMs && nearTap(x, y);
      if (!restoredThumb) tapped_ = false;   // a thumb left alone by the tap's lift is not the next touch
      dragging_ = false;
      afterDrag_ = mt_.mayDrag(ms) && !afterTap_;
      ignored_ = cfg_.typingMs && typed_ && ms - lastKeyMs_ < cfg_.typingMs;
      claimedTouch_ = false;
      g_ = Gesture();
      g_.x0 = x;
      g_.y0 = y;
      g_.pressButton = pressing_ ? pressButton_ : 0;
      g_.typing = ignored_;
    } else if (palmFollowed || (replaced && !back)) {
      tapDisqualified_ = true;
    }
    if (back) {
      ++g_.gaps;
      g_.gapMs = uint32_t(ms - gapMs);
      g_.gapCount = gapCount_;
      for (unsigned f = 0; f < kFingers; ++f) g_.gapFlags[f] = gapFlags_[f];
    }
    if (fingers && fingers == fingers_ && !replaced) {
      const int32_t dx = x - x_, dy = y - y_;
      travel_ += uint32_t((dx < 0 ? -dx : dx) + ((dy < 0 ? -dy : dy) * kYNum + kYDen / 2) / kYDen);
    }
    // The multitouch route (piano-keyboard-mt=1) at the counted-contact stage: palms, the resting thumb and a
    // typing-ignored touch never reach it, so the 250 ms guard gates the MT frames too. A claim (two or more counted
    // fingers, through the end sequence) silences the plain engine's motion, wheel and Control+arrow swipes below (the
    // plugin scrolls, swipes and taps); its physical buttons stay (the frame header's bit reaches nothing under TopCase).
    if (cfg_.mt) {
      const CoverMt::Lone lone = held ? CoverMt::Lone::wait : fingers >= 2 ? CoverMt::Lone::take
                                 : !afterDrag_ || pressed_ || (switches & 3) ? CoverMt::Lone::plain
                                 : tapStill(ms) ? CoverMt::Lone::wait : CoverMt::Lone::take;
      mt_.update(ids, mtx, mty, fingers, (switches & 1) != 0, ignored_, lone, &mo);
      frameClaim_ = mo.claimed;
      if (frameClaim_) claimedTouch_ = true;
    }
    if (fingers) { g_.x1 = x; g_.y1 = y; }
    if (fingers > most_) most_ = uint8_t(fingers);
    if (rest_.freed()) g_.rested = false;
    if (restCount && touching_) g_.rested = true;
    if (switches & 3) pressed_ = true;
    // The press (button 1): which button it is is decided when it starts; motion settles after each change. Two fingers far
    // apart (millimetres: 34 X counts, 51 Y counts each) are one finger pressing and one resting.
    const bool press = switches & 1;
    if (press && !pressing_) {
      const int32_t dx = fx[1] - fx[0], dy = (fy[1] - fy[0]) * kYNum / kYDen;
      const int64_t far = int64_t(cfg_.secondaryMm) * 34;
      const bool apart = fingers == 2 && int64_t(dx) * dx + int64_t(dy) * dy > far * far;
      pressButton_ = fingers >= 2 && !apart ? 2 : 1;
      if (touching_) g_.pressButton = pressButton_;
    }
    if (press != pressing_ || bool(switches & 2) != second_) settleUntil_ = ms + cfg_.pressSettleMs;
    pressing_ = press;
    second_ = switches & 2;
    uint8_t buttons = press ? pressButton_ : 0;
    if (switches & 2) buttons |= 2;
    const bool waits = afterTap_ && !dragging_ && fingers == 1 && most_ == 1 && !pressed_;
    if (!fingers) dragging_ = false;
    else if (waits && !held && !ignored_ && !tapStill(ms)) dragging_ = g_.dragged = true;
    if (dragging_) buttons |= 1;
    const bool threeSwipe = fingers >= 3;
    // Rebase when membership changes. Slot reordering alone preserves motion.
    if (fingers != fingers_ || replaced) {
      moveX_ = moveY_ = scrollX_ = scrollY_ = 0;
      lockX_ = lockY_ = 0;
      lock_ = 0;
      swipeX0_ = x;
      swipeY0_ = y;
    } else if (fingers) {
      const int32_t dx = x - x_, dy = y - y_;
      if (!ignored_ && !held && ms >= settleUntil_) {
        if (threeSwipe) swipe(x, y);   // recognised either way; with gestures on three fingers do nothing else
        if (threeSwipe && cfg_.gestures) {
        } else if (fingers == 1) {
          if (!frameClaim_ && !waits) {   // claimed: a remaining finger after a gesture moves nothing until every finger is up
            moveX_ += dx;
            moveY_ += kYNum * dy;
          }
        } else if (!frameClaim_) {   // claimed: the plugin scrolls, the plain wheel is off
          const int32_t sign = cfg_.scrollInvert ? -1 : 1;
          scrollX_ += sign * dx;
          scrollY_ -= sign * kYNum * dy;
          lock(dx, dy);
        }
      }
    }
    if (!fingers && touching_) {
      tapButton = finishTouch(upMs, buttons != 0, lateMs);
      if (tapButton && claimedTouch_) claimedTap = true;   // a claimed touch's tap: the MT header pulses it
    }
    fingers_ = uint8_t(fingers);
    for (unsigned f = 0; f < fingers; ++f) {
      contacts_[f] = ids[f];
      contactX_[f] = mtx[f];
      contactY_[f] = mty[f];
    }
    restCount_ = uint8_t(restCount);
    for (unsigned f = 0; f < restCount; ++f) restingIds_[f] = resting[f];
    x_ = x;
    y_ = y;
    // Until the scroll axis is decided nothing scrolls; then only the locked axis (a free one: both).
    if (lock_ == 1) scrollX_ = 0;
    if (lock_ == 2) scrollY_ = 0;
    unsigned n = 0;
    const int32_t mx = take(&moveX_, cfg_.divide, 32767), my = take(&moveY_, kYDen * cfg_.divide, 32767);
    const bool scrolling = !cfg_.axisLock || lock_;
    const int32_t sy = scrolling ? take(&scrollY_, kYDen * cfg_.scrollCounts, 127) : 0;
    const int32_t sx = scrolling ? take(&scrollX_, cfg_.scrollCounts, 127) : 0;
    // The claim silences the plain engine's motion and wheel, never its physical buttons: under TopCase's trackpad class
    // the frame header's button reaches nothing (its pointer call is skipped while header byte 7 bit 1 is set, then the
    // header is stripped), so a press, the two-finger right button and the physical right bit stay this device's,
    // claimed or not - one report per change, no motion, and a hold carries across the claim's start and end.
    const bool emit = frameClaim_ ? buttons != buttons_ : (mx || my || sy || sx || buttons != buttons_);
    buttons_ = buttons;
    if (emit && frameClaim_) {
      put(out[n++], buttons, 0, 0, 0, 0);   // buttons only: the multitouch frames carry the fingers
    } else if (emit) {
      put(out[n++], buttons, mx, my, sy, sx);
      if (mx || my) ++g_.moves;
      if (sx || sy) ++g_.scrolls;
    }
    // A claimed gesture that this frame ended: its pending end sequence (the tap's header pulse first, then the lift,
    // gone 10 ms later, empty 20 ms later), with the remaining-finger hold kept when a finger is still counted. The
    // return says whether that pulse carried the tap - a finger lifting earlier already ended the gesture, and then
    // this tap (still within it) is the plain device's, not a lost one.
    const bool mtTapPulsed = mt_.finalize(tapButton, fingers != 0, ms, travel_ <= cfg_.tapTravel, &mo);
    if (tapButton) {
      ++taps_;
      if (!claimedTap || !mtTapPulsed) {
        n = 0;   // at a lift or replacement, the tap's two reports are all
        put(out[n++], tapButton, 0, 0, 0, 0);
        put(out[n++], 0, 0, 0, 0, 0);
      }
    }
    if (mt) *mt = mo;
    return n;
  }
  // The touch that just ended (once per touch), for the log.
  bool takeGesture(Gesture *g)
  {
    if (!gestureDone_) return false;
    gestureDone_ = false;
    *g = finished_;
    return true;
  }
  // A three-finger swipe to send (gestures on), once.
  Swipe takeSwipe()
  {
    const Swipe s = pendingSwipe_;
    pendingSwipe_ = Swipe::none;
    return s;
  }
  // The MCU's own relative mouse report (ID 2): buttons, X, Y, wheel.
  static void mouse(const uint8_t *m, uint8_t out[kPointerBytes])
  {
    const int32_t wheel = int16_t(le16(m + 6));
    put(out, m[1] & 7, int16_t(le16(m + 2)), int16_t(le16(m + 4)), wheel > 127 ? 127 : wheel < -127 ? -127 : wheel, 0);
  }
  static void release(uint8_t out[kPointerBytes]) { put(out, 0, 0, 0, 0, 0); }
  // A sleep or Hall close keeps the same pad. Only physical removal
  // forgets whether the controller has ever supplied a contact count.
  void disconnect() { countSeen_ = false; }
  // Nothing held or pending. Keep the diagnostic counters.
  void reset()
  {
    const uint32_t taps = taps_, gestures = gestures_, continuations = continuations_, swipes = swipes_, vetoes = vetoes_;
    const bool countSeen = countSeen_;
    *this = Pointer(cfg_);
    vetoes_ = vetoes;
    taps_ = taps;
    gestures_ = gestures;
    continuations_ = continuations;
    swipes_ = swipes;
    countSeen_ = countSeen;
  }
  uint32_t taps() const { return taps_; }
  uint32_t vetoes() const { return vetoes_; }
  uint32_t gestures() const { return gestures_; }
  uint32_t continuations() const { return continuations_; }
  uint32_t swipes() const { return swipes_; }

 private:
  // The touch so far may still be a tap.
  bool tapStill(uint64_t ms) const
  {
    return cfg_.tap && !pressed_ && !ignored_ && !tapDisqualified_ && ms - downMs_ <= cfg_.tapMs && travel_ <= cfg_.tapTravel;
  }
  // Within two taps' travel of where the last touch ended.
  bool nearTap(int32_t x, int32_t y) const
  {
    const int64_t dx = x - finished_.x1, dy = int64_t(y - finished_.y1) * kYNum / kYDen, far = 2 * int64_t(cfg_.tapTravel);
    return dx * dx + dy * dy <= far * far;
  }
  // Within a tap's travel of a counted finger of the last report.
  bool wasNear(int32_t x, int32_t y) const
  {
    for (unsigned i = 0; i < fingers_; ++i) {
      const int64_t dx = x - contactX_[i], dy = int64_t(y - contactY_[i]) * kYNum / kYDen, far = cfg_.tapTravel;
      if (dx * dx + dy * dy <= far * far) return true;
    }
    return false;
  }
  // `ms`: when the fingers left, `lateMs` ago (the veto looks back from now).
  uint8_t finishTouch(uint64_t ms, bool buttonsDown, uint32_t lateMs)
  {
    const uint64_t duration = ms - downMs_;
    bool tapped = !buttonsDown && tapStill(ms);
    if (tapped && cfg_.tapVeto && cfg_.tapVeto(cfg_.tapVetoContext, uint32_t(duration) + lateMs)) {
      tapped = false;
      g_.vetoed = true;
      ++vetoes_;
    }
    touching_ = false;
    swipeDone_ = false;
    g_.ms = uint32_t(duration);
    g_.travel = travel_;
    g_.most = most_;
    g_.pressed = pressed_;
    g_.tap = tapped ? (most_ >= 3 ? 4 : most_ == 2 ? 2 : 1) : 0;
    finished_ = g_;
    tapped_ = g_.tap == 1;
    tapMs_ = ms;
    ++gestures_;
    gestureDone_ = true;
    return g_.tap;
  }

  // Three fingers: 300 X counts (~9 mm) from where three were first down, along an axis at least twice the other.
  void swipe(int32_t x, int32_t y)
  {
    if (swipeDone_) return;
    const int32_t dx = x - swipeX0_, dy = (y - swipeY0_) * kYNum / kYDen;
    const int32_t ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    Swipe s = Swipe::none;
    if (ay >= 300 && ay >= 2 * ax) s = dy < 0 ? Swipe::up : Swipe::down;
    else if (ax >= 300 && ax >= 2 * ay) s = dx < 0 ? Swipe::left : Swipe::right;
    if (s == Swipe::none) return;
    swipeDone_ = true;
    g_.swipe = s;
    ++swipes_;
    if (cfg_.gestures && !frameClaim_) pendingSwipe_ = s;   // claimed: the plugin's three-finger swipe is the native one
  }
  // The scroll axis: decided after 40 X counts (~1.2 mm) of travel; 1 vertical, 2 horizontal, 3 free.
  void lock(int32_t dx, int32_t dy)
  {
    if (!cfg_.axisLock || lock_) return;
    lockX_ += uint32_t(dx < 0 ? -dx : dx);
    lockY_ += uint32_t(((dy < 0 ? -dy : dy) * kYNum) / kYDen);
    if (lockX_ + lockY_ < 40) return;
    lock_ = lockY_ >= 2 * lockX_ ? 1 : lockX_ >= 2 * lockY_ ? 2 : 3;
  }
  static int32_t take(int32_t *pending, int32_t unit, int32_t limit)
  {
    int32_t steps = *pending / unit;
    if (steps > limit) steps = limit;
    if (steps < -limit) steps = -limit;
    *pending -= steps * unit;
    return steps;
  }
  static void put(uint8_t *o, uint8_t buttons, int32_t x, int32_t y, int32_t wheel, int32_t pan)
  {
    o[0] = buttons;
    putLe16(o + 1, uint16_t(int16_t(x)));
    putLe16(o + 3, uint16_t(int16_t(y)));
    o[5] = uint8_t(int8_t(wheel));
    o[6] = uint8_t(int8_t(pan));
  }
  PointerConfig cfg_;
  CoverMt mt_;
  RestJudge rest_;
  uint8_t contacts_[kFingers] = {}, restingIds_[kFingers] = {}, restCount_ = 0;
  int32_t contactX_[kFingers] = {}, contactY_[kFingers] = {};
  pianogpuboost::ContactBoost<kFingers> boost_;
  uint8_t boostButtons_ = 0, mouseBoostButtons_ = 0;
  bool mouseBoostBooked_ = false;
  uint64_t mouseBoostMs_ = 0;
  uint8_t fingers_ = 0, buttons_ = 0, most_ = 0, pressButton_ = 1, lock_ = 0;
  bool touching_ = false, pressed_ = false, pressing_ = false, second_ = false, continuation_ = false, countSeen_ = false;
  bool gestureDone_ = false, ignored_ = false, typed_ = false, swipeDone_ = false, tapDisqualified_ = false;
  bool palmBlocked_ = false;
  bool tapped_ = false;      // the last touch was a one-finger tap, at tapMs_ (finished_ has where)
  uint64_t liftMs_ = 0;      // the report without a contact that waits to be a lift (0: none), and what it said
  uint8_t gapCount_ = 0, gapFlags_[kFingers] = {};
  bool left_ = false;        // lift() is running: that report is one
  bool afterTap_ = false, dragging_ = false;   // this touch follows it; it holds the left button
  uint64_t tapMs_ = 0;
  bool afterDrag_ = false;   // the touch began while macOS might hold a three-finger drag's button
  bool frameClaim_ = false, claimedTouch_ = false;   // this frame's MT claim; the touch has been claimed at all
  int32_t x_ = 0, y_ = 0, moveX_ = 0, moveY_ = 0, scrollX_ = 0, scrollY_ = 0, swipeX0_ = 0, swipeY0_ = 0;
  uint32_t travel_ = 0, lockX_ = 0, lockY_ = 0;
  uint64_t downMs_ = 0, lastKeyMs_ = 0, settleUntil_ = 0;
  uint32_t taps_ = 0, gestures_ = 0, continuations_ = 0, swipes_ = 0, vetoes_ = 0;
  Swipe pendingSwipe_ = Swipe::none;
  Gesture g_ = {}, finished_ = {};
};

// ------------------------------------------------------------------------------------------------- the cover's backlight
// The keyboard backlight (command 0x23, 0..100; Linux's nanosic::kbd_backlight): the level set at boot (piano-keyboard-backlight,
// default 0: off, as the cover is left without the boot argument), the keyboard-brightness keys if the cover sends them (consumer
// 0x79 up, 0x7a down, 0x7c toggle: 10 per step; they still go to macOS), and an optional idle timeout (off after idleMs without a
// key or a touch, back at the next one). Each call returns the value to send, or -1 for nothing. A level over 100 is never sent.
class Backlight {
 public:
  void configure(uint32_t level, uint32_t idleMs)
  {
    level_ = level;
    idleMs_ = idleMs;
    shown_ = -1;
  }
  int attach(uint64_t ms)
  {
    lastInputMs_ = ms;
    if (level_ > 100) return -1;
    return show(int(level_));
  }
  int input(uint64_t ms)
  {
    lastInputMs_ = ms;
    if (level_ > 100 || shown_ != 0 || !level_) return -1;
    return show(int(level_));   // back from the idle off
  }
  uint64_t deadline() const
  {
    return idleMs_ && level_ && level_ <= 100 && shown_ > 0 ? lastInputMs_ + idleMs_ : 0;
  }
  int tick(uint64_t ms)
  {
    if (!idleMs_ || level_ > 100 || !level_ || shown_ <= 0 || ms - lastInputMs_ < idleMs_) return -1;
    return show(0);
  }
  int consumer(uint16_t usage, uint64_t ms)
  {
    lastInputMs_ = ms;
    uint32_t level = level_ > 100 ? 0 : level_;
    if (usage == 0x79) level = level + 10 > 100 ? 100 : level + 10;
    else if (usage == 0x7a) level = level < 10 ? 0 : level - 10;
    else if (usage == 0x7c) { if (level) { toggled_ = level; level = 0; } else level = toggled_ ? toggled_ : 50; }
    else return -1;
    level_ = level;
    return show(int(level));
  }
  void detach() { shown_ = -1; }
  uint32_t level() const { return level_; }

 private:
  int show(int v)
  {
    if (v == shown_) return -1;
    shown_ = v;
    return v;
  }
  uint32_t level_ = 0, idleMs_ = 0, toggled_ = 0;
  int shown_ = -1;
  uint64_t lastInputMs_ = 0;
};

// ------------------------------------------------------------------------------------------------------------ the poll plan
// Without a data IRQ, check the latch every activeMs while reports
// flow, idleMs when attached and open, slowMs otherwise. Only a missing
// interrupt or an outstanding read failure needs a periodic frame read.
enum class PollMode : uint8_t { active, idle, slow };
inline const char *pollModeName(PollMode m) { return m == PollMode::active ? "active" : m == PollMode::idle ? "idle" : "slow"; }
struct PollConfig {
  uint32_t activeMs = 4, idleMs = 30, slowMs = 200, holdMs = 2000, hallMs = 500;
};
class PollPlan {
 public:
  struct Minute {
    uint32_t wakes, inMode[3], ms;
  };
  void configure(const PollConfig &c) { cfg_ = c; }
  const PollConfig &config() const { return cfg_; }
  // A frame with reports, or a latched edge.
  void activity(uint64_t now)
  {
    last_ = now;
    seen_ = true;
  }
  PollMode mode(uint64_t now, bool attached, bool closed) const
  {
    if (seen_ && now - last_ < cfg_.holdMs) return PollMode::active;
    return !attached || closed ? PollMode::slow : PollMode::idle;
  }
  uint32_t sleepMs(PollMode m) const { return m == PollMode::active ? cfg_.activeMs : m == PollMode::idle ? cfg_.idleMs : cfg_.slowMs; }
  uint32_t readEveryMs(PollMode m) const { return m == PollMode::active ? 1000 : m == PollMode::idle ? 5000 : 10000; }
  // One wakeup of the loop in mode m. Every 60 s (from the first wakeup) a minute's summary is ready for takeMinute().
  void wake(uint64_t now, PollMode m)
  {
    if (!started_) {
      started_ = true;
      windowStart_ = now;
    }
    ++wakes_;
    ++inMode_[unsigned(m)];
    if (now - windowStart_ >= 60000) {
      minute_ = {wakes_, {inMode_[0], inMode_[1], inMode_[2]}, uint32_t(now - windowStart_)};
      ready_ = true;
      windowStart_ = now;
      wakes_ = 0;
      inMode_[0] = inMode_[1] = inMode_[2] = 0;
    }
  }
  bool takeMinute(Minute *m)
  {
    if (!ready_) return false;
    ready_ = false;
    *m = minute_;
    return true;
  }

 private:
  PollConfig cfg_;
  uint64_t last_ = 0, windowStart_ = 0;
  bool seen_ = false, ready_ = false, started_ = false;
  uint32_t wakes_ = 0, inMode_[3] = {};
  Minute minute_ = {};
};

}  // namespace pianokeyboard
#endif
