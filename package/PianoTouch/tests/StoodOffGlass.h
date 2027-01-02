// SPDX-License-Identifier: BSD-2-Clause-Patent
// What a glass that stood off its reference looked like (W-656): recorded on 2027-01-03 on a BOE panel that took no touch for 4.5 minutes, out
// of machdep.piano_touch_trace, after the line medians: the nodes no finger was near, the median of up to 32 frames (half of them kept
// within 10, all within 21). Rows 23..39, columns 12..37; kUnseen where the recording has nothing. In the same minutes the whole glass
// was 228 to 277 high after the medians and 147 to 196 deep before them, with two contacts in one place of 17 nodes.
#ifndef PIANO_TOUCH_STOOD_OFF_GLASS_H
#define PIANO_TOUCH_STOOD_OFF_GLASS_H
#include <cstdint>

constexpr int kStoodOffRow = 23, kStoodOffColumn = 12, kStoodOffRows = 17, kStoodOffColumns = 26;
constexpr int16_t kUnseen = 999;
constexpr int16_t kStoodOff[kStoodOffRows][kStoodOffColumns] = {
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 102, 187, 93, -41, -53, -36, -10, -25, -47, kUnseen, kUnseen},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 63, 192, 253, 123, -27, -53, -69, -26, -60, kUnseen, kUnseen},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 49, 45, 37, 214, 30, -12, -10, 30, 0, kUnseen, kUnseen},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, -10, -59, 66, 19, 58, 4, -29, -33, -48, -59, -89},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 90, -24, -4, -6, 116, 6, 33, -59, -56, -42, -65},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 6, -9, -70, 19, 22, 45, 5, -76, -34, -6, -43},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 22, 9, -69, 29, -2, 80, 94, 3, 15, -35, -32},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, -13, 32, 14, -49, 16, 19, 121, 64, -12, 14, -95},
    {kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, kUnseen, 0, -50, -67, -51, -60, -7, -71, 0, 47, 0, -21},
    {-63, 8, 8, 10, 4, -11, 33, 13, -23, 29, -22, -82, 2, -22, -63, 17, 20, 17, -53, 10, 20, 2, 0, 40, -51, -81},
    {12, 13, 7, 8, 8, -6, 36, 28, 19, 0, -21, -6, -13, -75, -36, -50, 30, -66, 11, 86, 77, -1, 32, -30, -1, -63},
    {9, 7, 7, 10, -2, -9, -31, 41, 34, 25, 22, 10, -42, 35, -26, -44, 23, 15, -33, -37, 3, -14, -8, 11, -71, -41},
    {1, 3, 8, 9, -5, -17, 42, 41, 38, 45, -22, -30, 40, 37, 39, -54, -20, 38, -21, 78, -15, kUnseen, -24, kUnseen, kUnseen, kUnseen},
    {-76, 3, 3, -1, 60, -29, 32, -30, 42, -22, -3, -25, 31, -9, 71, -43, 21, -4, 13, -26, 15, kUnseen, -4, kUnseen, kUnseen, kUnseen},
    {-2, 4, -8, 7, -20, 14, -1, 32, 46, 51, 63, 12, -26, 72, 57, 38, -54, 0, -7, -5, -6, kUnseen, 3, kUnseen, kUnseen, kUnseen},
    {-5, -1, -5, -8, -28, 38, -41, -11, 44, -19, 46, 98, -6, 25, -36, 1, 12, -48, 52, 31, -27, kUnseen, 11, kUnseen, kUnseen, kUnseen},
    {-9, -3, -10, -8, 35, -39, -78, 54, 31, -11, 41, 29, 38, 52, 45, -6, -21, -16, 68, -25, 26, kUnseen, 56, kUnseen, kUnseen, kUnseen},
};

#endif
