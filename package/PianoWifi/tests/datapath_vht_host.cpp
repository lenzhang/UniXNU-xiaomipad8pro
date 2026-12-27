// SPDX-License-Identifier: BSD-2-Clause-Patent
// The VHT capability an association request carries: the chip's own MPDU and A-MPDU limits, and the constant without them.
#include "WifiHtVht.h"
#include <cstdio>
using namespace pianowifi;
int main()
{
  struct { uint32_t firmware, want; } const cases[] = {
    {0, kOwnVhtCap},
    {0x03800132, 0x03800132},                      // 11454 bytes, exponent 7
    {0x03800133, 0x03800132},                      // the reserved length
    {0x01800031, 0x01800031},                      // 7991 bytes, exponent 3, no STBC
    {0xffffffff, 0x03800132},                      // beamforming, widths, 160 MHz short GI: not taken from here
    {0x00000400, 0x00000100},                      // four STBC streams there are one here
  };
  int failures = 0;
  for (const auto &c : cases)
    if (ownVhtCap(c.firmware) != c.want) { std::printf("FAIL %08x -> %08x\n", c.firmware, ownVhtCap(c.firmware)); ++failures; }
  uint8_t payload[4 + kWmiMacPhyCapsWords * 4] = {};
  WmiHeCaps out;
  payload[0] = uint8_t(kWmiMacPhyCapsWords * 4);
  payload[2] = uint8_t(kWmiTagMacPhyCapabilities);
  payload[3] = uint8_t(kWmiTagMacPhyCapabilities >> 8);
  payload[4 + 16 * 4] = 0x32;
  payload[4 + 16 * 4 + 1] = 0x01;
  payload[4 + 16 * 4 + 3] = 0x03;
  if (!wmiParseHeCaps(out, payload, sizeof payload) || out.vhtCap5g != 0x03000132) { std::printf("FAIL parse\n"); ++failures; }
  std::printf("datapath_vht_host: %s\n", failures ? "failed" : "all checks passed");
  return failures != 0;
}
