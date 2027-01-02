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

GPU = 'package/PianoA830/adreno830'
SOC = GPU + '/platform/sm8750'
POWER = 'package/PianoPower'
WIFI = 'package/PianoWifi'
NATIVE = {}


def package(name, stems, suffix='cpp'):
    for stem in stems.split():
        NATIVE[f'package/{name}/tests/{stem}_host.{suffix}'] = name


package('NativeGopDisplay', 'gop_color_block gop_dp_head gop_frame_info gop_gpu_presenter '
        'gop_swapinfo_hold gop_timed_present gop_vblank_teardown gop_video_role '
        'gop_power_shot_model gop_vbl_nightshift_stress')
package('PianoDpu', 'dpu_dp_scanout dpu_dp_smmu dpu_flip_ring dpu_initial_mode dpu_vblank_client '
        'dpu_idle dpu_mode_switch dpu_panel dpu_scaler dpu_slice_interactions dpu_snapshot')
package('PianoCdsp', 'cdsp_plan rpmh')
package('PianoIR', 'enc', 'c')
package('PianoIR', 'ir gpi setpower')
package('PianoPolicy', 'sched')
package('PianoPower', 'critical cx_holders ddr_stats wake_on_plug')
package('PianoThermal', 'cpu_icc dram_hold governor_delivery junction schedutil stall_watch stepwise cluster_votes full_idle')
package('PianoUsbHost', 'ucsi xhcihost')
package('PianoWifi', 'addba_churn awdl_control awdl_core awdl_engine awdl_ring irq_sleep msix wifi_link_quality datapath datapath_vht pcie_sleep')
NATIVE['package/PianoA830/board/tests/test_gpu_gmu14_replay.cpp'] = 'board'
NATIVE['package/NativeRamBlock/Test/header-dump.cpp'] = 'store'
NATIVE['tooling/native/piano-wifi-supplicant/tests/managed_host.c'] = 'managed'
NATIVE['tooling/native/gop-shot/tests/gop_cli_host.c'] = 'gop-cli'
for stem in ('pogo_sm8750', 'pogo_uefi_kb', 'pogo_uefi_platform', 'uefi_picker'):
    NATIVE[f'firmware/bootmenu/test/{stem}_test.c'] = 'bootmenu'
for name in ('inventory.cpp', 'mailbox.cpp', 'test_boot_guard.c', 'test_boot_manager.c',
             'test_entries.c', 'test_session.c', 'test_stage0.c', 'test_store.c', 'test_wait.c'):
    NATIVE[f'firmware/bootmenu/guard/tests/{name}'] = 'bootmenu-guard'
for name in ('full_cursor_order.cpp', 'gop_scaled_cursor_host.cpp', 'gop_swap_timeline_host.cpp'):
    NATIVE[f'package/NativeGopDisplay/tests/{name}'] = 'NativeGopDisplay'
NATIVE['package/NativeRamBlock/tests/system-gpt.cpp'] = 'ramblock-gpt'
for name in ('cold-link.cpp', 'cold-path.cpp', 'full_cursor_1227.cpp', 'panelcolour_idle.cpp',
             'panelcolour_rates.cpp', 'panelcolour_wake.cpp', 'sleep-scanout.cpp'):
    NATIVE[f'package/PianoDpu/tests/{name}'] = 'PianoDpu'
NATIVE['package/PianoPower/tests/sleep/sleep_s2idle_coord_host.cpp'] = 'PianoSleep'
NATIVE['tooling/benchmarks/tests/test_bench_host.c'] = 'benchmarks'
NATIVE['tooling/benchmarks/tests/test_modes_host.c'] = 'benchmarks-modes'
NATIVE['userland/piano-thermald/tests/thermal_notify_map.c'] = 'thermald'
NATIVE['userland/piano-thermald/tests/daemon_host.m'] = 'thermald-objc'
# Extra standalone scripts. The value names the wrapper's output directory variable.
SHELL = {}
SHELL['tooling/camera/extension/tests/run-host.sh'] = None
SHELL['package/PianoFastrpc/tests/run-fastrpc-host.sh'] = None
SHELL['tooling/native/fastrpc/tests/sanitize.sh'] = None
PYTHON = set()


# These modules define cases without calling unittest.main(). Direct execution
# returns zero even when every test would fail. Discover just the named module.
CAMERA = 'tooling/native/piano-cam-apps-check'
MOVIE = CAMERA + '/tests/test_movie_host.py'
UNITTEST = {
    'tooling/build/test_content_hash.py', MOVIE,
    CAMERA + '/tests/test_action.py', CAMERA + '/tests/test_frames.py', CAMERA + '/tests/test_grade.py',
    'tooling/native/piano-gui-checks/tests/test_energy_picker.py',
    'tooling/native/piano-gui-checks/tests/test_session_tcc.py',
}


# The key is the source, the value is its scheduled owner and the invocation
# fragment to look for there. Never give a member a separate passing result.
SUITES = {}


def members(owner, folder, files):
    for name in files.split():
        SUITES[folder + '/' + name] = (owner, name)


switch = 'tooling/switch/run-tests.sh'
members(switch, 'firmware/bootmenu/test', 'piano_gh_wdt_test.c')
for name in ('test-bootflag', 'test-bootguard-sdam'):
    SUITES[f'firmware/selector/test/{name}.c'] = (switch, 'make -C firmware/selector test')
members('tooling/persist/test-nvram-path-b.py', 'firmware/nvram/test', 'efi.c path-b.c')
SUITES['package/PianoCamera/tests/camera_af_host.cpp'] = (
    'package/PianoCamera/tests/run-camera-host.sh', 'package/PianoCamera/tests/*_host.cpp')
SUITES['package/PianoDp/tests/dp_sm8750_host.cpp'] = ('package/PianoDp/tests/run-dp-host.sh', 'run dp_sm8750_host')
fastrpc = 'package/PianoFastrpc/tests/run-fastrpc-host.sh'
members(fastrpc, 'package/PianoFastrpc/tests', 'fastrpc_host.cpp')
SUITES['package/PianoFastrpc/tests/process_host.cpp'] = (fastrpc, 'process-suite.sh')
members('tooling/native/fastrpc/tests/sanitize.sh', 'tooling/native/fastrpc/tests', 'fastrpc_port_host.cpp dspqueue_host.cpp rpcmem_free_host.c')
for name in ('battery_heat', 'charge_parity', 'charge_state', 'chargerdata_acsync', 'loan_settle', 'xiaomi_orig_replay',
             'fwset_mca', 'mipps_mca', 'power_buck_health_stress', 'pps_buck_hv2_audit'):
    SUITES[f'package/PianoPower/tests/{name}_host.cpp'] = ('package/PianoPower/tests/run-charge-host.sh', name + '_host')
for name in ('duplex_timing_model_host', 'audio_glink_spkprot_stress_host'):
    SUITES[f'package/PianoAudio/tests/{name}.cpp'] = ('package/PianoAudio/tests/run-audio-host.sh', name)
for name in ('au_4m_host', 'full_capability_model', 'irq_mmio_host', 'core_restart_host', 'full_formats_hevc',
             'full_log_core', 'full_session_geometry_host', 'full_session_queue_host', 'full_session_vt_host',
             'jianying_avc_host', 'lifecycle_host', 'log_line', 'slices_av1_host', 'slices_host'):
    SUITES[f'package/PianoVideo/tests/{name}.cpp'] = ('package/PianoVideo/tests/run-bringup-host.sh', name)
for stem in ('async-snapshot', 'batch', 'concurrent', 'daily', 'dataio', 'depth', 'direct', 'guard',
             'log-quiet', 'persist', 'pipeline', 'power', 'seeddisk', 'serial-parity', 'sparse', 'split',
             'stagepool', 'staging-lifetime', 'volatile-pool', 'volatile-stress', 'volatile'):
    SUITES[f'package/NativeRamBlock/Test/{stem}.cpp'] = ('package/NativeRamBlock/Test/run-tests.sh', stem)
for stem in ('pump_route_host', 'qc_buck_host', 'direct_supply_host', 'qc_direct_host', 'session-stock-buck', 'session-stock'):
    SUITES[f'package/PianoPower/tests/{stem}.cpp'] = ('package/PianoPower/tests/run-charge-host.sh', stem)
for stem in ('data-unmap', 'persist_system', 'persist_writeback', 'unmap-suspend'):
    SUITES[f'package/NativeRamBlock/tests/{stem}.cpp'] = ('tooling/persist/volumes/tests/test_driver.py', stem)
SUITES['package/PianoUsbHost/tests/replay/port_replay_host.cpp'] = ('package/PianoUsbHost/tests/run-port-replay-host.sh', 'port_replay_host')
SUITES['package/PianoBluetooth/tests/stock_h4_host.cpp'] = ('tooling/native/piano-bluetooth/tests/test-start-runtime.py', 'stock_h4_host')
members('tooling/camera/extension/tests/run-host.sh', 'tooling/camera/extension/tests',
        'compat_frame_host.m movie_host.m output_host.c provider_host.m')
members('tooling/native/piano-torch/test-cli.sh', 'tooling/native/piano-torch/tests', 'args_host.c')
members('tooling/native/tests/run-native-utilities-host.sh', 'tooling/native/piano-wifi-controls/tests',
        'country_probe_host.c desktop_gate_host.c')

# Edges that run against the product graph (a driver check using pair tooling).
CONSUMERS = {'tooling/persist/common.py': ['package/NativeRamBlock/Test/header-dump.cpp']}

COPIES = {}
UNAVAILABLE = {
    'tooling/native/npu/anegraph/tests/coreml_layers.m': 'Core ML runtime probe and private layer fixtures',
    'tooling/native/npu/anegraph/tests/espresso_reference.c': 'Espresso network, input tensors and blob names',
    'tooling/native/npu/anegraph/tests/live_text.m': 'Vision Live Text probe for interactive comparison',
    'tooling/native/npu/anehelper/tests/ane_client_probe.m': 'ANE runtime, model and tensors',
    'tooling/native/npu/anehelper/tests/ane_h16_sim.m': 'host h16 simulation helper built by build-h16-sim.sh',
    'tooling/native/npu/anehelper/tests/ane_sweep.m': 'tablet/Mac Vision and Core ML sweep tool built by build-anehelper.sh tools',
    'tooling/native/npu/anehelper/tests/anecut_tool.c': 'manual MIL graph cutting tool taking a model directory argument',
    'tooling/native/npu/anehelper/tests/cpu_segment.m': 'manual CPU segmentation probe built by build-h16-sim.sh',
    'tooling/native/piano-remote/tests/engine_host.c': 'six irext binary fixtures for the mini IR library',
}
for name, needs in {
    'builtin_cache.cpp': 'Turnip ICD, Vulkan and Mesa BLAKE3 headers',
    'deferred_bo.cpp': 'Turnip ICD and hostsim peer',
    'pipeline_cache.cpp': 'Turnip ICD, hostsim and generated NativeTurnipShaders.h',
    'pipeline_cache_ios.cpp': 'iOS Turnip library in the QEMU software peer',
    'plugin_smoke.cpp': 'Turnip bundle, hostsim and glslangValidator',
    'vulkan_smoke.c': 'Turnip ICD, Vulkan headers and hostsim peer',
}.items():
    UNAVAILABLE[f'{GPU}/tests/hostsim/{name}'] = needs

OBSOLETE = {}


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
                        'SPRITE_FLAGS=--bundled-sprites', binary], check=True)
        subprocess.run([binary], check=True)
        return
    if suite in ('NativeGopDisplay', 'PianoDpu'):
        subprocess.run([sys.executable, 'tooling/panel/panel-tables.py', 'header', 'data/panel',
                        tmp / 'PanelTables.h'], check=True)
        includes.insert(0, tmp)
        includes.extend(['package/NativeGopDisplay', 'package/PianoDpu', 'package/include'])
        if stem == 'dpu_dp_scanout_host':
            sources.append('package/PianoDpu/DpuDpScanout.cpp')
    elif suite == 'bootmenu-guard':
        includes.extend(['firmware/bootmenu/guard', 'package/include'])
    elif suite in ('ramblock-gpt', 'PianoSleep', 'PianoPower'):
        includes.append('package/include')
    elif suite == 'benchmarks-modes':
        flags.extend(['-framework', 'CoreFoundation', '-framework', 'CoreGraphics', '-framework', 'IOKit'])
    elif suite == 'thermald-objc':
        flags.extend(['-fobjc-arc', '-framework', 'Foundation', '-framework', 'IOKit'])
    elif suite == 'PianoIR':
        includes.extend(['package/PianoTouch', 'package/PianoDwc3', 'package/include'])
        if stem in ('gpi_host', 'setpower_host'):
            includes.insert(0, source.parent / 'hostkit')
        if stem != 'enc_host':
            sources.append('package/PianoTouch/GeniSpi.c')
    elif suite == 'PianoCdsp':
        includes.extend([POWER, SOC, 'package/include', 'package/common'])
        sources.append(POWER + '/QcomRpmh.c')
        sources.append('package/PianoCdsp/PianoCdspPlan.c')
        if stem == 'rpmh_host':
            sources.append(SOC + '/Sm8750Rpmh.c')
        else:
            sources.extend(POWER + '/' + name + '.c' for name in ('QcomGlink', 'QcomSmp2p', 'Sm8750Scm'))
    elif suite == 'PianoThermal':
        includes.extend(['package/include', SOC])
        if stem == 'cpu_icc_host':
            includes.insert(0, source.parent / 'cpu_icc_kernel')
            sources.append(SOC + '/Sm8750Rpmh.c')
    elif suite == 'PianoUsbHost':
        includes.extend(['package/PianoDwc3', POWER])
    elif suite == 'PianoWifi':
        includes.extend(['package/include', POWER, SOC])
        if stem in ('awdl_control_host', 'awdl_engine_host'):
            sources.extend([WIFI + '/awdl/nw_awdl_proto.c', WIFI + '/awdl/nw_p2p_awdl.c'])
    elif suite == 'board':
        includes.extend([source.parent / 'host-include', GPU, GPU + '/tests', SOC, 'package/include'])
        flags.extend(['-DADRENO830_HOST_TEST', '-DADRENO830_MACOS'])
        sources.extend([SOC + '/Sm8750Tsens.c', GPU + '/A830Dcvs.cpp', GPU + '/A830PowerState.cpp',
                        GPU + '/A830Recovery.cpp'])
        args.append(source.parent / 'fixtures/gmu14')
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
    compiler = cc if source.suffix in ('.c', '.m') else cxx
    subprocess.run([*compiler, *flags, source, *objects, '-o', binary], check=True)
    if suite == 'store':
        # No image builder or UniXNU checkout is needed for the codec.
        sys.path.insert(0, str(Path('tooling/persist').resolve()))
        import common
        identity = bytes(range(32)).hex()
        for flags, flattened in ((0, 0), (1, 17)):
            actual = subprocess.check_output([binary, '128', identity, '3', str(flags), str(flattened)])
            if actual != common.store_header_block(128, identity, 3, flags, flattened):
                raise ValueError(f'store header mismatch for flags {flags}')
    else:
        subprocess.run([binary, *args], check=True)


if __name__ == '__main__':
    native(sys.argv[1], Path(sys.argv[2]))
