// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Captured on the tablet, 2026-12-13 16:49 (installed system, the Xiaomi original charger, the keyboard cover docked): the
// PianoPower log from the plug to the steady state and the buck-contract lines of the same boot. Every value below was read
// from that capture; nothing here is derived from an assumption about the charger. Times are milliseconds after the first
// decision that saw the source (the "charge-link: live link" line).
//
// What the capture does NOT hold, and the replay therefore models (xiaomi_orig_replay_host.cpp names each as a model):
//  - raw GLINK frames (the UCSI connector status bytes other than the RDO; the per-command notification timing is taken
//    from the 7-8 ms spacing of the buck-contract lines);
//  - the firmware's answer to a fixed 9 V request from this state: no run has ever sent one.
#ifndef PIANO_XIAOMI_ORIG_PAD1_20261213_H
#define PIANO_XIAOMI_ORIG_PAD1_20261213_H
#include <stdint.h>

namespace xiaomi_orig_20261213 {

// "ucsi: PD contract from the firmware's source list: object 1, fixed 5000 mV 3000 mA (source 3000 mA), RDO 0x1304b12c"
constexpr uint32_t kRdoFixed5 = 0x1304b12cu;
// "buck-contract: ... rdo=0x7301f441 ... error=6 fresh PD status/invalid RDO ... obj=7 unmapped=1 mca_pdos=4": the firmware's own
// request after MiPPS (object position 7; as a PPS request 5000 mV 3250 mA). Position 7 indexes neither firmware list below.
constexpr uint32_t kRdoAfterMipps = 0x7301f441u;

// "ucsi: firmware source list offered (2 objects): 5000-5000 mV 3000 mA, 9000-9000 mV 3000 mA" (the list at the attach)
constexpr uint32_t kListAttach[2][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}};
// "mca: the source's PDOs (4, unusable slots 0): #1 3.6-10 V 5000 mA, #2 3.6-11 V 5000 mA, #3 5.0-5 V 3000 mA, #4 9.0-9 V 3000 mA"
constexpr uint32_t kListVerified[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};

// The firmware's source type (0x2000c): unknown at the attach, "PD (10)" with the first list, "PD PPS (11)" with the second.
// PD (verified) (12) was never reported, in this capture or any earlier one.
constexpr int32_t kTypeAttach = 0, kTypePd = 10, kTypeVerified = 11;

// The timeline.
constexpr uint64_t kPdMs = 1253;          // type PD, the 2-object list, the fixed 5 V contract (16:49:14.417-.425)
constexpr uint64_t kMippsStartMs = 1269;  // "MiPPS: authentication started" (16:49:14.433)
constexpr uint64_t kRenegMs = 24436;      // MCA notifications 0 and 2, then "no PD contract ... error 7" (16:49:37.600-38.192)
constexpr uint64_t kMippsDoneMs = 29298;  // "MiPPS: verified (adapter 0xa661)" (16:49:42.462)
constexpr uint64_t kListVerifiedMs = 30325;   // the 4-object list and type PD PPS (16:49:43.489-.498)

// The bus as the firmware reported it: at the attach, with 397 mA drawn (the input limit at 100 mA), with 2734 mA drawn (3000 mA).
constexpr uint32_t kBusAttachMv = 5068, kBusLightMv = 5103, kBusLightMa = 397, kBusLoadedMv = 4628, kBusLoadedMa = 2734;

// The packs and the firmware's battery reading at the plug: 44 %, 3786 mV, the gauges 44.6 C, 0x202a 42 C.
constexpr int kSocPct = 44, kPackMv = 3786, kGaugeDeciC = 446, kTbatC = 42;

// What the tablet did (the defects): 43 ladder lines alternating between input limit 500 and 100 mA in the 24 s of the MiPPS
// exchange, the firmware's input limit at 100 mA for 30 s, and no voltage request in the whole capture.
constexpr unsigned kCapturedLadderFlips = 43;

// ---- The second capture, 2026-12-13 18:27-18:40 (the same tablet and charger, the first build that asks for fixed 9 V).
// "mca: write PD fixed request (0x21018) = 9000: ok (0)" at 18:28:17.357, "policy: the bus is at 8949 mV: 9 V on" 17 ms later
// with 391 mA drawn. The request the observer read stayed 0x7301f441 (generation 9) until 18:28:21.393; then
// "buck-contract: gen=10 ... rdo=0 ... error=7 status unknown/stale" (a connector change, bus 8936 mV) and, 32 ms later,
// "ucsi: PD contract from the firmware's source list: object 2, fixed 9000 mV 1600 mA (source 3000 mA), RDO 0x230280a0".
constexpr uint32_t kRdoFixed9 = 0x230280a0u;
constexpr uint32_t kNineOnMv = 8949, kNineOnMa = 391, kNineRenegMv = 8936;
constexpr uint64_t kNineRenegAfterMs = 4028;   // from the request's answer to the connector change (17.357 -> 21.385)
// After "mca: write PD fixed request (0x21018) = 5000: ok (0)" (18:28:21.723) the bus read 5106 mV 16 ms later, the request
// read stayed the 9 V one until 18:28:26.390 ("no PD contract ... generation 11"), then
// "PD contract ... object 1, fixed 5000 mV 1600 mA (source 3000 mA), RDO 0x130280a0, generation 11".
constexpr uint32_t kRdoBackAt5 = 0x130280a0u;
constexpr uint64_t kFiveRenegAfterMs = 4667;
// What the tablet did (the defects of that build): "policy: 9 V not reached, lost or refused: 5 V until the source is detached"
// 28 ms before the fixed 9 V contract was read; afterwards 219 "DCP/QC" and 262 "PD" policy lines in turn (every status poll of
// the observer, 8-9 ms apart), the charge current written 3000 and 1500 mA in turn.
constexpr unsigned kCapturedClassFlips = 219 + 262;

// ---- The third capture, 2026-12-13 20:52-20:56 (the same tablet and charger; the first build whose 9 V session holds).
// 9 V in force from 20:52:50.918, the fixed contract 0x230280a0 read at 20:52:55.302, the input limit 1600 mA from 20:53:05,
// "charging: in 1081 mA at 8874 mV (9.5 W), battery +414 mA" at 20:53:24. The observer's status poll every 5 s: eight
// "buck-contract" lines 7-8 ms apart, "status unknown/stale ... inflight=17" and "validated ... inflight=0" in turn (a
// notification per command, its CCI read), the power source line "adapter Rp" and "adapter PD contract" in turn with them.
// 20:53:35.728, in the decision of such a notification:
// "buck-fast: seq=2034 path=PD 5 V ... fallback=2", "buck-safety: seq=2034 valid=0x17 cp=0x2 lpd=0 dtpt=0",
// "ladder: 5 V (object 255, contract object 0, MiPPS pending 0)"; the sample before and the one 9 ms later read valid=0x1f
// (103 samples 0x1f and this one 0x17 between 20:20 and 20:56; no buck-pack and no buck-reobserve line: the byte was not read).
// Bit 3 is pack B's ISC byte (GaugeAlerts::readPack, 2u << 2).
constexpr uint32_t kSafetyValidMissed = 0x17u;
// The way back: the bus at 5059 mV 335 ms later, "no PD contract ... generation 27" and the 5 V request 0x130280a0 at
// 20:53:40.728-.761, the poll at 20:53:45.733-.799 planning "PD ... 500 mA (row)" and "DCP/QC ... 1500 mA (Rp, 3000 mA
// advertised)" in turn (three times each, "ladder: 5 V" / "ladder: 5 V ready" with them, five input-limit writes),
// 9 V asked at 20:53:45.854 and in force at 20:53:50.836; the input limit back at 1600 mA at 20:54:05.058 (29 s after the miss).
constexpr unsigned kCapturedWayBackClassFlips = 6;

}  // namespace xiaomi_orig_20261213
#endif
