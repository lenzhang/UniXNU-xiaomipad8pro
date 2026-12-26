// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// V5a qualification contract, deliberately narrower than general AVC decoding.
#pragma once
#include "PianoVideoNal.h"
#include "PianoVideoCadence.h"
#include "PianoVideoVTWire.h"
#include "PianoVideoNative.h"
#include "../VideoDirectAttributes.h"
#include "../VideoEncode.h"
#include "../VideoFixture.h"
#include "PianoVideoCodec.h"
#ifdef KERNEL
#include <IOKit/IOLib.h>   // IOLog: the refused-av1C line
#endif
namespace pianovideo { namespace vtcontract {
constexpr uint32_t kMaxAuBytes = 1u << 20;
constexpr uint32_t kMaxAuBytesWide = 4u << 20;
// Bound snapshots independently of the native AU limit. Rejected frames still
// need completion; a dfrm error reply alone does not retire a VT frame.
constexpr uint32_t kMaxMessageBytes = 4u << 20;
// Bounded NV12/P010 task wiring. 8K NV12 is 47.5 MiB and 8K P010 94.9 MiB; a 4K layout stays far below.
constexpr uint32_t kMaxSurfaceBytes = 128u << 20;
constexpr uint32_t kParameterBytes = 35; // start4+SPS22+start4+PPS5
constexpr unsigned kMaxSidebandSurfaces = 5;

// Native session staging, normalization and submit use the same 4 MiB bound.
constexpr uint32_t auCapBytes() { return kMaxAuBytesWide; }

inline bool sendScalars(const uint64_t *input, unsigned inputs, uint64_t *output, unsigned outputs)
{
  return input && inputs >= 1 && inputs <= 1 + kMaxSidebandSurfaces && output && outputs >= 1;
}

inline bool sidebandSurfaces(const uint64_t *slots, unsigned count, bool strictPadding,
                             uint32_t (&ids)[kMaxSidebandSurfaces], unsigned &used)
{
  used = 0;
  if (count > kMaxSidebandSurfaces || (count && !slots)) return false;
  for (; used < count && slots[used]; ++used) {
    if (slots[used] > UINT32_MAX) return false;
    ids[used] = uint32_t(slots[used]);
  }
  if (strictPadding)
    for (unsigned i = used; i < count; ++i)
      if (slots[i]) return false;
  return true;
}

// Both sample entries can carry the same length-prefixed HEVC pictures.
// Require the existing hvcC and AU checks for either tag. In-band VPS/SPS/PPS
// must still match the active configuration before the first slice.
inline uint32_t decoderCodec(uint32_t type) {
  return type == vtwire::cc("hev1") ? vtwire::cc("hvc1") : type;
}

// Same metadata for inventory registration and the global dcap query.
// Apple's profile and level numbers are separate from the HFI enums.
inline int capabilities(vtwire::Plist &p,bool hevc,bool wide = false,bool hevcL61 = false) {
  const int profileValues[]={p.integer(hevc?1:66),p.integer(hevc?2:77),hevc?-1:p.integer(100)};
  const int profiles=p.array(profileValues,hevc?2:3);
  const int keys[]={p.string("VTIsHardwareAccelerated"),p.string("VTMaxDecodeLevel"),p.string("VTMaxPlaybackLevel")};
  const uint32_t level=hevc?codec::hevcMaxLevel(wide,hevcL61):codec::avcMaxLevel(wide);
  const int values[]={p.boolean(true),p.integer(level),p.integer(level)};
  const int support=p.dict(keys,values,3);
  const int perKeys[]={p.string(hevc?"1":"66"),p.string(hevc?"2":"77"),hevc?-1:p.string("100")};
  const int perValues[]={support,support,support};
  const int per=p.dict(perKeys,perValues,hevc?2:3);
  const int rootKeys[]={p.string("VTSupportedProfiles"),p.string("VTPerProfileSupport")};
  const int rootValues[]={profiles,per};return p.dict(rootKeys,rootValues,2);
}
inline int inventoryEntry(vtwire::Plist &p,bool hevc,bool wide = false,bool hevcL61 = false) {
  const int types[]={p.string(hevc?"hvc1":"avc1"),hevc?p.string("hev1"):-1};
  const int keys[]={p.string("VTCodecType"),p.string("CMClassImplementationName"),p.string("IsPreferredInternalPlugin"),p.string("VTRating"),p.string("CMClassImplementationID"),p.string("VTDecoderCapabilities")};
  const int values[]={p.array(types,hevc?2:1),p.string(hevc?"PianoVideo native bounded HEVC Main Main10":"PianoVideo native bounded AVC High"),p.boolean(false),p.integer(400),p.string(hevc?"com.unixnu.pianovideo.decoder.hevc":"com.unixnu.pianovideo.decoder.avc"),capabilities(p,hevc,wide,hevcL61)};
  return p.dict(keys,values,6);
}
// PV JPEG: CMPhoto's hardware JPEG path in a guest (VTParavirtualizedJPEGSession: jcap when the session is created, then jdec/jenc).
// This endpoint has no JPEG codec. A 27.3 host without one answers jcap with ,err -17506 (CMPhoto's status when its hardware JPEG
// codec cannot be opened) and no ,jca capability dictionary; the guest's session create then fails and CMPhoto decodes in software.
// jdec/jenc need a session only a successful jcap creates; they get the same answer. Each request is answered, never dropped.
constexpr int kNoHardwareJpeg = -17506;
inline bool jpegMessage(uint32_t type) {
  return type == vtwire::cc("jcap") || type == vtwire::cc("jdec") || type == vtwire::cc("jenc");
}
inline uint32_t jpegReply(const vtwire::Header &h, uint8_t *out, uint32_t cap) {
  vtwire::Writer w(out, cap);
  w.header(h.type, vtwire::FlagReply, h.uuid, h.request);
  w.s32(vtwire::cc(",err"), kNoHardwareJpeg);
  return w.ok() ? w.size() : 0;
}
inline uint32_t completionInfo(uint32_t flags,bool image,int error) {return (flags&1)|((image&&!error)?0u:2u);}
inline bool atoms(const uint8_t *p, uint32_t n) {
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a;
  while (at != end) if (!vtwire::next(at, end, a)) return false;
  return true;
}
inline bool unique(const uint8_t *p, uint32_t n, uint32_t type, vtwire::Atom &result) {
  if (!atoms(p, n)) return false;
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a; bool found = false;
  while (vtwire::next(at, end, a)) if (a.type == type) {
    if (found) return false;
    found = true; result = a;
  }
  return found;
}
// The transport first bounds the whole message. The normalized sample has its own bound.
inline bool message(const uint8_t *p, uint32_t n) {
  if (!p || n < vtwire::HeaderBytes || n > kMaxMessageBytes || !atoms(p, n)) return false;
  const uint8_t *at = p + vtwire::HeaderBytes, *end = p + n;
  // Each atom consumes at least eight bytes. Track the parameters with
  // transport or session semantics in fixed space, so optional metadata
  // can grow to the message limit without a quadratic duplicate scan.
  using vtwire::cc;
  constexpr uint32_t keys[] = {
    cc(",can"), cc(",cid"), cc(",cod"), cc(",dca"), cc(",dec"), cc(",dfl"), cc(",dur"),
    cc(",efl"), cc(",enc"), cc(",err"), cc(",fds"), cc(",fop"), cc(",fpr"), cc(",frm"),
    cc(",gin"), cc(",hin"), cc(",inf"), cc(",key"), cc(",pat"), cc(",pba"), cc(",pro"),
    cc(",pts"), cc(",sbf"), cc(",sup"), cc(",uui"), cc(",val"), cc(",vdi"), cc(",ver")
  };
  bool seen[sizeof(keys)/sizeof(keys[0])] = {};
  vtwire::Atom a;
  while (vtwire::next(at, end, a)) {
    if (a.type != cc("para") || a.size < 8) return false;
    const uint32_t key = vtwire::be32(a.body);
    for (unsigned i = 0; i < sizeof(seen)/sizeof(seen[0]); ++i) if (key == keys[i]) {
      if (seen[i]) return false;
      seen[i] = true;
      break;
    }
  }
  return true;
}
// Read only the bounded slice-header prefix needed for the supported progressive
// Baseline SPS (POC type2). Emulation prevention is skipped without an extra copy.
using nal::Bits;
inline bool idr(const uint8_t *p, uint32_t n, uint32_t cap = kMaxAuBytes) {
  if (!p || n < 4 || n > cap - kParameterBytes - 4 || p[0] != 0x65) return false;
  Bits b{p + 1, n - 1};
  const uint32_t first = b.ue(), slice = b.ue(), pps = b.ue();
  const uint32_t frame = b.read(4), id = b.ue();
  // No P/B slices or multiple slices/pictures; one IDR starts the only AU.
  return b.good && first == 0 && (slice == 2 || slice == 7) && pps == 0 && frame == 0 && id <= 65535;
}
inline bool sample(const uint8_t *p, uint32_t n, uint32_t cap = kMaxAuBytes) {
  return p && n >= 8 && n <= cap - kParameterBytes && vtwire::be32(p) == n - 4 && idr(p + 4, n - 4, cap);
}
inline bool normalizedAu(const uint8_t *p, uint32_t n, uint32_t cap = kMaxAuBytes) {
  if (!p || n < kParameterBytes + 8 || n > cap || memcmp(p, session::kAccessUnit, kParameterBytes)) return false;
  const uint8_t start[4] = {0, 0, 0, 1};
  if (memcmp(p + kParameterBytes, start, 4) || !idr(p + kParameterBytes + 4, n - kParameterBytes - 4, cap)) return false;
  // Another Annex-B start code is a second slice/AU or unsupported NAL. Reject
  // forbidden raw 00 00 {00,01,02}; emulation-prevented fixture passes.
  for (uint32_t i = kParameterBytes + 5; i + 2 < n; ++i)
    if (!p[i] && !p[i+1] && p[i+2] < 3) return false;
  return true;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap) {
  if (!sample(p, n, cap) || !out || cap < n + kParameterBytes) return 0;
  memcpy(out, session::kAccessUnit, kParameterBytes);
  vtwire::put32(out + kParameterBytes, 1);
  memcpy(out + kParameterBytes + 4, p + 4, n - 4);
  const uint32_t bytes = n + kParameterBytes;
  return normalizedAu(out, bytes, cap) ? bytes : 0;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const codec::Config &cfg, bool prepend) {
  return codec::normalize(p,n,out,cap,cfg,prepend);
}
// Target version6 indexed keys are stable table positions, confirmed in the
// decoded 27.3 initializer: SampleDescriptionExtensionAtoms=49 (0x1972d1cd8),
// avcC=105 and sinf=109 (0x1972d2038). hvcC=112: array starts
// sp+8 at 0x1972d1a48; hvcC constant 0x1e406ca10 is stored at sp+0x388
// at 0x1972d2090. These are target table positions, not FourCC ordering.
inline bool dictionaryEntry(const uint8_t *p, uint32_t n, uint16_t index, const char *name, vtwire::Atom &out, bool *present = nullptr) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    bool match=false;
    if (key.type==vtwire::cc("idxk")) {
      if (key.size!=2) return false;
      match=(uint32_t(key.body[0])|(uint32_t(key.body[1])<<8))==index;
    } else if (key.type==vtwire::cc("strk")) {
      char text[128];if(!vtwire::plistString(key.body,key.size,text,sizeof text))return false;
      match=!strcmp(text,name);
    } else return false;
    if (match) { if(present)*present=true;if(found)return false;found=true;out=value; }
  }
  return found;
}
inline bool plistData(const uint8_t *p,uint32_t n,const uint8_t *&bytes,uint32_t &count) {
  if (!p || n<41 || memcmp(p,"bplist00",8))return false;
  const uint8_t *t=p+n-32;const unsigned os=t[6];
  if (!os || os>8 || t[7]!=1 || vtwire::be64(t+8)!=1 || vtwire::be64(t+16)!=0)return false;
  const uint64_t table=vtwire::be64(t+24);if(table<9 || table>n-32 || os>n-32-table)return false;
  uint64_t at=0;for(unsigned i=0;i<os;++i)at=(at<<8)|p[table+i];
  if(at<8 || at>=table || (p[at]&0xf0)!=0x40)return false;
  uint64_t length=p[at++]&15;
  if(length==15){if(at>=table || (p[at]&0xf0)!=0x10 || (p[at]&15)>3)return false;
    const unsigned size=1u<<(p[at++]&15);if(size>table-at)return false;
    length=0;for(unsigned i=0;i<size;++i)length=(length<<8)|p[at++];
  }
  if(length>UINT32_MAX || length!=table-at)return false;
  bytes=p+at;count=uint32_t(length);return true;
}
// The vp09 configuration atom's key shape in the SampleDescriptionExtensionAtoms
// dictionary is not pinned (hvcC is idxk 112, avcC 105; vpcC has no pinned index),
// so the vp09 walk accepts the one datv entry whose bplist payload parses as an
// admitted vpcC. The vpcC shape check is tight (12/20 bytes, version, profile
// 0/2 with its tied depth, 4:2:0 and an advisory level), and a second
// parseable entry is refused, so no other configuration atom can be misread.
inline bool vp9Configuration(const uint8_t *p,uint32_t n,codec::Config &incoming,
                             const uint8_t *&bytes,uint32_t &count) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    if (value.type!=vtwire::cc("datv")) continue;
    const uint8_t *raw=nullptr;uint32_t rawBytes=0;
    vp9::Config candidate;
    if (!plistData(value.body,value.size,raw,rawBytes) || !vp9::parseVpcC(raw,rawBytes,candidate)) continue;
    if (found) return false;
    found=true;bytes=raw;count=rawBytes;
  }
  return found && codec::parseVp9(bytes,count,incoming);
}
// The av01 shape of the same walk (the SampleDescriptionExtensionAtoms dictionary carries no
// pinned av1C index either): the one datv entry whose bplist payload parses as an admitted
// av1C (its four header bytes plus the configOBUs tail, Main 8-bit 4:2:0, level <= 6.1). A second parseable entry is refused.
// A key that names its entry must name av1C. Each entry parses into a candidate apart from incoming, as the vp09
// walk does: a later entry that is not an av1C (colr, pasp, clli...) used to zero incoming on its way to being skipped,
// and the sample then failed as a format change.
inline bool av1Configuration(const uint8_t *p,uint32_t n,codec::Config &incoming,
                             const uint8_t *&bytes,uint32_t &count) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    if (value.type!=vtwire::cc("datv")) continue;
    if (key.type==vtwire::cc("strk")) {
      char text[128];
      if (!vtwire::plistString(key.body,key.size,text,sizeof text)) return false;
      if (strcmp(text,"av1C")) continue;
    }
    const uint8_t *raw=nullptr;uint32_t rawBytes=0;
    av1::Config candidate;
    if (!plistData(value.body,value.size,raw,rawBytes) || !av1::parseAv1C(raw,rawBytes,candidate)) continue;
    if (found) return false;
    found=true;bytes=raw;count=rawBytes;
  }
  return found && codec::parseAv1(bytes,count,incoming);
}
inline bool exceedsWideHevcSize(uint32_t width, uint32_t height) {
  // The same hardware dimensions as the format request.
  return width && height && !((width | height) & 1) &&
         (width > session::kWideHevcWidth || height > session::kWideHevcHeight);
}
// The SPS parser already applied the conformance window. Only dsta/dcan can
// narrow that picture further. Padding in either dimension adds no samples.
// Keep the source SPS intact for firmware geometry and the decode budget.
inline bool displayGeometry(avc::Sps &s, uint32_t width, uint32_t height) {
  if (width < 96 || height < 96 || ((width | height) & 1)) return false;
  if (width < s.width) s.width = width;
  if (height < s.height) s.height = height;
  s.right = s.codedWidth - s.left - s.width;
  s.bottom = s.codedHeight - s.top - s.height;
  return true;
}
// A live pool has one coded allocation, aperture and pixel format. An AVC
// colr atom can change the last of these without changing the parameter sets.
inline bool continues(const codec::Config &live, const codec::Config &next) {
  const auto &a = live.s, &b = next.s;
  return live.same(next) && a.codedWidth == b.codedWidth && a.codedHeight == b.codedHeight &&
         a.left == b.left && a.top == b.top && a.width == b.width && a.height == b.height &&
         live.pixelFormat() == next.pixelFormat();
}
inline bool sampleFormat(const vtwire::Atom &fdsc,const codec::Config &cfg,codec::Config &incoming, bool *overEnvelope = nullptr) {
  using namespace vtwire; Atom media,codec,dimensions,extensions,dictionary,description,configuration;
  auto le32=[](const uint8_t *p){uint32_t v;memcpy(&v,p,4);return v;};
  if (!unique(fdsc.body,fdsc.size,cc("mdia"),media) || media.size!=4 || le32(media.body)!=cc("vide") ||
      !unique(fdsc.body,fdsc.size,cc("codc"),codec) || codec.size!=4 || decoderCodec(le32(codec.body))!=cfg.format() ||
      !unique(fdsc.body,fdsc.size,cc("vdim"),dimensions) || dimensions.size!=8 ||
      !unique(fdsc.body,fdsc.size,cc("extn"),extensions) || !unique(extensions.body,extensions.size,cc("dict"),dictionary))return false;
  Atom protection; bool protectedData=false;
  dictionaryEntry(dictionary.body,dictionary.size,101,"CommonEncryptionProtected",protection,&protectedData);
  dictionaryEntry(dictionary.body,dictionary.size,102,"CommonEncryptionTrackEncryptionBox",protection,&protectedData);
  dictionaryEntry(dictionary.body,dictionary.size,103,"CommonEncryptionOriginalFormat",protection,&protectedData);
  if (protectedData || !dictionaryEntry(dictionary.body,dictionary.size,49,"SampleDescriptionExtensionAtoms",description) || description.type!=cc("dict"))return false;
  const uint8_t *p=nullptr;uint32_t n=0;
  if (cfg.isAv1()) {
    if (!av1Configuration(description.body,description.size,incoming,p,n)) return false;
    dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
    dictionaryEntry(description.body,description.size,105,"avcC",protection,&protectedData);
    dictionaryEntry(description.body,description.size,112,"hvcC",protection,&protectedData);
    dictionaryEntry(description.body,description.size,999,"vpcC",protection,&protectedData);
    if(protectedData)return false;
    incoming.av1.width = cfg.s.width; incoming.av1.height = cfg.s.height;
    incoming.s.codedWidth = cfg.s.width; incoming.s.codedHeight = cfg.s.height;
  } else if (cfg.isVp9()) {
    if (!vp9Configuration(description.body,description.size,incoming,p,n)) return false;
    dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
    dictionaryEntry(description.body,description.size,105,"avcC",protection,&protectedData);
    dictionaryEntry(description.body,description.size,112,"hvcC",protection,&protectedData);
    if(protectedData)return false;
    incoming.vp9.width = le32(dimensions.body); incoming.vp9.height = le32(dimensions.body+4);
    if (overEnvelope) *overEnvelope = !codec::nativeAdmitted(incoming,true);
  } else {
    if (!dictionaryEntry(description.body,description.size,cfg.isHevc()?112:105,cfg.isHevc()?"hvcC":"avcC",configuration) || configuration.type!=cc("datv"))return false;
    dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
    dictionaryEntry(description.body,description.size,cfg.isHevc()?105:112,cfg.isHevc()?"avcC":"hvcC",protection,&protectedData);
    if(protectedData)return false;
    if (!plistData(configuration.body,configuration.size,p,n)) return false;
    const uint32_t width = le32(dimensions.body), height = le32(dimensions.body+4);
    if (width > session::kMaxDecodeWidth || height > session::kMaxDecodeHeight) {
      if (overEnvelope && cfg.isHevc()) *overEnvelope = exceedsWideHevcSize(width, height);
      return false;
    }
    if (!(cfg.isHevc()?codec::parseHevc(p,n,incoming):codec::parseAvc(p,n,incoming,true))) return false;
    // fdsc repeats display metadata, not a request to resize the output.
    // Inherit the live aperture and any range supplied only at session start.
    if (!incoming.s.rangeStated) incoming.s.color |= cfg.s.color & avc::kFullRange;
    if (displayGeometry(incoming.s, cfg.s.width, cfg.s.height) && continues(cfg, incoming)) return true;
    if (overEnvelope && cfg.isHevc()) {
      codec::Rate rate{};
      *overEnvelope = !codec::allowed(codec::avcHevcAdmission(incoming, true, rate, cfg.hevcHighLevel));
    }
    return false;
  }
  // A description may omit the range or add it. Only two stated ranges that differ are a change.
  if (cfg.s.rangeStated && incoming.s.rangeStated && cfg.pixelFormat() != incoming.pixelFormat()) return false;
  return le32(dimensions.body) == cfg.s.width && le32(dimensions.body+4) == cfg.s.height && cfg.same(incoming);
}
__attribute__((noinline)) inline bool sampleFormat(const vtwire::Atom &fdsc,const codec::Config &cfg) {
  codec::Config incoming;
  return sampleFormat(fdsc,cfg,incoming);
}
// A grid is assembled on the CPU. The picture limits apply to each HEVC
// decode, independently of the size of the IOSurface receiving the grid.
constexpr uint32_t CanvasSide = session::kMaxDecodeWidth;
constexpr const char *GridKeys[] = {
  "DecoderCanClipEdges", "MaximumCanvasWidth", "MaximumCanvasHeight", "MaximumCanvasRowBytes",
  "MinimumDecodableWidth", "MinimumDecodableHeight", "MinimumTileWidth", "MinimumTileHeight",
  "MaximumTileWidth", "MaximumTileHeight", "TileByteAlignment", "TileWidthPixelAlignment", "TileHeightPixelAlignment"
};
constexpr unsigned GridFields = sizeof GridKeys / sizeof *GridKeys;
// Upper bound including two para headers, two bplist headers/trailers,
// dictionaries and their references, 2-byte offsets, ASCII length markers
// and the largest scalar (64-bit integer). Only short keys and small dicts.
constexpr unsigned gridReplyCapacity() {
  unsigned bytes = vtwire::HeaderBytes + 2 * (16 + 40 + 3);
  auto field = [](const char *key) {
    unsigned n = 0;
    while (key[n]) ++n;
    return 2 + 2 + 3 + n + 2 + 9;
  };
  for (auto key : GridKeys) bytes += field(key);
  return bytes + field("PixelFormatType") + field("IOSurfaceProperties") + 4; // one-item array
}
inline bool gridReply(vtwire::Writer &out, const uint8_t *sessionId, const codec::Config &config,
                      bool wide, vtwire::Plist &tree) {
  tree.reset();
  const int format = tree.integer(config.pixelFormat());
  const int canvasKeys[] = {tree.string("IOSurfaceProperties"), tree.string("PixelFormatType")};
  const int canvasValues[] = {tree.dict(nullptr,nullptr,0), tree.array(&format,1)};
  out.header(vtwire::cc("TDsr"),0,sessionId,0);
  out.plist(vtwire::cc(",cba"),tree,tree.dict(canvasKeys,canvasValues,2));
  // Plist serializes the whole node arena, even nodes outside the selected root.
  tree.reset();
  const uint32_t limits[] = {1,CanvasSide,CanvasSide,CanvasSide*2,96,96,96,96,
    wide ? session::kWideHevcWidth : codec::kHevcMaxWidth,
    wide ? session::kWideHevcHeight : codec::kHevcMaxHeight,1,2,2};
  static_assert(GridFields == sizeof limits / sizeof *limits && GridFields < 15);
  int keys[GridFields], values[GridFields];
  for (unsigned i=0;i<GridFields;++i) {
    keys[i]=tree.string(GridKeys[i]);
    values[i]=i ? tree.integer(limits[i]) : tree.boolean(true);
  }
  out.plist(vtwire::cc(",tdr"),tree,tree.dict(keys,values,GridFields));
  return out.ok();
}

struct TileRegion {
  uint32_t left=0, top=0, columns=0, rows=0, destX=0, destY=0;
  uint8_t uuid[16]={};
  bool read(const uint8_t *m, uint32_t n) {
    using namespace vtwire;
    Param p;
    if (!param(m,n,cc(",uui"),p) || p.type!=cc("=uui") || p.size!=sizeof uuid) return false;
    memcpy(uuid,p.value,sizeof uuid);
    auto pair = [&](uint32_t key,uint32_t type,uint32_t &a,uint32_t &b) {
      if (!param(m,n,key,p) || p.size!=8 || p.type!=type) return false;
      a=be32(p.value);
      b=be32(p.value+4);
      return (a|b)<=INT32_MAX;
    };
    return pair(cc(",opb"),cc("=32p"),destX,destY) && pair(cc(",tco"),cc("=32p"),left,top) &&
           pair(cc(",tcd"),cc("=32s"),columns,rows);
  }
};
struct InputReport {
  FrameClock clock;
  int64_t token = 0;
  bool hasToken = false, transportReject = false;
  uint32_t flags = 0;
  codec::Picture picture;
  uint32_t parameterType = 0, bytes = 0;
  const uint8_t *data = nullptr;
  const char *decision = "frame-parameter";
  // IINA.md: the caller's sample table carried no size and no timing entries, so Apple's
  // serializer sent neither ssiz nor stia (the FFmpeg/mpv shape). Reported for the host's
  // once-per-session note; the byte-exact rules are unchanged when either atom is present.
  bool sampleTableAbsent = false, overEnvelope = false;
};
inline bool inputRequest(const uint8_t *m, uint32_t n, InputReport &r, const codec::Config *cfg = nullptr,
                         codec::Config *scratch = nullptr, uint32_t cap = kMaxAuBytes, TileRegion *tile = nullptr) {
  r = InputReport{};
  const auto key = vtwire::cc(tile ? ",til" : ",frm");
  if (!message(m,n) || !(r.hasToken = vtwire::paramS64(m,n,key,r.token))) return false;
  vtwire::Param p; vtwire::Atom sbuf,sdat;
  if (cfg) {
    if (!vtwire::param(m,n,key,p) || p.size != 8) { r.transportReject = true; return false; }
    if (tile) {
      r.decision = "tile-region";
      if (!tile->read(m,n)) return false;
    }
    r.decision = "decode-flags";
    if (vtwire::param(m,n,vtwire::cc(",dfl"),p)) {
      if (p.size!=4 || (p.type!=vtwire::cc("=u32") && !(tile && p.type==vtwire::cc("=s32")))) {
        r.transportReject = true; return false;
      }
      r.flags = vtwire::be32(p.value);
    } else if (!tile) { r.transportReject = true; return false; }
    if (!tile) {
      if (r.flags & ~15u) { r.transportReject = true; return false; }
      r.decision = "unsupported-frame-options";
      if (vtwire::param(m,n,vtwire::cc(",fop"),p)) { r.transportReject = true; return false; }
    }
  }
  r.decision = "sample-parameter";
  if (!vtwire::param(m,n,vtwire::cc(",sbf"),p)) return false;
  r.parameterType = p.type;
  if (p.type != vtwire::cc("=sbf")) return false;
  r.decision = "sbuf-layout";
  if (!unique(p.value,p.size,vtwire::cc("sbuf"),sbuf)) return false;
  r.decision = "sdat-layout";
  if (!unique(sbuf.body,sbuf.size,vtwire::cc("sdat"),sdat)) return false;
  r.data = sdat.body; r.bytes = sdat.size; r.decision = "sample-not-qualified";
  if (cfg) {
    r.decision = "sample-metadata";
    vtwire::Atom number, sizes, timing, outputPts, protectedAtom;
    auto le32 = [](const uint8_t *q) { uint32_t v; memcpy(&v,q,4); return v; };
    // Payloads here are memory blocks in the target serializer, unlike BE atoms
    // and PV scalar parameters (decoded 27.3 AppendNumSamples/SizeArray).
    // Apple writes ssiz and stia only when the caller supplied sample-size and sample-timing
    // entries (27.3 serializer, IINA.md §1); FFmpeg/mpv samples carry neither. When absent the
    // sample size is the AU data length (already r.bytes). The optional media clock supplies the measured workload.
    const bool sizesPresent = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("ssiz"),sizes);
    const bool timingPresent = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("stia"),timing);
    r.sampleTableAbsent = !sizesPresent && !timingPresent;
    if (tile) {
      // A still has no media clock. Reject multiple samples and impossible
      // data lengths, but allow absent tables and trailing container padding.
      if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("nsmp"),number) &&
          (!unique(sbuf.body,sbuf.size,vtwire::cc("nsmp"),number) || number.size!=4 || le32(number.body)!=1)) return false;
      if (sizesPresent) {
        if (!unique(sbuf.body,sbuf.size,vtwire::cc("ssiz"),sizes)) return false;
        if (sizes.size) {
          if (sizes.size!=4 || !le32(sizes.body) || le32(sizes.body)>r.bytes) return false;
          r.bytes=le32(sizes.body);
        }
      }
    } else {
      if (!unique(sbuf.body,sbuf.size,vtwire::cc("nsmp"),number) || number.size != 4 || le32(number.body) != 1 ||
          (sizesPresent && (!unique(sbuf.body,sbuf.size,vtwire::cc("ssiz"),sizes) || sizes.size != 4 || le32(sizes.body) != r.bytes)) ||
          (timingPresent && (!unique(sbuf.body,sbuf.size,vtwire::cc("stia"),timing) || timing.size != 72))) return false;
      auto finiteTime = [&](const uint8_t *q, bool required) {
        const uint32_t scale = le32(q+8), flags = le32(q+12);
        if (!required && flags == 0) return true; // explicitly invalid DTS is legal
        return (flags & 1) && !(flags & ~3u) && scale && scale <= 0x7fffffffu;
      };
      if (timingPresent && (!finiteTime(timing.body,false) || !finiteTime(timing.body+24,true) || !finiteTime(timing.body+48,false))) return false;
      const bool hasOutputPts = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("opts"),outputPts);
      if (hasOutputPts &&
          (!unique(sbuf.body,sbuf.size,vtwire::cc("opts"),outputPts) || outputPts.size != 24 || !finiteTime(outputPts.body,true))) return false;
      if (timingPresent && !r.clock.read(timing.body+48,FrameClock::Decode))
        r.clock.read(timing.body+24,FrameClock::Presentation);
      if (r.clock.source == FrameClock::None && hasOutputPts)
        r.clock.read(outputPts.body,FrameClock::OutputPresentation);
    }
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("crpt"),protectedAtom) ||
        vtwire::find(sbuf.body,sbuf.size,vtwire::cc("kdcr"),protectedAtom)) return false;
    r.decision = "sample-format-change";
    vtwire::Atom fdsc;
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("fdsc"),fdsc) &&
        (!unique(sbuf.body,sbuf.size,vtwire::cc("fdsc"),fdsc) ||
         !(scratch ? sampleFormat(fdsc,*cfg,*scratch,&r.overEnvelope) : sampleFormat(fdsc,*cfg))))return false;
    r.decision = "sample-not-qualified";
    if (!codec::accessUnit(r.data,r.bytes,*cfg,&r.picture,cap)) return false;
  } else if (!sample(r.data,r.bytes,cap)) return false;
  r.decision = "accept"; return true;
}
struct FormatReport {
  uint32_t parameterType = 0, bytes = 0, declared = 0, codec = 0, width = 0, height = 0;
  uint32_t extensionBytes = 0, atomBytes = 0, avcBytes = 0;
  codec::Admission admission = codec::Admission::Envelope;
  codec::Rate rate;
  bool terminalZero = false, declinedEnvelope = false;
  const char *decision = "missing-fds";
  // The av1C the parser refused, and the branch that refused it: the record itself, still in the caller's message.
  const char *av1Reason = nullptr;
  const uint8_t *av1Config = nullptr;
  uint32_t av1ConfigBytes = 0;
  // The same for a refused avcC (its bytes: avcBytes): the word goes into the decision's line.
  const char *avcReason = nullptr;
  const uint8_t *avcConfig = nullptr;
};
// A refused avcC, once per refused dsta: at most its first 128 bytes as hex, 64 a line. Codec parameters only, as an av1C.
constexpr uint32_t kAvcRefusalBytes = 128, kAvcRefusalLine = 64;
struct AvcRefusalLine { uint32_t bytes = 0; char hex[2 * kAvcRefusalLine + 1] = {}; };
inline bool avcRefusal(const uint8_t *p, uint32_t n, uint32_t at, AvcRefusalLine &out) {
  out = AvcRefusalLine{};
  const uint32_t shown = n < kAvcRefusalBytes ? n : kAvcRefusalBytes;
  if (!p || at >= shown) return false;
  out.bytes = shown - at < kAvcRefusalLine ? shown - at : kAvcRefusalLine;
  constexpr char digits[] = "0123456789abcdef";
  for (uint32_t i = 0; i < out.bytes; ++i) { out.hex[2 * i] = digits[p[at + i] >> 4]; out.hex[2 * i + 1] = digits[p[at + i] & 15]; }
  return true;
}
// A dcan asks as often as the client likes, so only a dsta earns the bytes.
inline bool avcRefusalOf(const uint8_t *message, uint32_t bytes, const FormatReport &r) {
  vtwire::Header head;
  return r.avcReason && r.avcConfig && vtwire::header(message, bytes, head) && head.type == vtwire::cc("dsta");
}
__attribute__((noinline)) inline void logAvcRefusal(const uint8_t *message, uint32_t bytes, const FormatReport &r) {
#ifdef KERNEL
  AvcRefusalLine line;
  if (!avcRefusalOf(message, bytes, r)) return;
  for (uint32_t at = 0; avcRefusal(r.avcConfig, r.avcBytes, at, line); at += kAvcRefusalLine)
    IOLog("PianoVideoVT AVC: avcC refused size %ux%u bytes %u reason %s at %u hex %s\n", r.width, r.height, r.avcBytes, r.avcReason, at, line.hex);
#else
  (void)message; (void)bytes; (void)r;
#endif
}
// A refused av1C, once per refused dsta (a session's one format request; never per frame): its first 64 bytes
// as hex and the parser branch that refused it, so the next refusal names its own cause instead of a byte
// count. An av1C is codec parameters only - profile, level, chroma, the sequence header OBU - no identity,
// URL or pixel content. av1Refusal is the pure half, read by the host tests; the kext logs it.
constexpr uint32_t kAv1RefusalBytes = 64;
struct Av1Refusal { uint32_t bytes = 0, shown = 0; const char *reason = "none"; char hex[2 * kAv1RefusalBytes + 1] = {}; };
inline void av1Refusal(const uint8_t *p, uint32_t n, Av1Refusal &out) {
  out = Av1Refusal{};
  out.bytes = n;
  out.shown = n < kAv1RefusalBytes ? n : kAv1RefusalBytes;
  constexpr char digits[] = "0123456789abcdef";
  for (uint32_t i = 0; i < out.shown; ++i) { out.hex[2 * i] = digits[p[i] >> 4]; out.hex[2 * i + 1] = digits[p[i] & 15]; }
  av1::Config again;
  const char *reason = nullptr;
  av1::parseAv1C(p, n, again, &reason);   // the same bytes refuse the same way; this time for the branch's name
  out.reason = reason ? reason : "none";
}
// Whether a refused format request earns the line: a dsta whose av1C the parser refused. A dcan asks about a
// format as often as the client likes (per frame, for some), so it stays silent. Fills the line when it does.
inline bool av1RefusalOf(const uint8_t *message, uint32_t bytes, const FormatReport &r, Av1Refusal &out) {
  vtwire::Header head;
  if (!r.av1Config || !vtwire::header(message, bytes, head) || head.type != vtwire::cc("dsta")) return false;
  av1Refusal(r.av1Config, r.av1ConfigBytes, out);
  return true;
}
// The kext's one line per refused dsta; its own frame keeps the hex buffer off the format parser's stack.
__attribute__((noinline)) inline void logAv1Refusal(const uint8_t *message, uint32_t bytes, const FormatReport &r) {
#ifdef KERNEL
  Av1Refusal refused;
  if (av1RefusalOf(message, bytes, r, refused))
    IOLog("PianoVideoVT AV1: av1C refused size %ux%u bytes %u shown %u reason %s hex %s\n",
          r.width, r.height, refused.bytes, refused.shown, refused.reason, refused.hex);
#else
  (void)message; (void)bytes; (void)r;
#endif
}
// QuickTime ImageDescription extensions alone may end in a zero u32. The
// native CM bridge includes it in the declared size. Recognize it only at an
// atom boundary and at the exact end; message/sample atoms remain strict.
inline bool imageExtensions(const uint8_t *p, uint32_t n, uint32_t &atomBytes, bool &terminalZero) {
  atomBytes = 0; terminalZero = false;
  if (!p) return false;
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a;
  while (at != end) {
    if (end - at == 4 && !vtwire::be32(at)) { terminalZero = true; atomBytes = n - 4; return true; }
    if (!vtwire::next(at, end, a)) return false;
  }
  atomBytes = n;
  return true;
}
// wide: the HEVC envelope's switch; wideAvc: the AVC one (AVC-4K.md). Each reflects native support and caller policy.
inline bool formatParsed(const vtwire::ImageDescription &d, FormatReport *report, codec::Config &parsed,
                         bool wide, bool wideAvc, bool hevcL61) {
  using namespace vtwire;
  FormatReport local;
  FormatReport &r = report ? *report : local;
  r.codec = d.codec; r.width = d.width; r.height = d.height; r.extensionBytes = d.extensionsSize;
  r.avcBytes = 0;
  r.av1Reason = nullptr;
  r.av1Config = nullptr;
  r.av1ConfigBytes = 0;
  r.avcReason = nullptr;
  r.avcConfig = nullptr;
  r.declinedEnvelope = false;
  r.decision = "extension-layout";
  if (!imageExtensions(d.extensions, d.extensionsSize, r.atomBytes, r.terminalZero)) return false;
  r.decision = "codec";
  const bool hevc=decoderCodec(d.codec)==cc("hvc1"), vp9=d.codec==cc("vp09"), av1=d.codec==cc("av01");
  if (d.codec != cc("avc1") && !hevc && !vp9 && !av1) return false;
  const bool envelope=(hevc || vp9 || av1) ? wide : wideAvc;
  r.decision = "dimensions";
  if (!d.width || !d.height || d.width > session::kMaxDecodeWidth || d.height > session::kMaxDecodeHeight ||
      ((d.width | d.height) & 1)) return false;
  r.decision = av1?"av1C-missing-or-duplicate":vp9?"vpcC-missing-or-duplicate":hevc?"hvcC-missing-or-duplicate":"avcC-missing-or-duplicate";
  Atom parameter;
  if (!unique(d.extensions, r.atomBytes, av1?cc("av1C"):vp9?cc("vpcC"):hevc?cc("hvcC"):cc("avcC"), parameter)) return false;
  r.avcBytes = parameter.size;
  r.decision = av1?"av1C-configuration":vp9?"vpcC-configuration":hevc?"hvcC-configuration":"avcC-configuration";
  if (av1) {
    if (!codec::parseAv1(parameter.body,parameter.size,parsed)) {
      av1::Config again;
      av1::parseAv1C(parameter.body,parameter.size,again,&r.av1Reason);   // the same bytes refuse the same way: for the branch's name
      r.av1Config = parameter.body; r.av1ConfigBytes = parameter.size;
      return false;
    }
    parsed.av1.width = d.width; parsed.av1.height = d.height;
    parsed.s.width = d.width; parsed.s.height = d.height;
    parsed.s.codedWidth = d.width; parsed.s.codedHeight = d.height;
    parsed.depth = parsed.av1.bitDepth;
  } else if (vp9) {
    if (!codec::parseVp9(parameter.body,parameter.size,parsed)) return false;
    parsed.vp9.width = d.width; parsed.vp9.height = d.height;
    parsed.s.width = d.width; parsed.s.height = d.height;
    parsed.s.codedWidth = d.width; parsed.s.codedHeight = d.height;
    parsed.depth = parsed.vp9.bitDepth;
    parsed.s.level = parsed.vp9.hfiLevel();
  } else if (hevc) {
    if (!codec::parseHevc(parameter.body,parameter.size,parsed)) return false;
  } else {
    r.avcConfig = parameter.body;
    if (!codec::parseAvc(parameter.body,parameter.size,parsed,true,&r.avcReason)) return false;
  }
  if (!vp9 && !av1 && !displayGeometry(parsed.s, d.width, d.height)) {
    if (!hevc) r.avcReason = "container-size";
    return false;
  }
  // AVC is parsed to its widest syntax so that a stream outside the envelope in force is reported as such, not as bad syntax.
  r.decision = av1?"av1-native-envelope":vp9?"vp9-native-envelope":hevc?"hevc-native-envelope":"avc-native-envelope";
  if (!av1) {
    r.rate = {};
    r.admission = vp9 ? codec::vp9Admission(parsed.vp9,envelope,r.rate) : codec::avcHevcAdmission(parsed,envelope,r.rate,hevcL61);
    switch (r.admission) {
      case codec::Admission::Timing: r.decision = "coded-rate-unknown"; break;
      case codec::Admission::Level: r.decision = "level-high"; break;
      case codec::Admission::Workload: r.decision = "level-workload"; break;
      default: break;
    }
    if (!codec::allowed(r.admission)) { r.declinedEnvelope = true; return false; }
  } else if (!codec::nativeAdmitted(parsed,envelope)) {
    r.declinedEnvelope = true;
    return false;
  }
  Atom protectedAtom;
  r.decision = "protected-or-codec-mismatch";
  if (find(d.extensions, r.atomBytes, cc("sinf"), protectedAtom) ||
      ((vp9||av1) && (find(d.extensions, r.atomBytes, cc("avcC"), protectedAtom) ||
               find(d.extensions, r.atomBytes, cc("hvcC"), protectedAtom))) ||
      (av1 && find(d.extensions, r.atomBytes, cc("vpcC"), protectedAtom)) ||
      (!(vp9||av1) && find(d.extensions, r.atomBytes, hevc?cc("avcC"):cc("hvcC"), protectedAtom))) return false;
  Atom colr;
  if(find(d.extensions,r.atomBytes,cc("colr"),colr)) {
    if(!unique(d.extensions,r.atomBytes,cc("colr"),colr)||colr.size<10)return false;
    if(vtwire::be32(colr.body)==cc("nclx")) {
      if(colr.size < 11)return false;
      // An explicit bitstream range wins over the container.
      if ((colr.body[10] & 0x80) && !parsed.s.rangeStated)
        parsed.s.color |= avc::kFullRange;
    }
  }
  parsed.hevcHighLevel = hevc && parsed.s.level > session::kWideHevcLevel;
  r.decision = "accept";
  return true;
}
// Keep the optional result's large parser record off callers that already
// supplied storage. Kernel paths always provide their heap/session object.
__attribute__((noinline)) inline bool formatUnstored(const vtwire::ImageDescription &d,FormatReport *report,
                                                    bool wide,bool wideAvc,bool hevcL61) {
  codec::Config parsed;return formatParsed(d,report,parsed,wide,wideAvc,hevcL61);
}
inline bool format(const vtwire::ImageDescription &d, FormatReport *report = nullptr, codec::Config *config = nullptr,
                   bool wide = false, bool wideAvc = false, bool hevcL61 = false) {
  return config?formatParsed(d,report,*config,wide,wideAvc,hevcL61):formatUnstored(d,report,wide,wideAvc,hevcL61);
}
// A stub only needs the image description. Keep its path and the
// session-backed parser independent of the optional stack-based helper.
inline bool formatDescription(const uint8_t *m, uint32_t n, FormatReport &r, vtwire::ImageDescription &d) {
  using namespace vtwire;
  r = FormatReport{};
  r.decision = "message-layout";
  if (!message(m, n)) return false;
  Param p;
  r.decision = "missing-fds";
  if (!param(m, n, cc(",fds"), p)) return false;
  r.parameterType = p.type; r.bytes = p.size;
  if (p.size >= 4) r.declared = be32(p.value);
  r.decision = "fds-type";
  if (p.type != cc("=fds")) return false;
  r.decision = "image-description";
  if (!imageDescription(p.value, p.size, d)) return false;
  r.codec = d.codec; r.width = d.width; r.height = d.height; r.extensionBytes = d.extensionsSize;
  r.decision = "declared-size";
  return r.declared == p.size;
}
// Shared by dsta/dcan and by the real CoreMedia serializer host test.
inline bool formatRequest(const uint8_t *m, uint32_t n, FormatReport &r, codec::Config *config = nullptr, bool wide = false,
                          bool wideAvc = false, bool hevcL61 = false) {
  vtwire::ImageDescription d;
  const bool ok = formatDescription(m,n,r,d) && format(d, &r, config, wide, wideAvc, hevcL61);
  if (!ok) { logAv1Refusal(m,n,r); logAvcRefusal(m,n,r); }
  return ok;
}
// The decoder's pixel buffer attributes (Dpba). Direct output asks CoreVideo for the VPU's own linear layout
// (VideoDirectAttributes.h); the rows and columns outside the picture are extended pixels, so the buffer's size and clean
// aperture stay the active picture.
inline int pixelBufferAttributes(vtwire::Plist &p, const codec::Config &config, bool direct) {
  const int format = p.integer(config.pixelFormat());
  const auto d = session::directAttributes(config.s.width, config.s.height, config.s.codedWidth, config.s.codedHeight, config.depth);
  int keys[8] = {p.string("Width"), p.string("Height"), p.string("PixelFormatType"), p.string("BytesPerRowAlignment"),
                 p.string("PlaneAlignment"), p.string("IOSurfaceProperties")};
  int values[8] = {p.integer(config.s.width), p.integer(config.s.height), p.array(&format, 1),
                   p.integer(direct ? d.bytesPerRowAlignment : 64), p.integer(direct ? d.planeAlignment : 256)};
  unsigned count = 6;
  if (direct && d.allocationBytes) {
    const int key = p.string("IOSurfaceAllocSize"), value = p.integer(d.allocationBytes);
    values[5] = p.dict(&key, &value, 1);
  } else {
    values[5] = p.dict(nullptr, nullptr, 0);
  }
  const auto extend = [&](const char *name, uint32_t pixels) {
    if (!direct || !pixels) return;
    keys[count] = p.string(name); values[count++] = p.integer(pixels);
  };
  extend("ExtendedPixelsBottom", d.extendedPixelsBottom);
  extend("ExtendedPixelsRight", d.extendedPixelsRight);
  return p.dict(keys, values, count);
}
inline bool extent(uint64_t offset, uint64_t stride, uint64_t rows, uint64_t width, uint64_t size) {
  return enc::planeFits(offset, stride, rows, width, size);
}
inline bool layout(const native::Layout &l, uint64_t length) {
  const bool hevc=l.codec==vtwire::cc("hvc1"), vp9=l.codec==vtwire::cc("vp09"), av1=l.codec==vtwire::cc("av01"), ten=l.bitdepth==10;
  // The native side only reports admitted geometries; AVC's bounds here are its widest (codec::nativeAdmitted gates them).
  const uint32_t vp9Width=codec::kVp9WideWidth;
  const uint32_t vp9Height=codec::kVp9WideHeight;
  const uint32_t vp9CodedHeight=codec::kVp9WideCodedHeight;
  const uint32_t sampleBytes=ten?2:1,
    maxWidth=av1?codec::kAv1WideWidth:vp9?vp9Width:session::kWideHevcWidth,
    maxHeight=av1?codec::kAv1WideHeight:vp9?vp9Height:session::kWideHevcHeight;
  // AVC's coded height here is its widest syntax (480 macroblock rows): the native side only reports admitted geometries.
  const uint32_t maxCodedHeight=av1?codec::kAv1WideCodedHeight:vp9?vp9CodedHeight:session::kWideHevcCodedHeight;
  const uint32_t expectedStride=((l.codedWidth*sampleBytes+(ten?255:127))&~(ten?255u:127u));
  return (hevc||vp9||av1||l.codec==vtwire::cc("avc1")) && (!ten||hevc||vp9||av1) && (l.bitdepth==8||ten) &&
    l.width >= 96 && l.height >= 96 && l.width <= maxWidth && l.height <= maxHeight && !((l.width|l.height)&1) &&
    l.codedWidth >= l.width && l.codedWidth <= maxWidth && l.codedHeight >= l.height && l.codedHeight <= maxCodedHeight &&
    !((l.codedWidth|l.codedHeight|l.cropLeft|l.cropTop)&1) &&
    l.cropLeft <= l.codedWidth-l.width && l.cropTop <= l.codedHeight-l.height &&
    l.stride == expectedStride && l.scanlines == ((l.codedHeight+31)&~31u) &&
    uint64_t(l.yOffset) == uint64_t(l.cropTop)*l.stride+uint64_t(l.cropLeft)*sampleBytes &&
    uint64_t(l.uvOffset) == uint64_t(l.stride)*l.scanlines+uint64_t(l.cropTop/2)*l.stride+uint64_t(l.cropLeft)*sampleBytes &&
    l.bytes <= length && l.bytes <= kMaxSurfaceBytes &&
    (l.format == decodePixelFormat(l.bitdepth, false) || l.format == decodePixelFormat(l.bitdepth, true)) &&
    !(l.yOffset & (sampleBytes-1)) && !(l.uvOffset & (sampleBytes-1)) &&
    extent(l.yOffset,l.stride,l.height,uint64_t(l.width)*sampleBytes,l.bytes) &&
    extent(l.uvOffset,l.stride,l.height/2,uint64_t(l.width)*sampleBytes,l.bytes) &&
    uint64_t(l.yOffset)+uint64_t(l.height-1)*l.stride+uint64_t(l.width)*sampleBytes <= l.uvOffset;
}
struct Plane { uint64_t width = 0, height = 0, offset = 0, stride = 0; uint32_t nonlinear = 0, bytesPerElement = 0; };
struct Surface {
  uint64_t base = 0, size = 0; uint32_t id = 0, format = 0, planes = 0; Plane plane[3];
};
inline bool mappedSurfaceBounds(const Surface &s) {
  return s.base && s.size && s.size <= kMaxSurfaceBytes && s.base <= UINT64_MAX - s.size;
}
// Compute the destination spans once at admission. Coordinates are luma
// pixels. Odd origins would share a chroma pair with a neighbouring tile.
// Odd extents consume the final whole pair and the last chroma row.
struct TileSpan { uint64_t offset=0; uint32_t bytes=0, rows=0; };
inline bool tileSpans(const Surface &v,const TileRegion &r,uint32_t width,uint32_t height,
                      uint32_t format,TileSpan (&span)[2]) {
  const auto &y=v.plane[0], &uv=v.plane[1];
  if (!mappedSurfaceBounds(v) || v.planes!=2 || v.format!=format ||
      (format!=enc::k420v && format!=enc::k420f && format!=enc::kX420) ||
      y.width>CanvasSide || y.height>CanvasSide || r.destX>=y.width || r.destY>=y.height ||
      !r.columns || !r.rows || r.left>=width || r.top>=height ||
      r.columns>width-r.left || r.rows>height-r.top ||
      ((r.left|r.top|r.destX|r.destY)&1)) return false;
  const uint32_t unit=format==enc::kX420 ? 2 : 1;
  const uint32_t roomX=uint32_t(y.width)-r.destX, roomY=uint32_t(y.height)-r.destY;
  const uint32_t w=r.columns<roomX ? r.columns : roomX, h=r.rows<roomY ? r.rows : roomY;
  if (uv.width<(y.width+1)/2 || uv.height<(y.height+1)/2) return false;
  uint64_t ends[2];
  for (unsigned i=0;i<2;++i) {
    const auto &p=v.plane[i];
    const uint32_t element=unit<<i;
    if (p.nonlinear || p.width>v.size/element || p.stride>v.size ||
        (p.bytesPerElement && p.bytesPerElement!=element) ||
        ((v.base|p.offset|p.stride)&(unit-1)) ||
        !extent(p.offset,p.stride,p.height,p.width*element,v.size)) return false;
    ends[i]=p.offset+(p.height-1)*p.stride+p.width*element;
    const uint64_t start=p.offset+(r.destY>>i)*p.stride+uint64_t(r.destX)*unit;
    span[i]={start,((w+i)>>i)*element,(h+i)>>i};
    if (!extent(start,p.stride,span[i].rows,span[i].bytes,v.size)) return false;
  }
  return ends[0]<=uv.offset || ends[1]<=y.offset;
}
inline bool surfaceBounds(const Surface &s, uint32_t width, uint32_t height) {
  return width >= 96 && height >= 96 && width <= session::kWideHevcWidth && height <= session::kWideHevcHeight &&
    enc::valid420Dimensions(width, height) && mappedSurfaceBounds(s);
}
inline bool biPlanarSurface(const Surface &s, uint32_t width, uint32_t height, bool ten) {
  const uint64_t rowBytes=uint64_t(width)*(ten?2:1);
  return surfaceBounds(s,width,height) && s.planes == 2 &&
    s.plane[0].width == width && s.plane[0].height == height && s.plane[1].width == width/2 && s.plane[1].height == height/2 &&
    !s.plane[0].nonlinear && !s.plane[1].nonlinear &&
    !(s.plane[0].offset&(ten?1u:0u)) && !(s.plane[1].offset&(ten?1u:0u)) &&
    !(s.plane[0].stride&(ten?1u:0u)) && !(s.plane[1].stride&(ten?1u:0u)) &&
    extent(s.plane[0].offset,s.plane[0].stride,height,rowBytes,s.size) && extent(s.plane[1].offset,s.plane[1].stride,height/2,rowBytes,s.size) &&
    s.plane[1].offset >= s.plane[0].offset + uint64_t(height-1)*s.plane[0].stride + rowBytes;
}
inline bool surface(const Surface &s, uint32_t width = 320, uint32_t height = 240, uint32_t format = enc::k420v) {
  const bool ten = format == enc::kX420 || format == vtwire::cc("xf20");
  return s.format == format && (format == enc::k420v || format == enc::k420f || ten) &&
    biPlanarSurface(s,width,height,ten);
}
// Native 27.3 IOSurface lookup lock result. Plane+0x6c is a byte:
// IOSurfaceClientGetBytesPerRowOfPlane 0x1876b7978 uses ldrb, as does
// GetBaseAddressOfPlane 0x1876b7c2c. Neighbouring bytes are not this flag.
inline bool parseSurfaceResult(const uint8_t *b, uint32_t n, uint32_t id, Surface &v) {
  if (!b || n != 0xc68) return false;
  auto u64 = [&](uint32_t at) { uint64_t x; memcpy(&x,b+at,8); return x; };
  auto u32 = [&](uint32_t at) { uint32_t x; memcpy(&x,b+at,4); return x; };
  v.base=u64(0); v.id=u32(0x18); v.size=u64(0x20); v.format=u32(0x48); v.planes=u32(0x58);
  for (unsigned p=0;p<3 && p<v.planes;++p) {
    const uint32_t at=0x88+p*0x98;
    uint16_t bytesPerElement;
    memcpy(&bytesPerElement, b + at + 0x30, sizeof bytesPerElement);
    v.plane[p]={u64(at),u64(at+8),u64(at+0x18),u64(at+0x20),b[at+0x6c],bytesPerElement};
  }
  // Packed IOSurfaces have no plane records. The main record has their
  // width, height, stride and pixel offset within the allocation.
  if (v.format == enc::kBgra && !v.planes) v.plane[0]={u64(0x28),u64(0x30),u64(0x40),u64(0x38),0};
  return v.id==id;
}
inline bool surfaceResult(const uint8_t *b, uint32_t n, uint32_t id, Surface &v, uint32_t width = 320, uint32_t height = 240, uint32_t format = enc::k420v) {
  return parseSurfaceResult(b,n,id,v) && surface(v,width,height,format);
}
// An encoder source record, from a lookup's bytes (encoderSurfaceResult) or from the surface object itself
// (piano-video-vt-borrow=3). Validate the complete active layout before mapping pixels.
inline bool encoderSurface(const Surface &v, uint32_t id, uint32_t width, uint32_t height, bool tenBit) {
  if (v.id != id || !mappedSurfaceBounds(v)) return false;
  const auto &y = v.plane[0];
  if (y.width != width || y.height != height || y.nonlinear) return false;
  if (!tenBit && v.format == enc::kBgra)
    return v.planes <= 1 && enc::bgraInputFits({y.offset, y.stride}, width, height, v.size);

  if (!tenBit && v.format == enc::kf420) {
    if (v.planes != 3) return false;
    enc::InputPlane planes[3];
    for (unsigned i = 0; i < 3; ++i) {
      const auto &p = v.plane[i];
      if (p.width != (i ? width / 2 : width) || p.height != (i ? height / 2 : height) ||
          p.nonlinear || p.bytesPerElement != 1) return false;
      planes[i] = {p.offset, p.stride};
    }
    return enc::planarInputFits(planes, width, height, v.size);
  }
  if (tenBit ? v.format != enc::kX420 || !enc::valid420Dimensions(width, height)
             : v.format != enc::k420v && v.format != enc::k420f) return false;
  const auto &uv = v.plane[1];
  return v.planes == 2 && !uv.nonlinear &&
    uv.width == enc::chromaSamples(width) && uv.height == enc::chromaSamples(height) &&
    (!tenBit || !((y.offset | y.stride | uv.offset | uv.stride) & 1)) &&
    enc::biPlanarInputFits({y.offset, y.stride}, {uv.offset, uv.stride}, width, height, tenBit ? 2 : 1, v.size);
}
inline bool encoderSurfaceResult(const uint8_t *b, uint32_t n, uint32_t id, Surface &v,
                                 uint32_t width, uint32_t height, bool tenBit) {
  return parseSurfaceResult(b,n,id,v) && encoderSurface(v,id,width,height,tenBit);
}
// Geometry and linearity have already been checked in both records. Keep
// only the mapping fields from lookup while reusing its storage for lock.
struct EncoderSurfaceMapping {
  uint64_t base, size;
  uint32_t format, planes;
  enc::InputPlane layout[3];
  explicit EncoderSurfaceMapping(const Surface &s)
    : base(s.base), size(s.size), format(s.format), planes(s.planes), layout{} {
    for (unsigned i = 0; i < 3; ++i) layout[i] = {s.plane[i].offset, s.plane[i].stride};
  }
  bool matches(const Surface &s) const {
    if (base != s.base || size != s.size || format != s.format || planes != s.planes) return false;
    const unsigned count = planes ? planes : 1;
    for (unsigned i = 0; i < count && i < 3; ++i)
      if (layout[i].offset != s.plane[i].offset || layout[i].stride != s.plane[i].stride) return false;
    return true;
  }
};
// All calls under the session lock. Invalid input does not consume the one-AU
// budget. Cancellation suppresses success, settles an accepted frame once.
struct RejectedFrame { int64_t token = 0; int error = 0; };
// Independent of the single accepted AU. A full queue fails the transport, so
// the guest's send-error path completes its frame without losing a token.
struct RejectedFrames {
  static constexpr unsigned Capacity = 8;
  RejectedFrame frames[Capacity];
  unsigned head = 0, count = 0;
  bool push(int64_t token, int error) {
    if (!error || count == Capacity) return false;
    frames[(head + count) % Capacity] = {token,error}; ++count; return true;
  }
  bool pop(RejectedFrame &frame) {
    if (!count) return false;
    frame = frames[head]; head = (head + 1) % Capacity; --count; return true;
  }
};
struct State {
  bool started = false, accepted = false, completed = false, terminal = false, cancelled = false;
  bool accept() { if (!started || accepted || terminal || cancelled) return false; accepted = true; return true; }
  bool complete() { if (!accepted || completed) return false; completed = true; return true; }
  bool success() const { return accepted && !completed && !cancelled; }
  // VT's WaitForAsynchronousFrames calls FinishDelayedFrames even after a
  // rejected sample. No native input means nothing to drain or terminate.
  void finish() { if (accepted) terminal = true; }
  void cancel() { cancelled = terminal = true; }
};
} }
