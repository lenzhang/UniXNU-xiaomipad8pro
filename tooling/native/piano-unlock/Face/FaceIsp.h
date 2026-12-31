// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C"
#endif
// WIDTH / 2 x HEIGHT / 2 BGRA pixels into BGRA. 0 when the picture does not fit BYTES. One thread at a time.
int pianoFaceRaw(const uint8_t *raw, size_t bytes, uint32_t width, uint32_t height, uint32_t stride, uint32_t bayer, float gain,
                 uint8_t *bgra);
