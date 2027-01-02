// SPDX-License-Identifier: GPL-2.0-or-later
// Lane 2 observation transaction: portable records and bounded log-line formatting for one connection
// generation: the raw EDID and parsed timing verdicts, DPCD 0x600 (sink power), DPCD sink and lane status,
// the source stream configuration actually written, and IRQ_HPD status. No I/O, no
// allocation; every line is bounded to kDpObsLineMax characters (the kext log's 480-character line).
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "DpEdid.h"
#include "DpExternalModes.h"
#include "DpHotplug.h"
#include "DpStream.h"

namespace pianodp {

constexpr size_t kDpObsLineMax = 440;

// The steps of a display from the plug to its frames (DpWay.h keeps them).
enum class DpStep : uint8_t {
  Plug,      // something on the connector (the notification's mux)
  Mode,      // the firmware is in DisplayPort mode
  Hpd,       // the display says it is there
  Route,     // the PHY and the AUX switch are the display's
  Aux,       // it answers: its receiver capabilities are read
  Edid,
  Link,      // trained
  Mainlink,  // a mode is accepted and runs
  Frames,    // the display engine sends them; what they show is not known here
  Count,
};
inline const char *dpStepName(DpStep s)
{
  static const char *const names[] = {"plug", "mode", "hpd", "route", "aux", "edid", "link", "stream", "frames"};
  return s < DpStep::Count ? names[unsigned(s)] : "?";
}

struct DpObsSink {
  void (*line)(void *context, const char *text) = nullptr;
  void *context = nullptr;
  uint64_t (*nowMs)(void *context) = nullptr;
  void (*step)(void *context, DpStep step) = nullptr;
  void reached(DpStep s) const { if (step) step(context, s); }
  void emit(const char *text) const
  {
    if (line && text) line(context, text);
  }
};

// The connection identity on every observation line: the DP training ticket (route) generation and, once a
// stream session exists, its generation. Zero session means not yet assigned (discovery precedes the session).
struct DpObsContext {
  uint32_t route = 0;
  uint64_t session = 0;
};

class DpObsLine {
 public:
  char text[kDpObsLineMax + 1]{};
  size_t length = 0;
  bool truncated = false;

  void clear()
  {
    length = 0;
    text[0] = 0;
    truncated = false;
  }
  void put(char c)
  {
    if (length < kDpObsLineMax) {
      text[length++] = c;
      text[length] = 0;
    } else {
      truncated = true;
    }
  }
  void add(const char *s)
  {
    while (s && *s) put(*s++);
  }
  void addNumber(uint64_t value, unsigned base, bool upper, unsigned width, char pad)
  {
    char digits[24];
    unsigned n = 0;
    do {
      const unsigned d = unsigned(value % base);
      value /= base;
      digits[n++] = char(d < 10 ? '0' + d : (upper ? 'A' : 'a') + (d - 10));
    } while (value && n < sizeof digits);
    while (width > n && n < sizeof digits) digits[n++] = pad;
    while (n) put(digits[--n]);
  }
  void addSigned(int64_t value, unsigned width, char pad)
  {
    if (value < 0) {
      put('-');
      addNumber(uint64_t(-(value + 1)) + 1, 10, false, width ? width - 1 : 0, pad);
    } else {
      addNumber(uint64_t(value), 10, false, width, pad);
    }
  }
  void addf(const char *fmt, ...)
  {
    va_list ap;
    va_start(ap, fmt);
    while (fmt && *fmt) {
      if (*fmt != '%') {
        put(*fmt++);
        continue;
      }
      ++fmt;
      char pad = ' ';
      if (*fmt == '0') {
        pad = '0';
        ++fmt;
      }
      unsigned width = 0;
      while (*fmt >= '0' && *fmt <= '9') {
        width = width * 10 + unsigned(*fmt - '0');
        ++fmt;
      }
      bool wide = false;
      if (*fmt == 'l') {
        wide = true;
        ++fmt;
        if (*fmt == 'l') ++fmt;
      }
      const char spec = *fmt ? *fmt++ : 0;
      switch (spec) {
        case 's': {
          const char *s = va_arg(ap, const char *);
          add(s ? s : "(null)");
          break;
        }
        case 'c': put(char(va_arg(ap, int))); break;
        case 'u':
          addNumber(wide ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned), 10, false, width, pad);
          break;
        case 'd':
          addSigned(wide ? (int64_t)va_arg(ap, long long) : (int64_t)va_arg(ap, int), width, pad);
          break;
        case 'x':
          addNumber(wide ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned), 16, false, width, pad);
          break;
        case 'X':
          addNumber(wide ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned), 16, true, width, pad);
          break;
        case '%': put('%'); break;
        default: break;
      }
    }
    va_end(ap);
  }
};

inline void addObsPrefix(DpObsLine &out, const DpObsContext &ctx, const char *stage)
{
  out.addf("%s obs route %u", stage, (unsigned)ctx.route);
  if (ctx.session) out.addf(" gen %llu", (unsigned long long)ctx.session);
}

inline void addHexWord(DpObsLine &out, uint32_t word)
{
  if (word == UINT32_MAX) out.add("fail");
  else out.addf("%08x", (unsigned)word);
}

inline void addHexBytes(DpObsLine &out, const uint8_t *bytes, size_t length)
{
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < length; ++i) {
    out.put(digits[bytes[i] >> 4]);
    out.put(digits[bytes[i] & 15]);
  }
}

inline const char *dpAuxStatusName(DpAuxStatus status)
{
  switch (status) {
    case DpAuxStatus::Ack: return "Ack";
    case DpAuxStatus::Nack: return "Nack";
    case DpAuxStatus::Timeout: return "Timeout";
    case DpAuxStatus::Defer: return "Defer";
    case DpAuxStatus::ShortTransfer: return "ShortTransfer";
    case DpAuxStatus::IoError: return "IoError";
    case DpAuxStatus::HpdLost: return "HpdLost";
  }
  return "?";
}

// DPCD 0x600 SET_POWER state field (bits 2:0).
inline const char *dpSinkPowerName(uint8_t value)
{
  switch (value & 0x07) {
    case 0x01: return "D0";
    case 0x02: return "D3";
    case 0x05: return "D3, AUX on";
    default: return "unchanged/unknown";
  }
}

// DPCD 0x200-0x203, with 0x204-0x207 when the existing IRQ read supplies them.
inline void addSinkStatusFields(DpObsLine &out, const uint8_t *bytes, size_t length, uint8_t revision)
{
  out.add(" raw ");
  addHexBytes(out, bytes, length);
  if (length < 4) return;
  const unsigned sinkCount = revision ? dpSinkCount(bytes[0], revision) : unsigned(bytes[0] & 0x3f);
  const uint8_t vectorMask = revision >= 0x12 ? 0x7f : 0x4f;
  out.addf("; sink_count %u; service_vector 0x%02x; lane_status 0x%02x 0x%02x (lane0 0x%x lane1 0x%x lane2 0x%x lane3 0x%x)",
           sinkCount, unsigned(bytes[1] & vectorMask), unsigned(bytes[2]), unsigned(bytes[3]), unsigned(bytes[2] & 0xf),
           unsigned(bytes[2] >> 4), unsigned(bytes[3] & 0xf), unsigned(bytes[3] >> 4));
  if (length >= 6)
    out.addf("; 0x204 0x%02x (align %u link_updated %u downstream_changed %u); 0x205 0x%02x",
             unsigned(bytes[4]), unsigned(bytes[4] & 1), unsigned((bytes[4] >> 7) & 1), unsigned((bytes[4] >> 6) & 1),
             unsigned(bytes[5]));
  if (length >= 8) out.addf("; 0x206 0x%02x 0x207 0x%02x", unsigned(bytes[6]), unsigned(bytes[7]));
}

// ---------------------------------------------------------------- records filled by the DP engine / board

// One IRQ_HPD sample: the single DPCD 0x200-0x207 read and whether it parsed.
struct DpIrqObs {
  bool readAttempted = false, readOk = false, parsed = false;
  DpAuxStatus aux = DpAuxStatus::IoError;
  uint8_t bytes[kDpHpdIrqBytes]{};
  size_t length = 0;
  DpHpdIrq irq{};
};

// Separate DPCD reads after training or +1 s into the stream, skipping clear-on-read 0x204.
struct DpSinkStatusObs {
  DpAuxStatus aux = DpAuxStatus::IoError, sinkStatusAux = DpAuxStatus::IoError;
  uint8_t bytes[4]{}, sinkStatus = 0;
};

// The DP controller's state and "video ready" bits sampled right after the SEND_VIDEO command.
struct DpVideoStateObs {
  bool attempted = false, ready = false;
  uint32_t stateCtrl = UINT32_MAX, mainlinkReady = UINT32_MAX, intrStatus2 = UINT32_MAX;
  uint32_t mainlinkCtrl = UINT32_MAX, configCtrl = UINT32_MAX;
};

// INTF_0's timing/config words read back when the stream was staged, and the frame counter read at enable.
// Kept out of pianodpd::Head/Request: NativeGopDisplay's class is at its 16 KiB bound.
struct IntfWords {
  uint32_t en = 0, config = 0, config2 = 0, panelFormat = 0, countEn = 0, hsync = 0, vsyncPeriod = 0, vsyncWidth = 0,
           dispHctl = 0, actHctl = 0, dataHctl = 0, actDataHctl = 0, dispVStart = 0, dispVEnd = 0, actVStart = 0,
           actVEnd = 0, polarity = 0, border = 0, underflowColor = 0, hsyncSkew = 0, mux = 0, status = 0, frameAtEnable = 0;
};

struct DpIntfWordsRequest {
  uint64_t generation = 0;
  IntfWords words{};
};

// The source stream configuration read back from the registers it was written to.
struct DpStreamSourceObs {
  uint32_t pixBranch = 0, pixRcgCmd = 0, pixRcgCfg = 0, pixRcgM = 0, pixRcgN = 0, pixRcgD = 0;
  uint32_t p0IntfConfig = 0, p0Bist = 0, p0TimingEn = 0;
  uint32_t hwVersion = 0, mainlinkCtrl = 0, stateCtrl = 0, configCtrl = 0, laneMap = 0, mainlinkReady = 0, intrStatus2 = 0;
  uint32_t mvid = 0, nvid = 0, msaTotal = 0, msaStart = 0, msaSync = 0, msaActive = 0, msaMisc = 0;
  uint32_t tuSize = 0, tuBoundary = 0, tuModeration = 0;
};

// ---------------------------------------------------------------- EDID and mode selection

inline void formatEdidBlockLine(DpObsLine &out, const DpObsContext &ctx, const uint8_t *block, unsigned index, unsigned blocks)
{
  addObsPrefix(out, ctx, "D3");
  out.addf(" edid block %u/%u checksum %s raw ", index, blocks, edid_detail::edidChecksumOk(block) ? "ok" : "bad");
  addHexBytes(out, block, kEdidBlockBytes);
}

inline void formatEdidSummaryLine(DpObsLine &out, const DpObsContext &ctx, unsigned blocks, unsigned preferredFeatureBit,
                                  int firstDtd, size_t admitted, size_t parsed)
{
  addObsPrefix(out, ctx, "D3");
  out.addf(" edid: %u block(s), base preferred-feature bit1 %u, first DTD mode %d, %u admitted of %u parsed timings", blocks,
           preferredFeatureBit, firstDtd, unsigned(admitted), unsigned(parsed));
}

inline void formatEdidModeLine(DpObsLine &out, const DpObsContext &ctx, size_t index, size_t count, const EdidInfo &edid,
                               const EdidMode &mode, bool preferred, const DpModeVerdict &verdict)
{
  const DpTiming &t = mode.timing;
  const uint32_t hTotal = uint32_t(t.hActive) + t.hBlank, vTotal = uint32_t(t.vActive) + t.vBlank;
  const unsigned hBack = unsigned(t.hBlank) - t.hSyncOffset - t.hSyncWidth;
  const unsigned vBack = unsigned(t.vBlank) - t.vSyncOffset - t.vSyncWidth;
  const uint64_t pixelHz = uint64_t(t.pixelKhz) * 1000, framePixels = uint64_t(hTotal) * vTotal;
  addObsPrefix(out, ctx, "D3");
  out.addf(" edid mode %u/%u: ", unsigned(index + 1), unsigned(count));
  if (mode.vic) out.addf("vic %u", unsigned(mode.vic));
  else out.add("dtd");
  out.addf(" %ux%u pixel_khz %u h(a %u t %u s %u bp %u fp %u %c) v(a %u t %u s %u bp %u fp %u %c)", unsigned(t.hActive),
           unsigned(t.vActive), unsigned(t.pixelKhz), unsigned(t.hActive), unsigned(hTotal), unsigned(t.hSyncWidth), hBack,
           unsigned(t.hSyncOffset), t.hSyncPositive ? '+' : '-', unsigned(t.vActive), unsigned(vTotal), unsigned(t.vSyncWidth),
           vBack, unsigned(t.vSyncOffset), t.vSyncPositive ? '+' : '-');
  out.addf(" refresh %llu/%llu Hz", (unsigned long long)pixelHz, (unsigned long long)framePixels);
  if (preferred) out.add(" preferred");
  if (mode.vic && edid.nativeVic(mode.vic)) out.add(" native");
  if (verdict.admitted)
    out.addf(" admitted %ux%u@%u", unsigned(verdict.timing.horizontal.active), unsigned(verdict.timing.vertical.active),
             unsigned((verdict.timing.refresh16_16 + 32768) >> 16));
  else if (!verdict.evaluated) out.add(" refused at dp-modes: mode table full (kMaxModes = 32), not evaluated");
  else out.addf(" refused at dp-modes: %s", dpModeRefusalName(verdict.refusal, verdict.stream));
}

// ---------------------------------------------------------------- sink DPCD readings

inline void formatSinkPowerLine(DpObsLine &out, const DpObsContext &ctx, bool before, bool ok, DpAuxStatus status, uint8_t value)
{
  addObsPrefix(out, ctx, "D3");
  out.addf(" DPCD 0x600 %s training: ", before ? "before" : "after");
  if (ok) out.addf("0x%02x (%s)", unsigned(value), dpSinkPowerName(value));
  else out.addf("read failed (aux %s)", dpAuxStatusName(status));
}

inline void formatSinkStatusLine(DpObsLine &out, const DpObsContext &ctx, const char *when, const DpSinkStatusObs &obs,
                                 uint8_t revision)
{
  addObsPrefix(out, ctx, "D3");
  out.addf(" DPCD 0x200-0x203 %s:", when);
  if (obs.aux == DpAuxStatus::Ack) addSinkStatusFields(out, obs.bytes, sizeof obs.bytes, revision);
  else out.addf(" read failed (aux %s)", dpAuxStatusName(obs.aux));
  out.add("; 0x204 unsampled (clear-on-read)");
  if (obs.sinkStatusAux == DpAuxStatus::Ack) out.addf("; 0x205 0x%02x", unsigned(obs.sinkStatus));
  else out.addf("; 0x205 read failed (aux %s)", dpAuxStatusName(obs.sinkStatusAux));
}

inline void formatIrqLine(DpObsLine &out, const DpObsContext &ctx, const DpIrqObs &obs, uint8_t revision, const char *action)
{
  addObsPrefix(out, ctx, "D3");
  out.add(" irq_hpd:");
  if (!obs.readAttempted) out.add(" DPCD 0x200-0x207 unsampled (no link-health read)");
  else if (!obs.readOk) out.addf(" DPCD 0x200-0x207 read failed (aux %s)", dpAuxStatusName(obs.aux));
  else {
    out.add(" DPCD 0x200-0x207");
    addSinkStatusFields(out, obs.bytes, obs.length, revision);
    out.addf("; link_equalized %u", unsigned(obs.irq.linkHealthy));
  }
  out.addf("; action: %s", action);
}

// ---------------------------------------------------------------- source stream configuration

inline void formatSourcePixelLine(DpObsLine &out, const DpObsContext &ctx, const DpStreamSourceObs &obs)
{
  addObsPrefix(out, ctx, "D5");
  out.add(" pixel0: branch ");
  addHexWord(out, obs.pixBranch);
  out.add(" rcg cmd ");
  addHexWord(out, obs.pixRcgCmd);
  out.add(" cfg ");
  addHexWord(out, obs.pixRcgCfg);
  if (obs.pixRcgCfg != UINT32_MAX)
    out.addf(" (source %u mode %u hid %u)", unsigned((obs.pixRcgCfg >> 8) & 7), unsigned((obs.pixRcgCfg >> 12) & 3),
             unsigned(obs.pixRcgCfg & 0x1f));
  out.add(" M ");
  if (obs.pixRcgM == UINT32_MAX) out.add("fail"); else out.addf("%04x", unsigned(obs.pixRcgM & 0xffff));
  out.add(" N ");
  if (obs.pixRcgN == UINT32_MAX) out.add("fail"); else out.addf("%04x", unsigned(obs.pixRcgN & 0xffff));
  out.add(" D ");
  if (obs.pixRcgD == UINT32_MAX) out.add("fail"); else out.addf("%04x", unsigned(obs.pixRcgD & 0xffff));
}

inline void formatSourceLinkLine(DpObsLine &out, const DpObsContext &ctx, const DpStreamSourceObs &obs)
{
  addObsPrefix(out, ctx, "D5");
  out.add(" link: hw ");
  addHexWord(out, obs.hwVersion);
  out.add(" mainlink_ctrl ");
  addHexWord(out, obs.mainlinkCtrl);
  out.add(" state ");
  addHexWord(out, obs.stateCtrl);
  out.add(" config ");
  addHexWord(out, obs.configCtrl);
  if (obs.configCtrl != UINT32_MAX) out.addf(" (lanes %u)", unsigned(((obs.configCtrl >> 4) & 3) + 1));
  out.add(" lane_map ");
  addHexWord(out, obs.laneMap);
  out.add(" mainlink_ready ");
  addHexWord(out, obs.mainlinkReady);
  out.add(" intr_status2 ");
  addHexWord(out, obs.intrStatus2);
  out.add(" mvid ");
  addHexWord(out, obs.mvid);
  out.add(" nvid ");
  addHexWord(out, obs.nvid);
}

inline void formatSourceMsaLine(DpObsLine &out, const DpObsContext &ctx, const DpStreamSourceObs &obs)
{
  addObsPrefix(out, ctx, "D5");
  out.add(" msa: total ");
  addHexWord(out, obs.msaTotal);
  out.add(" start ");
  addHexWord(out, obs.msaStart);
  out.add(" sync ");
  addHexWord(out, obs.msaSync);
  out.add(" active ");
  addHexWord(out, obs.msaActive);
  out.add(" misc ");
  addHexWord(out, obs.msaMisc);
}

inline void formatSourceTuLine(DpObsLine &out, const DpObsContext &ctx, const DpStreamSourceObs &obs)
{
  addObsPrefix(out, ctx, "D5");
  out.add(" tu/p0: tu_size ");
  addHexWord(out, obs.tuSize);
  out.add(" boundary ");
  addHexWord(out, obs.tuBoundary);
  out.add(" moderation ");
  addHexWord(out, obs.tuModeration);
  out.add("; p0 intf_config ");
  addHexWord(out, obs.p0IntfConfig);
  if (obs.p0IntfConfig != UINT32_MAX) out.addf(" (wide_bus %u)", unsigned((obs.p0IntfConfig >> 4) & 1));
  out.add(" bist ");
  addHexWord(out, obs.p0Bist);
  out.add(" timing_engine ");
  addHexWord(out, obs.p0TimingEn);
}

inline void formatIntfTimingLine(DpObsLine &out, const DpObsContext &ctx, const IntfWords &w)
{
  addObsPrefix(out, ctx, "D5");
  out.add(" intf0 timing: hsync ");
  addHexWord(out, w.hsync);
  out.add(" vsync_period ");
  addHexWord(out, w.vsyncPeriod);
  out.add(" vsync_width ");
  addHexWord(out, w.vsyncWidth);
  out.add(" disp_hctl ");
  addHexWord(out, w.dispHctl);
  out.add(" act_hctl ");
  addHexWord(out, w.actHctl);
  out.add(" data_hctl ");
  addHexWord(out, w.dataHctl);
  out.add(" act_data_hctl ");
  addHexWord(out, w.actDataHctl);
  out.add(" vstart ");
  addHexWord(out, w.dispVStart);
  out.add(" vend ");
  addHexWord(out, w.dispVEnd);
  out.add(" active_vstart ");
  addHexWord(out, w.actVStart);
  out.add(" active_vend ");
  addHexWord(out, w.actVEnd);
  out.add(" polarity ");
  addHexWord(out, w.polarity);
  out.add(" border ");
  addHexWord(out, w.border);
  out.add(" underflow_color ");
  addHexWord(out, w.underflowColor);
  out.add(" hsync_skew ");
  addHexWord(out, w.hsyncSkew);
}

inline void formatIntfConfigLine(DpObsLine &out, const DpObsContext &ctx, const IntfWords &w)
{
  addObsPrefix(out, ctx, "D5");
  out.add(" intf0 config: en ");
  addHexWord(out, w.en);
  out.add(" status ");
  addHexWord(out, w.status);
  out.add(" config ");
  addHexWord(out, w.config);
  out.add(" config2 ");
  addHexWord(out, w.config2);
  out.add(" panel_format ");
  addHexWord(out, w.panelFormat);
  out.add(" count_en ");
  addHexWord(out, w.countEn);
  out.add(" mux ");
  addHexWord(out, w.mux);
  out.add(" frame_at_enable ");
  addHexWord(out, w.frameAtEnable);
}

inline void formatVideoStateLine(DpObsLine &out, const DpObsContext &ctx, const DpVideoStateObs &v)
{
  addObsPrefix(out, ctx, "D5");
  out.addf(" send_video: %s state_ctrl ", v.ready ? "ready" : "not-ready");
  addHexWord(out, v.stateCtrl);
  out.add(" mainlink_ready ");
  addHexWord(out, v.mainlinkReady);
  out.add(" intr_status2 ");
  addHexWord(out, v.intrStatus2);
  out.add(" mainlink_ctrl ");
  addHexWord(out, v.mainlinkCtrl);
  out.add(" config ");
  addHexWord(out, v.configCtrl);
}

inline void formatOneSecondFrameLine(DpObsLine &out, const DpObsContext &ctx, uint64_t dtMs, bool enableValid,
                                     uint32_t frameAtEnable, uint32_t frameNow)
{
  addObsPrefix(out, ctx, "D5");
  if (!enableValid) {
    out.addf(" +1s: dt %llu ms INTF_0 frame %u now (frame at enable read failed)", (unsigned long long)dtMs,
             unsigned(frameNow));
    return;
  }
  const uint32_t advance = frameNow - frameAtEnable;
  const uint32_t fps = dtMs ? uint32_t((uint64_t(advance) * 1000 + dtMs / 2) / dtMs) : 0;
  out.addf(" +1s: dt %llu ms INTF_0 frame %u at enable, %u now, advanced %u (~%u frames/s)", (unsigned long long)dtMs,
           unsigned(frameAtEnable), unsigned(frameNow), unsigned(advance), unsigned(fps));
}

}  // namespace pianodp
