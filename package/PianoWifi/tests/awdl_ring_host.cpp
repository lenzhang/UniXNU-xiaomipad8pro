// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for WifiAwdlIoucRing.h: the 48-byte IO80211 event-pipe record, 4-byte padding, wrap with the 'P' pad word,
// full/empty detection against the reader's offset, and refusal of a corrupted (userspace-writable) read offset.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "WifiAwdlIoucRing.h"

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

static_assert(sizeof(sheng_awdl_iouc_event_meta) == 48, "SIZEOF_IOUCMETADATA is 0x30");
static_assert(offsetof(sheng_awdl_iouc_event_meta, timestamp_sec) == 8 && offsetof(sheng_awdl_iouc_event_meta, payload_length) == 24 &&
              offsetof(sheng_awdl_iouc_event_meta, event_code) == 28 && offsetof(sheng_awdl_iouc_event_meta, ifname) == 32,
              "record layout");
static_assert(sizeof(sheng_awdl_iouc_ring_state) == 8 && SHENG_AWDL_IOUC_RING_BYTES == 65536 && SHENG_AWDL_IOUC_STATE_BYTES == 16384,
              "64 KiB ring, 16 KiB state, {read, write} offsets");

static sheng_awdl_iouc_event_meta metaAt(const std::vector<uint8_t> &r, uint32_t off) {
  sheng_awdl_iouc_event_meta m; std::memcpy(&m, r.data() + off, sizeof m); return m;
}

static void testEncode() {
  std::vector<uint8_t> ring(SHENG_AWDL_IOUC_RING_BYTES);
  sheng_awdl_iouc_ring_state st{0, 0}; uint16_t seq = 0;
  const uint32_t payload = 2;                                   // EV 46's state word is 4 bytes; 2 exercises the padding
  const uint8_t p[2] = {0xaa, 0xbb};
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 46, "awdl0", p, payload, 1700000000, 123456));
  sheng_awdl_iouc_event_meta m = metaAt(ring, 0);
  CHECK(m.state == SHENG_AWDL_IOUC_STATE_VALID && m.sequence == 1 && m.timestamp_sec == 1700000000 && m.timestamp_usec == 123456);
  CHECK(m.payload_length == 2 && m.padding == 2 && m.event_code == 46 && std::strcmp(m.ifname, "awdl0") == 0);
  CHECK(ring[48] == 0xaa && ring[49] == 0xbb && ring[50] == 0 && ring[51] == 0);
  CHECK(st.write_offset == 52 && st.read_offset == 0);
  // A 4-byte payload needs no padding; the sequence counts up; a long interface name is cut to 15 characters + NUL.
  uint32_t ev = 2;
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 195, "awdl0-name-too-long", &ev, 4, 1, 2));
  m = metaAt(ring, 52);
  CHECK(m.sequence == 2 && m.padding == 0 && m.payload_length == 4 && std::strlen(m.ifname) == 15 && st.write_offset == 52 + 52);
  // Empty payload and a null payload pointer with length 0 are fine; oversized and null-with-length are refused.
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 1, "awdl0", nullptr, 0, 0, 0));
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 1, "awdl0", nullptr, 4, 0, 0));
  std::vector<uint8_t> big(SHENG_AWDL_IOUC_MAX_PAYLOAD + 1);
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 48, "awdl0", big.data(), big.size(), 0, 0));
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 48, "awdl0", big.data(), SHENG_AWDL_IOUC_MAX_PAYLOAD, 0, 0));
}

static void testWrapAndFull() {
  const uint32_t size = 4096;
  std::vector<uint8_t> ring(size, 0xee);
  sheng_awdl_iouc_ring_state st{0, 0}; uint16_t seq = 0;
  std::vector<uint8_t> payload(1000, 7);
  // Fill: records of 1048 bytes; three fit, the fourth would meet the (empty) reader at offset 0 -> refused as full.
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 1000, 0, 0) && st.write_offset == 1048);
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 1000, 0, 0) && st.write_offset == 2096);
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 1000, 0, 0) && st.write_offset == 3144);
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 1000, 0, 0) && st.write_offset == 3144);
  // The reader consumes two records: the writer wraps (pads 3144..4095 with 'P', record at 0).
  st.read_offset = 2096;
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 195, "awdl0", payload.data(), 1000, 0, 0));
  CHECK(st.write_offset == 1048);
  uint32_t pad; std::memcpy(&pad, ring.data() + 3144, 4);
  CHECK(pad == SHENG_AWDL_IOUC_STATE_PAD && metaAt(ring, 0).event_code == 195 && metaAt(ring, 0).sequence == 4);
  // The writer is now behind the reader (1048 < 2096): a record that would reach the reader is refused, one that fits is not.
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 1000, 0, 0));   // 1048+1048 == 2096
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 900, 0, 0));
  // Reader caught up: everything is writable again.
  st.read_offset = st.write_offset;
  CHECK(sheng_awdl_iouc_ring_write(ring.data(), size, &st, &seq, 48, "awdl0", payload.data(), 8, 0, 0));
}

static void testCorruptReader() {
  std::vector<uint8_t> ring(SHENG_AWDL_IOUC_RING_BYTES);
  sheng_awdl_iouc_ring_state st{0, 0}; uint16_t seq = 0;
  uint32_t ev = 2;
  st.read_offset = SHENG_AWDL_IOUC_RING_BYTES;       // out of range (state memory is writable by wifip2pd)
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 46, "awdl0", &ev, 4, 0, 0));
  st.read_offset = 2;                                // not 4-aligned
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 46, "awdl0", &ev, 4, 0, 0));
  st.read_offset = 0; st.write_offset = 6;           // corrupt writer offset is also refused
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), ring.size(), &st, &seq, 46, "awdl0", &ev, 4, 0, 0));
  CHECK(!sheng_awdl_iouc_ring_write(nullptr, 0, &st, &seq, 46, "awdl0", &ev, 4, 0, 0));
  CHECK(!sheng_awdl_iouc_ring_write(ring.data(), 100, &st, &seq, 46, "awdl0", &ev, 4, 0, 0));   // too small a ring
  CHECK(st.write_offset == 6);                       // a refused write leaves the writer untouched
}

int main() {
  testEncode(); testWrapAndFull(); testCorruptReader();
  std::puts("awdl_ring_host: ok");
  return 0;
}
