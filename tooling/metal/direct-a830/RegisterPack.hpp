/* SPDX-License-Identifier: MIT */
#pragma once

#include "util/macros.h"
#include "fd6_hw.h"
#include "freedreno_pm4.h"
#include "freedreno_dev_info.h"

struct fd_reg_pair {
    uint32_t reg;
    uint64_t value;
    bool is_address;
};

#define TU_CS_H // Select the raw-address fields used by Turnip.
#include "a6xx-pack.xml.h"
#undef TU_CS_H
