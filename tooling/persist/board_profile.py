#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos, boards/erhai/board.toml and
# tools/build-support/wifi.py. See NOTICE-full-chip-1227.md.
"""Piano stock layout and local WCN7860 members. No files are taken from a unit profile.

The Android prefix identifies the layout. Project IDs can overlap across layouts.
The radio reads its own modem partition, so a replacement names the physical
member there. Only a sourced second-foundry mapping can supply 'second'.
"""
# package/PianoA830/board/PianoGpuInputs.h and docs/drivers/gpu.md §2.
# These are the low 16 bits. Never infer the upper bits or a revision from them.
SOC_IDS = (618, 639)

# common.LUN0_FIRST_UNPROTECTED and layout_pad2.SUPER_LAST, in 4 KiB LBAs.
# No project IDs are known for Piano. Both measured storage layouts share this prefix.
VARIANTS = [
    dict(name='piano', products=['piano', 'Xiaomi Pad 8 Pro'], super_last_lba=3632127),
]

# package/PianoWifi/WifiHw.h, docs/drivers/wifi.md and firmware/known-sets/os4.0.5.json.
# AMSS is loaded separately by MHI and cannot be replaced by a WLFW member.
WIFI = dict(board='bd_p81.elf', regdb='regdb_xiaomi.bin', phy='phy_ucode20.elf',
            aux='aux_ucode20.elf', qdss='qdss_trace_config_v2.cfg')


def identify(userdata_first):
    return next((v for v in VARIANTS if v['super_last_lba'] + 1 == userdata_first), None)


def firmware(variant):
    """Named stock members, with this layout's replacements only."""
    files = {role: {'name': name} for role, name in WIFI.items()}
    for role, own in variant.get('wifi_firmware', {}).items():
        if role not in files:
            raise ValueError(f'{role}: not a WLFW member')
        files[role] = own
    if variant.get('second'):
        second = variant['second']
        files['second'] = {'name': second} if isinstance(second, str) else second
    return files


def _word(value):
    try:
        n = int(value, 0) if isinstance(value, str) else value
        if type(n) is int and 0 <= n <= 0xffffffff:
            return n
    except ValueError:
        pass
    return None


def soc_pairs(rows):
    """The root qcom,msm-id pairs, retaining revision, flags and order."""
    pairs = []
    for row in rows if isinstance(rows, (list, tuple)) else ():
        if isinstance(row, (list, tuple)) and len(row) >= 2:
            pair = [_word(row[0]), _word(row[1])]
            if None not in pair and pair not in pairs:
                pairs.append(pair)
    return pairs


def resolve(userdata_first, board=None, product=None):
    """Resolve resources, never installation eligibility. Ignore unknown optional fields."""
    variant = identify(userdata_first)
    facts = board if isinstance(board, dict) else {}
    soc = _word(facts.get('soc_id'))
    rows = soc_pairs(facts.get('socs'))
    compatible = [pair for pair in rows if pair[0] & 0xffff in SOC_IDS]
    projects = facts.get('project_ids')
    projects = [p for p in projects if isinstance(p, str) and p] if isinstance(projects, list) else []
    product = product or facts.get('product')
    product = product if isinstance(product, str) else None
    candidates = [word & 0xffff for word, _ in compatible] if rows else SOC_IDS
    matches = (variant and (not product or product in variant['products'])
               and (not projects or not variant.get('project_ids') or set(projects).intersection(variant['project_ids']))
               and candidates and (soc is None or (soc & 0xffff) in candidates))
    return dict(name=variant['name'] if variant else None, product=product, project_ids=projects,
                soc_id=soc, socs=rows, compatible_socs=compatible,
                wifi={key: member['name'] for key, member in firmware(variant).items()} if matches else {})
