#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Piano host recipes missing from filename and single-line discovery.

Only the host portions of the native recipes belong here. Never invoke a
kext builder for a unit test. All generated files live under the suite TMPDIR.
"""
import os
from pathlib import Path
import subprocess
import sys

DIRECT = 'tooling/metal/direct-a830'
GPU = 'package/PianoA830/adreno830'
SOC = GPU + '/platform/sm8750'
POWER = 'package/PianoPower'
WIFI = 'package/PianoWifi'
NATIVE = {}


def package(name, stems, suffix='cpp'):
    for stem in stems.split():
        NATIVE[f'package/{name}/tests/{stem}_host.{suffix}'] = name


package('NativeGopDisplay', 'gop_color_block gop_dp_head gop_frame_info gop_gpu_presenter gop_late_boost '
        'gop_swapinfo_hold gop_timed_present gop_vblank_teardown gop_video_role '
        'gop_power_shot_model gop_vbl_nightshift_stress')
package('PianoDpu', 'dpu_dp_scanout dpu_dp_smmu dpu_flip_ring dpu_initial_mode dpu_vblank_client '
        'dpu_idle dpu_mode_switch dpu_panel dpu_slice_interactions dpu_snapshot')
package('PianoCdsp', 'cdsp_plan rpmh')
package('PianoIR', 'enc', 'c')
package('PianoIR', 'ir gpi setpower')
package('PianoPolicy', 'sched')
package('PianoPower', 'critical wake_on_plug')
package('PianoThermal', 'cpu_icc governor_delivery junction schedutil stall_watch stepwise')
package('PianoUsbHost', 'ucsi xhcihost')
package('PianoWifi', 'addba_churn awdl_control awdl_core awdl_engine awdl_ring irq_sleep msix wifi_link_quality')
NATIVE['package/PianoA830/board/tests/test_gpu_gmu14_replay.cpp'] = 'board'
NATIVE['tooling/native/piano-wifi-supplicant/tests/managed_host.c'] = 'managed'
NATIVE['tooling/native/gop-shot/tests/gop_cli_host.c'] = 'gop-cli'
for stem in ('piano_tools', 'pogo_sm8750', 'pogo_uefi_kb', 'pogo_uefi_platform', 'uefi_picker'):
    NATIVE[f'firmware/bootmenu/test/{stem}_test.c'] = 'bootmenu'
for stem in ('00-declared-uses-verify', '01-format-catalog', '02-subresources', '03-slot-writer', '04-access-order'):
    NATIVE[f'{DIRECT}/tests/{stem}.cpp'] = 'direct'

# Extra standalone scripts. The value names the wrapper's output directory variable.
SHELL = {f'{DIRECT}/{name}/test_{name}.sh': variable for name, variable in (
    ('blit', 'BLIT_OUT'), ('cache', 'DIRECT_CACHE_TEST_OUT'), ('rop', 'ROP_OUT'), ('vfd', 'VFD_OUT'))}
SHELL['tooling/camera/extension/tests/run-host.sh'] = None
SHELL['tooling/native/fastrpc/tests/sanitize.sh'] = None
PYTHON = {'userspace/direct-metal/test-metrics.py', 'userspace/direct-metal/test-policy.py'}


def native(path, tmp):
    """Compile C dependencies as C and link only the objects used by this model."""
    source = Path(path)
    suite = NATIVE[path]
    stem = source.stem
    binary = tmp / 'check'
    args, flags, sources = [], [], []
    includes = [source.parent.parent]
    if suite == 'bootmenu':
        # Only the native mock target. Disable discovery of private artwork.
        binary = tmp / stem.replace('_', '-')
        subprocess.run(['make', '-C', 'firmware/bootmenu', f'OUT={tmp}', 'PRIVATE_SPRITE_DIR=',
                        'SPRITE_FLAGS=--allow-neutral-sprites', binary], check=True)
        subprocess.run([binary], check=True)
        return
    if suite in ('NativeGopDisplay', 'PianoDpu'):
        subprocess.run([sys.executable, 'tooling/panel/panel-tables.py', 'header', 'data/panel',
                        tmp / 'PanelTables.h'], check=True)
        includes.insert(0, tmp)
        if suite == 'NativeGopDisplay':
            includes.append('package/PianoDpu')
        if stem == 'dpu_dp_scanout_host':
            sources.append('package/PianoDpu/DpuDpScanout.cpp')
    elif suite == 'PianoIR':
        includes.extend(['package/PianoTouch', 'package/PianoDwc3', 'package/include'])
        if stem in ('gpi_host', 'setpower_host'):
            includes.insert(0, source.parent / 'hostkit')
        if stem != 'enc_host':
            sources.append('package/PianoTouch/GeniSpi.c')
    elif suite == 'PianoCdsp':
        includes.extend([POWER, SOC, 'package/include', 'package/common'])
        sources.append(POWER + '/QcomRpmh.c')
        if stem == 'rpmh_host':
            sources.append(SOC + '/Sm8750Rpmh.c')
        else:
            sources.append('package/PianoCdsp/PianoCdspPlan.c')
            sources.extend(POWER + '/' + name + '.c' for name in ('QcomGlink', 'QcomSmp2p', 'Sm8750Scm'))
    elif suite == 'PianoThermal':
        includes.extend(['package/include', SOC])
        if stem == 'cpu_icc_host':
            sources.append(SOC + '/Sm8750Rpmh.c')
    elif suite == 'PianoUsbHost':
        includes.extend(['package/PianoDwc3', POWER])
    elif suite == 'PianoWifi':
        includes.append('package/include')
        if stem in ('awdl_control_host', 'awdl_engine_host'):
            sources.extend([WIFI + '/awdl/nw_awdl_proto.c', WIFI + '/awdl/nw_p2p_awdl.c'])
    elif suite == 'board':
        includes.extend([source.parent / 'host-include', GPU, GPU + '/tests', SOC, 'package/include'])
        flags.extend(['-DADRENO830_HOST_TEST', '-DADRENO830_MACOS'])
        sources.extend([SOC + '/Sm8750Tsens.c', GPU + '/A830Dcvs.cpp', GPU + '/A830PowerState.cpp',
                        GPU + '/A830Recovery.cpp'])
        args.append(source.parent / 'fixtures/gmu14')
    elif suite == 'direct' and stem == '02-subresources':
        sources.append(DIRECT + '/tex/DirectTextureDescriptors.cpp')
    elif suite == 'gop-cli':
        flags.extend(['-D_DARWIN_C_SOURCE', '-framework', 'CoreFoundation', '-framework', 'CoreGraphics',
                      '-framework', 'ImageIO'])
        args.append(tmp / 'frame.png')
    flags.extend(['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'])
    flags.extend('-I' + str(directory) for directory in includes)
    cc = [os.environ.get('CC', 'cc'), '-std=c11']
    cxx = [os.environ.get('CXX', 'c++'), '-std=c++20', '-pthread']
    objects = []
    for extra in sources:
        if extra.endswith('.c'):
            obj = tmp / (Path(extra).stem + '.o')
            subprocess.run([*cc, *flags, '-c', extra, '-o', obj], check=True)
            objects.append(obj)
        else:
            objects.append(extra)
    compiler = cc if source.suffix == '.c' else cxx
    subprocess.run([*compiler, *flags, source, *objects, '-o', binary], check=True)
    subprocess.run([binary, *args], check=True)


if __name__ == '__main__':
    native(sys.argv[1], Path(sys.argv[2]))
