# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/tablet.py (REGIONS, recipe) and
# tools/build-support/desktop.py (save_private). Changed: a file of its own, this repository's default account.
"""The settings of the macOS an installation makes: the region and the local account typed on the tablet, as the recipe that
tooling/userland/account-setup/account_seed.py reads. It holds the password, so it is a private file in memory, gone with the assembly."""
import json
import os

# Language, locale and time zone of each region the installer offers.
REGIONS = {
    'zh_CN': ('zh-Hans', 'zh_CN', 'Asia/Shanghai'),
    'zh_TW': ('zh-Hant', 'zh_TW', 'Asia/Taipei'),
    'en_US': ('en', 'en_US', 'America/New_York'),
    'en_GB': ('en', 'en_GB', 'Europe/London'),
    'ja_JP': ('ja', 'ja_JP', 'Asia/Tokyo'),
    'ko_KR': ('ko', 'ko_KR', 'Asia/Seoul'),
}
# The account of an installation where nobody typed one, which the interface shows: its owner changes the password in macOS.
DEFAULT_USER, DEFAULT_PASSWORD = 'piano', 'piano'


def recipe(region, user=DEFAULT_USER, password=DEFAULT_PASSWORD):
    """The recipe for REGION and the account, the default one unless given."""
    language, locale, zone = REGIONS[region]
    return (f'[settings]\nuser = {json.dumps(user)}\npassword = {json.dumps(password, ensure_ascii=False)}\n'
            'auto_login = true\nskip_setup = true\n'
            f'language = "{language}"\nlocale = "{locale}"\ntime_zone = "{zone}"\n')


def save_private(path, text):
    with open(path, 'x', opener=lambda name, flags: os.open(name, flags, 0o600)) as stream:
        stream.write(text)
