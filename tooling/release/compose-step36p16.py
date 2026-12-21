#!/usr/bin/env python3
"""Seal successor ESPs with Step 3.6.15 recovery pairs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import types
import zlib

REPO = Path(__file__).resolve().parents[2]
for name in ('persist', 'adt', 'bootmenu'):
    sys.path.insert(0, str(REPO / 'tooling' / name))
import boot_args
import common
import firmware
import nvram_path_b
from picker_assets import sprite_flags
from payload_update import Fat32Image

ROOT = 'EFI/UniXNU/Payloads/k273/kernel.macho'
SEED = 'EFI/UniXNU/Payloads/k273/scratch-data.img'
MENU = 'EFI/UniXNU/unixnu.toml'
# Each unit's expected seed identity. The unit serials (the ledger folder names under --ledger-root) are private: they come
# from the environment or ~/.config/piano/env (PIANO_PAD1_SERIAL, PIANO_PAD2_SERIAL), never from this file.
PADS = {
    'pad1': '73b18bb3c886a6026d0c723f05b790fdb2fe011c38b6aee570f1e095a7309c72',
    'pad2': 'ffef4e6e5be4a5f7113bca89fca0c690e4e2a38e902b51e7663b74e9f444a9c0',
}


def unit_serial(pad):
    """The unit's serial from PIANO_<PAD>_SERIAL (environment first, then ~/.config/piano/env). Missing is fatal."""
    key = f'PIANO_{pad.upper()}_SERIAL'
    value = os.environ.get(key, '')
    env = Path.home() / '.config/piano/env'
    if not value and env.is_file():
        for line in env.read_text().splitlines():
            m = re.fullmatch(rf'\s*(?:export\s+)?{key}=["\']?([^"\'\s#]*)["\']?\s*(?:#.*)?', line)
            if m:
                value = m[1]
    if not re.fullmatch(r'[0-9A-Za-z]{4,32}', value or ''):
        raise SystemExit(f'{key} is not set (environment or ~/.config/piano/env): the ledger folder of {pad} is named by it')
    return value
PREDECESSOR_STAGE_SUMS = {
    '15': 'ddffb0e189ffc3f18673cb22081b3db2e5f52d6a161bc0d61155d0898b32551b',
    '18': 'b9c4b09f4833fe8b43d58cfaa73b3d38f303dc3c63e6891b29e33cd85b1cec74',
    '19': '226ff3cd101bd33e4a38305630fe7575c95eaa61677870371b727c321c66d40d',
    '20': '156f39e4acbc398919eef3ec9f6384280ea927089079361a2b6c7a0f87331a65',
    '21': '580201c82e6d084964b6410d9d74bf8edc1eeea22cc1ae579dce475d0f316b7f',
    '22': '14614bcb7f89bfa23ee651972819d5083bc8e42987e374aeed03f5d90981b35a',
    '23': '826b6b0a7504fc139b84f33d8fec8a494795b602e2235bd84b92f64ea47d7618',
    '25': 'b957c7956518affef6cf9649a050aeac4ed377d5ad514f8dbe3c23774fe14c2f',
    '26': '328f636ba411848bdefa3913008dea50442e719fc2a3404f7a1ea6a098c90b58',
    '27': '7fed3d33628efc15cb12dd7272987587fdae3a71b1e54428c8f6deef831539f8',
    '28': '7fed3d33628efc15cb12dd7272987587fdae3a71b1e54428c8f6deef831539f8',   # S36p28b carried S36p27's stage
    '29': 'f341775f8316967a958251c4e45fee5d513ac270a1296f9ff9ea344e1a04674c',   # S36p29 (pad2 installed)
    '30': '9cb523865af4712424520b83bb6ccfb5a96dc764483eec785737334262a49e5d',   # S36p30 (pad2 installed)
    '31': 'ac8e04c7ade0eeef6e48fbd2db795ff2c7f17654999d99fa3df746cc64662571',   # S36p31 (pad2 installed)
    '32': 'ac8e04c7ade0eeef6e48fbd2db795ff2c7f17654999d99fa3df746cc64662571',   # S36p32 (pad2 installed; userland = S36p31's)
    '33': '94d207018bb8964c183a9fd9bbfed0b9f941f65a0827951dccb6653d421ab9cc',   # S36p33 (pad2 installed)
    '34': '94ba7a084c05f5def37a545d49e4aed14ca9eddcd57329ca46b5f4d3cb35c9ac',   # S36p34 (pad1 and pad2 installed)
    '35': 'ea2e4ce8a2267befdd38151d9027747cf37c2ec3567c29939c72e4663d001f12',   # S36p35 (pad1 and pad2)
    '36': 'ea2e4ce8a2267befdd38151d9027747cf37c2ec3567c29939c72e4663d001f12',   # S36p36 (pad1 and pad2; userland = S36p35's)
    '37': '646851086eefca24690ef6955a179a0000030abee415ad3a905d7d4508149968',   # S36p37 (pad1 installed, producer 5bf1e1d04)
    '38': '93ae5567694d0420f0e44d592b2a142d80627653f52f76521e44a2eba04b08f5',   # S36p38 (pad1 installed)
    '39': 'a80407254ccaed0adf65ccbad11083b03b533f2e5cdd30160aade0d778109dbd',   # S36p39 (pad1 installed, producer 5cf181e12)
    '40': '19b1a5b3942bb5c9cbda8b92fbe046da22ec5fccd014ece11fd3d0e2984ad63f',   # S36p40 (pad1, producer eed0a4859)
    '41': 'a24cc1e79dbf41d72623ab5dbc5bfb96dfaa4071501d039fbd95009ebe1b2f8c',   # S36p41 (pad1 and pad2, producer c9f8d9a24)
    '42': 'b3f6049ff65e68bef94d9361e83c8f10c09f1b2a95e7000bb5d16e65d23d6e40',   # S36p42 (pad1 installed, producer 7377fd57f)
    '43': '919b373c9a70f28a8ec1bb6972c905f4986c584eb25aff8cf25e89f3120242eb',   # S36p43 (pad1 installed, producer 10d53dabf)
    '44': '221603fe4006a6a90a5705c04222b65ff9fe99efcad7fad5de7ea7fe364b27b1',   # S36p44 (pad1 installed, producer c302790e6)
    '45': '7eeb5af39bafc998c9bae3b474b307cc6456a96fad57935c303d327864e89b67',   # S36p45 (pad2 installed, producer 19e38dead)
    '46': 'ca8a539d2fbf6e197b64173abc9c95622ece5d11e5c737b84d9eecbb6f370fe5',   # S36p46 (pad2 installed, producer 07f359d7b)
    '48': 'b81f815a0dc36c905fa890cdbcda3bfae87474f05c592947d85c0f97eba371d8',   # S36p48 (pad2 installed, producer 65f8a5b33)
    '49': '4c471e6ae51925e04f09d798449b868365c3137db20378a7db7f290225d2a1f6',   # S36p49 (pad1 installed, producer 3d80e6f25)
    '50': '4a964131dbeda131fc0432d3212ab205082cbfd59b6acd99e2d89f9c4f7a5fea',   # S36p50 (pad2 installed, producer aed42e4e3)
    '51': '9dd65c894bf0f52808cab61a490a6fb06f5c92fa66365d28887aa6357aa91dc2',   # S36p51 (pad1 installed, producer a405a61d0)
    '52': '51e51f0ec1f212d3e9a350fa54ef92c6669640173ba165c52547612c1dc7ea1e',   # S36p52 (pad2 installed, producer 2db53465a)
    '54': '0b1c113a7acac9efb5c9199eb53620805aea15ad832986c1c9181e97ccbd00b6',   # S36p54 (pad2 installed, RC1, producer ae4d62217)
    '55': 'ace15bcdd063cba66208ad58b277b0d485cb99ca2feb85927aba1f2e31befd7a',   # S36p55 (pad1 installed, RC1b candidate, producer cc3ebb687)
    '57': 'df0bd8b571a9090ec6766e4bc1552e98fa8a24a0998e265e228ef2672d993922',   # S36p57 (pad1 installed, RC1b final, producer ebd5b2fb2)
    '59': '0bb190ea27db29000c5932d23d65c36e09c44426116be033c50a3241ef40c356',   # S36p59 (pad1 installed, display batch 1, producer 90536ecbc)
    '61': 'd29dfea35a6c33f9f56536eb17c9157d4e8cf496d64b65948d25101fa2d35435',   # S36p61 (pad1 installed, display batch 1g, producer 992a332fe)
    '62': '5d772192b36c548b62eeef6f8e19d3be73893a1ed649a71d4df33fe0ac88518f',   # S36p62 (pad1 installed, display batch 1h, producer 4f6b8f6dc)
    '63': 'f93153b744b1bb01f3313fb53e5a312b3740e41a6771a2be1de0f29df7d8b089',   # S36p63 (pad1 installed, display batch 1i, producer 5d05d411e)
    '64': '560df46149c296488578e3093e666a98ca5a7096fcd1d90da51f3aea2b5e774f',   # S36p64 (pad1 installed, display batch 1k, producer 2869da8ed)
    '65': '560df46149c296488578e3093e666a98ca5a7096fcd1d90da51f3aea2b5e774f',   # S36p65 (pad1 installed, cursor-swap KC aebedae00, userland of 2869da8ed)
    '66': 'a51f6420eed04afd3dd1c3b623bd7d35d7a6bb418b26a43118a5a46dbef1ed77',   # S36p66 (pad1 installed, display batch 1m 7cae3c0b3, S36p65 KC reused)
    '67': '624e5cb130a10969cfa5f91b4f75113b972c8cf87da1bc8a201ddf813459a6a0',   # S36p67 (pad1 installed, display batch 1n a6195c901, S36p65 KC reused)
    '68': 'f992d8c9327e22d898773d7c66aef06bad33d1e6b7654dd10b403c3a0593d0c1',   # S36p68 (pad1 installed, display batch 1o a616a01a7, S36p65 KC reused)
    '69': '915c8753a8cb2bcba8f4d891dfe7c4297b638b17c3de37009bce994dac24e19b',   # S36p69 (pad1 installed, display batch 1p cd56573f0, S36p65 KC reused)
    '70': 'dc963b0a7fff2d2833e9774b69e701f543499ad3c3bd82da625a7e7789bd71ff',   # S36p70 (pad1 installed, display batch 1q 235008e57, S36p65 KC reused)
    '71': '71d42126490be533932f3ae4d1fd323e286bfaf886a5b2aea50c8c06fd5f13c7',   # S36p71 (pad1 installed, display batch 1r 0e1142aaa, S36p65 KC reused)
    '72': '88b0d19015dcaf03fa7941779ef3027e4f74cf6481d5d8c067a55580076e840a',   # S36p72 (pad1 installed, display batch 1s 5acc0c856, S36p65 KC reused)
    '73': '1a8966c9ffc8b982524e7cd52ec48adcab2226b08703df1932d48007b19b0b5a',   # S36p73 (pad1 installed, display batch 1t 79450f014, S36p65 KC reused)
    '74': '4e80d68a9e3cf435225b2f8d3a40ad62c2453f11e6a4e7b1f6001ce5e9be3020',   # S36p74 (pad1 installed, display batch 1u 2eb87c987, S36p65 KC reused)
    '75': 'f8b6e4650bba9485f80de51658f70ecbcfbabb59a493ba2473b75cfde8f40b3e',   # S36p75 (pad1 installed, display batch 1v 5f3167593, S36p65 KC reused)
    '76': 'bc10b094e209320b4ff94b6d0665b3be689849dfdaadf9cb07ee2b568029a1b6',   # S36p76 (pad1 installed, display batch 1w 11c43bb08, S36p65 KC reused)
    '77': '5561c031e26f6680c161eef5f2c39ae9e4dc423ce83b5356454dbe2815f37abe',   # S36p77 (pad1 installed, package c44799140, S36p65 KC reused)
    '78': '72e43832c7d4f8f8ad8ee7d7c5c436a19b3176979789a29a69ecb953380add79',   # S36p78 (pad1 and pad2 installed, package 750ca84c0, own KC 934b2bf7)
    '79': '284c3743130df2b4e1ff9181e871ae419e268cd093b93c037cc964068335ef2e',   # S36p79 (pad1 and pad2 installed, package aabb30405, NPU KC 8b198f83)
    '80': '3f94213e96a4460f7e9a742f09faa4de022c44803c8a148188471909b6b3724c',   # S36p80 (pad1 and pad2 installed, package 533aca4f4, KC f227cfd7)
    '81': '4fb7c29fc65e0fd8103dee715c6b43f412d96158ec6226b8f6f389819bbaf676',   # S36p81 (pad1 and pad2 installed, package 14406a129, KC dcecaca9)
    '82': '0070eba0ddae2f50a7603ce4e5a39ceaeedae51c476c650baafd037a308fe944',   # S36p82 (pad1 and pad2 installed, package eed008dc9, KC 0e675931)
    '83': '4253fbb6520bb2f7d6fcd29a24a8ead1abded05abf0bac531a2f633b2598a911',   # S36p83 (pad1 and pad2 installed, package 1169b8bf6, KC ac1f05fc)
    '84': '156f175c0f402f319395103cdff4f54b1aa714107bf49d99b9e84ffa92ab5c4a',   # S36p84 (pad1 and pad2 installed, package 9eb3c6421, KC 597a03ff)
    '85': '156f175c0f402f319395103cdff4f54b1aa714107bf49d99b9e84ffa92ab5c4a',   # S36p85 (pad1 and pad2 installed, package 5a5e5bc91, KC cbaff8b3)
    '86': '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e',   # S36p86 (pad1 and pad2 installed, package 247be13f3, KC 41a58cc5)
    '87': '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e',   # S36p87 (pad1 and pad2 installed, package ab55630f6, KC ef252350)
    '88': '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e',   # S36p88 (pad1 and pad2 installed, package d07876b73, KC ef252350)
    '89': '44146fde23bebf95547d2d1877d1338b02aa43cffd448b9372e75ab16a5c5c1e',   # S36p89 (pad1 and pad2 installed, package 763e98e90, KC 051db86d)
    '90': '886a86b995cfae87f3f72763029b57fad99ec6d7995da2b3f8ba0d6bcdee817e',   # S36p90 (pad1 and pad2 installed, package a68310d6c, KC 051db86d)
    '91': '6c49068a2eb26b6712b5f7d3d4f1b23b96f87867b87190e3fefc728b93711904',   # S36p91 (pad1 and pad2 installed, package e4281c4bf, KC 051db86d)
}
# {(step, unit): live stage} where the two units installed different builds of one step and the unit's own differs from
# the table's. pad2's installed S36p37 is its last re-roll (ESP 1ac3bcab, kit manifest 2b4ffd1d): its userland is the one
# pad1 installed as S36p38, not pad1's S36p37 (producer 5bf1e1d04) that PREDECESSOR_STAGE_SUMS['37'] names.
UNIT_PREDECESSOR_STAGE_SUMS = {
    ('37', 'pad2'): '93ae5567694d0420f0e44d592b2a142d80627653f52f76521e44a2eba04b08f5',
    # pad2's S36p55 (kit of 12-17 over its installed S36p54, installed 12-19 on the way to Step 3.6.75): its stage carries
    # pad2's own rows, so it is not pad1's S36p55 stage that PREDECESSOR_STAGE_SUMS['55'] names.
    ('55', 'pad2'): '4a54ac3027e0d6f2edc5decebacdd3df8c87539a9be041b253b95508c0bcb04b',
}
# {release step: installed predecessor step}. A release admits the live stage and the ESP records of the step this
# names beside the Step 3.6.15 rollback pairs, through --step<N>. Step 3.6.24 was held at NO-GO and never installed, so
# Step 3.6.25 follows the installed Step 3.6.23 through the same --step23 as Step 3.6.24, not the step before it.
# Step 3.6.26 follows the installed Step 3.6.25 through --step25: both units run its Path B ESPs. Step 3.6.27 follows the
# installed Step 3.6.26 through --step26, Step 3.6.28 the installed Step 3.6.27 through --step27.
INSTALLED_PREDECESSOR = {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23, 26: 25, 27: 26, 28: 27, 29: 28, 30: 29, 31: 30, 32: 31, 33: 32, 34: 33, 35: 34, 36: 35, 37: 36, 38: 37, 39: 38, 40: 39, 41: 40, 42: 41, 43: 42, 44: 43, 45: 44, 46: 45, 47: 46, 48: 46, 49: 48, 50: 48, 51: 50, 52: 50, 53: 51, 54: 52, 55: 54, 56: 54, 57: 54, 58: 54, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 64, 66: 65, 67: 66, 68: 67, 69: 68, 70: 69, 71: 70, 72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76, 78: 77, 79: 78, 80: 79, 81: 80, 82: 81, 83: 82, 84: 83, 85: 84, 86: 85, 87: 86, 88: 87, 89: 88, 90: 89, 91: 90, 92: 91}
PREDECESSOR_TABLE = dict(INSTALLED_PREDECESSOR)   # as released, never overridden
# From Step 3.6.29 on a release can be built for a unit whose installed line is an earlier step than the table names
# (--predecessor-step N, with --stepN: pad2 runs Step 3.6.26 while pad1 runs Step 3.6.28b). The same content, the unit's own
# installed predecessor as the live stage the installer admits and as the recovery pair.
UNIT_PREDECESSOR_STEP = 29
# From Step 3.6.26 on the forward ESP also carries its own boot menu and ADT: the governed boot defaults (the static-if
# validation_disables=0x800 on the two macOS lines; piano-oryon-prime-pull=1, piano-cpufreq-schedutil=1 and
# piano-vm-mthp64k=<mode> in the ADT tail) and the unit's provisioned Path B NVRAM binding, re-staged from the ledger as
# the installed ADT carries it. The mTHP default is mode 1: on pad2 silicon it scored 7,000 Geekbench multi-core
# against 6,927 for mode 3.
FORWARD_BOOT_STEP = 26
FORWARD_ENTRIES = ('macos-27.3', 'macos-27.3-diag')
VALIDATION_DISABLES = 'validation_disables=0x800'
DISPLAY_ARG = 'piano-dpu-dyn-refresh=1'
MTHP_MODES = (0, 1, 3)
MTHP_DEFAULT = 1
# From Step 3.6.27 on:
# - the recovery pair is the installed predecessor (the --step<N> kit's ESP the ledger names, its live userland and the signed
#   boot_a the unit runs), not Step 3.6.15's;
# - a unit's Mac identity file (docs/identity.md section 10) can be placed in the forward ADT (--unit-identity PAD=FILE): the
#   properties make-piano-adt.py --unit-identity places (root serial-number and mlb-serial-number, /chosen
#   piano-unit-rom and, where the file has one, unique-chip-id), set on the carried ADT before the Path B handoff is staged. No value is printed or written to a record;
# - a release can name the units it is for (--pads) and register a candidate signed selector for a unit (--selector-v2
#   PAD=SIGNED_IMAGE): AVB-verified with the kit's key, footer-checked against the stock boot, paired with the forward ESP's
#   ADT and FD and Path B check; the installer writes it to boot_a only when asked (its --with-selector).
INSTALLED_ROLLBACK_STEP = 27
IDENTITY_STEP = 27
# From Step 3.6.28 on a unit's --selector-v2 image is the signed boot_a it runs (pad1 took it with Step 3.6.27's
# --with-selector): the forward boot_a and the rollback boot_a are that image, so the install leaves boot_a's bytes as they are.
SELECTOR_INSTALLED_STEP = 28
# From Step 3.6.28 on --cpuidle LEVEL sets the forward ADT's piano-cpuidle (ANALYSIS-cpu3-idle-hang-s36p28-1213.md: level 1's PSCI
# CPU_SUSPEND lost CPU 3 under Gunyah; 0 is WFI-only idle). The kit's tag then carries -ci<LEVEL>, so its ESP image never shares
# a name with an earlier ESP of the same KC.
CPUIDLE_STEP = 28
# From Step 3.6.36 on the forward ADT also carries piano-cpufreq-sweep=1 (kernel lane, 2026-12-15): it only arms the root-written
# cluster pins machdep.piano_cpufreq_sweep0/1 (0 = off, nothing pinned at boot), so one installed boot can A/B the Prime clock.
SWEEP_STEP = 36
SWEEP_ARGS = {'piano-cpufreq-sweep': '1'}
# Step 3.6.96 (s96, k27 0062 + 0186): bit 4 lets external power end a sleep; tooling/k273/m2-sleep-args.py renders the same mask.
WAKE_ARGS = {'piano-sleep-wake': '23'}


def with_wake(step, extra):
    """EXTRA plus the wake mask from Step 3.6.92 on."""
    return {**(extra or {}), **WAKE_ARGS} if step >= 92 else extra


IDENTITY_KEYS = (('', 'serial-number'), ('', 'mlb-serial-number'), ('chosen', 'piano-unit-rom'))
# From the loader step on (the first release whose units run the loader boot_a; its register script names the step here, in
# derive-step36p16-installers.py and in the tests) a kit carries the loader with its logo, and no option turns the logo off:
# - EFI/UniXNU/boot-logo.bin is on each forward ESP. --boot-logo PAD=FILE supplies a PBLG mask (the bundled installer
#   mask or a per-unit rendering from generate-boot-logo.js). Otherwise carry it forward from the installed ESP.
# - --firmware-volume DIR is the loader's FD build directory (tooling/firmware/build-fd.sh): the kit's fd-<release>.fd is that
#   firmware volume, the one inside the signed loader, so the FD pair and the Path B check run for the registered loader.
# - --selector-v2 names the signed loader of every unit of --pads, each verified with its own public key (--selector-key
#   PAD=PUBLIC.pem, else the kit's boot-signing.pub.pem). The recovery pair is that loader over the predecessor's plain ESP;
#   the boot_a the unit ran before is recorded as the deeper rollback (a failing boot_a is returned by the maintenance
#   session's own `rollback boot-a`, never by the kit's pair).
# - The ledger may name a logo ESP: an out-of-kit derivative of an admissible installed ESP plus that one file, as its build
#   record's boot_logo.base says (pad_install.py's and the 2026-12-17 writes' shape). It is admitted, and its logo is the one
#   carried forward.
BOOT_LOGO_STEP = 79
BOOT_LOGO_PATH = 'EFI/UniXNU/boot-logo.bin'
BOOT_LOGO_BYTES = 32 + 1024 * 1024
FD_NAME = 'piano-uefi-A-bundled.fd'
FD_STAMPS = ('ram-payload-first', 'ram-window', 'memory-plan')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def read(path):
    return json.loads(path.read_text())


def write(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')


def clone(source, dest):
    subprocess.run(['/bin/cp', '-c', source, dest], check=True)
    subprocess.run(['/usr/bin/cmp', '-s', source, dest], check=True)


def verify_boot(avbtool, android, pubkey, boot, unsigned, policy):
    with tempfile.TemporaryDirectory(dir=unsigned.parent, prefix='verify-avb.') as temp:
        image = Path(temp) / 'boot.img'
        clone(boot, image)
        subprocess.run([sys.executable, avbtool, 'verify_image', '--image', image,
                        '--key', pubkey], check=True)
    subprocess.run([sys.executable, '-I', REPO / 'tooling/switch/pack-selector.py',
                    '--check-signed', boot, android, '--unsigned', unsigned, *policy], check=True)


def archive_rollback(prior_live, local, pins, staging, selection=''):
    """The rollback archive: the predecessor's payload with this tree's installer, which knows both startup layouts. The supervised
    wrapper puts the files in place first and publishes the old stage last, so a cut on the way boots the new stage, whose
    installer completes the new layout again. SELECTION is the SHA-256 of the new stage's SHA256SUMS, the one this archive takes back."""
    local.mkdir(parents=True)
    for name in ('kernel.macho.trustcache', 'userland-update.tar'):
        clone(prior_live / name, local / name)
    shutil.copy2(REPO / 'tooling/userland/install.sh', local / 'install-rollback.sh')
    sys.path.insert(0, str(REPO / 'tooling/userland'))
    from stage import rollback_apply
    (local / 'apply-update.sh').write_text(rollback_apply(staging, digest(local / 'userland-update.tar'),
                                                          digest(local / 'install-rollback.sh'), selection))
    (local / 'apply-update.sh').chmod(0o755)
    pins['userland_rollback'] = {path.name: digest(path) for path in sorted(local.iterdir())}


def verify_startup_retirements(live, status):
    """Keep the exact retirement list bound through any live-archive repack."""
    expected = status.get('startup_retirements_sha256')
    if not expected and not status.get('retired_launchd'):
        return
    name = 'release-startup-retirements.tsv'
    try:
        data = (live / 'staging' / name).read_bytes()
        sums = (live / 'staging/SHA256SUMS').read_bytes()
        with tarfile.open(live / 'userland-update.tar') as archive:
            member = archive.getmember(f'userland/{name}')
            archived_sums = archive.getmember('userland/SHA256SUMS')
            if (member.isfile() and archived_sums.isfile() and sha(data) == expected
                    and f'{expected}  {name}'.encode() in sums.splitlines()
                    and archive.extractfile(member).read() == data
                    and archive.extractfile(archived_sums).read() == sums):
                return
    except (KeyError, FileNotFoundError):
        pass
    raise SystemExit(f'{live}: the archive or staging directory lost the pinned startup retirement list')


def rebuilt_kernel_pins(out, release):
    """Use the audited KC artifacts copied into this release directory."""
    pins = {}
    prov_path = out / 'kc-provenance.json'
    one_lane = prov_path.is_file() and read(prov_path).get('lane_mode') == 'one-lane'
    for lane, suffix in (('beta1', ''), ('26c60', '_26c60')):
        kc = out / f'KC-{release}-{lane}.bin'
        if lane == '26c60' and one_lane and not kc.is_file():
            continue
        kernel = out / f'K-{release}{"-26c60" if suffix else ""}.macho'
        audit = read(kc.with_name(kc.stem + '-audit.json'))
        assert audit['mh_fileset'] and audit['fileset_entries'] > 0
        pins[f'kc{suffix}_sha256'] = digest(kc)
        pins[f'kernel{suffix}'] = {'sha256': digest(kernel), 'uuid': audit['kernel_uuid']}
    return pins


def copy_audited_kernels(source, out, release, audited_step):
    provenance = read(source / 'kc-provenance.json')
    assert provenance['release'] == f'Step 3.6.{audited_step}'
    audited_release = f's36p{audited_step}'
    lanes = provenance['lanes']
    assert 'beta1' in lanes and set(lanes) <= {'beta1', '26c60'}, sorted(lanes)
    if provenance.get('lane_mode') != 'one-lane':
        assert set(lanes) == {'beta1', '26c60'}, f'two-lane kit missing a lane: {sorted(lanes)}'
    for lane, kernel_suffix in (('beta1', ''), ('26c60', '-26c60')):
        if lane not in lanes:
            continue
        record = lanes[lane]
        audit = record['audit']
        assert audit['result'] == 'PASS'
        for entry, filename in (
            (record['standalone_kernel'], f'K-{audited_release}{kernel_suffix}.macho'),
            (record['kc'], f'KC-{audited_release}-{lane}.bin'),
            (audit['fileset_report'], f'KC-{audited_release}-{lane}-audit.json'),
        ):
            original = source / filename
            assert entry['path'] == filename and digest(original) == entry['sha256'], original
            clone(original, out / filename.replace(audited_release, release))
    clone(source / 'kc-provenance.json', out / 'kc-provenance.json')


# From Step 3.6.23 on every firmware file the forward collection pins must be on the forward ESP: a pin the predecessor ESP
# lacks (Merge #141's private PianoAudio/mic-ns.bin) is added from --firmware-dir, checked against the pin; never silently left
# out, which would leave the kext's loader with PIANO_FW_NOT_FOUND on the installed boot.
ESP_FIRMWARE_STEP = 23


def esp_firmware_additions(kc_bytes, files, firmware_dir):
    """{ESP path: bytes} that the forward ESP (FILES: {path: bytes}) must gain for the pins in KC_BYTES. A pinned file the ESP
    holds with another size or SHA-256, or one that is missing with no checked copy in FIRMWARE_DIR (out/firmware's layout:
    DIR/<pin path>), is refused. No hash of a private pin is printed."""
    added = {}
    for pin in firmware.pins_in(kc_bytes):
        path = f'{firmware.ESP_DIR}/{pin["path"]}'
        private = ' (a private pin: no hash shown)' if pin['private'] else ''
        have = files.get(path)
        if have is not None:
            if len(have) != pin['size'] or sha(have) != pin['sha256']:
                raise SystemExit(f'{path}: the forward ESP holds another file than the collection pins{private}')
            continue
        if firmware_dir is None:
            raise SystemExit(f'the collection pins {path}, which the forward ESP lacks: pass --firmware-dir DIR '
                             f'with DIR/{pin["path"]}{private}')
        found, problems = firmware.staged([pin], firmware_dir)
        if problems:
            raise SystemExit(f'the collection pins {path}; in --firmware-dir: {problems[0][1]}{private}')
        added[path] = found[0][1]
    return added


def add_esp_files(image, added):
    """Write ADDED ({ESP path: bytes}, paths the image lacks) into IMAGE in place and refresh the FSInfo free count."""
    fat = Fat32Image(image)
    for path, data in sorted(added.items()):
        fat.scan()
        assert path.casefold() not in {k.casefold() for k in common.fat32_read(image)['files']}, path
        fat.replace_file(path, data)
    info_sector, backup_sector = struct.unpack_from('<HH', fat.data, 48)
    table = fat.data[fat.fat_off[0] + 8:fat.fat_off[0] + 4 * (fat.clusters + 2)]
    free = [index for index, (entry,) in enumerate(struct.iter_unpack('<I', table), 2) if not entry & 0x0fffffff]
    for sector in (info_sector, backup_sector + info_sector):
        offset = sector * fat.sector
        if fat.data[offset:offset + 4] == b'RRaA' and fat.data[offset + 484:offset + 488] == b'rrAa':
            struct.pack_into('<II', fat.data, offset + 488, len(free), free[0] if free else 0xffffffff)
    fat.flush()


def check_fat(image):
    check = subprocess.run(['/sbin/fsck_msdos', '-n', image], capture_output=True, text=True, check=True)
    assert 'MODIFIED' not in check.stdout + check.stderr
    return check.stdout.splitlines()


def boot_logo(data):
    """The record of DATA, the file generate-boot-logo.js writes (pad_install.py's boot_logo_result checks): path, sha256,
    bytes, width, height. Anything else is refused."""
    if not 32 <= len(data) <= BOOT_LOGO_BYTES:
        raise SystemExit(f'{BOOT_LOGO_PATH}: {len(data)} bytes, not a boot logo file (a 32-byte header and at most 1024x1024)')
    magic, version, width, height, fmt, stride, length, crc = struct.unpack_from('<4s7I', data)
    if (magic != b'PBLG' or version != 1 or fmt != 1 or not 0 < width <= 1024 or not 0 < height <= 1024
            or stride != width or length != width * height or length != len(data) - 32
            or crc != zlib.crc32(data[32:])):
        raise SystemExit(f'{BOOT_LOGO_PATH}: not a PBLG version 1 A8 bitmap, the output of tooling/persist/generate-boot-logo.js')
    return {'path': BOOT_LOGO_PATH, 'sha256': sha(data), 'bytes': len(data), 'width': width, 'height': height}


def logo_file(files):
    """(path, bytes) of the boot logo in FILES, an ESP's FAT table; (None, None) when the ESP has none."""
    return next(((path, data) for path, data in files.items() if path.casefold() == BOOT_LOGO_PATH.casefold()), (None, None))


def logo_derivative(record, ledger, admissible):
    """(base entry, logo sha256) when RECORD, the build record beside the ESP the ledger names, says that ESP is an
    admissible installed ESP plus EFI/UniXNU/boot-logo.bin (its boot_logo.base: the image and SHA-256 of the base, as the
    2026-12-17 writes name them, or only the SHA-256 as pad_install.py names it). None when RECORD is no logo ESP's. A logo
    ESP over an ESP this kit does not admit, or a record of other bytes, is refused."""
    entry = record.get('boot_logo')
    if not isinstance(entry, dict):
        return None
    base = entry.get('base') if isinstance(entry.get('base'), dict) else {}
    if not re.fullmatch(r'[0-9a-f]{64}', base.get('sha256') or '') or not re.fullmatch(r'[0-9a-f]{64}', entry.get('sha256') or ''):
        return None
    if record.get('sha256') != ledger['sha256'] or record.get('image') not in (ledger['image'], 'esp.img'):
        raise SystemExit(f"the ledger names {ledger['image']} {ledger['sha256'][:8]}, which its build record does not describe")
    found = [item for item in admissible if item['sha256'] == base['sha256'] and base.get('image', item['image']) == item['image']]
    if not found:
        raise SystemExit(f"the ledger names {ledger['image']}, a logo ESP over {base.get('image', 'the ESP ' + base['sha256'][:8])}, "
                         'which is not an installed ESP this kit admits: compose over the kit whose ESP it is')
    return found[0], entry['sha256']


def check_logo_derivative(image, ledger, record, base_image):
    """The logo's bytes when IMAGE (the ESP the ledger names) holds exactly the files of BASE_IMAGE plus the one boot logo its
    RECORD names, on the same FAT geometry; anything else is refused."""
    try:
        with_logo, base = common.fat32_read(image, expected_sha=ledger['sha256']), common.fat32_read(base_image)
    except ValueError as error:
        raise SystemExit(f'{image.name}: {error} (the ledger names it as {ledger["sha256"]})') from None
    files, base_files = with_logo.pop('files'), base.pop('files')
    path, data = logo_file(files)
    if with_logo.pop('problems') or base.pop('problems') or with_logo != base or path is None:
        raise SystemExit(f'{image.name} is not {base_image.name} plus {BOOT_LOGO_PATH} on the same FAT geometry')
    if {name: value for name, value in files.items() if name != path} != base_files:
        raise SystemExit(f'{image.name}: files other than {BOOT_LOGO_PATH} differ from {base_image.name}')
    if sha(data) != record['boot_logo']['sha256']:
        raise SystemExit(f'{image.name}: {path} is not the logo its build record names')
    return data


def firmware_volume(folder):
    """(FD path, record) of the firmware volume a kit ships when it is the loader's: FOLDER is tooling/firmware/build-fd.sh's
    output directory (FD_NAME and its three stamps, each naming the FD's SHA-256). The record is the boot record's fd
    (tooling/persist/common.py boot_fd_bound reads ram_window)."""
    source = folder / FD_NAME
    try:
        stamps = {name: source.with_name(f'{source.name}.{name}').read_text().split() for name in FD_STAMPS}
    except OSError as error:
        raise SystemExit(f'{folder} is not a firmware volume build directory: {error}') from None
    checksum = digest(source)
    for name, stamp in stamps.items():
        if not stamp or stamp[0] != checksum:
            raise SystemExit(f'{source.name}.{name} does not name the FD\'s SHA-256 {checksum}')
    try:
        window = int(stamps['ram-window'][1], 0)
    except (IndexError, ValueError):
        raise SystemExit(f'{source.name}.ram-window does not name a window bound') from None
    return source, {'sha256': checksum, 'memory_plan': True, 'ram_payload_first': True, 'ram_window': window,
                    'path': str(source)}


def loader_gate(step, pads, selectors, firmware_volume):
    """The refusal of a kit that would ship the loader by halves, from Step 3.6.BOOT_LOGO_STEP on: every unit of PADS names its
    signed loader (SELECTORS: {pad: image}) and the kit's firmware volume is the loader's (FIRMWARE_VOLUME: its build
    directory). The message, else None. --predecessor-step exempts no unit."""
    if step < BOOT_LOGO_STEP:
        return None
    if set(selectors) != set(pads):
        return f'Step 3.6.{BOOT_LOGO_STEP} on: --selector-v2 names the signed loader boot_a of every unit of --pads'
    if firmware_volume is None:
        return f'Step 3.6.{BOOT_LOGO_STEP} on: --firmware-volume names the loader\'s FD build directory'
    return None


def alternate_esp_path(persist, release, pad, tag, alternate_pad):
    """The installed ESP of the predecessor kit's unit: the image its pins name (new_image), else the Path B image a
    provisioning round left beside it, else the forward ESP the predecessor composed."""
    names = ([alternate_pad['new_image']] if alternate_pad.get('new_image') else
             [f"esp-{release}-{pad}-{tag}-pathb.img", f"esp-{release}-{pad}-{tag}.img"])
    for name in names:
        if (persist / name).is_file():
            return persist / name
    raise SystemExit(f'{pad}: no installed {release} ESP in {persist} ({", ".join(names)})')


def forward_menu(data):
    """(menu bytes, {entry id: args}): the boot menu DATA with validation_disables=0x800 leading the args of the two
    macOS entries, [boot] timeout = 3 and nothing else changed. The installed invariants are refused if they do not hold."""
    lines, entry, lines_args, boot, timeout_line = data.decode().split('\n'), None, {}, False, None
    for index, line in enumerate(lines):
        stripped = line.strip()
        if re.fullmatch(r'\[boot\]\s*(?:#.*)?', stripped):
            boot = True
        elif stripped.startswith('['):
            boot = False
        if boot and re.fullmatch(r'timeout\s*=\s*\d+(?:\s*#.*)?', stripped):
            if timeout_line is not None:
                raise SystemExit('unixnu.toml: [boot] has two timeout lines')
            timeout_line = index
        if stripped == '[[entry]]':
            entry = None
        named = re.fullmatch(r'id = "([^"\\]*)"', stripped)
        if named:
            entry = named[1]
        quoted = re.fullmatch(r'args = "([^"\\]*)"', line)
        if quoted and entry in FORWARD_ENTRIES:
            if entry in lines_args:
                raise SystemExit(f'unixnu.toml: {entry} has two args lines')
            words = quoted[1].split()
            if VALIDATION_DISABLES not in words:
                if any(boot_args.name_of(word) == 'validation_disables' for word in words):
                    raise SystemExit(f'unixnu.toml: {entry} sets another validation_disables')
                words = [VALIDATION_DISABLES, *words]
            lines_args[entry] = ' '.join(words)
            lines[index] = f'args = "{lines_args[entry]}"'
    if timeout_line is not None:
        lines[timeout_line] = re.sub(r'^(\s*timeout\s*=\s*)\d+', r'\g<1>3', lines[timeout_line], count=1)
    new = '\n'.join(lines).encode()
    before, after = common.toml_loads(data.decode()), common.toml_loads(new.decode())
    entries = {item['id']: item for item in after['entry']}
    if sorted(lines_args) != sorted(FORWARD_ENTRIES) or any(entries[k]['args'] != v for k, v in lines_args.items()):
        raise SystemExit(f'unixnu.toml: expected one args line in each of {", ".join(FORWARD_ENTRIES)}')
    if (before['boot'].get('timeout') not in (0, 3) or after['boot'].get('timeout') != 3 or
            after['boot'] != {**before['boot'], 'timeout': 3} or
            after['boot'].get('default') != FORWARD_ENTRIES[0]):
        raise SystemExit('unixnu.toml: the forward menu must set timeout = 3 and keep default = "macos-27.3"')
    if [{**item, 'args': None} if item['id'] in FORWARD_ENTRIES else item for item in after['entry']] != \
            [{**item, 'args': None} if item['id'] in FORWARD_ENTRIES else item for item in before['entry']] or \
            {k: v for k, v in after.items() if k not in ('entry', 'boot')} != \
            {k: v for k, v in before.items() if k not in ('entry', 'boot')}:
        raise SystemExit('unixnu.toml: only the two macOS args lines and the [boot] timeout may change')
    for name, line in lines_args.items():
        words = line.split()
        if len(line.encode()) > boot_args.LEGACY_MAX:
            raise SystemExit(f'unixnu.toml: {name} args are {len(line.encode())} bytes, over {boot_args.LEGACY_MAX}')
        if DISPLAY_ARG not in words:
            raise SystemExit(f'unixnu.toml: {name} lacks {DISPLAY_ARG}')
    if any(boot_args.name_of(word) == 'piano-reset-after' for word in lines_args[FORWARD_ENTRIES[0]].split()):
        raise SystemExit(f'unixnu.toml: the installed default {FORWARD_ENTRIES[0]} must not carry piano-reset-after')
    return new, lines_args


def adt_prop(node, name):
    found = [p for p in node[0] if p[0] == name]
    if len(found) > 1:
        raise SystemExit(f'the ADT has {len(found)} {name} properties')
    return found[0] if found else None


def unit_identity_values(path):
    """The identity file's ADT values ({(node, property): bytes}); a malformed file is refused without its values."""
    sys.path.insert(0, str(REPO / 'tooling/identity'))
    import unit_identity
    if stat.S_IMODE(path.stat().st_mode) & 0o077:
        raise SystemExit(f'{path}: a unit identity file is private (mode 0600)')
    try:
        unit = unit_identity.load(path)
    except ValueError as error:
        raise SystemExit(str(error)) from None
    values = {('', 'serial-number'): unit['serial-number'], ('', 'mlb-serial-number'): unit['mlb-serial-number'],
              ('chosen', 'piano-unit-rom'): unit['rom']}
    values = {key: text.encode('ascii') + b'\0' for key, text in values.items()}
    if unit_identity.CHIP in unit:   # little-endian, as the generator writes it
        values['chosen', unit_identity.CHIP] = int(unit[unit_identity.CHIP], 16).to_bytes(8, 'little')
    return values


BOARD_FACTS = (('product', 'udid-version', 2), ('defaults', 'no-effaceable-storage', 1))   # as in configs/k273-adt.toml


def with_board_facts(adt):
    """ADT bytes with BOARD_FACTS ((node, property, u32) rows): a carried ADT from before one of them gains it."""
    root = boot_args.load(adt)
    for name, key, number in BOARD_FACTS:
        nodes = [c for c in root[1] if any(p[0] == 'name' and p[2] == name.encode() + b'\0' for p in c[0])]
        if len(nodes) != 1:
            raise SystemExit(f'the ADT has {len(nodes)} /{name} nodes')
        value = number.to_bytes(4, 'little')
        found = adt_prop(nodes[0], key)
        if found:
            found[1], found[2] = len(value), value
        else:
            nodes[0][0].append([key, len(value), value, None])
    return boot_args.serialize(root)


def with_unit_identity(adt, values):
    """ADT bytes with the unit identity VALUES as make-piano-adt.py --unit-identity places them: an existing property replaced where it stands, a new one appended to its node. A placeholder (DarwinBoot fills it) is refused."""
    root = boot_args.load(adt)
    nodes = {'': root, 'chosen': boot_args.chosen(root)}
    for (node, name), value in values.items():
        found = adt_prop(nodes[node], name)
        if found:
            if found[1] & 0x80000000:
                raise SystemExit(f'/{node}/{name}: a placeholder property (DarwinBoot fills it), not an identity value')
            found[1], found[2] = len(value), value
        else:
            nodes[node][0].append([name, len(value), value, None])
    return boot_args.serialize(root)


def identity_record(adt, values, plain):
    """Proof (lengths only) that ADT carries VALUES and differs from PLAIN, the same ADT made without them, in nothing else."""
    root = boot_args.load(adt)
    nodes = {'': root, 'chosen': boot_args.chosen(root)}
    record = {}
    for (node, name), value in values.items():
        found = adt_prop(nodes[node], name)
        if not found or found[2] != value:
            raise SystemExit(f'/{node}/{name}: the forward ADT does not carry the identity file\'s value')
        record[f'/{node}/{name}'.replace('//', '/')] = {'present': True, 'bytes': len(found[2])}
    base = boot_args.load(plain)
    base_nodes = {'': base, 'chosen': boot_args.chosen(base)}
    for (node, name), _ in values.items():
        original = adt_prop(base_nodes[node], name)
        found = adt_prop(nodes[node], name)
        if original:
            found[1], found[2] = original[1], original[2]
        else:
            nodes[node][0].remove(found)
    if boot_args.serialize(root) != plain:
        raise SystemExit('the forward ADT differs from the one made without the identity outside its three properties')
    serial = adt_prop(base, 'serial-number')
    record['/serial-number']['replaced_existing'] = serial is not None
    record['other_bytes_identical'] = True
    return record


def forward_adt(adt, line, mthp_mode, cpuidle=None, extra=None):
    """ADT bytes whose /chosen/piano-boot-args-<set of LINE> sets piano-oryon-prime-pull=1,
    piano-cpufreq-schedutil=1 and, for a non-zero MTHP_MODE, piano-vm-mthp64k=MTHP_MODE (mode 0 drops the key: the
    kernel's default is off), and with CPUIDLE (Step 3.6.28 on, --cpuidle) piano-cpuidle=CPUIDLE, and every EXTRA name=value
    (Step 3.6.36 on: SWEEP_ARGS). A key already in the set is replaced where it stands, never repeated."""
    set_name = boot_args.selector(line.split())
    if set_name in (None, '0'):
        raise SystemExit('the macOS line selects no piano-boot-args set')
    current = boot_args.sets(adt).get(boot_args.prop_name(set_name))
    if not current:
        raise SystemExit(f'the ADT has no /chosen/{boot_args.prop_name(set_name)}')
    wanted = {'piano-oryon-prime-pull': '1', 'piano-cpufreq-schedutil': '1',
              'piano-vm-mthp64k': str(mthp_mode) if mthp_mode else None}
    if cpuidle is not None:
        wanted['piano-cpuidle'] = str(cpuidle)
    wanted.update(extra or {})
    words, placed = [], set()
    for word in current.split():
        name = boot_args.name_of(word)
        if name in wanted:
            if name in placed or wanted[name] is None:
                continue
            word = f'{name}={wanted[name]}'
            placed.add(name)
        words.append(word)
    words += [f'{name}={value}' for name, value in wanted.items() if value is not None and name not in placed]
    new = boot_args.with_set(adt, set_name, words)
    merged, status = boot_args.merged(line, new)
    if status != 'appended' or not all(word in merged.split() for word in words):
        raise SystemExit(f'the macOS line does not take the ADT tail ({status})')
    return new


def stage_path_b(adt, binding, seed, store, line, kc):
    """(ADT bytes, record, property) with the unit's provisioned Path B binding staged in /chosen as the loader takes
    it: one 120-byte piano-nvram-path-b."""
    staged, record = nvram_path_b.stage(boot_args, adt, binding, seed, store, line.split(), kc)
    if record is None:
        raise SystemExit('the Path B binding was not staged')
    handoff = [p[2] for p in boot_args.chosen(boot_args.load(staged))[0] if p[0] == nvram_path_b.PROP]
    if len(handoff) != 1 or len(handoff[0]) != nvram_path_b.HANDOFF_BYTES:
        raise SystemExit(f'/chosen/{nvram_path_b.PROP}: expected one {nvram_path_b.HANDOFF_BYTES}-byte property')
    return staged, record, handoff[0]


def installed_handoff(adt):
    """The /chosen/piano-nvram-path-b of an installed ADT, or None."""
    found = [p[2] for p in boot_args.chosen(boot_args.load(adt))[0] if p[0] == nvram_path_b.PROP]
    return found[0] if len(found) == 1 else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sprite_flags(parser)
    for name in ('predecessor', 'out', 'ledger_root', 'avbtool', 'android_boot'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--step', type=int, choices=(16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92), default=16)
    parser.add_argument('--audited-kc-dir', type=Path, help='audited Step 3.6.17 or 3.6.20 through 3.6.45 KC inputs (3.6.34 carries the 3.6.33 collections, 3.6.37 to 3.6.42 the 3.6.36 ones; 3.6.43 and 3.6.44 their own, 3.6.45 and 3.6.46 the 3.6.44 ones)')
    parser.add_argument('--step18', type=Path, help='verified Step 3.6.18 predecessor kit for Step 3.6.19')
    parser.add_argument('--step19', type=Path, help='verified Step 3.6.19 predecessor kit for Step 3.6.20')
    parser.add_argument('--step20', type=Path, help='verified Step 3.6.20 predecessor kit for Step 3.6.21')
    parser.add_argument('--step21', type=Path, help='verified Step 3.6.21 predecessor kit for Step 3.6.22')
    parser.add_argument('--step22', type=Path, help='verified Step 3.6.22 predecessor kit for Step 3.6.23')
    parser.add_argument('--step23', type=Path, help='verified Step 3.6.23 predecessor kit for Steps 3.6.24 and 3.6.25')
    parser.add_argument('--step25', type=Path, help='verified Step 3.6.25 predecessor kit for Step 3.6.26')
    parser.add_argument('--step26', type=Path, help='verified Step 3.6.26 predecessor kit for Step 3.6.27')
    parser.add_argument('--step27', type=Path, help='verified Step 3.6.27 predecessor kit for Step 3.6.28')
    parser.add_argument('--step28', type=Path, help='verified Step 3.6.28 predecessor kit (the installed S36p28b) for Step 3.6.29')
    parser.add_argument('--step29', type=Path, help='verified Step 3.6.29 kit a unit runs, for Step 3.6.30 or a Step 3.6.29 '
                                                    'respin over it (--predecessor-step 29)')
    parser.add_argument('--step30', type=Path, help='verified Step 3.6.30 kit a unit runs (pad2\'s installed S36p30), '
                                                    'for Step 3.6.31')
    parser.add_argument('--step31', type=Path, help='verified Step 3.6.31 kit a unit runs (pad2\'s installed S36p31), '
                                                    'for Step 3.6.32')
    parser.add_argument('--step32', type=Path, help='verified Step 3.6.32 kit a unit runs (pad2\'s installed S36p32), '
                                                    'for Step 3.6.33')
    parser.add_argument('--step33', type=Path, help='verified Step 3.6.33 kit a unit runs (pad2\'s installed S36p33), '
                                                    'for Step 3.6.34')
    parser.add_argument('--step34', type=Path, help='verified Step 3.6.34 kit a unit runs (pad1\'s or pad2\'s installed '
                                                    'S36p34), for Step 3.6.35')
    parser.add_argument('--step35', type=Path, help='verified Step 3.6.35 kit a unit runs (pad1\'s or pad2\'s installed '
                                                    'S36p35), for Step 3.6.36')
    parser.add_argument('--step36', type=Path, help='verified Step 3.6.36 kit a unit runs (pad1\'s or pad2\'s installed '
                                                    'S36p36), for Step 3.6.37')
    parser.add_argument('--step37', type=Path, help='verified Step 3.6.37 kit a unit runs (pad1\'s installed S36p37), '
                                                    'for Step 3.6.38')
    parser.add_argument('--step38', type=Path, help='verified Step 3.6.38 kit a unit runs (pad1\'s installed S36p38), '
                                                    'for Step 3.6.39')
    parser.add_argument('--step39', type=Path, help='verified Step 3.6.39 kit a unit runs (pad1\'s installed S36p39), '
                                                    'for Step 3.6.40')
    parser.add_argument('--step40', type=Path, help='verified Step 3.6.40 kit a unit runs (pad1\'s installed S36p40), '
                                                    'for Step 3.6.41')
    parser.add_argument('--step41', type=Path, help='verified Step 3.6.41 kit a unit runs (the installed S36p41), '
                                                    'for Step 3.6.42')
    parser.add_argument('--step42', type=Path, help='verified Step 3.6.42 kit a unit runs (pad1\'s installed S36p42), '
                                                    'for Step 3.6.43')
    parser.add_argument('--step43', type=Path, help='verified Step 3.6.43 kit a unit runs (pad1\'s installed S36p43), '
                                                    'for Step 3.6.44')
    parser.add_argument('--step44', type=Path, help='verified Step 3.6.44 kit a unit runs (pad1\'s installed S36p44), '
                                                    'for Step 3.6.45')
    parser.add_argument('--step45', type=Path, help='verified Step 3.6.45 kit a unit runs (pad2\'s installed S36p45), '
                                                    'for Step 3.6.46')
    parser.add_argument('--step46', type=Path, help='verified Step 3.6.46 kit a unit runs (pad2\'s installed S36p46), '
                                                    'for Step 3.6.47')
    parser.add_argument('--step48', type=Path, help='verified Step 3.6.48 kit a unit runs (pad2\'s installed S36p48), '
                                                    'for Step 3.6.49')
    parser.add_argument('--step49', type=Path, help='verified Step 3.6.49 kit a unit runs (pad1\'s installed S36p49), '
                                                    'for Step 3.6.51')
    parser.add_argument('--step50', type=Path, help='verified Step 3.6.50 kit a unit runs (pad2\'s installed S36p50), '
                                                    'for Step 3.6.51 and Step 3.6.52')
    parser.add_argument('--step51', type=Path, help='verified Step 3.6.51 kit a unit runs (pad1\'s installed S36p51), '
                                                    'for Step 3.6.52, Step 3.6.53 and Step 3.6.54')
    parser.add_argument('--step52', type=Path, help='verified Step 3.6.52 kit a unit runs (pad2\'s installed S36p52), '
                                                    'for Step 3.6.54')
    parser.add_argument('--step54', type=Path, help='verified Step 3.6.54 kit a unit runs (pad2\'s installed S36p54, RC1), '
                                                    'for Step 3.6.55, Step 3.6.56, Step 3.6.57 and Step 3.6.58')
    parser.add_argument('--step55', type=Path, help='verified Step 3.6.55 kit a unit runs (pad1\'s installed S36p55, the RC1b '
                                                    'candidate cc3ebb687), for Step 3.6.57 and Step 3.6.58')
    parser.add_argument('--step57', type=Path, help='verified Step 3.6.57 kit a unit runs (pad1\'s installed S36p57, RC1b '
                                                    'final ebd5b2fb2), for Step 3.6.59')
    parser.add_argument('--step59', type=Path, help='verified Step 3.6.59 kit a unit runs (pad1\'s installed S36p59, display '
                                                    'batch 1 90536ecbc), for Step 3.6.60')
    parser.add_argument('--step61', type=Path, help='verified Step 3.6.61 kit a unit runs (pad1\'s installed S36p61, display '
                                                    'batch 1g 992a332fe), for Step 3.6.62')
    parser.add_argument('--step62', type=Path, help='verified Step 3.6.62 kit a unit runs (pad1\'s installed S36p62, display '
                                                    'batch 1h 4f6b8f6dc), for Step 3.6.63')
    parser.add_argument('--step63', type=Path, help='verified Step 3.6.63 kit a unit runs (pad1\'s installed S36p63, display '
                                                    'batch 1i 5d05d411e), for Step 3.6.64')
    parser.add_argument('--step64', type=Path, help='verified Step 3.6.64 kit a unit runs (pad1\'s installed S36p64, display '
                                                    'batch 1k 2869da8ed), for Step 3.6.65')
    parser.add_argument('--step65', type=Path, help='verified Step 3.6.65 kit a unit runs (pad1\'s installed S36p65, cursor-swap '
                                                    'KC aebedae00), for Step 3.6.66')
    parser.add_argument('--step66', type=Path, help='verified Step 3.6.66 kit a unit runs (pad1\'s installed S36p66, display '
                                                    'batch 1m 7cae3c0b3), for Step 3.6.67')
    parser.add_argument('--step67', type=Path, help='verified Step 3.6.67 kit a unit runs (pad1\'s installed S36p67, display '
                                                    'batch 1n a6195c901), for Step 3.6.68')
    parser.add_argument('--step68', type=Path, help='verified Step 3.6.68 kit a unit runs (pad1\'s installed S36p68, display '
                                                    'batch 1o a616a01a7), for Step 3.6.69')
    parser.add_argument('--step69', type=Path, help='verified Step 3.6.69 kit a unit runs (pad1\'s installed S36p69, display '
                                                    'batch 1p cd56573f0), for Step 3.6.70')
    parser.add_argument('--step70', type=Path, help='verified Step 3.6.70 kit a unit runs (pad1\'s installed S36p70, display '
                                                    'batch 1q 235008e57), for Step 3.6.71')
    parser.add_argument('--step71', type=Path, help='verified Step 3.6.71 kit a unit runs (pad1\'s installed S36p71, display '
                                                    'batch 1r 0e1142aaa), for Step 3.6.72')
    parser.add_argument('--step72', type=Path, help='verified Step 3.6.72 kit a unit runs (pad1\'s installed S36p72, display '
                                                    'batch 1s 5acc0c856), for Step 3.6.73')
    parser.add_argument('--step73', type=Path, help='verified Step 3.6.73 kit a unit runs (pad1\'s installed S36p73, display '
                                                    'batch 1t 79450f014), for Step 3.6.74')
    parser.add_argument('--step74', type=Path, help='verified Step 3.6.74 kit a unit runs (pad1\'s installed S36p74, display '
                                                    'batch 1u 2eb87c987), for Step 3.6.75')
    parser.add_argument('--step75', type=Path, help='verified Step 3.6.75 kit a unit runs (pad1\'s installed S36p75, display '
                                                    'batch 1v 5f3167593), for Step 3.6.76')
    parser.add_argument('--step76', type=Path, help='verified Step 3.6.76 kit a unit runs (pad1\'s installed S36p76, display '
                                                    'batch 1w 11c43bb08), for Step 3.6.77')
    parser.add_argument('--step77', type=Path, help='verified Step 3.6.77 kit a unit runs (pad1\'s installed S36p77, display '
                                                    'batch 1x c44799140), for Step 3.6.78')
    parser.add_argument('--step78', type=Path, help='verified Step 3.6.78 kit a unit runs (the installed S36p78 of pad1 or pad2, '
                                                    'package 750ca84c0), for Step 3.6.79')
    parser.add_argument('--step79', type=Path, help='verified Step 3.6.79 kit a unit runs (the installed S36p79 of pad1 or pad2, '
                                                    'package aabb30405), for Step 3.6.80')
    parser.add_argument('--step80', type=Path, help='verified Step 3.6.80 kit a unit runs (the installed S36p80 of pad1 or pad2, '
                                                    'package 533aca4f4), for Step 3.6.81')
    parser.add_argument('--step81', type=Path, help='verified Step 3.6.81 kit a unit runs (the installed S36p81 of pad1 or pad2, '
                                                    'package 14406a129), for Step 3.6.82')
    parser.add_argument('--step82', type=Path, help='verified Step 3.6.82 kit a unit runs (the installed S36p82 of pad1 or pad2, '
                                                    'package eed008dc9), for Step 3.6.83')
    parser.add_argument('--step83', type=Path, help='verified Step 3.6.83 kit a unit runs (the installed S36p83 of pad1 or pad2, '
                                                    'package 1169b8bf6), for Step 3.6.84')
    parser.add_argument('--step84', type=Path, help='verified Step 3.6.84 kit a unit runs (the installed S36p84 of pad1 or pad2, '
                                                    'package 9eb3c6421), for Step 3.6.85')
    parser.add_argument('--step85', type=Path, help='verified Step 3.6.85 kit a unit runs (the installed S36p85 of pad1 or pad2, '
                                                    'package 5a5e5bc91), for Step 3.6.86')
    parser.add_argument('--step86', type=Path, help='verified Step 3.6.86 kit a unit runs (the installed S36p86 of pad1 or pad2, '
                                                    'package 247be13f3), for Step 3.6.87')
    parser.add_argument('--step87', type=Path, help='verified Step 3.6.87 kit a unit runs (the installed S36p87 of pad1 or pad2, '
                                                    'package ab55630f6), for Step 3.6.88')
    parser.add_argument('--step88', type=Path, help='verified Step 3.6.88 kit a unit runs (the installed S36p88 of pad1 or pad2, '
                                                    'package d07876b73), for Step 3.6.89')
    parser.add_argument('--step89', type=Path, help='verified Step 3.6.89 kit a unit runs (the installed S36p89 of pad1 or pad2, '
                                                    'package 763e98e90), for Step 3.6.90')
    parser.add_argument('--step90', type=Path, help='verified Step 3.6.90 kit a unit runs (the installed S36p90 of pad1 or pad2, '
                                                    'package a68310d6c), for Step 3.6.91')
    parser.add_argument('--step91', type=Path, help='verified Step 3.6.91 kit a unit runs (the installed S36p91 of pad1 or pad2, '
                                                    'package e4281c4bf), for Step 3.6.92')
    parser.add_argument('--predecessor-step', type=int, metavar='N',
                        help='Step 3.6.29 on: the installed step of the unit(s) this kit is for, when not the table\'s')
    parser.add_argument('--installed-kit', type=Path, metavar='KIT',
                        help='a respin: the verified kit of THIS step the unit(s) run (e.g. 92e over the installed 92d); the '
                             'installer then admits that kit\'s ESP and keeps it as the recovery pair (same as --predecessor-step '
                             'N --stepN for the step itself, without a per-step argument)')
    parser.add_argument('--installed-stage-sum', metavar='SHA256',
                        help='with --installed-kit: the sha256 of the staging/SHA256SUMS the unit(s) run (read on the unit)')
    parser.add_argument('--pads', default=','.join(PADS), help='the units this release is for (comma-separated; default all)')
    parser.add_argument('--unit-identity', action='append', default=[], metavar='PAD=FILE',
                        help=f'Step 3.6.{IDENTITY_STEP} on: the unit\'s Mac identity file, placed in its forward ADT')
    parser.add_argument('--selector-v2', action='append', default=[], metavar='PAD=SIGNED_IMAGE',
                        help=f'Step 3.6.{INSTALLED_ROLLBACK_STEP} on: a candidate signed selector boot_a image registered for '
                        'the unit (its unsigned pack beside it, NAME.img for NAME-signed.img); written only by --with-selector')
    parser.add_argument('--cpuidle', type=int, choices=(0, 1),
                        help=f'Step 3.6.{CPUIDLE_STEP} on: the piano-cpuidle the forward ADT sets (default: as carried)')
    parser.add_argument('--mthp-mode', type=int, choices=MTHP_MODES,
                        help=f'Step 3.6.{FORWARD_BOOT_STEP} on: the vm.piano_mthp64k boot default the forward ADT sets '
                        f'(piano-vm-mthp64k; 0 leaves it off; default {MTHP_DEFAULT})')
    parser.add_argument('--firmware-dir', type=Path, help='Step 3.6.23 on: checked copies (DIR/<pin path>) of the firmware '
                        'files the collection pins and the predecessor ESP lacks, e.g. DIR/PianoAudio/mic-ns.bin')
    parser.add_argument('--boot-logo', action='append', default=[], metavar='PAD=FILE',
                        help=f'Step 3.6.{BOOT_LOGO_STEP} on: the unit\'s boot logo, the file EFI/UniXNU/boot-logo.bin holds, '
                        'that generate-boot-logo.js rendered on the tablet (PBLG). A unit whose installed ESP carries none needs '
                        'it; given, it replaces the carried one')
    parser.add_argument('--firmware-volume', type=Path,
                        help=f'Step 3.6.{BOOT_LOGO_STEP} on: the loader\'s FD build directory (tooling/firmware/build-fd.sh: '
                        'piano-uefi-A-bundled.fd and its three stamps): the kit\'s firmware volume')
    parser.add_argument('--selector-key', action='append', default=[], metavar='PAD=PUBLIC.pem',
                        help=f'Step 3.6.{BOOT_LOGO_STEP} on: the public key the unit\'s --selector-v2 image is signed with '
                        '(default: the kit\'s boot/boot-signing.pub.pem)')
    args = parser.parse_args()
    if (args.step >= 18) != (args.audited_kc_dir is not None):
        parser.error('--audited-kc-dir is required only for Steps 3.6.18 through 3.6.26')
    if args.installed_kit is not None:
        # A respin over the installed kit of the same step (lead 12-24: every later userland set of one KC, 92e, 92f, ...): the
        # generic form of --predecessor-step N --stepN with N = this step, so no per-step argument is needed.
        table_prior = INSTALLED_PREDECESSOR.get(args.step)
        if (args.predecessor_step not in (None, args.step) or getattr(args, f'step{args.step}', None) is not None or
                (table_prior is not None and getattr(args, f'step{table_prior}', None) is not None)):
            parser.error('--installed-kit is a respin over this step: no --predecessor-step for another step and no '
                         f'--step{args.step} or --step{table_prior} beside it')
        args.predecessor_step = args.step
        setattr(args, f'step{args.step}', args.installed_kit)
        if args.installed_stage_sum is None or not re.fullmatch(r'[0-9a-f]{64}', args.installed_stage_sum):
            parser.error('--installed-kit needs --installed-stage-sum: the sha256 of the live staging/SHA256SUMS the unit(s) run')
        pinned = PREDECESSOR_STAGE_SUMS.setdefault(str(args.step), args.installed_stage_sum)
        if pinned != args.installed_stage_sum:
            parser.error(f'--installed-stage-sum differs from the pinned Step 3.6.{args.step} stage sum {pinned[:8]}')
    elif getattr(args, 'installed_stage_sum', None) is not None:
        parser.error('--installed-stage-sum goes with --installed-kit')
    if args.predecessor_step is not None and (args.step < UNIT_PREDECESSOR_STEP or
                                              (not hasattr(args, f'step{args.predecessor_step}')
                                               and args.predecessor_step != args.step)):
        parser.error(f'--predecessor-step names an installed step, from Step 3.6.{UNIT_PREDECESSOR_STEP} on')
    if args.predecessor_step is not None:
        INSTALLED_PREDECESSOR[args.step] = args.predecessor_step
    for prior_step in sorted(set(INSTALLED_PREDECESSOR.values())):
        followers = [step for step, prior in INSTALLED_PREDECESSOR.items() if prior == prior_step]
        if (getattr(args, f'step{prior_step}') is not None) != (INSTALLED_PREDECESSOR.get(args.step) == prior_step):
            parser.error(f'--step{prior_step} is required only for Step 3.6.{followers[0]}'
                         + (f' and Step 3.6.{followers[-1]}' if len(followers) > 1 else ''))
    if args.firmware_dir is not None and (args.step < ESP_FIRMWARE_STEP or not args.firmware_dir.is_dir()):
        parser.error(f'--firmware-dir is a directory, from Step 3.6.{ESP_FIRMWARE_STEP} on')
    if args.mthp_mode is not None and args.step < FORWARD_BOOT_STEP:
        parser.error(f'--mthp-mode is for Step 3.6.{FORWARD_BOOT_STEP} on')
    if args.cpuidle is not None and args.step < CPUIDLE_STEP:
        parser.error(f'--cpuidle is for Step 3.6.{CPUIDLE_STEP} on')
    if args.step >= FORWARD_BOOT_STEP and args.mthp_mode is None:
        args.mthp_mode = MTHP_DEFAULT
    pads = args.pads.split(',')
    if not pads or len(set(pads)) != len(pads) or not set(pads) <= set(PADS):
        parser.error(f'--pads: a comma-separated subset of {", ".join(PADS)}')

    def per_pad(specs, option, first_step):
        table = {}
        for spec in specs:
            pad, sep, value = spec.partition('=')
            if not sep or pad not in pads or pad in table or not value:
                parser.error(f'{option} PAD=VALUE with PAD one of --pads, once each')
            table[pad] = Path(value)
        if table and args.step < first_step:
            parser.error(f'{option} is for Step 3.6.{first_step} on')
        return table
    identities = {pad: unit_identity_values(path) for pad, path in
                  per_pad(args.unit_identity, '--unit-identity', IDENTITY_STEP).items()}
    selectors = per_pad(args.selector_v2, '--selector-v2', INSTALLED_ROLLBACK_STEP)
    if args.step >= SELECTOR_INSTALLED_STEP and set(selectors) != set(pads) and args.predecessor_step is None:
        parser.error(f'Step 3.6.{SELECTOR_INSTALLED_STEP} on: --selector-v2 names the signed boot_a of every unit of --pads')
    logos = per_pad(args.boot_logo, '--boot-logo', BOOT_LOGO_STEP)
    keys = per_pad(args.selector_key, '--selector-key', BOOT_LOGO_STEP)
    if args.firmware_volume is not None and args.step < BOOT_LOGO_STEP:
        parser.error(f'--firmware-volume is for Step 3.6.{BOOT_LOGO_STEP} on')
    refusal = loader_gate(args.step, pads, selectors, args.firmware_volume)
    if refusal:
        parser.error(refusal)
    if args.predecessor_step is not None and args.predecessor_step < SELECTOR_INSTALLED_STEP - 1 and selectors:
        parser.error('--selector-v2: a unit on a line before Step 3.6.27 runs its inherited selector')
    assert digest(args.avbtool) == 'e5a664a38db623da00f080219bc0ee60a640a9dc4a872803616fae4938ac749b'
    out = args.out.resolve()
    prior = args.predecessor.resolve()
    release = f's36p{args.step}'
    kit = out / f'inst-{release}'
    old = prior / 'inst-s36p15'
    live = out / f'ul-{release}/live'
    prior_live = prior / 'ul-s36p15/live'
    # Check the inherited selector before copying any release files. Older
    # kits can lack provenance or carry metadata from another build.
    policy = {'bundled': ['--bundled-sprites'], 'private': ['--require-private-sprites'], None: []}[args.sprite_policy]
    packed = old / 'boot/boot-piano-selector-s36p15-v12.img'
    packer = runpy.run_path(str(REPO / 'tooling/switch/pack-selector.py'))
    try:
        sprites = packer['selector_sprites'](packed, policy=args.sprite_policy)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    pins = read(old / 'pins.json')
    status = read(live / 'live.json')
    trust = (out / f'K-{release}.macho.trustcache').read_bytes()
    assert sha(trust) == status['trust']['sha256'] == digest(live / 'kernel.macho.trustcache')
    assert digest(live / 'userland-update.tar') == status['archive_sha256']
    verify_startup_retirements(live, status)
    assert digest(prior_live / 'userland-update.tar') == pins['archive_sha256']
    assert digest(prior_live / 'staging/SHA256SUMS') == pins['stage_sums_sha256']
    alternate = (getattr(args, f'step{INSTALLED_PREDECESSOR[args.step]}')
                 if args.step in INSTALLED_PREDECESSOR else None)
    if alternate:
        alternate = alternate.resolve()
        alternate_step = str(INSTALLED_PREDECESSOR[args.step])
        alternate_release = f's36p{alternate_step}'
        alternate_kit = alternate / f'inst-{alternate_release}'
        alternate_pins = read(alternate_kit / 'pins.json')
        unit_sums = {UNIT_PREDECESSOR_STAGE_SUMS.get((alternate_step, pad), PREDECESSOR_STAGE_SUMS[alternate_step]) for pad in pads}
        assert len(unit_sums) == 1, f'the units of --pads run different Step 3.6.{alternate_step} builds: compose them apart'
        pins['live_predecessors'] = {'15': PREDECESSOR_STAGE_SUMS['15'], alternate_step: unit_sums.pop()}
        assert pins['stage_sums_sha256'] == pins['live_predecessors']['15']
        # Its stage, archive and trust cache against its own pins: they become the rollback archive.
        runpy.run_path(str(REPO / 'tooling/release/stage-step36p16.py'))['installed_userland'](alternate, alternate_step)
        assert alternate_pins['stage_sums_sha256'] == pins['live_predecessors'][alternate_step]
        if args.step >= 20:
            assert status['installed_trust_sha256'] == alternate_pins['trust_sha256']

    release_helpers = types.ModuleType('release')
    release_helpers.sha = sha
    sys.modules['release'] = release_helpers
    replace = runpy.run_path(str(REPO / 'tooling/release/esp_payloads.py'))['replace_esp_payloads']
    del sys.modules['release']
    if args.audited_kc_dir:
        copy_audited_kernels(args.audited_kc_dir, out, release,
                             {20: 20, 21: 21, 22: 22, 23: 23, 24: 24, 25: 25, 26: 26, 27: 27, 28: 28, 29: 29, 30: 30, 31: 31, 32: 32, 33: 33, 34: 33, 35: 35, 36: 36, 37: 36, 38: 36, 39: 36, 40: 36, 41: 36, 42: 36, 43: 43, 44: 44, 45: 44, 46: 44, 47: 47, 48: 48, 49: 49, 50: 49, 51: 49, 52: 49, 53: 49, 54: 54, 55: 54, 56: 56, 57: 54, 58: 56, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 65, 66: 65, 67: 65, 68: 65, 69: 65, 70: 65, 71: 65, 72: 65, 73: 65, 74: 65, 75: 65, 76: 65, 77: 65, 78: 78, 79: 78, 80: 78, 81: 78, 82: 78, 83: 78, 84: 78, 85: 78, 86: 78, 87: 78, 88: 78, 89: 78, 90: 78, 91: 78, 92: 78}.get(args.step, 17))
    new_kernels = rebuilt_kernel_pins(out, release) if args.step >= 17 else {}
    old_tag = pins['tag']
    tag = f"k{new_kernels['kc_sha256'][:8]}" if new_kernels else old_tag
    if args.cpuidle is not None:
        tag += f'-ci{args.cpuidle}'
    if args.step >= 92:
        # W-170 (12-23): two userland kits on one KC (92c, 92d) built the same ESP name and the second install stopped on the
        # first one's sealed persistent copy ("differs"). The trust cache carries every userland CDHash, so its digest names the pair.
        tag += f'-u{sha(trust)[:8]}'
    replacements = {ROOT + '.trustcache': trust}
    if new_kernels:
        replacements[ROOT] = (out / f'KC-{release}-beta1.bin').read_bytes()
    if args.step >= ESP_FIRMWARE_STEP:
        # Both lanes pin the same files when both are built; a beta1-only kit checks beta1's pins.
        kc_lanes = ('beta1', '26c60') if 'kc_26c60_sha256' in new_kernels else ('beta1',)
        lane_pins = [firmware.pins_in((out / f'KC-{release}-{lane}.bin').read_bytes()) for lane in kc_lanes]
        if len(lane_pins) > 1:
            assert lane_pins[0] == lane_pins[1], 'the two collections pin different firmware files'
        else:
            assert lane_pins[0], 'beta1 collection has no firmware pins'
    for folder in ('fd', 'boot'):
        (kit / folder).mkdir(parents=True)
        for source in sorted((old / folder).iterdir()):
            clone(source, kit / folder / source.name.replace('s36p15', release))
    fd_entry = None
    if args.firmware_volume is not None:
        # The loader's firmware volume takes the base kit's place, stamps and all (Step 3.6.BOOT_LOGO_STEP on).
        source, fd_entry = firmware_volume(args.firmware_volume.resolve())
        target = kit / 'fd' / f'fd-{release}.fd'
        clone(source, target)
        for name in FD_STAMPS:
            clone(source.with_name(f'{source.name}.{name}'), target.with_name(f'{target.name}.{name}'))
        print(f'PASS kit firmware volume {target.name} {fd_entry["sha256"]} (memory plan, RAM payload first, '
              f'window bound {fd_entry["ram_window"]:#x}): the base kit\'s FD is not this kit\'s', flush=True)
    boot_dir = kit / 'boot'
    unsigned = boot_dir / f'boot-piano-selector-{release}-v12.img'
    pubkey = boot_dir / 'boot-signing.pub.pem'
    for record in (boot_dir / 'boot-v12.json', unsigned.with_suffix(unsigned.suffix + '.avb.json')):
        write(record, {**read(record), **sprites})

    for pad, expected_seed in PADS.items():
        if pad not in pads:
            continue
        serial = unit_serial(pad)
        old_pins = pins['pads'][pad]
        old_persist = old / 'persist' / pad
        old_esp = old_persist / f'esp-s36p15-{pad}-{old_tag}.img'
        old_selector = old_persist / f'boot-piano-selector-s36p15-v12-{pad}-signed.img'
        selector = boot_dir / f'boot-piano-selector-{release}-v12-{pad}-signed.img'
        old_meta = read(old_esp.with_suffix('.json'))
        if alternate:
            old_pins['live_esps'] = {'15': {'image': old_esp.name, 'sha256': old_pins['new']}}
            alternate_pad = alternate_pins['pads'][pad]
            # The composed forward ESP, f"esp-{alternate_release}-{pad}-{alternate_pins['tag']}.img", unless the unit
            # runs a later image of the same release (Path B provisioning: new_image, or the -pathb.img beside it).
            alternate_esp = alternate_esp_path(alternate_kit / 'persist' / pad, alternate_release, pad,
                                               alternate_pins['tag'], alternate_pad)
            alternate_meta = read(alternate_esp.with_suffix('.json'))
            assert alternate_meta['sha256'] == alternate_pad['new'] == digest(alternate_esp)
            assert alternate_meta['seed'] == old_meta['seed']
            assert alternate_pad['signed_boot']['sha256'] == old_pins['signed_boot']['sha256']
            if int(alternate_step) < INSTALLED_ROLLBACK_STEP:
                assert (alternate_pad['rollback']['image'], alternate_pad['rollback']['sha256']) == (old_esp.name, old_pins['new'])
            else:
                # The predecessor itself rolled back to its own installed predecessor (Step 3.6.27 on): the table's, or an
                # earlier step's for a unit built with --predecessor-step (pad2's S36p29 rolls back to S36p26), or, for a
                # respin over its own step (pad2's S36p29b over S36p29), an image of that step under another KC tag.
                # A predecessor that was itself built with --predecessor-step rolls back to the step its own kit names as its
                # live predecessor (pad1's S36p57 over its S36p55, which is later than the table's 57 -> 54).
                held = re.fullmatch(rf'esp-s36p(\d+)-{pad}-(k[0-9a-f]{{8}}(?:-ci\d+)?(?:-u[0-9a-f]{{8}})?)(-pathb)?\.img', alternate_pad['rollback']['image'])
                own_predecessors = set(alternate_pins.get('live_predecessors') or {}) - {'15'}
                assert held and (int(held[1]) <= PREDECESSOR_TABLE[int(alternate_step)] or held[1] in own_predecessors or
                                 (held[1] == alternate_step and held[2] != alternate_pins['tag'])), alternate_pad['rollback']['image']
                assert alternate_pins['tag'] != tag or alternate_step != str(args.step), 'a respin needs a new KC tag'
            old_pins['live_esps'][alternate_step] = {'image': alternate_esp.name, 'sha256': alternate_pad['new']}
        admissible = list(old_pins['live_esps'].values()) if alternate else [
            {'image': old_esp.name, 'sha256': old_pins['new']}]
        ledger = read(args.ledger_root / serial / 'installed.json')
        installed = next((entry for entry in admissible
                          if (ledger['image'], ledger['sha256']) == (entry['image'], entry['sha256'])), None)
        installed_image = old_esp if installed is None or installed['sha256'] == old_pins['new'] else (
            alternate_esp if alternate else old_esp)
        derivative, derivative_record, carried_logo = None, None, None
        if installed is None and alternate is not None and args.step >= BOOT_LOGO_STEP:
            # An out-of-kit logo ESP (the 2026-12-17 writes): the installed ESP plus EFI/UniXNU/boot-logo.bin and nothing else.
            derivative_record = args.ledger_root / serial / Path(ledger['image']).with_suffix('.json')
            if derivative_record.is_file():
                derivative = logo_derivative(read(derivative_record), ledger, admissible)
                if derivative is not None:
                    installed_image = args.ledger_root / serial / ledger['image']
                    carried_logo = check_logo_derivative(installed_image, ledger, read(derivative_record),
                                                     old_esp if derivative[0]['sha256'] == old_pins['new'] else alternate_esp)
                    old_pins['live_esps'][str(alternate_step)] = {'image': ledger['image'], 'sha256': ledger['sha256']}
                    print(f'PASS {pad}: the ledger names the logo ESP {ledger["image"]} {ledger["sha256"][:8]}: '
                          f'{derivative[0]["image"]} plus {BOOT_LOGO_PATH} ({derivative[1][:8]}), nothing else; admitted', flush=True)
        if installed is None and derivative is None:
            raise SystemExit(f'{pad}: the ledger names {ledger["image"]} {ledger["sha256"][:8]}, not an installed ESP this kit '
                             'admits (' + ', '.join(entry['image'] for entry in admissible) + ')')
        assert old_meta['sha256'] == old_pins['new'] == digest(old_esp)
        assert old_meta['seed']['identity_sha256'] == ledger['seed']['identity_sha256']
        assert old_meta['files'][ROOT] == pins['kc_sha256']
        assert old_meta['files'][ROOT + '.trustcache'] == pins['trust_sha256']
        assert digest(selector) == digest(old_selector) == old_pins['signed_boot']['sha256']
        verify_boot(args.avbtool, args.android_boot, pubkey, selector, unsigned, policy)
        verify_boot(args.avbtool, args.android_boot, pubkey, old_selector, unsigned, policy)

        local = kit / 'persist' / pad
        final = kit / 'esp' / pad / tag
        local.mkdir(parents=True)
        final.mkdir(parents=True)
        image = local / f'esp-{release}-{pad}-{tag}.img'
        pad_replacements, cmdlines, nvram_meta = dict(replacements), {}, None
        if args.step >= FORWARD_BOOT_STEP:
            old_files = common.fat32_read(old_esp, expected_sha=old_pins['new'])['files']
            new_menu, cmdlines = forward_menu(old_files[MENU])
            line = cmdlines[FORWARD_ENTRIES[0]]
            binding = args.ledger_root / serial / 'nvram-binding.bin'
            if 'nvram_path_b_binding_sha256' in ledger:
                assert digest(binding) == ledger['nvram_path_b_binding_sha256'], binding
            plain_adt = with_board_facts(forward_adt(old_files[ROOT + '.adt'], line, args.mthp_mode, args.cpuidle,
                                                     with_wake(args.step, SWEEP_ARGS if args.step >= SWEEP_STEP else None)))
            identity_meta = None
            if pad in identities:
                identity_adt = with_unit_identity(plain_adt, identities[pad])
                new_adt, nvram_meta, handoff = stage_path_b(identity_adt, binding, old_meta['seed'], old_meta['store'], line,
                                                            replacements[ROOT])
                staged_plain = stage_path_b(plain_adt, binding, old_meta['seed'], old_meta['store'], line,
                                            replacements[ROOT])
                identity_meta = identity_record(new_adt, identities[pad], staged_plain[0])
                print(f'PASS {pad}: unit Mac identity in the forward ADT: ' + ', '.join(
                    f'{name} {entry["bytes"]} bytes' for name, entry in identity_meta.items() if isinstance(entry, dict))
                    + ' (values not shown); every other ADT byte is the identity-free forward ADT\'s', flush=True)
            else:
                new_adt, nvram_meta, handoff = stage_path_b(plain_adt, binding, old_meta['seed'], old_meta['store'], line,
                                                            replacements[ROOT])
            if alternate:
                # The installed Path B ADT carries this binding: the forward ADT re-stages the same 120 bytes.
                carried = installed_handoff(subprocess.check_output(['mtype', '-i', alternate_esp,
                                                                     '::/' + ROOT + '.adt']))
                assert carried in (None, handoff), f'{pad}: the staged Path B handoff is not the installed one'
            pad_replacements.update({ROOT + '.adt': new_adt, MENU: new_menu})
            print(f'PASS {pad}: forward menu ({VALIDATION_DISABLES}), ADT piano-oryon-prime-pull=1 '
                  f'piano-cpufreq-schedutil=1 piano-vm-mthp64k={args.mthp_mode}'
                  + (f' piano-cpuidle={args.cpuidle}' if args.cpuidle is not None else '')
                  + ''.join(f' {k}={v}' for k, v in (with_wake(args.step, SWEEP_ARGS if args.step >= SWEEP_STEP else None) or {}).items()) + f', Path B handoff {len(handoff)} bytes '
                  f'(binding {nvram_meta["binding_sha256"][:16]})', flush=True)
        layout, extents, unchanged = replace(Fat32Image, old_esp, image, old_meta['files'], pad_replacements)
        logo_record = None
        if args.step >= BOOT_LOGO_STEP:
            # The loader's picture. --boot-logo wins; else the logo is carried forward from the ESP the ledger names.
            if pad in logos:
                try:
                    logo, source = logos[pad].read_bytes(), f'--boot-logo {logos[pad].name}'
                except OSError as error:
                    raise SystemExit(f'--boot-logo {pad}={logos[pad]}: {error}') from None
            elif carried_logo is not None:
                logo, source = carried_logo, f'the installed ESP {ledger["image"]}'
            else:
                _, logo = logo_file(common.fat32_read(installed_image, expected_sha=ledger['sha256'])['files'])
                if logo is None:
                    raise SystemExit(f'{pad}: the installed ESP {ledger["image"]} has no {BOOT_LOGO_PATH} and --boot-logo names '
                                     f'none. Pass --boot-logo {pad}=tooling/installer/boot-logo.pblg or a per-unit rendering.')
                source = f'the installed ESP {ledger["image"]}'
            logo_record = dict(boot_logo(logo), source=source)
            old_pins['boot_logo'] = logo_record
        added = {}
        if args.step >= ESP_FIRMWARE_STEP:
            added = esp_firmware_additions(replacements[ROOT], common.fat32_read(image)['files'], args.firmware_dir)
        firmware_added = sorted(added)
        if logo_record is not None:
            added[BOOT_LOGO_PATH] = logo
        if firmware_added:
            print(f'PASS {pad}: added {len(firmware_added)} pinned firmware file(s) the predecessor ESP lacks: '
                  + ', '.join(firmware_added), flush=True)
        if logo_record is not None:
            print(f'PASS {pad}: boot logo {BOOT_LOGO_PATH} {logo_record["sha256"]} ({logo_record["width"]}x'
                  f'{logo_record["height"]}, {logo_record["bytes"]} bytes) from {logo_record["source"]}: on the forward ESP, '
                  'nothing turns it off', flush=True)
        if added:
            add_esp_files(image, added)
        image_hash = digest(image)
        fat = common.fat32_read(image, expected_sha=image_hash)
        assert not fat['problems'] and all(fat[k] == v for k, v in old_meta['fat32'].items())
        files = fat['files']
        hashes = {name: sha(data) for name, data in files.items()}
        assert hashes == {**old_meta['files'],
                          **{name: sha(data) for name, data in {**pad_replacements, **added}.items()}}
        if args.step >= ESP_FIRMWARE_STEP:
            assert not esp_firmware_additions(replacements[ROOT], files, None)
        new_cmdlines = {**old_meta['cmdlines'], **cmdlines}
        assert common.check_esp_payloads(files, dict(old_meta, cmdlines=new_cmdlines)) == old_meta['ram_window']
        fsck = check_fat(image)
        print(f'PASS {pad}: forward ESP fsck_msdos -n', flush=True)
        for name, wanted in hashes.items():
            assert sha(subprocess.check_output(['mtype', '-i', image, '::/' + name])) == wanted, name
        with tempfile.TemporaryDirectory(dir=out / 'tmp', prefix=f'{pad}-seed.') as folder:
            paths = [Path(folder) / 'before', Path(folder) / 'after']
            for esp, target in zip((old_esp, image), paths):
                with target.open('wb') as stream:
                    subprocess.run(['mtype', '-i', esp, '::/' + SEED], stdout=stream, check=True)
                assert digest(target) == old_meta['seed']['file_sha256'] == expected_seed
            subprocess.run(['/usr/bin/cmp', *paths], check=True)
            if alternate:
                with paths[1].open('wb') as stream:
                    subprocess.run(['mtype', '-i', alternate_esp, '::/' + SEED], stdout=stream, check=True)
                subprocess.run(['/usr/bin/cmp', *paths], check=True)

        rollback = {'image': old_esp.name, 'sha256': old_pins['new']}
        rollback_boot = {'boot_a': old_selector.name, 'esp': old_esp.name, 'sha256': digest(old_selector)}
        rollback_live = prior_live
        if args.step >= INSTALLED_ROLLBACK_STEP:
            # The unit returns to what it runs now: the installed predecessor's ESP (the ledger's image), its live userland and
            # its signed boot_a (the same bytes as the inherited selector: asserted above against the predecessor's pins).
            rollback = {'image': alternate_esp.name, 'sha256': alternate_pad['new']}
            rollback_boot = {'boot_a': old_selector.name, 'esp': alternate_esp.name, 'sha256': digest(old_selector)}
            rollback_live = alternate / f'ul-{alternate_release}/live'
            if derivative is None:
                assert (ledger['image'], ledger['sha256']) == (rollback['image'], rollback['sha256']), \
                    f'{pad}: the ledger does not name the installed predecessor ESP'
            else:
                # The logo ESP the ledger names is that predecessor's ESP plus the logo (checked above).
                assert derivative[0]['sha256'] == rollback['sha256'], \
                    f'{pad}: the ledger names {ledger["image"]}, a logo ESP over {derivative[0]["image"]}, not the installed predecessor ESP'
        (final / 'kernel.macho.adt').write_bytes(files[ROOT + '.adt'])
        (final / 'unixnu.toml').write_bytes(files[MENU])
        metadata = dict(old_meta, image=image.name, variant=f'step3.6.{args.step}', sha256=image_hash,
                        files=hashes, trust={'sha256': sha(trust)}, rollback=rollback)
        if new_kernels:
            metadata['kc'] = {'sha256': new_kernels['kc_sha256'], 'kernel': new_kernels['kernel']}
        metadata['adt'] = dict(old_meta['adt'], path=str(final / 'kernel.macho.adt'))
        if args.step >= FORWARD_BOOT_STEP:
            metadata.update(cmdlines=new_cmdlines, nvram_path_b=nvram_meta)
            if identity_meta:
                metadata['unit_identity'] = identity_meta
            if args.cpuidle is not None:
                metadata['piano_cpuidle'] = args.cpuidle
            metadata['adt'].update(bytes=len(files[ROOT + '.adt']), sha256=sha(files[ROOT + '.adt']))
            old_pins['menu_sha256'] = sha(files[MENU])
        metadata['step36'] = dict(old_meta['step36'], base_sha256=old_meta['sha256'],
                                  base_path=str(old_esp), replaced=sorted(pad_replacements), layout=layout,
                                  **({'added_from_firmware_dir': firmware_added} if firmware_added else {}),
                                  **({'timeout': 3} if args.step >= FORWARD_BOOT_STEP else {}),
                                  changed_ranges=extents, outside_bytes_verified=unchanged,
                                  fat_files_mtype_verified=len(hashes), fsck=fsck)
        if logo_record is not None:
            # As pad_install.py reads a logo ESP's record: the file's SHA-256 is checked against the ESP it ships on.
            metadata['boot_logo'] = {key: logo_record[key] for key in ('path', 'sha256', 'bytes', 'width', 'height', 'source')}
        write(image.with_suffix('.json'), metadata)
        write(final / 'esp.json', dict(metadata, image='esp.img'))
        (final / 'esp.img.sha256').write_text(f'{image_hash}  esp.img\n')
        image.chmod(0o444)
        os.chflags(image, stat.UF_IMMUTABLE)
        (final / 'esp.img').symlink_to(os.path.relpath(image, final))
        (out / f'esp-{release}-{pad}').symlink_to(os.path.relpath(final, out), target_is_directory=True)
        if args.step >= FORWARD_BOOT_STEP and fd_entry is None:
            # The installer's own offline gates, on the forward set: DarwinBoot writes the ADT's memory plan and the
            # signed image carries the FD; the Path B loader and kernel receipts take the new ADT with the unit's Data.
            # (A kit whose firmware volume is the loader's checks the registered loader alone: below.)
            subprocess.run([sys.executable, '-I', REPO / 'tooling/persist/check-fastrpc-boot-pair.py',
                            '--adt', final / 'kernel.macho.adt', '--fd', kit / 'fd' / f'fd-{release}.fd',
                            '--boot-image', selector], check=True)
            subprocess.run(['/bin/sh', REPO / 'tooling/persist/qualify-nvram-pathb.sh', '--check', '--unit', pad,
                            '--record', final / 'esp.json', '--esp', final / 'esp.img', '--firmware', selector],
                           check=True)
        for source in (old_esp, old_esp.with_suffix('.json'), old_selector, selector, unsigned):
            clone(source, local / source.name)
        if alternate:
            for source in (alternate_esp, alternate_esp.with_suffix('.json')):
                clone(source, local / source.name)
        if derivative is not None:
            # The launcher's ledger check admits the installed logo ESP by name (LEDGER_IMG_<step>): its image and record travel.
            for source in (installed_image, derivative_record):
                clone(source, local / source.name)
        rollback_image = local / rollback['image']
        assert digest(rollback_image) == rollback['sha256'], rollback_image
        check_fat(rollback_image)
        os.chflags(rollback_image, stat.UF_IMMUTABLE)
        print(f'PASS {pad}: rollback ESP {rollback["image"]} fsck_msdos -n', flush=True)
        boot_record = read(old_persist / 'boot-v12-s36p15.json')
        boot_record['images'][unsigned.name] = boot_record['images'].pop(unsigned.name.replace(release, 's36p15'))
        boot_record['signed'] = {name: dict(old_pins['signed_boot']) for name in (selector.name, old_selector.name)}
        boot_record.update(rollback=rollback_boot, status='AVB verified offline', **sprites)
        if pad in selectors:
            candidate = selectors[pad].resolve()
            if not candidate.name.endswith('-signed.img'):
                raise SystemExit(f'--selector-v2 {pad}: {candidate.name} is not a NAME-signed.img')
            candidate_unsigned = candidate.with_name(candidate.name.removesuffix('-signed.img') + '.img')
            source_dir = str(candidate.parent)
            for source in (candidate, candidate_unsigned):   # verified from the kit's copies, never in the source folder
                clone(source, local / source.name)
            candidate, candidate_unsigned = local / candidate.name, local / candidate_unsigned.name
            verify_boot(args.avbtool, args.android_boot, keys[pad].resolve() if pad in keys else pubkey, candidate,
                        candidate_unsigned, policy)
            # The DarwinBoot of the candidate takes the forward ESP: the FD pair and the Path B loader receipts.
            subprocess.run([sys.executable, '-I', REPO / 'tooling/persist/check-fastrpc-boot-pair.py',
                            '--adt', final / 'kernel.macho.adt', '--fd', kit / 'fd' / f'fd-{release}.fd',
                            '--boot-image', candidate], check=True)
            subprocess.run(['/bin/sh', REPO / 'tooling/persist/qualify-nvram-pathb.sh', '--check', '--unit', pad,
                            '--record', final / 'esp.json', '--esp', final / 'esp.img', '--firmware', candidate],
                           check=True)
            entry = {'bytes': candidate.stat().st_size, 'sha256': digest(candidate)}
            if fd_entry is not None:
                # Each signed image names the firmware volume inside it: the loader's is the kit's; the inherited selector's
                # is the base kit's.
                entry['fd_sha256'] = fd_entry['sha256']
                for inherited in boot_record['signed'].values():
                    inherited.setdefault('fd_sha256', pins['fd_sha256'])
                boot_record['fd'] = dict(fd_entry)
            boot_record['signed'][candidate.name] = entry
            boot_record['images'][candidate_unsigned.name] = {'bytes': candidate_unsigned.stat().st_size,
                                                              'sha256': digest(candidate_unsigned)}
            old_pins['selector_v2'] = {'signed': {'image': candidate.name, **entry},
                                       'unsigned': {'image': candidate_unsigned.name,
                                                    'sha256': digest(candidate_unsigned)},
                                       'source': source_dir}
            if pad in keys:
                old_pins['selector_v2']['key'] = {'image': keys[pad].name, 'sha256': digest(keys[pad])}
            if args.step >= SELECTOR_INSTALLED_STEP:
                # The unit runs this image: it is the forward boot_a and the recovery pair's boot_a.
                old_pins['selector_v2']['installed'] = True
                rollback_boot = {'boot_a': candidate.name, 'esp': rollback['image'], 'sha256': entry['sha256']}
                boot_record['rollback'] = rollback_boot
                if args.step < BOOT_LOGO_STEP:
                    print(f'PASS {pad}: installed selector {candidate.name} {entry["sha256"]}: AVB, stock footer, FD pair and '
                          'Path B with the forward ESP; the forward and the rollback boot_a (bytes unchanged)', flush=True)
                else:
                    # The loader: the first kit to name it changes the unit's boot_a. The kit's pair keeps it over the
                    # predecessor's plain ESP (it boots, without the logo); the image the unit ran before is the deeper rollback.
                    previous = ((alternate_pad.get('selector_v2') or {}).get('signed') if alternate else None)
                    previous = {'image': previous['image'], 'sha256': previous['sha256']} if previous else {
                        'image': old_selector.name, **old_pins['signed_boot']}
                    old_pins['selector_v2']['previous'] = previous
                    print(f'PASS {pad}: loader boot_a {candidate.name} {entry["sha256"]} (FD {fd_entry["sha256"][:8]}, '
                          f'verified with {"--selector-key" if pad in keys else "the kit\'s key"}): AVB, stock footer, FD pair '
                          'and Path B with the forward ESP; the forward and the rollback boot_a. The unit ran '
                          f'{previous["image"]} {previous["sha256"][:8]} before: the deeper rollback (maintenance session '
                          '`rollback boot-a`)', flush=True)
            else:
                print(f'PASS {pad}: candidate selector {candidate.name} {entry["sha256"]}: AVB, stock footer, FD pair and '
                      'Path B with the forward ESP; registered, written only with --with-selector', flush=True)
        # W-170 (12-24): the boot record names its rollback ESP, so two kits of one step differ in it; from Step 92 it carries the
        # ESP's tag (with the -u<trust> suffix) like the ESP image, or the second kit stops on the first one's persistent copy.
        write(local / (f'boot-v12-{release}-{tag}.json' if args.step >= 92 else f'boot-v12-{release}.json'), boot_record)
        old_pins.update(new=image_hash, rollback=rollback, rollback_boot=rollback_boot,
                        esp_allocated=image.stat().st_blocks * 512,
                        rollback_allocated=rollback_image.stat().st_blocks * 512)
        archive_rollback(rollback_live, kit / 'rollback-userland' / pad, old_pins, status['staging'],
                         digest(live / 'staging/SHA256SUMS'))
        print(f'PASS {pad}: {len(hashes)} FAT files verified, ESP {image_hash}, cmp Data seed {expected_seed}',
              flush=True)

    shutil.copytree(old / 'pad-side', kit / 'pad-side')
    for tool in (REPO / 'tooling/release/verify-abi-plugin-pre-esp.py', REPO / 'tooling/k27/plugin-name.py'):
        shutil.copy2(tool, kit / 'pad-side' / tool.name)
    shutil.copy2(REPO / 'tooling/regress/checks.tsv', kit / 'checks.tsv')
    pins.update(new_kernels)
    if 'kc_26c60_sha256' not in new_kernels:   # a beta1-only kit: the base kit's 26C60 pins are not this kit's files
        for name in ('kc_26c60_sha256', 'kernel_26c60'):
            pins.pop(name, None)
    pins['pads'] = {pad: entry for pad, entry in pins['pads'].items() if pad in pads}
    pins.update(tag=tag, predecessor_stage_sums_sha256=pins['stage_sums_sha256'],
                stage_sums_sha256=digest(live / 'staging/SHA256SUMS'),
                trust_sha256=sha(trust), archive_sha256=status['archive_sha256'],
                apply_sha256=digest(live / 'apply-update.sh'), checks_sha256=digest(kit / 'checks.tsv'))
    if fd_entry is not None:
        pins['fd_sha256'] = fd_entry['sha256']
    write(kit / 'pins.json', pins)
    (kit / 'FINAL-TAG').write_text(tag + '\n')


if __name__ == '__main__':
    main()
