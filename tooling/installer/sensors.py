# SPDX-License-Identifier: GPL-2.0-only
# The hw_platform and platform_subtype names and the formats of the soc0 attributes follow
# Qualcomm's Android socinfo driver: The Linux Foundation, Linaro Ltd. and Qualcomm Innovation Center.
# Origin: https://github.com/MiCode/Xiaomi_Kernel_OpenSource
# 45fb9bd6ae5ba2942fc1d53e4b6b46ef76992f71, drivers/soc/qcom/socinfo.c (tables and show functions).
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tools/installer/sensors.py.
# Changed: the stock configuration comes from the tablet's own Android partitions (stock_firmware.py), and this repository's generator.
"""This tablet's sensor pack: its persist registry and SoC identity with the stock configuration of its Android."""
import re
import shutil
import subprocess
import sys
import tarfile

from board import REPO

GENERATOR = REPO / 'package/PianoSensors/tools/make-sensor-pack.py'
OUT = REPO / 'out/sensors'   # the generator writes a unit's calibration only below the repository's ignored out/
PACK = 'EFI/UniXNU/piano-sensors.pack'
PERSIST = 'mnt/vendor/persist/'   # where Android mounts the persist partition
CONFIGURATION = ('vendor', 'odm')

HW_PLATFORM = {0: 'Unknown', 1: 'Surf', 2: 'FFA', 3: 'Fluid', 4: 'SVLTE_FFA', 5: 'SLVTE_SURF',
               7: 'MDM_MTP_NO_DISPLAY', 8: 'MTP', 9: 'Liquid', 10: 'Dragon', 11: 'QRD', 13: 'HRD', 14: 'DTV',
               21: 'RCM', 23: 'STP', 24: 'SBC', 25: 'ADP', 31: 'HDK', 33: 'ATP', 34: 'IDP', 36: 'WDP', 40: 'CRD'}
QRD = 11
QRD_SUBTYPE = {0: 'QRD', 1: 'SKUAA', 2: 'SKUF', 3: 'SKUAB', 5: 'SKUG'}
SUBTYPE = {0: 'Unknown', 1: 'charm', 2: 'strange', 3: 'strange_2a'}


def need(condition, message):
    if not condition:
        raise ValueError(message)


def soc0(text):
    """The Android /sys/devices/soc0 attributes from the mainline soc0 device and its qcom_socinfo debugfs
    fields, which read the same SMEM socinfo words."""
    values = dict(re.findall(r'^(?:SOC0|SOCINFO) (\w+) (\S+)$', text, re.M))
    need(all(k in values for k in ('soc_id', 'revision', 'hardware_platform', 'hardware_platform_subtype',
                                   'platform_version')), 'The RAM installer reported no SoC identity')
    platform, subtype = int(values['hardware_platform']), int(values['hardware_platform_subtype'])
    need(platform in HW_PLATFORM, f'Unknown hardware platform {platform}')
    if platform == QRD:
        name = 'INVALID' if subtype > max(QRD_SUBTYPE) else QRD_SUBTYPE.get(subtype)
    else:
        name = 'Invalid' if subtype > max(SUBTYPE) else SUBTYPE[subtype]
    need(name is not None, f'Unknown platform subtype {subtype}')
    text = dict(hw_platform=HW_PLATFORM[platform], platform_subtype=name, platform_subtype_id=str(subtype),
                platform_version=str(int(values['platform_version'])), soc_id=values['soc_id'],
                revision=values['revision'])
    return ''.join(f'{key}={value}\n' for key, value in text.items())


def rename(source, target, prefix):
    """The archive SOURCE as TARGET with PREFIX before each name: the generator goes by the DSP's paths."""
    with tarfile.open(source) as old, tarfile.open(target, 'w') as new:
        for member in old:
            data = old.extractfile(member) if member.isfile() else None
            member.name = prefix + member.name.removeprefix('./')
            new.addfile(member, data)


def build(text, stage, reader):
    """The pack from the environment's report TEXT, STAGE/persist.tar, and the configuration in the Android partitions of READER
    (stock_firmware.Stock)."""
    (stage / 'soc0.txt').write_text(soc0(text))
    rename(stage / 'persist.tar', stage / 'persist-sensors.tar', PERSIST)
    for name in CONFIGURATION:
        folder = reader.root(f'{name}_a') / 'etc/sensors'
        need(folder.is_dir(), f'Android\'s {name}_a has no sensor configuration')
        with tarfile.open(stage / f'{name}-etc-sensors.tar', 'w') as archive:
            archive.add(folder, f'{name}/etc/sensors')
    pack = OUT / 'piano-sensors.pack'
    try:
        result = subprocess.run([sys.executable, '-I', GENERATOR, '--dump', stage, '--out', pack], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True)
        need(result.returncode == 0, 'Sensor pack: ' + result.stdout.strip())
        print(result.stdout.strip(), flush=True)
        shutil.copyfile(pack, stage / 'piano-sensors.pack')
    finally:
        shutil.rmtree(OUT, ignore_errors=True)
    return stage / 'piano-sensors.pack'
