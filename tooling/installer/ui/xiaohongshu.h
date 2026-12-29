/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang
 * Derived from docs/media/follow-xiaohongshu.png. Bit x of row y is set
 * for a black module at pixel (48 + 9*x, 48 + 9*y). The UI adds the quiet zone. */
static const uint32_t xhs_rows[] = {
    0x1fc5307f, 0x1040ee41, 0x175b2a5d, 0x175cfe5d, 0x17517a5d, 0x104c7141,
    0x1fd5557f, 0x001e5000, 0x00a89f69, 0x1264c41b, 0x0fed0a45, 0x0f6cdab2,
    0x1a79197a, 0x043a8092, 0x1d93956c, 0x0b576433, 0x0a10f3d6, 0x10f48206,
    0x1aa126d5, 0x18b62dbc, 0x05fb54c1, 0x1d1bbb00, 0x0953787f, 0x0d153141,
    0x13f7c25d, 0x0d5e795d, 0x1119625d, 0x08bbea41, 0x0a70f97f,
};
