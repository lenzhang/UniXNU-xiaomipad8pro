// SPDX-License-Identifier: GPL-2.0-or-later
// Darwin's interface media words, for the drivers' host tests. test-linux.py compares them with the Mac's.
#pragma once
#define IFM_NMASK 0x000000e0
#define IFM_ETHER 0x00000020
#define IFM_IEEE80211 0x00000080
#define IFM_AUTO 0
#define IFM_FDX 0x00100000
