// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// One decoder, one offer: every authorized VideoToolbox client gets the same codecs and the same verdict on the same stream
// description, with the wide envelope on and off. The production host runs on the scripted peers of vt_cancel_host.cpp.
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I. -I.. -I../vt -I../../common -I../../include clientoffers_host.cpp -o /tmp/clientoffers_host && /tmp/clientoffers_host
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"   // its main() is an ordinary function here and is never called
#define main vt_cancel_main
#include "vt_cancel_host.cpp"
#undef main
#pragma clang diagnostic pop

namespace clientoffers {
using vtclient::Identity;
using vtclient::Kind;
unsigned failures, checks;
#define EXPECT(x) do { ++checks; if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

uint32_t fourcc(const std::string &name) { return vtwire::be32(reinterpret_cast<const uint8_t *>(name.data())); }
struct Client { const char *label; Identity identity; };
// The identities come from the production classifier, never from a literal Kind.
Identity classify(const char *name, bool entitled, bool platform, const char *signingId, const char *team = nullptr) {
  return vtclient::identify(vtclient::grantName(name), entitled, platform, signingId, team, name);
}
const Client authorized[] = {
  {"webkit-gpu", classify("com.apple.WebKit.GPU", true, true, "com.apple.WebKit.GPU")},
  {"chrome-gpu", classify("Google Chrome Helper (GPU)", false, false, "com.google.Chrome.helper", "EQHXZ8M8AV")},
  {"vt-xpc", classify("VTDecoderXPCService", false, true, "com.apple.coremedia.videodecoder")},
  {"quicktime", classify("QuickTime Player", false, true, "com.apple.QuickTimePlayerX")},
  {"unsigned", classify("ffplay", false, false, nullptr)},
};
const Client outside[] = {
  {"webcontent", classify("com.apple.WebKit.WebContent", false, true, "com.apple.WebKit.WebContent")},
  {"networking", classify("com.apple.WebKit.Networking", false, true, "com.apple.WebKit.Networking")},
  {"gpu-without-entitlement", classify("com.apple.WebKit.GPU", false, true, "com.apple.WebKit.GPU")},
  {"gpu-not-platform", classify("com.apple.WebKit.GPU", true, false, "com.apple.WebKit.GPU")},
  {"gpu-other-signature", classify("com.apple.WebKit.GPU", true, true, "unrelated")},
};

// Attribution, authorization and decoder support are three answers.
void identities() {
  const Kind kinds[] = {Kind::WebKitGpu, Kind::ChromeGpu, Kind::VtXpc, Kind::Other, Kind::Other};
  for (unsigned i = 0; i < std::size(authorized); ++i) {
    const auto &id = authorized[i].identity;
    EXPECT(id.kind == kinds[i] && id.authorized());
    EXPECT(id.qualifiesForGrant() == (i == 0));   // only WebKit's GPU helper passes the credential gate
    EXPECT(id.offersHevc(false) && id.offersHevc(true));
    EXPECT(id.advertisesWideHevc(true) && id.advertisesWideHevc(false) == (i == 0));
  }
  for (const auto &client : outside) {
    const auto &id = client.identity;
    EXPECT(id.kind == Kind::Other && id.webKitFamily && !id.authorized() && !id.qualifiesForGrant());
    EXPECT(!id.offersHevc(false) && !id.offersHevc(true) && !id.advertisesWideHevc(false));
  }
}

// The codecs of the `decs` inventory, in order.
std::vector<std::string> codecs(const Identity &identity) {
  Harness h(false, identity);
  uint8_t b[128], uuid[16] = {};
  Writer w(b, sizeof b); w.header(cc("decs"), FlagRequest, uuid, 1);
  assert(!h.ingress(w, b));
  const auto &reply = h.messages.back();
  Param list; assert(param(reply.data(), uint32_t(reply.size()), cc(",dec"), list));
  const InventoryView view(list.value, list.size);
  std::vector<std::string> out;
  uint64_t entries, types;
  const auto *items = view.body(view.top, 10, entries);
  for (uint64_t i = 0; i < entries; ++i) {
    const auto *names = view.body(view.key(items[i], "VTCodecType"), 10, types);
    for (uint64_t k = 0; k < types; ++k)
      for (const char *name : {"avc1", "hvc1", "hev1", "vp09", "av01"})
        if (view.string(names[k], name)) out.push_back(name);
  }
  return out;
}
void offers() {
  // The second hvc1 is the software decoder behind ours.
  const std::vector<std::string> all = {"avc1", "hvc1", "hev1", "vp09", "av01", "hvc1"}, noHevc = {"avc1", "vp09", "av01"};
  for (bool wide : {false, true}) {
    wideHeld = wide;
    for (const auto &client : authorized) {
      EXPECT(codecs(client.identity) == all);
      Harness h(false, client.identity);
      for (const auto &name : all) { h.codecQuery(fourcc(name)); EXPECT(replyStatus(h) == 0); }
    }
    for (const auto &client : outside) {
      EXPECT(codecs(client.identity) == noHevc);
      Harness h(false, client.identity);
      for (const char *name : {"hvc1", "hev1"}) {
        h.codecQuery(fourcc(name)); EXPECT(replyStatus(h) == kUnsupported);
        EXPECT(!h.createDecoder(fourcc(name)) && !h.session() && replyStatus(h) == kUnsupported);
      }
    }
  }
}

// What the host made of one dsta: 0 or the declined status, and the picture it will deliver.
struct Verdict {
  bool admitted = false;
  uint32_t width = 0, height = 0, codedWidth = 0, codedHeight = 0, depth = 0, format = 0;
  bool operator==(const Verdict &) const = default;
};
struct Stream {
  const char *label; uint32_t tag; unsigned width, height; std::vector<uint8_t> config; bool narrow, wide;
};
using Bytes = std::vector<uint8_t>;
Bytes box(const char (&type)[5], const Bytes &body) {
  Bytes out; vtfixture::appendAtom(out, cc(type), body.data(), uint32_t(body.size())); return out;
}
// Optional sample-entry metadata a decoder has no use for.
Bytes metadata() {
  Bytes out;
  for (const auto &atom : {box("pasp", {0,0,0,1, 0,0,0,1}), box("fiel", {1,0}), box("btrt", Bytes(12, 1)),
                           box("colr", {'n','c','l','x', 0,1, 0,1, 0,1, 0}), box("zzzz", {1,2,3,4,5})})
    out.insert(out.end(), atom.begin(), atom.end());
  return out;
}
int start(Harness &h, const Stream &s, const Bytes &extra) {
  std::vector<uint8_t> b(4096);
  Writer w(b.data(), uint32_t(b.size())); w.header(cc("dsta"), FlagRequest, h.session()->uuid, 2);
  Bytes image(86);
  put32(image.data() + 4, s.tag); put32(image.data() + 32, s.width << 16 | s.height);
  const auto atom = s.tag == cc("avc1") ? box("avcC", s.config) : box("hvcC", s.config);
  image.insert(image.end(), atom.begin(), atom.end());
  image.insert(image.end(), extra.begin(), extra.end());
  put32(image.data(), uint32_t(image.size()));
  uint8_t *p = b.data() + w.size();
  const uint32_t bytes = uint32_t(image.size()), total = w.size() + 16 + bytes;
  assert(total <= b.size());
  put32(p, 16 + bytes); put32(p + 4, cc("para")); put32(p + 8, cc(",fds")); put32(p + 12, cc("=fds"));
  memcpy(p + 16, image.data(), bytes);
  assert(!kernelThreadJoinTarget); kernelThreadJoinTarget = h.joinTarget;
  const int rc = h.ingress(b.data(), total);
  kernelThreadJoinTarget = nullptr;
  return rc;
}
Verdict offer(const Client &client, const Stream &s, const Bytes &extra) {
  native.reset();
  Harness h(false, client.identity);
  const auto before = h.client->stats();
  Verdict v;
  EXPECT(!h.createDecoder(s.tag) && h.session());
  if (!h.session()) return v;
  assert(!start(h, s, extra));
  const int status = replyStatus(h);
  v.admitted = status == 0;
  // The refusal keeps its recovery code: WebKit's GPU helper is told to try the next decoder.
  const bool webKitHevc = client.identity.kind == Kind::WebKitGpu && s.tag != cc("avc1");
  EXPECT(v.admitted || status == (webKitHevc ? kDecoderUnavailable : kUnsupported));
  const auto after = h.client->stats();
  EXPECT(after.admitted == before.admitted + v.admitted && after.declined == before.declined + !v.admitted);
  EXPECT(native.opens == unsigned(v.admitted) && native.prepares == unsigned(v.admitted) && !native.submits);
  if (v.admitted) {
    const auto &c = h.session()->config;
    v.width = c.s.width; v.height = c.s.height; v.codedWidth = c.s.codedWidth; v.codedHeight = c.s.codedHeight;
    v.depth = c.depth; v.format = c.pixelFormat();
    h.removeUuid(h.session()->uuid); h.workerThread.join();
    EXPECT(native.closes == 1);
  }
  return v;
}
void streams() {
  const auto hevc = [](unsigned depth, unsigned w, unsigned h, unsigned level, unsigned crop = 0) {
    return hevcfixture::Fixture(depth, true, w, h, level, crop).hvcc;
  };
  const uint32_t hvc1 = cc("hvc1"), hev1 = cc("hev1"), avc1 = cc("avc1");
  const Stream table[] = {
    {"hvc1 1080p Main", hvc1, 1920, 1080, hevc(8, 1920, 1080, 120), true, true},
    {"hev1 1080p Main", hev1, 1920, 1080, hevc(8, 1920, 1080, 120), true, true},
    {"hvc1 1080p Main10", hvc1, 1920, 1080, hevc(10, 1920, 1080, 120), true, true},
    {"hvc1 1088 rows, window 1080", hvc1, 1920, 1080, hevc(8, 1920, 1088, 120, 8), true, true},
    {"hev1 1088 rows, container 1080", hev1, 1920, 1080, hevc(10, 1920, 1088, 120), true, true},
    {"hvc1 1080p level 4.1", hvc1, 1920, 1080, hevc(8, 1920, 1080, 123), true, true},
    {"hvc1 2160p Main10", hvc1, 3840, 2160, hevc(10, 3840, 2160, 153), true, true},
    {"hev1 2160p Main", hev1, 3840, 2160, hevc(8, 3840, 2160, 150), true, true},
    {"avc1 1080p", avc1, 1920, 1080, avcfixture::Stream(1920, 1080, 42).avcc, true, true},
    {"avc1 2160p", avc1, 3840, 2160, avcfixture::Stream(3840, 2160, 52, 4, 4).avcc, true, true},
  };
  unsigned starts = 0;
  for (bool wide : {false, true}) for (const auto &s : table) {
    wideHeld = wide;
    Verdict first;
    for (const auto &client : authorized) for (bool extra : {false, true}) {
      const auto v = offer(client, s, extra ? metadata() : Bytes{});
      ++starts;
      if (&client == authorized && !extra) first = v;   // every other client must agree with this one
      if (v.admitted != (wide ? s.wide : s.narrow) || !(v == first)) {
        std::printf("FAIL %s, %s, wide %u, metadata %u: admitted %u\n", client.label, s.label, wide, extra, v.admitted);
        ++failures;
      }
      if (v.admitted) EXPECT(v.width == s.width && v.height == s.height);
      ++checks;
    }
  }
  std::printf("%u starts, ", starts);
}

// Two clients at once: an answer and a decoder's UUID stay with the client that owns them.
void ownership() {
  native.reset(); wideHeld = false;
  const Stream s{"", cc("hvc1"), 1920, 1080, hevcfixture::Fixture(8).hvcc, true, true};
  Harness webKit(false, authorized[0].identity), chrome(false, authorized[1].identity);
  EXPECT(!webKit.createDecoder(s.tag) && webKit.session());
  if (!webKit.session()) return;
  assert(!start(webKit, s, {}));
  EXPECT(replyStatus(webKit) == 0 && chrome.messages.empty());
  uint8_t b[128]; Writer w(b, sizeof b);
  w.header(cc("dinv"), FlagRequest, webKit.session()->uuid, 9);
  EXPECT(!chrome.ingress(w, b) && replyStatus(chrome) == kBadState);
  EXPECT(webKit.session()->started && !webKit.session()->stopping && !native.closes);
  webKit.removeUuid(webKit.session()->uuid); webKit.workerThread.join();
  EXPECT(native.opens == 1 && native.closes == 1);
}
} // namespace clientoffers

int main() {
  using namespace clientoffers;
  identities();
  offers();
  streams();
  ownership();
  wideHeld = false; native.reset();
  std::printf("%u checks, %u failures\n", checks, failures);
  if (failures) return 1;
  std::puts("Client offers PASS: attribution, authorization and codec support separate; 5 authorized clients agree, 5 WebKit identities stay outside");
}
