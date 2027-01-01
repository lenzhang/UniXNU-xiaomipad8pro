#!/usr/bin/env python3
"""Assemble the Direct Metal live overlay and additive static trust cache."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tomllib

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/userland'))
import stage

_plugin_spec = importlib.util.spec_from_file_location('plugin_name', REPO / 'tooling/k27/plugin-name.py')
plugin_name = importlib.util.module_from_spec(_plugin_spec)
_plugin_spec.loader.exec_module(plugin_name)

MERGE_91 = '644588670adc9442075a9bccb96f293c93631a33'
MERGE_101 = 'eeaf02f3946230b244ebed021d99953abd336f86'
MERGE_103 = '6c220853a9876dd2368625b7fb5406f579c507dc'
MERGE_114 = '361f1e291e917c65af2d6996384434b4dd7816b0'
MERGE_127 = '97834acb69374a231ea097ad97896ee6dff37e00'
MERGE_132 = '0be5a6ff0f9da1cda4847457d21780e01cf82d33'
# The Merge #154 producer of Step 3.6.23 (sol/astra-gpu-uche-wb-cohtest-unleash), pinned by its signed bytes below.
DIRECT_SOURCE_23 = '4aacb16e59601ab27369d472a4bd1ba37bd69b54'
# The Merge #158 producer of Step 3.6.24 (sol/astra-direct-ir3-accel + xr10), pinned by its signed bytes below.
DIRECT_SOURCE_24 = '0d747e02438c22232c37167b331817caed6bcc05'
# The Merge #168 producer of Step 3.6.25 (the Direct Metal chunk-retirement fix), pinned by its signed bytes below.
DIRECT_SOURCE_25 = '3e1b9ff2b56babf81f1d4e7292958c587e002f62'
# The unified Merge #207 producer of Step 3.6.26, built at Merge #208 (BUILD-s36p26-metal-m207.md), pinned by its signed
# bytes below.
DIRECT_SOURCE_26 = '556ad9a3e91b1f0a95ee72b9e20c8af812057c03'
# Step 3.6.27 (pad1) carries the Step 3.6.26 Direct Metal producer unchanged: its release changes kexts, two userland units and
# the ADT, not the GPU userland.
DIRECT_SOURCE_27 = DIRECT_SOURCE_26
# Step 3.6.28 (pad1) changes only the kernel collection (PianoPower): it carries the same producer.
DIRECT_SOURCE_28 = DIRECT_SOURCE_27
DIRECT_SOURCE_29 = DIRECT_SOURCE_28   # Step 3.6.29 (pad1): the Direct producer of Step 3.6.26, the Hybrid ICD rebuilt
# Step 3.6.30 (pad2): the unified producer built at claude/next b82d1307e (Direct native-vector 9fe27ce6e, NAM memoryless NO
# f5e11a390, the compositor's native-resolution image block 65e94b9cd) with the Turnip ICD of Mesa patch 0033 (WindowServer
# prefer_sysmem), the recipe of the S36p26 m207 producer.
DIRECT_SOURCE_30 = 'b82d1307ead1f6c987c79b969198c620cefc67fc'
# Step 3.6.31 (pad2): the same recipe at claude/next 0e7927172, which adds frontend patch 0161 (WindowServer's ws_main_thread
# takes NativeGopDisplay's display hold, 5e39b1644); Direct and Turnip sources are unchanged since b82d1307e.
DIRECT_SOURCE_31 = '0e792717282f67d0d1865d8977c316a2ec3eefd7'
# Step 3.6.32 (pad2): the Step 3.6.31 Metal producer, not rebuilt: 0e7927172..f6de68c73 changes no Metal, Direct or Turnip source
# (only NativeGopDisplay, PianoThermal and the release tools); the staged bundles are S36p31's bytes.
DIRECT_SOURCE_32 = DIRECT_SOURCE_31
# Step 3.6.33 (pad2): the installed lineage without frontend 0161 (d053ab685, merged as 3e4525aac): WindowServer takes no display hold.
DIRECT_SOURCE_33 = 'd053ab6858a6abb38147413bfa31e830cc7fe731'
# Step 3.6.34: claude/next d37ec8d29 = the S36p33 producer + Direct AIR subgroup caps (8d1a68398) + plugin 0018 (WindowServer CA
# pacing on) + frontend 0162 (WindowServer per-command-buffer IOSurface use counts).
DIRECT_SOURCE_34 = 'd37ec8d29431725c37f3b98fecf44c5824c398e5'
# Step 3.6.35: claude/next e25f89d3e = the S36p34 producer + the guarded tile shuffle (direct-a830, 92e19bd48) + frontend 0163
# (RenderStateCache in NBRenderEncoder). No Metal input changed from e25f89d3e to the release commit.
DIRECT_SOURCE_35 = 'e25f89d3ec2fd4bb0e693fa1956f974a408c4e29'
BUNDLE = plugin_name.definition(REPO / 'package/PianoA830/adreno830/NativeAdrenoABI.h')[1] + '.bundle'
GPU_UNIT = 'gpu-' + BUNDLE.removesuffix('.bundle').lower()
MACHOS = ('NativeAdrenoMetal', 'libpiano_a830_direct.dylib', 'libvulkan_freedreno.dylib')
COMPILER = 'libpiano_a830_compiler.dylib'   # the driver's compiler, which Metal's compiler service loads from beside it
EXPECTED = {
    'Contents/MacOS/NativeAdrenoMetal': 'a2ddc5b26148728f9a0474d9180e713960347f28d1417c09c35f17029db795ab',
    'Contents/MacOS/libpiano_a830_direct.dylib': 'a5f37de10f92776d642b4c38bdd89b1c5fb5123f4ce0ac19b54b1cf65e56c0ee',
    'Contents/MacOS/libvulkan_freedreno.dylib': 'ea1b5039313b010fe5024f139dd9ec1b47e2b822e106eaaa0688cc4ce1c07d87',
    'Contents/Resources/gpu_bvh.metallib': 'b7da88aae0b20968aec6da9a99e02b12d0f307c7b18a68e4d2eb1b9aeab3da97',
}
EXPECTED_BENCH = ('piano-direct-metal-compute', 'piano-metal-baseline', 'libpiano_a830_direct.dylib')
# The signed Unified and Pure Zero-Vulkan producers of each step, by release step.
UNIFIED_EXECUTABLES = {
    20: {
        'hybrid': '8443f389a4f1a27d450d75a37e471ab71a4362609aa8821cecb4f699351bc732',
        'pure-direct': 'e3fb989082643f7ac56565cfeb0e8231e5c51b83feabfa70881b337dede1a5af',
    },
    21: {
        'hybrid': '036140a18aa386e453878e0fa4d640d7fd18432666166cc0d1efc7d02ffdf3cd',
        'pure-direct': '1ed227c8c7937a7c7df71b59f70efabf36f94fc696df74e03429c3dc550124bc',
    },
    22: {
        'hybrid': '5d076124dd86c4b02f338a41e1c0770fdea84f00bdae6183bdc7b8635f2d9274',
        'pure-direct': '7dbd74afc339f764dcf465e84f7ac96eec87f6ede5643d548f4a86ea15e88e0c',
    },
    23: {
        'hybrid': '3241f438d1f68c6f7fbcbdbbd5108bce8ed3b4e0a84a44d151aed2f759222376',
        'pure-direct': '2f4b1e9c9e004a648c83b6fc1370c2fd2edcd17c1ca6669963363783d1c25bf5',
    },
    24: {
        'hybrid': '1339db75c6a62bd92ea6b1a4adb27f0c0700fffb8c438efba3e287d929489ad3',
        'pure-direct': 'db16403bbd80f1f1301445d3a9d8006e36ca89209da237c007af5f84f5799f0f',
    },
    25: {
        'hybrid': '52bfab33fe6d3f031067885effcceb7b065c62cfc459e25afa8f1802ec0c1723',
        'pure-direct': 'e9457571248df518f2d424689dc49354d7b3839e34fe1f1ee9e5ae9ac49de7ef',
    },
    26: {
        'hybrid': '9d8f21c97dc426a5e147c7dac5662b28715579b2d0f00c08d9a43c9cb7383eb5',
        'pure-direct': 'a674c3153fb2f5ffd35813efc47199c9e51c0a1b8a3953a423fd2d9bce87ddee',
    },
}
UNIFIED_EXECUTABLES[27] = UNIFIED_EXECUTABLES[26]
UNIFIED_EXECUTABLES[28] = UNIFIED_EXECUTABLES[27]
# Step 3.6.29: the #207 producer with the Hybrid Turnip ICD rebuilt at claude/next 1463f97e7 (Mesa patch 0025 without its two
# GMEM-forcing rules; build-turnip-a830.sh --icd-only on the s36p15 release Mesa base, which rebuilds the installed ICD 483089af
# byte for byte at fa36699fb) and the Hybrid bundle re-signed: a new Hybrid executable, the same Pure one and Direct dylib.
UNIFIED_EXECUTABLES[29] = {'hybrid': 'a95bbb15aab5847f1b65fe8d67976f739f7e15d0fbe60e2d06426f312afa2d1d',
                           'pure-direct': UNIFIED_EXECUTABLES[28]['pure-direct']}
# Step 3.6.30 (pad2): both bundles relinked at b82d1307e (DIRECT_SOURCE_30), the Hybrid one around the Mesa 0033 Turnip ICD
# (sha256 0596879d); the benchmark set is the same direct-a830 build.
UNIFIED_EXECUTABLES[30] = {'hybrid': 'b6e97198b9295d84fefcdb835f3dfc2454de22d57d6067b2336748d30da90007',
                           'pure-direct': '5035a31ebeec1f01f0b54b070af0fa3e2ba273026189312446628e91add00853'}
# Step 3.6.31 (pad2): both bundles relinked at 0e7927172 (DIRECT_SOURCE_31: frontend 0161 in the Hybrid one), the same Mesa 0033
# ICD 0596879d; the Direct dylib rebuilt (NativeAdrenoPublish.h of the LLCC readback change), the benchmark set its @rpath copy.
UNIFIED_EXECUTABLES[31] = {'hybrid': 'fd7e85e11ec8e26eed94c7c23c0aa52e93aaca109b27cdcdd16f521446484a4a',
                           'pure-direct': 'faaac73b670e5db8b4c761114e34c74ffd9ff78f945eb922c8fea056f246cc30'}
# The signed Direct dylib that both bundles of a step carry, by release step. The producers of Step 3.6.22 and
# Step 3.6.23 stage it beside the bundles as well.
DIRECT_DYLIBS = {
    22: '9a96b48bf4ae02bb4043d207719d7ffa6c7afedcde5595509707e9ff825ff76b',
    23: 'b10e5a79c760825a33d6626bf1c03db97f6920e4312ffad816eecb1af4a74934',
    24: '73d197f390ffbf3562f0b434d4e0f1bdd521f06ba866024283aed3415e4f658b',
    25: 'b70037ad452030078d937f974b178d9928739d70279d3987fe6dc845463ec7dc',
    26: '7a8dcbf30ade8711655badd621a4eca2067e94eb62cb1c5a37c5f12ff2910ddf',
}
DIRECT_DYLIBS[27] = DIRECT_DYLIBS[26]
DIRECT_DYLIBS[28] = DIRECT_DYLIBS[27]
DIRECT_DYLIBS[29] = DIRECT_DYLIBS[28]
DIRECT_DYLIBS[30] = '3f6702592dc03ab1b580599391905cde6b79f2e3cd7da2de5d55d85e5cf1d247'
DIRECT_DYLIBS[31] = '6b6137708fe822918b3773144a74a60489f1a51abc4d2d90da7a2da33b5e5d68'   # NativeAdrenoPublish.h (d89e1977a)
# Step 3.6.32 (pad2): S36p31's staged producer as is (Hybrid fd7e85e1, Pure faaac73b, Direct 6b613770, ICD 0596879d).
UNIFIED_EXECUTABLES[32] = UNIFIED_EXECUTABLES[31]
DIRECT_DYLIBS[32] = DIRECT_DYLIBS[31]
# Step 3.6.33 (pad2): both bundles relinked at d053ab685 without frontend 0161, the same Mesa 0033 ICD 0596879d; the Direct dylib
# rebuilt from unchanged sources in that worktree (the benchmark set its @rpath copy 4497dc09).
UNIFIED_EXECUTABLES[33] = {'hybrid': 'fd7e0c1068eca4b6b9531179caa3cdff62d6d653234ac5b1ddde8e0841e2898a',
                           'pure-direct': '2834f98651f1ea4cb2c7345a98d7f906b3c2b350e4d75a81a9a84512c8f3af67'}
DIRECT_DYLIBS[33] = 'ea6d874f465715232b206767925faae031378e32cf8f9fa386f7d5a24527d42d'
UNIFIED_EXECUTABLES[34] = {'hybrid': '0cf521b3e1f07e46f17f5ee36392b7212d9d040461e92a04439f2dc283e85993',
                           'pure-direct': 'e17d64ec9babb267eb16410bf5027b373cd7e972a70298c7f2f482a41d2df1b5'}
DIRECT_DYLIBS[34] = '7706ce6656831f38762d2bd2318f15d3047fe8005f63d975af4afc6dace91f64'
UNIFIED_EXECUTABLES[35] = {'hybrid': '74989b527154675d46c7d5e6f4ee5b001e166be0a5ee4b3344f77998c80cb093',
                           'pure-direct': 'e83def293a9a0d6571a5afce00e4015cb24d8a941b830d025cda14273269cfd3'}
DIRECT_DYLIBS[35] = '3e3614e515f1355a301d01007e971c926916b7808c1cd9d581f194ce027a939c'
# Step 3.6.36: the S36p35 Metal producer unchanged (no Metal input changed from e25f89d3e to the release commit; the
# kernel k27 0164-0168 and the ICD input key landed); its Hybrid ICD rebuilt at the release tree reproduced 0596879d,
# and the producer carries that build's input record.
DIRECT_SOURCE_36 = DIRECT_SOURCE_35
UNIFIED_EXECUTABLES[36] = dict(UNIFIED_EXECUTABLES[35])
DIRECT_DYLIBS[36] = DIRECT_DYLIBS[35]
# Step 3.6.37 (owner 2026-12-15, "remove Vulkan outright"): no Vulkan in the userland. The GPU unit installs the Pure Direct
# bundle (relink-plugin.sh --no-vulkan-icd: no translator bridge, no Turnip ICD, -DPIANO_NO_VULKAN_ICD=1, so every process,
# WindowServer included, opens the Direct device) at the app-library path and its addons links; nam-gl-compiler (the Hybrid
# frontend's GLCoreIR helper) and the separate /private/var/piano/direct-pure copy leave the manifest, so the pad's userland
# installer retires their files. The producer stages pure-direct/ only: no Hybrid, no ICD and no ICD input record.
NO_VULKAN_STEP = 37
DIRECT_SOURCE_37 = 'e7cab2abc3ece2c6869f837ac63c0d947de7621c'
UNIFIED_EXECUTABLES[37] = {'pure-direct': '1340fdbbf4367db6ffee5db6fa8f6077b62450fd59c436019d2d1a1162a58e35'}
DIRECT_DYLIBS[37] = 'b8cd08a2e65a7c413d2b8502a21b8a7736b583df37dacc940e9a78fbac580259'
# {release step: installed predecessor step}. A release reads the installed trust through --step<N>, where N is this
# table's entry: the kit's ul-s36p<N>/live and K-s36p<N>.macho.trustcache. Step 3.6.24 was held at NO-GO and never
# installed, so Step 3.6.25 follows the installed Step 3.6.23 through the same --step23 as Step 3.6.24, not the step
# before it. Step 3.6.26 follows the installed Step 3.6.25 (its Path B ESPs) through --step25, and Step 3.6.27 the installed
# Step 3.6.26 through --step26; Step 3.6.28 the installed Step 3.6.27 through --step27.
INSTALLED_PREDECESSOR = {19: 18, 20: 19, 21: 20, 22: 21, 23: 22, 24: 23, 25: 23, 26: 25, 27: 26, 28: 27, 29: 28, 30: 29, 31: 30, 32: 31, 33: 32, 34: 33, 35: 34, 36: 35, 37: 36, 38: 37, 39: 38, 40: 39, 41: 40, 42: 41, 43: 42, 44: 43, 45: 44, 46: 45, 47: 46, 48: 46, 49: 48, 50: 48, 51: 50, 52: 50, 53: 51, 54: 52, 55: 54, 56: 54, 57: 54, 58: 54, 59: 54, 60: 54, 61: 54, 62: 54, 63: 54, 64: 54, 65: 64, 66: 65, 67: 66, 68: 67, 69: 68, 70: 69, 71: 70, 72: 71, 73: 72, 74: 73, 75: 74, 76: 75, 77: 76, 78: 77, 79: 78, 80: 79, 81: 80, 82: 81, 83: 82, 84: 83, 85: 84, 86: 85, 87: 86, 88: 87, 89: 88, 90: 89, 91: 90, 92: 91}
# From Step 3.6.29 on a release can be built for a unit whose installed line is an earlier step than the table names
# (--predecessor-step N, with --stepN: pad2 runs Step 3.6.26 while pad1 runs Step 3.6.28b). The same content, the unit's own
# installed predecessor as the live stage the installer admits and as the recovery pair. --predecessor-step may name the step
# itself: a respin (S36p29b) over the installed kit of the same step (pad2's S36p29), with --step29 that kit.
UNIT_PREDECESSOR_STEP = 29
# Step 3.6.38 (2026-12-15): pad1's re-roll over its installed Step 3.6.37, which carried the 5bf1e1d04 producer and with it
# the unset-function-constant P0 of the wsd-fat-metallib review (every unset constant zeroed, so is_function_constant_defined
# defaults broke). The Step 3.6.37 producer as pinned above (b224564e6, claude/next d56387058): the same userland pad2's
# Step 3.6.37 carries.
DIRECT_SOURCE_38 = DIRECT_SOURCE_37
UNIFIED_EXECUTABLES[38] = dict(UNIFIED_EXECUTABLES[37])
DIRECT_DYLIBS[38] = DIRECT_DYLIBS[37]
# Step 3.6.39 (2026-12-15): pad1's re-roll over its installed Step 3.6.38. The producer claude/next 5cf181e12: the Direct
# Stencil8/D32S8 path and the format/texture-type work (3cfbb38d6, the RenderBox Stencil8 spin), the J4 compute constant retry
# (45d036780), install.sh's staged-bundle retirement (ab1e4cdda: no seed-adopted Vulkan link put back), the IOSurface use
# count held only in flight (504bec3ae) and the coop-fill widening (7e98b6b80).
DIRECT_SOURCE_39 = '5cf181e121bcac5bb5bb0938c76a5996ad85bb5f'
UNIFIED_EXECUTABLES[39] = {'pure-direct': 'a6812be683a7aa381ece159a888d23742144cbf88904330cc19f1cb62b3ab0ce'}
DIRECT_DYLIBS[39] = 'b90a89d4d027715dbf6928b6e4f1da539dadcf2b9e4f48ebd7a47f0325b900a0'
# Step 3.6.40 (2026-12-15): pad1's re-roll over its installed Step 3.6.39. The producer eed0a4859 (claude/next 494d97ad9 =
# 5cf181e12 + the ws-direct gate, the guarded v4 join, MPS GEMM, argument-buffer/function tables and the ws-ios refusals; plus
# the used_mask VFD fix 480f90bbf: a VS may read more components than its vertex format, VFD defaults 0).
DIRECT_SOURCE_40 = 'eed0a4859082bdced1bbcdfcf51c2f1322e789ef'
UNIFIED_EXECUTABLES[40] = {'pure-direct': '973145589ac10d6cd3e349a10d95cb0144c1380a1f39450e8ebac215e37b267f'}
DIRECT_DYLIBS[40] = 'b3e2cb37447513a7509b6ba2c13fa4e7d68c365c42a4811c63588eb8ffdad241'
# Step 3.6.41 (2026-12-15): pad1's re-roll over Step 3.6.40 and pad2's over its Step 3.6.37 (--predecessor-step 37). The
# producer claude/next c9f8d9a24: S36p40's eed0a4859 plus the
# writable slots / VFT (2b7d53134), dm05 + residency (f11a51411), the syslib harness (fa7e2972e) and Direct generateMipmaps
# (a66d42eac, the Apple-measured odd-level filter), Direct counter sets/heaps (ab9686aa6) that never throw (c9f8d9a24), the Path
# Tracer unbound-slot defaults (35e6f880b), rust-repro (bcb311765) and the GB7.1 perf-gate tooling.
DIRECT_SOURCE_41 = 'c9f8d9a2458cfda6e1b9fca8f1e57609f1150134'
UNIFIED_EXECUTABLES[41] = {'pure-direct': '0d57293a6acf55879b71fc648b1fdee28c171735161e6e339d66f67648dea5d6'}
DIRECT_DYLIBS[41] = 'da38c635f66d7dfab384f416e0e411bc299ca17fe7b7e594fc1196e07c7703bc'
# Step 3.6.42 (2026-12-16): both units' re-roll over their installed Step 3.6.41. The producer claude/next (pinned below by
# the restage): S41's c9f8d9a24 plus the ICB pipeline flag, narrow storage, dm-06/07/79, J4, the WindowServer shared-event
# fix (eventPort round trip, foreign waits/signals) and the RenderBox FBF fix. The Direct frontend + dylib pair cannot be
# live-applied (bindfs keeps replaced vnodes; the boot re-stages the frontend), so it ships as this userland release.
DIRECT_SOURCE_42 = '7377fd57fe266bcd24a0e10b673f4698aba979d9'
UNIFIED_EXECUTABLES[42] = {'pure-direct': 'aaefdfdc0af79a90e72be4e5c33030cd9fcfa0fbe2936a58b098ad3044e2cd56'}
DIRECT_DYLIBS[42] = '64f96808ab5c543cff3e4e63cfea7b362e29ee9a01d8ce57bdd724c7533f2b36'
# Step 3.6.43 (2026-12-16): the first batched KC + userland release after S42: the fence-recovery stack (kext + Direct),
# hazard-trace, XR clear, iconservices targetDeviceArchitecture, dm-12/dm-08, waitfence split counters, and the CPU batch2
# kernel bits (LLCC, ac-weak, soft-ladder stop 3), with its own audited collections (KC map 43 -> 43).
DIRECT_SOURCE_43 = '10d53dabfdc69b66bfffbfd0bde9f1c0c3ab67b7'
UNIFIED_EXECUTABLES[43] = {'pure-direct': '684b0d4bd6f8af7796724714216506833319bd1f1e3eb6f3e23ecdf8c0a5da64'}
DIRECT_DYLIBS[43] = '8c8335677a1761e2a51014446490ebb2427221cb21dad3dac6701142d5a2d8e3'
# Step 3.6.44 (2026-12-16): pad1's KC + userland release over the installed Step 3.6.43: the debounced raw entry of the
# fullopp soft down-step (the S43 GPU hard exits), FBF sync/readback, compute/blit WaitFence recovery, the GEMM recognizer
# fix and dm-11, with its own audited collections (KC map 44 -> 44).
DIRECT_SOURCE_44 = 'c302790e603d45c790f14d371ce0cad4af8f6a57'
UNIFIED_EXECUTABLES[44] = {'pure-direct': '770b6d02c5cab80946f2fc7e0bcf3c82b083cb5beddc4333bd0d6a612b3cc5a5'}
DIRECT_DYLIBS[44] = 'ebee20c70e5e0751dd868f3dd11c8d5f449848dfaeb4cc6bbe948cc8a7cf3a4d'
# Step 3.6.45 (2026-12-16): the userland-only respin of Step 3.6.44 (same kernel and KC batch 1140cdb5, KC map 45 -> 44):
# the landed loop-unroll (313d49aab) and the runtime Direct trace trigger; pad1 over its installed S36p44, pad2 over S36p41.
DIRECT_SOURCE_45 = '19e38deadb8d7d4cb8d303d1876524f7166bc5a2'
UNIFIED_EXECUTABLES[45] = {'pure-direct': 'f4304398eb92604e20902dfbb0477ebfa7f8e85ccafe80fc60c0d3fd4fada3bf'}
DIRECT_DYLIBS[45] = 'd84ad4c3f2b2fbb458092fccf2c47cf4d88acc1c3468707587c88ae91484b3a4'
# Step 3.6.46 (2026-12-16, "S45.1"): the userland-only respin of Step 3.6.45 (same kernel and KC batch 1140cdb5, KC map
# 46 -> 44): the bridge-0010 Core Image kernel-library fix (CoreImage's dynamic metallibs admitted, the iconservicesagent
# CIBlur abort that wedged WindowServer on pad2 S45); pad2 over its installed S36p45, pad1 over its installed S36p44.
DIRECT_SOURCE_46 = '07f359d7bbd4949363009c5043e3bfb39cf8a5d1'
UNIFIED_EXECUTABLES[46] = {'pure-direct': 'b36005c820dab9402db4fa20d11a17713805acdb2d1d3e7a4e747ee853a1c055'}
DIRECT_DYLIBS[46] = '247e4fddaaeb192d8bb4633eaccc0da23675ee9169d4975059f307275b633556'
# Step 3.6.47 (2026-12-17, \"S47\"): the KC + userland release over pad2's installed Step 3.6.46 (own audited KC batch,
# KC map 47 -> 47, kernel batch 1140cdb5): the kext batch (kext2, FastRPC probe, NPU default-on, A830 SMMU), the particle P1
# fix, kextstack and vibrancy (claude/next = main 07b2b7d73).
DIRECT_SOURCE_47 = '07b2b7d730b9e5349e423f9111bea4c53fc42f57'
UNIFIED_EXECUTABLES[47] = {'pure-direct': '80f4b7d9ac688f06104e6ec2bc44dad6fd42c55087f361c3d2bfd687aacb0298'}
DIRECT_DYLIBS[47] = '97c907b0cff7bf09878b2326c19ad071e17edc4cf09148e49f58c01fa120c8d8'
# Step 3.6.48 (2026-12-17, "S48"): the KC + userland release over pad2's installed Step 3.6.46 (own audited KC batch,
# KC map 48 -> 48, kernel batch 1140cdb5): S47 + ulstack2-rest + the CPU-zone trip that no longer caps the GPU (r2) + the
# GPU-active CPU floor (main 65f8a5b33). S47 itself was never installed.
DIRECT_SOURCE_48 = '65f8a5b335ec2d925875ba89adcbb0608570ab30'
UNIFIED_EXECUTABLES[48] = {'pure-direct': 'a1e73a455c8e90be810766b65650fba0b82a7978e907a0a39aa9c5e8b515d1b2'}
DIRECT_DYLIBS[48] = '9025a25f107b47ed7439580ba2c03a7fcb61dd8aa7e0915d9b3b36f1c4614f86'
# Step 3.6.49 (2026-12-17, "S49"): the KC + userland release over pad2's installed Step 3.6.48 (own audited KC batch,
# KC map 49 -> 49, kernel batch 1140cdb5): S48 + the MPS hash-once NAM change + the GPU-active CPU floor released at idle
# on AC (main 3d80e6f25).
DIRECT_SOURCE_49 = '3d80e6f2504e21293174583f451c57e0a698f149'
UNIFIED_EXECUTABLES[49] = {'pure-direct': '8a2955cca1882f63c5946f1683c9be9a19eba0b0f41915c030c546c19d608f1b'}
DIRECT_DYLIBS[49] = '35215e34389748896aa39f2f203fee5589800baf73b558c89ed324255960e865'
# Step 3.6.50 (2026-12-17, "S50"): the userland release over pad2's installed Step 3.6.48 with S49's audited KC batch
# (KC map 50 -> 49, kernel batch 1140cdb5): S49 + the icon DAG fix (registry fallback prefers the stitchable CoreImage
# function across libraries, main aed42e4e3).
DIRECT_SOURCE_50 = 'aed42e4e33fd30766d620bd33b780cdbaa3f4502'
UNIFIED_EXECUTABLES[50] = {'pure-direct': 'a8751a0183c81f8c07ac112ca764004d8713bc3c06a562418e15ec5732b89343'}
DIRECT_DYLIBS[50] = '35215e34389748896aa39f2f203fee5589800baf73b558c89ed324255960e865'
# Step 3.6.51 (2026-12-17, "S51"): the userland release with S49's audited KC batch (KC map 51 -> 49, kernel batch
# 1140cdb5) over each unit's installed line: pad2 over Step 3.6.50 (--step50), pad1 over Step 3.6.49 (--predecessor-step 49
# --step49). S50 + the WS shared-event listener abort fix c8287adfd + the pipeline-key mid-state seed (claude/next a405a61d0).
DIRECT_SOURCE_51 = 'a405a61d0c4b62f304be4b3f2c141cdb21691806'
UNIFIED_EXECUTABLES[51] = {'pure-direct': 'f51d15dc1f2a0404abf0b59574bfb76ab1af0835c40077829ab34965e81b9f3a'}
DIRECT_DYLIBS[51] = '7955f0da84ff0a3923bee183f2bd69b700a3be58c43a7fffa61749dbce6bce0c'
# Step 3.6.52 (2026-12-17, "S52"): the userland release with S49's audited KC batch (KC map 52 -> 49, kernel batch
# 1140cdb5) over each unit's installed line: pad2 over Step 3.6.50 (--step50), pad1 over Step 3.6.51 (--predecessor-step 51
# --step51). S51 + the login-wallpaper heap fix 030d4e3e6 + the icon whole-path fix (main 2db53465a).
DIRECT_SOURCE_52 = '2db53465afab3dfc35fcad51c897a177e01a8285'
UNIFIED_EXECUTABLES[52] = {'pure-direct': '3c3fe2c66817e4669391c63a7ff3851c444ff66dccb3c4d1059b063102591da2'}
DIRECT_DYLIBS[52] = '7955f0da84ff0a3923bee183f2bd69b700a3be58c43a7fffa61749dbce6bce0c'
# Step 3.6.53 (2026-12-17, "S53"): the userland release with S49's audited KC batch (KC map 53 -> 49, kernel batch
# 1140cdb5) for pad1 over its installed Step 3.6.51 (table 53 -> 51, --step51). S52 + the Direct retain-references fix
# (d0fba8925..7418703c8) + the descriptor trace (21586be66/4a6775d8c), freeze/s53 7418703c8.
DIRECT_SOURCE_53 = '7418703c85b2acb2cd69720901a8d972b9a24e11'
UNIFIED_EXECUTABLES[53] = {'pure-direct': '51f4b8e1528d88d6a7bf97b4d53c8502f769466ac6a2c86dc8b20ad6c28d6c8c'}
DIRECT_DYLIBS[53] = '65a13ad5c26e789c2ee93caaa3197d074bb7e10accfdbe0b59c49bd24f9e9253'
# Step 3.6.54 (2026-12-17, "RC1"): the KC + userland release with its own audited KC batch (KC map 54 -> 54, kernel batch
# 1140cdb5, kc_source claude/rc1 5ab4240f7) for pad2 over its installed Step 3.6.52 (table 54 -> 52, --step52) and pad1 over
# its installed Step 3.6.51 (--predecessor-step 51 --step51). Userland = S54 freeze/s54 ae4d62217 (RC1's flash fix is kext-only).
DIRECT_SOURCE_54 = 'ae4d62217289ce7db6922615a633a9ee461f813b'
UNIFIED_EXECUTABLES[54] = {'pure-direct': 'f3e14177d3f15eee18b91cbfdfb9052d6a10c1b56db04306d3670efc8d4de710'}
DIRECT_DYLIBS[54] = '83a98cff99686cdc22d148e3e051b094bdea240118a37bd2de40946dd47a7b8e'
# Step 3.6.55 (2026-12-17, "RC1b"): RC1 + the heap-series GPU-content aliasing fix (Direct dylib only). RC1's audited KC batch
# is reused (KC map 55 -> 54, kc_source claude/rc1 5ab4240f7) for pad2 over its installed Step 3.6.54 (table 55 -> 54, --step54)
# and pad1 over its installed Step 3.6.51 (--predecessor-step 51 --step51).
DIRECT_SOURCE_55 = 'cc3ebb687c54943f1cdd85b769b0c1055a58f3e5'
UNIFIED_EXECUTABLES[55] = {'pure-direct': 'f72ec59f3021816f180bb60c0e7e6f3afdb39f80daf09f8dcd3f7a504244c342'}
DIRECT_DYLIBS[55] = '83a98cff99686cdc22d148e3e051b094bdea240118a37bd2de40946dd47a7b8e'
# Step 3.6.56 (2026-12-17, "RC1b + RC1A KCs"): the Step 3.6.55 userland with RC1A's own audited KC batch (RC1 + the PianoAne
# kext, kc_source 592ae7b71, KC map 56 -> 56), same predecessors as Step 3.6.55.
DIRECT_SOURCE_56 = 'cc3ebb687c54943f1cdd85b769b0c1055a58f3e5'
UNIFIED_EXECUTABLES[56] = {'pure-direct': 'f72ec59f3021816f180bb60c0e7e6f3afdb39f80daf09f8dcd3f7a504244c342'}
DIRECT_DYLIBS[56] = '83a98cff99686cdc22d148e3e051b094bdea240118a37bd2de40946dd47a7b8e'
# Step 3.6.57 (2026-12-17, "RC1b final"): RC1 + the heap-series aliasing fix + the heap-lease P1 fix (Pure executable only).
# RC1's audited KC batch is reused (KC map 57 -> 54) for pad2 over its installed Step 3.6.54 (table 57 -> 54, --step54) and
# pad1 over its installed Step 3.6.55 candidate (--predecessor-step 55 --step55).
DIRECT_SOURCE_57 = 'ebd5b2fb234bf980aa067ec8542d068cf3d3976a'
UNIFIED_EXECUTABLES[57] = {'pure-direct': 'c04c0a417c1f0ec90a166d67f665863d62b53422be59817251366c4e01acd4cf'}
DIRECT_DYLIBS[57] = '83a98cff99686cdc22d148e3e051b094bdea240118a37bd2de40946dd47a7b8e'
# Step 3.6.58 (2026-12-17, "RC1b final + RC1A KCs"): the Step 3.6.57 userland with RC1A's audited KC batch (KC map 58 -> 56),
# same predecessors as Step 3.6.57.
DIRECT_SOURCE_58 = 'PENDING'
UNIFIED_EXECUTABLES[58] = {'pure-direct': 'PENDING'}
DIRECT_DYLIBS[58] = 'PENDING'
# Step 3.6.59 (2026-12-17, "display batch 1"): the RC1b final userland + the first display batch (claude/display-batch1-1217:
# Core Animation framebuffer reads for the shape-mask pipelines, rows c/e). RC1's audited KC batch is reused (KC map 59 -> 54);
# pad1 over its installed Step 3.6.57 (--predecessor-step 57 --step57).
DIRECT_SOURCE_59 = '90536ecbcf75cff227b19c998f097e8071c7ba5c'
UNIFIED_EXECUTABLES[59] = {'pure-direct': 'd164154f1c9036077a6f179bbcf65c9b530430caca9ab3a2be4604b689bc2946'}
DIRECT_DYLIBS[59] = '1e08f6af8d67e8fa0b9c67e2d0324b821ef53d4f9230f0445e99826488b1c15c'
# Step 3.6.60 (2026-12-17, "display batch 1d"): display batch 1 + the Direct heap placement log (claude/display-batch1d-1217,
# DirectRuntimeTrace key heap=1, inert unless armed) for the login-wallpaper reads. RC1's audited KC batch is reused (KC map
# 60 -> 54); pad1 over its installed Step 3.6.59 (--predecessor-step 59 --step59).
DIRECT_SOURCE_60 = 'b2b6758af6c5d754bb6a266a845623ee6edd0f2f'
UNIFIED_EXECUTABLES[60] = {'pure-direct': '99d814f1543234cb41838646f2a384c1bd86e9b677910252532c8d4f7d4dc6d8'}
DIRECT_DYLIBS[60] = 'ea9da5cf59cd14017f839e8376cb9214de55782a14ea588262ff2d20503121fb'
# Step 3.6.61 (2026-12-17, "display batch 1g"): batch 1d + the row f login-flash fix (the frame waits for its own GPU completion
# before the flip) with its P1 fixes, the FBF capability guard dm-91 and the WindowServer flip-wait counter (claude/display-batch1f-1217).
# RC1's audited KC batch is reused (KC map 61 -> 54); pad1 over its installed Step 3.6.59 (--predecessor-step 59 --step59).
DIRECT_SOURCE_61 = '992a332feae59660e1e5c1b8e85f05194487da8d'
UNIFIED_EXECUTABLES[61] = {'pure-direct': '9edb096c5c361acc3305cc3bd5def2c10cfe43395bb4f53680e4db18ab50183c'}
DIRECT_DYLIBS[61] = 'ea9da5cf59cd14017f839e8376cb9214de55782a14ea588262ff2d20503121fb'
# Step 3.6.62 (2026-12-17, "display batch 1h"): batch 1g + the FBF wait-set narrowing (only the sync the frame-buffer-fetch
# draw needs: SYSMEM CCU_CLEAN_COLOR + CACHE_INVALIDATE7 + wait-for-idle, GMEM CACHE_INVALIDATE7 + wait-for-idle) and the dm-91
# guard updated to it (claude/display-batch1h-1217). RC1's audited KC batch is reused (KC map 62 -> 54); pad1 over its
# installed Step 3.6.61 (--predecessor-step 61 --step61).
DIRECT_SOURCE_62 = '4f6b8f6dc24f6561a6e0ffb9720974119dc9aa0a'
UNIFIED_EXECUTABLES[62] = {'pure-direct': 'bf9f67866be35b4502f2b6716e97f2c908dadc9cf45e931dbb2690650b67858d'}
DIRECT_DYLIBS[62] = 'fe5c9c6584886fad1989483c0e9ec4ede5e9d21f74d2731efac239aed96bcc8e'
# Step 3.6.63 (2026-12-17, "display batch 1i"): batch 1h + the BR_SP candidate fix: the draw-stream emitter keeps the
# write-to-trigger SP_UPDATE_CNTL on every draw and graphics invalidates the bindless descriptor cache when a table reuses an upload
# address (claude/display-batch1i-1217 5d05d411e). RC1's audited KC batch is reused (KC map 63 -> 54); pad1 over its installed
# Step 3.6.62 (--predecessor-step 62 --step62).
DIRECT_SOURCE_63 = '5d05d411e581516cc38466ede95ccff948069951'
UNIFIED_EXECUTABLES[63] = {'pure-direct': '7e0bccd2b74679a0fbeabc9eeadb73ac9d275848b8e71d9142e96619a2d286f0'}
DIRECT_DYLIBS[63] = 'ee316f3167dd549b8d18e48dd2c47f7ae6708ced5f28caeda74d82778fafe65a'
# Step 3.6.64 (2026-12-17, "display batch 1j"): batch 1i + the drag-lag fix: indexed draws take their index snapshot from a reused
# serial-worker slab instead of one GPU buffer per draw (claude/display-batch1j-1217 765975cc2). RC1's audited KC batch is reused
# (KC map 64 -> 54); pad1 over its installed Step 3.6.63 (--predecessor-step 63 --step63).
DIRECT_SOURCE_64 = '2869da8eded177a769f9eddbc9c779477b2be1db'
UNIFIED_EXECUTABLES[64] = {'pure-direct': 'ac0fa8df50d5a5db326fb7b6577cd96b65d5dcd3f48ad4abeb209da490daac4d'}
DIRECT_DYLIBS[64] = '8f90b33f3f83bf761972817e5abfcef77d2f28a52dfcb9c602baaf591be487a4'
# Step 3.6.65 (2026-12-17, "cursor-swap KC"): pad1 installed Step 3.6.64 + NativeGopDisplay/PianoDpu cursor-swap fix
# (own audited beta1 KC kit audited-kcs-s36p65 at aebedae00, KC map 65 -> 65; K-beta1.macho 1140cdb505f2 reused, not rebuilt).
# Userland unchanged from Step 3.6.64 unless the source commit changes Pure/Direct hashes; pad1 over installed 64 (--step64).
DIRECT_SOURCE_65 = '2869da8eded177a769f9eddbc9c779477b2be1db'
UNIFIED_EXECUTABLES[65] = {'pure-direct': 'ac0fa8df50d5a5db326fb7b6577cd96b65d5dcd3f48ad4abeb209da490daac4d'}
DIRECT_DYLIBS[65] = '8f90b33f3f83bf761972817e5abfcef77d2f28a52dfcb9c602baaf591be487a4'
# Step 3.6.66 (2026-12-18, "display batch 1m"): pad1 installed Step 3.6.65 + new Metal userland (Pure + Direct)
# from claude/display-batch1m-1218 (7cae3c0b3). Reuses Step 3.6.65's audited beta1 KC kit (KC map 66 -> 65, one-lane
# mode; K-beta1.macho 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.65 (--predecessor-step 65 --step65).
DIRECT_SOURCE_66 = '7cae3c0b3061b08130a9aea5cb53ca87951a2316'
UNIFIED_EXECUTABLES[66] = {'pure-direct': '7bcad695ebf3e330b5e10e1cb4e2c13fa8d6923107a8d8e53981e2a3d1ef6c34'}
DIRECT_DYLIBS[66] = '4b972b2baa997cd778815dd82260b47251af3bb436feed692907c7b04aae7d80'
# Step 3.6.67 (2026-12-18, "display batch 1n"): pad1 installed Step 3.6.66 + new Metal userland (Pure + Direct)
# from a6195c901. Reuses Step 3.6.65's audited beta1 KC kit (KC map 67 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.66 (--predecessor-step 66 --step66).
DIRECT_SOURCE_67 = 'a6195c901658f1911c40787ddf5ba78caa04e12d'
UNIFIED_EXECUTABLES[67] = {'pure-direct': '4bd240fb9979886cd7350e4e196483910d008ae78434d5667eb9976768c7ae51'}
DIRECT_DYLIBS[67] = '4b972b2baa997cd778815dd82260b47251af3bb436feed692907c7b04aae7d80'
# Step 3.6.68 (2026-12-18, "display batch 1o"): pad1 installed Step 3.6.67 + new Metal userland (Pure + Direct)
# from a616a01a7. Reuses Step 3.6.65's audited beta1 KC kit (KC map 68 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.67 (--predecessor-step 67 --step67).
DIRECT_SOURCE_68 = 'a616a01a7ccde43687eb9101f8202c57ef39288b'
UNIFIED_EXECUTABLES[68] = {'pure-direct': '8bc6ad6754291c64742bdc802580761c239595c4a21e896d54c1383a9325db2d'}
DIRECT_DYLIBS[68] = '246f3bc0694c5ff92a2ccc985f37c2998fd553e1641096bd7a73de27f2853b9e'
# Step 3.6.69 (2026-12-18, "display batch 1p"): pad1 installed Step 3.6.68 + new Metal userland (Pure + Direct)
# from cd56573f0. Reuses Step 3.6.65's audited beta1 KC kit (KC map 69 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.68 (--predecessor-step 68 --step68).
DIRECT_SOURCE_69 = 'cd56573f068b5c997786d292bc0548cc7b3bc2b2'
UNIFIED_EXECUTABLES[69] = {'pure-direct': '4448317bddf18ad0c3915a8555307790283d78af4d9ff2c6f04544f8d26e9f68'}
DIRECT_DYLIBS[69] = 'abfee09475f3b3487243bf3c59a88dfe4400b05740717c0b96f7c32bed2c95fe'
# Step 3.6.70 (2026-12-18, "display batch 1q"): pad1 installed Step 3.6.69 + new Metal userland (Pure + Direct)
# from 235008e57. Reuses Step 3.6.65's audited beta1 KC kit (KC map 70 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.69 (--predecessor-step 69 --step69).
DIRECT_SOURCE_70 = '235008e57d0f9b341681716146cb0f06f8bc613a'
UNIFIED_EXECUTABLES[70] = {'pure-direct': '51e95f84a76032ff7c4cf67dabed2c16c80621181e544f07066181c6b5c5f153'}
DIRECT_DYLIBS[70] = 'f1590ed7b9d4cad63b41d1c9b4529adc16da15eaf161261543483c481c1bda86'
# Step 3.6.71 (2026-12-18, "display batch 1r"): pad1 installed Step 3.6.70 + new Metal userland (Pure + Direct)
# from 0e1142aaa. Reuses Step 3.6.65's audited beta1 KC kit (KC map 71 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.70 (--predecessor-step 70 --step70).
DIRECT_SOURCE_71 = '0e1142aaa3ae3481162c5133e4a984aca3594328'
UNIFIED_EXECUTABLES[71] = {'pure-direct': 'f52ed116988ef69249e83515640fc6e50e5e14d730676aeb47f3080d73f48d62'}
DIRECT_DYLIBS[71] = '8ebfc42ee409fae44d9f89d03d97966618b9cacf1809a16aa16ea11a9c42d8ae'
# Step 3.6.72 (2026-12-18, "display batch 1s"): pad1 installed Step 3.6.71 + new Metal userland (Pure + Direct)
# from 5acc0c856. Reuses Step 3.6.65's audited beta1 KC kit (KC map 72 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.71 (--predecessor-step 71 --step71).
DIRECT_SOURCE_72 = '5acc0c8563560146851dad3b7e678934a3357bfb'
UNIFIED_EXECUTABLES[72] = {'pure-direct': 'c3ddadc02119490b7a375450c6b52b3a9ea3fcd107e817373ea7a1599e01bc8b'}
DIRECT_DYLIBS[72] = '85c9df205b3e12ca071e7b67342e29d46639af9438fc5aa0343bf5bf8da16b6d'
# Step 3.6.73 (2026-12-18, "display batch 1t"): pad1 installed Step 3.6.72 + new Metal userland (Pure + Direct)
# from 79450f014. Reuses Step 3.6.65's audited beta1 KC kit (KC map 73 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.72 (--predecessor-step 72 --step72).
DIRECT_SOURCE_73 = '79450f0148e63c6536b90d3d201321db91c8d86e'
UNIFIED_EXECUTABLES[73] = {'pure-direct': 'fcb1eab173d0ad80589f1d018c6b1a2b8f41ee3bba1b7e489bf63668b66661bb'}
DIRECT_DYLIBS[73] = 'e5ca25631e84c3a3ac8f2c296cff2bd80404044991ae4a221fb2cbfd33732b84'
# Step 3.6.74 (2026-12-18, "display batch 1u"): pad1 installed Step 3.6.73 + new Metal userland (Pure + Direct)
# from 2eb87c987. Reuses Step 3.6.65's audited beta1 KC kit (KC map 74 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.73 (--predecessor-step 73 --step73).
DIRECT_SOURCE_74 = '2eb87c9877f226fd5fd82dc953f53b6d9bd1f17c'
UNIFIED_EXECUTABLES[74] = {'pure-direct': '0680fc24aefd6ac12677a3f91f62274558622cd79c1a157fb11f9ef29b7cf8ff'}
DIRECT_DYLIBS[74] = '96a294cebb8ea3dc651dd696bd6f2c89dc56d447a9f6a807b0087744c062695d'
# Step 3.6.75 (2026-12-19, "display batch 1v"): pad1 installed Step 3.6.74 + new Metal userland (Pure + Direct)
# from 5f3167593. Reuses Step 3.6.65's audited beta1 KC kit (KC map 75 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.74 (--predecessor-step 74 --step74).
DIRECT_SOURCE_75 = '5f31675934c6597cd846912782db9642ba849095'
UNIFIED_EXECUTABLES[75] = {'pure-direct': 'fe7dabf516c2bbd40140a18b7f0cf5ad7ffff6de36fde48e17bb6c9fc3f966da'}
DIRECT_DYLIBS[75] = '96a294cebb8ea3dc651dd696bd6f2c89dc56d447a9f6a807b0087744c062695d'
# Step 3.6.76 (2026-12-19, "display batch 1w"): pad1 installed Step 3.6.75 + new Metal userland (Pure + Direct)
# from 11c43bb08; the Direct engine is rebuilt (signed rop viewport, clip/cull distances, multiview and plugin/dylib ABI).
# Reuses Step 3.6.65's audited beta1 KC kit (KC map 76 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.75 (--predecessor-step 75 --step75).
DIRECT_SOURCE_76 = '11c43bb08e9805927afbcbb42ceabf77c531e8e9'
UNIFIED_EXECUTABLES[76] = {'pure-direct': '3abbaf6e9b692b35aadcef735bd967961176d4e4f4b7219c4afbbb19b1ff528d'}
DIRECT_DYLIBS[76] = 'c987e258ad81dc30f32957891013fbab7f4e75aaa97dae76bf9897fef589268c'
# Step 3.6.77 (2026-12-19, "display batch 1x"): pad1 installed Step 3.6.76 + new Metal userland (Pure + Direct)
# from c44799140: the Direct device answers the proven GPU families again (Apple1..Apple5 NO, Mac2 kept) and an
# unknown texture usage as the system does (Core Image's Photo Booth destination). The kit carries the tip's
# userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).
# Reuses Step 3.6.65's audited beta1 KC kit (KC map 77 -> 65, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.76 (--predecessor-step 76 --step76).
DIRECT_SOURCE_77 = 'c4479914079270b8617da08ea751f1e1720416fe'
UNIFIED_EXECUTABLES[77] = {'pure-direct': '82446bde8656a178e95779654c98249fe02f16b0a2c9d87b41a3b0bce181973d'}
DIRECT_DYLIBS[77] = 'c987e258ad81dc30f32957891013fbab7f4e75aaa97dae76bf9897fef589268c'
# Step 3.6.78 (2026-12-19, "package"): pad1 installed Step 3.6.77 + new Metal userland (Pure + Direct)
# from 750ca84c0: the Direct device answers the proven GPU families again (Apple1..Apple5 NO, Mac2 kept) and an
# unknown texture usage as the system does (Core Image's Photo Booth destination). The kit carries the tip's
# userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).
# Uses Step 3.6.78's own audited beta1 KC kit (KC map 78 -> 78, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused, not rebuilt); pad1 over installed Step 3.6.77 (--predecessor-step 77 --step77).
DIRECT_SOURCE_78 = '750ca84c01117c587ccc658aabad73a0147b7461'
UNIFIED_EXECUTABLES[78] = {'pure-direct': '01db4c1ec7ee140997015cd7cd7902556b31d9e1ec155b606c5e296ca60d23a0'}
DIRECT_DYLIBS[78] = 'c987e258ad81dc30f32957891013fbab7f4e75aaa97dae76bf9897fef589268c'
# Step 3.6.79 (2026-12-19, "package", release candidate): both pads' installed Step 3.6.78 + new Metal userland
# (Pure + Direct) from aabb30405: GMEM visibility stream grows after an overflow, shader compiles in Apple's
# MTLCompilerService, the windowed OpenGL drawable, one kernel job per batch of SYSMEM passes. The kit carries the
# tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).
# KC: the NPU FastRPC KC built at 246baa7ba (kext inputs identical to the tip; file KC-s36p78-beta1.bin, so KC map
# 79 -> 78, one-lane mode; K-beta1.macho 1140cdb505f2 reused); over installed Step 3.6.78 (--predecessor-step 78 --step78).
DIRECT_SOURCE_79 = 'aabb30405c6f92dcd2073ed94ed3c1be2acc9849'
UNIFIED_EXECUTABLES[79] = {'pure-direct': '8f89f88f717425b984088db2580e4b9f12ff437b80667536da27c84ad7ba1d6e'}
DIRECT_DYLIBS[79] = '69f379b6226c8787c7a7355542060483168dc4147216abae5221bf3ec2e547e6'
# Step 3.6.80 (2026-12-20, "package"): both pads' installed Step 3.6.79 + new Metal userland (Pure + Direct)
# from f8ae9464d: metallib parse cache, Weather particles, Maps pass split with the trimmed access list,
# commitAndWaitUntilSubmitted returns at submission, draw list built in place, Blender refusals. The kit carries the
# tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).
# KC: the Step 80 KC (DVFS desktop heat, PianoVideo arena chunks, FastRPC heap growth + queue teardown), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 80 -> 78, one-lane mode; K-beta1.macho 1140cdb505f2 reused);
# over installed Step 3.6.79 (--predecessor-step 79 --step79).
DIRECT_SOURCE_80 = '533aca4f423101f84021ac98f6ea6e9564feb9af'
UNIFIED_EXECUTABLES[80] = {'pure-direct': '1f8409ef30aa7397e5eb96b51744e401999624e3b5c6768ed6e3170df0f823fb'}
DIRECT_DYLIBS[80] = '249c8b02bc6970631404a8a1b201c9ac370f641cfaa77d9d17fb78416ca521f6'
# Step 3.6.81 (2026-12-20, "package"): both pads' installed Step 3.6.80 + new Metal userland (Pure + Direct)
# from c2a1352e9: encode CPU cuts (typed draws, stage reuse), GPU pass work (empty-tile transfer skip, empty pass
# elision, folded sync pairs, scratch waits, tiling choice, Maps chunk limit, blit pool). The kit carries the
# tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).
# KC: the Step 81 KC (GPU power: DDR vote, resume ceiling, barriers, wake accounting, fault poll; display: fence IRQ,
# vblank idle tail, watchdog; FastRPC big memory), built by the Step 78 recipe (file KC-s36p78-beta1.bin, so KC map
# 81 -> 78, one-lane mode; K-beta1.macho 1140cdb505f2 reused); over installed Step 3.6.80 (--predecessor-step 80 --step80).
DIRECT_SOURCE_81 = '14406a129b976bc109d69f0c9cfec57b37b719b4'
UNIFIED_EXECUTABLES[81] = {'pure-direct': 'aab308b73b6a4e0f8fb9e948cf8fefd93617147b9841c18ee01d25e242003a79'}
DIRECT_DYLIBS[81] = '182705c23eb49e3a7561199bb81e10321ea841563c828d962d23a3c3b9ab3d31'
# Step 3.6.82 (2026-12-20, "package"): both pads' installed Step 3.6.81 + new Metal userland (Pure + Direct)
# from eed008dc9: automatic GMEM for dense depthless blending, same-frame VSC overflow recovery. The kit carries the
# tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes against the tip).
# KC: the Step 82 KC (idle wakeups: parked/event-driven waits in Wi-Fi, BT UART, DP/GOP, USB, torch, RAM refill),
# built by the Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 82 -> 78, one-lane mode; K-beta1.macho
# 1140cdb505f2 reused); over installed Step 3.6.81 (--predecessor-step 81 --step81).
DIRECT_SOURCE_82 = 'eed008dc96df399360d4f7c3fbf0a89be12040fa'
UNIFIED_EXECUTABLES[82] = {'pure-direct': 'ed54a25809a2b1b6e9bbda70d47c8037846eb77e29bd988b241db0c25c9b2467'}
DIRECT_DYLIBS[82] = '83fea76b6c559cf679de8e2306e1ee3ec9993e1e77e89fbea51b404f41cdd470'
# Step 3.6.83 (2026-12-20, "package"): both pads' installed Step 3.6.82 + new Metal userland (Pure + Direct)
# from 1169b8bf6: read-only argument-buffer stages are not writers, AIR cache 5, why= and gpu_us in the trace, batch
# split/wait counters, Direct jobs queued to the kernel and transient bounds (composite jobs per frame 7 -> 2).
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 83 KC (GPU: burst cap back to Step 81 + up_jumps/up_held, scanout-owner dispatch, FIFO fences, four-job
# fairness, queue wait in the per-second log, IFPC counter; Wi-Fi: TX ring without IRQ, parked poll rate), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 83 -> 78, one-lane mode; K-beta1.macho 1140cdb505f2 reused);
# over installed Step 3.6.82 (--predecessor-step 82 --step82).
DIRECT_SOURCE_83 = '1169b8bf685c47ddb07e3c16ebd4aea84b56acc9'
UNIFIED_EXECUTABLES[83] = {'pure-direct': '029805f5312619b31c8f355f94fa0ef009573504ad280b45fc215d130902370c'}
DIRECT_DYLIBS[83] = '69acbab7d236df8875df5b9b620c2d32e3814c94d18c381838ae8083ba90fd66'
# Step 3.6.84 (2026-12-20, "package"): both pads' installed Step 3.6.83 + new Metal userland (Pure + Direct)
# from 9eb3c6421: blending alone no longer makes a pass a GMEM candidate (automatic mode back to the Step 81
# rule), and the WindowServer GPU read-fault fix of the submit-depth batching.
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 84 KC (PianoThermal: per-zone step_wise ladder; load-based CPU curve in place of the 85 % snap,
# AC ceiling 4320, battery ceiling 4089.6), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 84 -> 78, one-lane mode; K-beta1.macho 1140cdb505f2 reused);
# over installed Step 3.6.83 (--predecessor-step 83 --step83).
DIRECT_SOURCE_84 = '9eb3c6421571cc547de008845b5dd02b60b4775d'
UNIFIED_EXECUTABLES[84] = {'pure-direct': '54a27f02799689a7a4dc2b5299379606ce75a863852bec02902f34c76b8655d9'}
DIRECT_DYLIBS[84] = 'e012732c8553d016a9a472fea89d9abb5855baa918d2bdc24d50c7e6206d8609'
# Step 3.6.85 (2026-12-21, "package", kernel half): both pads' installed Step 3.6.84 + the Metal userland (Pure + Direct)
# from 5a5e5bc91 (userland content unchanged from Step 84: no GPU or userland-unit change since 9eb3c6421).
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 85 KC (85k: PianoThermal idle cadence, DPU/GOP/touch idle waits, PMIC summary IRQ, GPU slumber wake; plus
# whichever single fixes passed their RAM proofs), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 85 -> 78, one-lane mode; K-beta1.macho 1140cdb505f2 reused);
# over installed Step 3.6.84 (--predecessor-step 84 --step84).
DIRECT_SOURCE_85 = '5a5e5bc913a1d8d44544b3140ddedec5e0809547'
UNIFIED_EXECUTABLES[85] = {'pure-direct': '54a27f02799689a7a4dc2b5299379606ce75a863852bec02902f34c76b8655d9'}
DIRECT_DYLIBS[85] = 'e012732c8553d016a9a472fea89d9abb5855baa918d2bdc24d50c7e6206d8609'
# Step 3.6.86 (2026-12-21, "package"): installed Step 3.6.85 + the Step 86 KC + the Metal userland (Pure + Direct) + the rebuilt BT runtime
# from 247be13f3 (85u1: main + Blender e72c85230 + submit85a-p1 d95e126a2, over the land86k kernel trunk).
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 86 KC (the 85 line + DD1p display DDR vote + BT1p with the read fix, kernel 34839ba8), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 86 -> 78, one-lane mode);
# over installed Step 3.6.85 (--predecessor-step 85 --step85).
DIRECT_SOURCE_86 = '247be13f38d13422a4319cd31177c794010dcc7b'
UNIFIED_EXECUTABLES[86] = {'pure-direct': '76bfef5ef4aeeaff56627edbdd1a7cdb93113674dea88ea645123197a601b656'}
DIRECT_DYLIBS[86] = '3b3c5c1062b8ad76945f9076f8e4285d262de7743854d12485a65394eca22eb5'
# Step 3.6.87 (2026-12-21, "package", kernel half): installed Step 3.6.86 + the Step 87 KC + the Metal userland (Pure + Direct)
# from ab55630f6 (K87b: userland content unchanged from Step 86 247be13f3; only kext sources changed).
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 87 KC (K87b: the 86 line + boot cover + GOP hold re-cut + direct-scanout lease diagnostics, kernel 34839ba8), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 87 -> 78, one-lane mode);
# over installed Step 3.6.86 (--predecessor-step 86 --step86).
DIRECT_SOURCE_87 = 'ab55630f639e30e72ffe70c5393790de486f80b9'
UNIFIED_EXECUTABLES[87] = {'pure-direct': '76bfef5ef4aeeaff56627edbdd1a7cdb93113674dea88ea645123197a601b656'}
DIRECT_DYLIBS[87] = '3b3c5c1062b8ad76945f9076f8e4285d262de7743854d12485a65394eca22eb5'
# Step 3.6.88 (2026-12-21, "package", kernel half): installed Step 3.6.87 + the Step 88 KC + the Metal userland (Pure + Direct)
# from d07876b73 (K88b: userland content unchanged from Step 87 ab55630f6; only kext sources changed).
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 88 KC (K88b: the 87 line + boot cover + GOP hold re-cut + direct-scanout lease diagnostics, kernel 34839ba8), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 88 -> 78, one-lane mode);
# over installed Step 3.6.87 (--predecessor-step 87 --step87).
DIRECT_SOURCE_88 = 'd07876b73cd0e5488142ceb040cb6526fca09b9d'
UNIFIED_EXECUTABLES[88] = {'pure-direct': '76bfef5ef4aeeaff56627edbdd1a7cdb93113674dea88ea645123197a601b656'}
DIRECT_DYLIBS[88] = '3b3c5c1062b8ad76945f9076f8e4285d262de7743854d12485a65394eca22eb5'
# Step 3.6.89 (2026-12-21, "package", kernel half): installed Step 3.6.88 + the Step 89 KC + the Metal userland (Pure + Direct)
# from 763e98e90 (K89b: Step 88 d07876b73 + DPU settle lockstep + DP behaviour; userland per the tip).
# The kit carries the tip's userland units (rc1/kit-userland.py; sealed only when check-kit-trunk-userland.py passes).
# KC: the Step 89 KC (K89b: the 88 line + boot cover + GOP hold re-cut + direct-scanout lease diagnostics, kernel 34839ba8), built by the
# Step 78 recipe (file KC-s36p78-beta1.bin, so KC map 89 -> 78, one-lane mode);
# over installed Step 3.6.88 (--predecessor-step 88 --step88).
DIRECT_SOURCE_89 = '763e98e90ff1b02b5ff3c732e699bb304bda235b'
UNIFIED_EXECUTABLES[89] = {'pure-direct': '76bfef5ef4aeeaff56627edbdd1a7cdb93113674dea88ea645123197a601b656'}
DIRECT_DYLIBS[89] = '3b3c5c1062b8ad76945f9076f8e4285d262de7743854d12485a65394eca22eb5'
# Step 3.6.90 (2026-12-23, "package", startup jobs): installed Step 3.6.89 + PianoSupport in place of 31 startup jobs. The KC
# (the Step 89 one, 051db86d, KC map 90 -> 78) and the Metal userland (763e98e90) are the installed Step 89 ones, unchanged;
# the ESP is new because the boot trust cache gains the rebuilt helpers.
# over installed Step 3.6.89 (--predecessor-step 89 --step89).
DIRECT_SOURCE_90 = '763e98e90ff1b02b5ff3c732e699bb304bda235b'
UNIFIED_EXECUTABLES[90] = {'pure-direct': '76bfef5ef4aeeaff56627edbdd1a7cdb93113674dea88ea645123197a601b656'}
DIRECT_DYLIBS[90] = '3b3c5c1062b8ad76945f9076f8e4285d262de7743854d12485a65394eca22eb5'
# Step 3.6.91 (2026-12-23, "userland", Metal / NAM driver): installed Step 3.6.90 + the integration of W-092 (Mac1 family),
# W-088 (aligned copies for app pointers), W-090 (pipeline key without library copies), W-089 (dual-source blending) and
# W-077 (shader-compiler UB). The KC (051db86d, KC map 91 -> 78), kernel and startup jobs are the installed Step 90 ones;
# the ESP is new only because the boot trust cache carries the new Metal Mach-Os.
# over installed Step 3.6.90 (--predecessor-step 90 --step90).
DIRECT_SOURCE_91 = '682b019cf8cc0dbeaa86517b2a6e40d7276d859e'
UNIFIED_EXECUTABLES[91] = {'pure-direct': 'c727b8f40ba45703d4d3dc04d7ae54d69faaa3e8d36e90488e998c2235124f83'}
DIRECT_DYLIBS[91] = '7d308b091f5583ec839cb9e4db60b0a6fd177dec848211eaa4f06a76f36d2adc'
# Step 3.6.92 (2026-12-23, "KC + userland", the first step whose KC and userland change together): installed Step 3.6.91 +
# the Step 92 KC (the s92 kernel line f3f4df35e: kernel K-s92 166bc991, GPU submit ABI 5; built by the Step 78 recipe, file
# KC-s36p78-beta1.bin, so KC map 92 -> 78, one-lane mode) + the v5 Metal / NAM bundle 92b (35a16f7dc, dm-125: W-095/W-097/W-089
# Maps/W-093/W-088) + the line's userland units (W-125 retires piano-en0-wifi-service; userland tip = the release tip). The KC
# and the bundle speak one A830 ABI and install together; the rollback set is the installed 91 kit as a whole.
# over installed Step 3.6.91 (--predecessor-step 91 --step91).
# Step 3.6.92d (2026-12-23, lead 23:17, "two trains"): the same KC; the bundle is 92b-w024 (2e7953517 = 92b + the W-024
# render-pass merge fix on ABI 5), a userland-only update of the 92 line.
# Step 3.6.93 (2026-12-25, built through the Step 92 respin path, --installed-kit): the kernel line 7e91e6370 (submit ABI 6) and the
# ABI-6 bundle 93u2, NativeAdrenoMetal6.bundle, built at a51648ded, over the installed 92l (pad1) or 92m (pad2). The installed ABI-5
# bundle stays on disk with its rows unchanged: it is what the rollback kernel loads.
# The producer is not named here any more: tooling/pipeline/build stages the set of the commit it builds, and `staged_producer` reads
# the set's own record.
DIRECT_SOURCE_92 = None
BENCH_DEST = '/usr/local/libexec/piano-direct-metal'
PURE_DEST = f'/private/var/piano/direct-pure/{BUNDLE}'
# From Step 3.6.26 on the stager installs the _modver=1.0 FastRPC userland (--fastrpc-stage) here: the CLI, the
# remote-call library and the calculator skel the CLI's handle_invoke URI needs, plus the arm64e builds when staged.
FASTRPC_STEP = 26
FASTRPC_UNIT = 'piano-fastrpc-tools'
FASTRPC_DEST = '/usr/local/libexec/piano-fastrpc'
FASTRPC_FILES = ('piano-fastrpc-hello', 'libcdsprpc.dylib', 'libcalculator_skel.so')
FASTRPC_OPTIONAL = ('arm64e/piano-fastrpc-hello', 'arm64e/libcdsprpc.dylib')
# The first step whose carried rows must be as fresh as the tree: from Step 3.6.23 on, a carried unit whose sources
# changed after the carried bytes were built is rebuilt (--rebuild-unit), replaced (--replace-bundle) or explicitly
# accepted (--accept-stale UNIT=REASON); it is never shipped stale silently.
FRESH_STEP = 23
# The source of the addon units that configs/userland.toml carries without a recipe. Units missing here and from the
# manifest are reported as unmapped.
ADDON_SOURCES = {
    'audio-pianomicns': ('package/PianoMicNS/PianoMicNS.c', 'package/PianoMicNS/MicNsCore.c',
                         'package/PianoMicNS/MicNsCore.h', 'package/PianoMicNS/Info.plist',
                         'package/PianoMicNS/third_party', 'package/PianoAudio/AudioTap.h',
                         'tooling/k27/build-piano-micns.sh'),
    'piano-camera-apps': ('tooling/camera/extension', 'tooling/camera/CameraIspPolish.h',
                          'tooling/camera/CameraLiveIsp.h', 'tooling/camera/CameraStill.h'),
}
# Rows that are never carried: the stager rebuilds them from the producers below. The freshness gate skips the units
# the stager owns outright; the carried vtenc-probe row only has its bytes swapped, so it stays under the gate.
STAGER_OWNED = (GPU_UNIT, 'piano-direct-pure', 'piano-direct-metal', FASTRPC_UNIT)
INFER_UNITS = ('piano-ane-helper', FASTRPC_UNIT)
STAGER_UNITS = (*STAGER_OWNED, 'vtenc-probe', 'piano-ane-helper')
# From Step 3.6.27 on a carried unit can be dropped (--drop-unit): its rows leave the manifest, so the pad's userland installer
# retires its receipt-tracked files (tooling/userland/install.sh: a receipt row the manifest no longer lists is retired when
# unchanged). The first such unit is audio-pianomicns, the PianoMicNS HAL plug-in (owner 2026-12-13: removed).
DROP_STEP = 27
CAMERA_CAPTURE = '/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture'


def unit_sources(manifest):
    """{unit: [repository paths]} of every ready unit of configs/userland.toml and the mapped addons: the files a
    rebuild reads (sources and the stamp's inputs, globbed), without tests and documentation."""
    doc = tomllib.loads(Path(manifest).read_text())
    sources = {name: list(paths) for name, paths in ADDON_SOURCES.items()}
    for unit in doc.get('unit', []):
        if unit.get('status') == 'planned':
            continue
        paths = set()
        for f in unit.get('file', []):
            patterns = ([f['source']] if 'source' in f else []) + list(f.get('sources', [])) + list(f.get('inputs', []))
            for pattern in patterns:
                matched = [Path(p).relative_to(REPO).as_posix() for p in sorted(REPO.glob(pattern))] or [pattern]
                paths.update(matched)
        sources[unit['name']] = sorted(p for p in paths if '/tests/' not in p and not p.endswith('.md'))
    return sources


def changed_paths(freeze, paths):
    """The paths among PATHS that differ between FREEZE and the checked-out tree's HEAD."""
    if not paths:
        return []
    result = subprocess.run(['git', '-C', REPO, 'diff', '--name-only', freeze, 'HEAD', '--', *paths],
                            capture_output=True, text=True, check=True)
    return sorted(result.stdout.split())


def pinned_userland(tip):
    commit = subprocess.check_output(['git', '-C', REPO, 'rev-parse', '--verify', f'{tip}^{{commit}}'],
                                     text=True).strip()
    manifest = 'configs/userland.toml'
    data = subprocess.check_output(['git', '-C', REPO, 'show', f'{commit}:{manifest}'])
    if (REPO / manifest).read_bytes() != data:
        raise SystemExit(f'--userland-tip {commit[:12]}: sync {manifest} from the pinned commit before staging')
    return commit, stage.load_manifest(REPO / manifest)


def installed_userland(kit, step):
    """Bind the carried stage and its archive to the installed kit's pins."""
    live = kit / f'ul-s36p{step}/live'
    pins = json.loads((kit / f'inst-s36p{step}/pins.json').read_text())
    record = json.loads((live / 'live.json').read_text())
    if (digest(live / 'staging/SHA256SUMS') != pins['stage_sums_sha256']
            or digest(live / 'userland-update.tar') != record['archive_sha256']
            or record['archive_sha256'] != pins['archive_sha256']
            or digest(live / 'kernel.macho.trustcache') != pins['trust_sha256']):
        raise SystemExit(f'{live}: the stage, archive or trust cache differs from the installed kit pins')
    with tarfile.open(live / 'userland-update.tar') as archive:
        member = archive.getmember('userland/SHA256SUMS')
        if not member.isfile() or archive.extractfile(member).read() != (live / 'staging/SHA256SUMS').read_bytes():
            raise SystemExit(f'{live}: the rollback archive describes a different staging tree')
    return live


def launchd_definition(dest):
    """Recognize loose and embedded launchd plists, including old rows typed file."""
    return dest.endswith('.plist') and (
        stage.dest_kind(dest) in ('daemon', 'agent') or bool(stage.BUNDLED_AGENT.fullmatch(dest))
        or bool(stage.view_job(dest)))


def launchd_handover(rows, plan, dropped=()):
    """{dest: record} of the carried rows a tree with the two startup helpers (stage.STARTUP_UNIT) leaves out of the release: the
    superseded startup units whole, and every job of ours in /Library or in Piano Monitor's bundle. install.sh retires the installed files at the next boot
    (docs/startup-jobs.md). Any other launchd job that disappears is refused unless --drop-unit names its unit (DROPPED)."""
    ready = {u['name']: u['files'] for u in plan['units'] if not u['planned']}
    planned = {f['dest'].casefold() for files in ready.values() for f in files}
    moved = stage.STARTUP_UNIT in ready
    retired, unknown = {}, []
    for row in rows:
        unit, kind, dest = row[0], row[1], row[8]
        if dest.casefold() in planned:
            continue
        if moved and unit in stage.STARTUP_SUPERSEDED_UNITS and unit not in ready:
            reason = 'its unit is replaced by ' + stage.STARTUP_UNIT
        elif moved and stage.announced_job(dest):
            reason = 'no startup job of ours stays in /Library or in an app'
        else:
            if kind != 'link' and launchd_definition(dest) and unit not in dropped:
                unknown.append(dest)
            continue
        retired[dest] = {'unit': unit, 'dest': dest, 'reason': reason}
    if unknown:
        raise SystemExit('carried launchd jobs the pinned manifest no longer installs, and that no startup helper replaces:\n  '
                         + '\n  '.join(sorted(unknown)))
    return retired


def freshness(units, sources, replaced, accepted, changed):
    """Classify the carried UNITS: {'fresh', 'stale', 'accepted', 'replaced', 'unmapped'}: lists or a dict of
    changed paths. CHANGED(paths) returns the paths changed since the carried build."""
    report = {'fresh': [], 'stale': {}, 'accepted': {}, 'replaced': sorted(replaced), 'unmapped': []}
    for unit in sorted(units):
        if unit in replaced:
            continue
        if unit not in sources:
            report['unmapped'].append(unit)
            continue
        delta = changed(sources[unit])
        if not delta:
            report['fresh'].append(unit)
        elif unit in accepted:
            report['accepted'][unit] = {'reason': accepted[unit], 'changed': delta}
        else:
            report['stale'][unit] = delta
    return report


def bundle_root(dests):
    """The one .app/.driver/.bundle directory every destination in DESTS is under."""
    roots = {dest.split('/Contents/', 1)[0] for dest in dests if '/Contents/' in dest}
    if len(roots) != 1 or any('/Contents/' not in dest for dest in dests):
        raise SystemExit(f'not one signed bundle: {sorted(dests)}')
    root = roots.pop()
    if not root.endswith(('.app', '.driver', '.bundle')):
        raise SystemExit(f'{root}: not an .app, .driver or .bundle')
    return root


def bundle_replacement(unit, dests, bundle):
    """{dest: bytes} for the carried rows DESTS of UNIT from the signed BUNDLE directory: the same members, a valid
    seal, the same architectures as the carried Mach-Os, and, beside it, a build.json that names the bytes."""
    root = bundle_root(dests)
    if Path(root).name != bundle.name:
        raise SystemExit(f'--replace-bundle {unit}: {bundle.name} is not {Path(root).name}')
    members = {path.relative_to(bundle).as_posix(): path for path in bundle.rglob('*') if path.is_file()}
    wanted = {dest[len(root) + 1:]: dest for dest in dests}
    if set(members) != set(wanted):
        raise SystemExit(f'--replace-bundle {unit}: members {sorted(members)} are not the carried rows {sorted(wanted)}')
    verify(bundle, '--deep')
    record = bundle.parent / 'build.json'
    if record.is_file():
        built = json.loads(record.read_text())
        assert built.get('bundle') == bundle.name, record
        assert built['files'] == {name: digest(path) for name, path in members.items()}, record
        executables = [path for name, path in members.items() if name.startswith('Contents/MacOS/')]
        assert [identity(path)['cdhash'] for path in executables] == [built['cdhash']], record
        commit = built.get('commit')
        if not commit or subprocess.run(['git', '-C', REPO, 'merge-base', '--is-ancestor', commit, 'HEAD']).returncode:
            raise SystemExit(f'--replace-bundle {unit}: {record} names commit {commit!r}, not in this tree\'s history')
        later = changed_paths(commit, ADDON_SOURCES.get(unit, ()))
        if later:
            raise SystemExit(f'--replace-bundle {unit}: built at {commit[:12]}; changed since: {", ".join(later)}')
    else:
        raise SystemExit(f'--replace-bundle {unit}: no build.json beside {bundle} (the build record names its commit)')
    return {wanted[name]: path.read_bytes() for name, path in members.items()}


def manifest_plan(recognizeme=None):
    """The manifest plan, with the Face ID add-on of RECOGNIZEME as unit recognizeme when given (stage.py's
    --recognizeme-dir: add_recognizeme checks the signed bundles and builds the unit's file list)."""
    plan = stage.load_manifest(REPO / 'configs/userland.toml')
    return stage.add_recognizeme(plan, Path(recognizeme)) if recognizeme is not None else plan


def unit_rows(unit, build_dir, option, check=False, recognizeme=None):
    """[(file, bytes)] of the ready UNIT of configs/userland.toml as tooling/userland/stage.py stages it (build_all):
    each file built from this tree, a launchd job in the staged form (its script named directly when the shebang
    selects the job's interpreter, Disabled for a unit that is off), and the unit's symbolic links. CHECK also runs
    stage.py's job checks against the whole manifest, which records each job's label. RECOGNIZEME names the local
    add-on directory whose unit recognizeme (stage.py add_recognizeme) is staged with the manifest's units."""
    plan = manifest_plan(recognizeme)
    match = [u for u in plan['units'] if u['name'] == unit and not u['planned']]
    if not match:
        raise SystemExit(f'{option} {unit}: not a ready unit of configs/userland.toml')
    built = []
    for f in match[0]['files']:
        f['on'] = match[0]['on']
        path = stage.build_file(f, build_dir)
        f['path'] = path
        built.append((f, path.read_bytes()))
    if check:
        stage.check_jobs(plan, built)
    scripts = {f['dest']: data.partition(b'\n')[0] for f, data in built
               if data.startswith(b'#!') and int(f['mode'], 8) & 0o111}
    rows = []
    for f, data in built:
        if f['kind'] != 'file':
            job = plistlib.loads(data)
            pinned = (stage.plan_unit_pinned(plan, f) if hasattr(stage, 'plan_unit_pinned')
                      else any(u.get('pinned') for u in plan['units'] if u['name'] == f['unit']))
            changed = not pinned and stage.name_script(job, scripts)
            if not f['on']:
                job['Disabled'] = True
                changed = True
            if changed:
                data = plistlib.dumps(job, fmt=plistlib.FMT_XML)
        rows.append((f, data))
    return rows + stage.link_rows(match[0])


def rebuild_replacement(unit, dests, build_dir):
    """{dest: bytes} for the carried rows DESTS of UNIT rebuilt from this tree with the stage.py recipe (a launchd
    job in the staged form, so a unit whose job is unchanged rebuilds to its carried bytes)."""
    built = [(f, data) for f, data in unit_rows(unit, build_dir, '--rebuild-unit')
             if f['dest'] in dests or not stage.view_job(f['dest'])]   # a moved job: moved_jobs()
    if {f['dest'] for f, _ in built} != set(dests):
        raise SystemExit(f'--rebuild-unit {unit}: the manifest installs {sorted(f["dest"] for f, _ in built)}, '
                         f'the carried rows are {sorted(dests)}')
    return {f['dest']: data for f, data in built}


def moved_jobs(unit, plan, dests, build_dir):
    """[(file, bytes)] of the App-cryptex view plists of the kept UNIT that are not among its carried rows DESTS."""
    return [(dict(f, on=u['on']), stage.build_file(f, build_dir).read_bytes()) for u in plan['units'] if u['name'] == unit
            for f in u['files'] if stage.view_job(f['dest']) and f['dest'] not in dests]


def new_rows(built):
    """The manifest rows of BUILT files the predecessor does not carry."""
    return [(dict(unit=f['unit'], kind=f['kind'], on=f['on'], mode=f['mode'], owner=f['owner'], sha256=stage.sha(data),
                  staged=f.get('staged') or f'files/{f["unit"]}/{f["name"]}', dest=f['dest'], label=f.get('label', '-')), data)
            for f, data in built]


def check_replacement(dest, old, new):
    """A replacement keeps what the carried row is: a thin or fat Mach-O with the same architectures, or not one."""
    kinds = [bool(hashes(dest, data)) for data in (old, new)]
    if kinds[0] != kinds[1]:
        raise SystemExit(f'{dest}: the replacement and the carried file are not both Mach-Os (or both not)')
    if kinds[0]:
        def archs(data):
            slices = stage.fat_slices(data)
            if slices:
                return sorted(arch for arch, _ in slices)
            cputype, subtype = struct.unpack_from('<II', data, 4)
            return [stage.macho_arch_name(cputype, subtype)]
        if archs(old) != archs(new):
            raise SystemExit(f'{dest}: architectures {archs(new)} replace {archs(old)}')


def split_pair(spec, option):
    name, sep, value = spec.partition('=')
    if not sep or not name or not value:
        raise SystemExit(f'{option} {spec!r}: UNIT=VALUE')
    return name, value


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def dump(path, obj):
    path.write_text(json.dumps(obj, indent=2, sort_keys=True) + '\n')


def hashes(name, data):
    if data[:4] == stage.MACHO:
        return {stage.macho_cdhash(data)}
    if data[:4] in stage.FAT_MAGICS:
        return set(stage.fat_cdhashes(name, data).values())
    return set()


def verify(path, *opts):
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', *opts, path], check=True)


def identity(path):
    verify(path)
    architecture = subprocess.check_output(['/usr/bin/lipo', '-archs', path], text=True).strip()
    signature = subprocess.run(['/usr/bin/codesign', '-dvvv', '--arch', architecture, path],
                               capture_output=True, text=True, check=True).stderr
    cdhash = next(line.partition('=')[2] for line in signature.splitlines() if line.startswith('CDHash='))
    assert hashes(path.name, path.read_bytes()) == {cdhash}, path
    return {'bytes': path.stat().st_size, 'sha256': digest(path), 'cdhash': cdhash,
            'architectures': [architecture]}


LINKEDIT_PAYLOADS = (0x26, 0x29, 0x80000033, 0x80000034)   # function starts, data in code, exports trie, chained fixups


def dylib_build(path):
    """What `install_name_tool -id` and the signature over its result leave alone, of a thin arm64e dylib: its UUID and
    install name, every load command but the install name, the symbol table and the signature, the segments, every
    section with the bytes and the relocation entries its file offsets name, the symbols by name and value (the rewrite
    re-lays the string table), and the payloads the link-edit load commands name. Two files whose tuples but the
    install name are equal are one build."""
    data = path.read_bytes()
    magic, cpu, subtype, kind, count = struct.unpack_from('<5I', data)
    assert (magic, cpu, subtype & 0xff, kind) == (0xfeedfacf, 0x0100000c, 2, 6), path
    commands, segments, sections, symbols, payloads, offset, uuid, install = [], [], [], [], [], 32, None, None
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, offset)
        body = data[offset + 8:offset + size]
        if cmd == 0x1b:
            uuid = body[:16]
        elif cmd == 0xd:
            install = body[struct.unpack_from('<I', body)[0] - 8:].split(b'\0', 1)[0]
        elif cmd == 0x19:
            vmaddr, vmsize, foff_lo, foff_hi = struct.unpack_from('<QQII', body, 16)
            if body[:16].rstrip(b'\0') == b'__LINKEDIT':
                vmsize = 0
            segments.append((body[:16], vmaddr, vmsize, foff_lo, foff_hi))
            for index in range(struct.unpack_from('<I', body, 56)[0]):
                section = body[64 + 80 * index:64 + 80 * (index + 1)]
                address, length = struct.unpack_from('<QQ', section, 32)
                at, _align, reloff, nreloc, flags = struct.unpack_from('<5I', section, 48)
                sections.append((section[16:32].rstrip(b'\0') + b'/' + section[:16].rstrip(b'\0'), address, length,
                                 section[64:], section[76:80],
                                 b'' if (flags & 0xff) in (1, 0xc, 0x12) or not at else data[at:at + length],
                                 data[reloff:reloff + 8 * nreloc]))
        elif cmd == 0x2:
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', body)
            strings = data[stroff:stroff + strsize]
            symbols.extend((strings[strx:].split(b'\0', 1)[0], n_type, n_sect, n_desc, value) for strx, n_type, n_sect,
                           n_desc, value in struct.iter_unpack('<IBBHQ', data[symoff:symoff + 16 * nsyms]))
        elif cmd in LINKEDIT_PAYLOADS:
            start, length = struct.unpack_from('<II', body)
            payloads.append((cmd, data[start:start + length]))
        elif cmd != 0x1d:
            commands.append((cmd, body))
        offset += size
    return uuid, install, commands, segments, sections, sorted(symbols), payloads


def carried_without_current_gpu(rows, base, replace_stager_owned=False):
    """Keep the previous ABI's app2 unit: it is the previous ESP's rollback plugin.

    Only the newly staged bundle's two app2 prefixes and its link into the OS cryptex are replaced. In particular,
    NativeAdrenoMetal.bundle is not a prefix-match casualty of staging
    NativeAdrenoMetal6.bundle; retirement is a later, explicit --drop-unit.
    With replace_stager_owned (compose-93u's --userland-tip), also drop every
    unit this stager appends afresh, preventing duplicate destinations while
    retaining the previous gpu-nativeadrenometal rollback unit.
    """
    prefixes = (base + '/', f'{stage.GPU_ADDONS}/{BUNDLE}/')
    os_link = f'{stage.GPU_APP_LIBRARY}/{stage.GPU_OS_LINKS}/{BUNDLE}'
    return [row for row in rows if not row[8].startswith(prefixes) and row[8] != os_link
            and not (replace_stager_owned and row[0] in STAGER_OWNED)]


def retired_carried_units(rows, step):
    """Carried units the release retires without a manifest unit of their own: piano-bluetooth-path1 (stage.RETIRED_BT) leaves
    every layer from DROP_STEP on. Older kits carried it as an addon only (no unit row in the old manifest), so --drop-unit alone
    missed it and its /usr/local/libexec/piano-bt-probe collided with the new piano-bt-probe (docs/userland.md: no layer carries it)."""
    return {stage.RETIRED_BT} if step >= DROP_STEP and any(row[0] == stage.RETIRED_BT for row in rows) else set()


def file_row(unit, dest, inside, data):
    mode = '0755' if hashes(dest, data) else '0644'
    return dict(unit=unit, name=Path(dest).name, kind='file', on=True, mode=mode,
                owner='root:wheel', sha256=stage.sha(data), staged=f'files/{unit}/{inside}',
                dest=dest, label='-')


def verify_archive(live, tree, bundles):
    with tarfile.open(live / 'userland-update.tar') as archive:
        files = [member for member in archive if not member.isdir()]
        expected = {f'userland/{name}': data for name, (data, _) in tree.items()}
        assert len(files) == len(expected) and {member.name for member in files} == expected.keys()
        assert all(member.isfile() and archive.extractfile(member).read() == expected[member.name]
                   for member in files)
        for bundle, bundle_rows in bundles:
            for row in bundle_rows:
                original = bundle / row['dest'].split(f'/{BUNDLE}/', 1)[1]
                assert archive.extractfile('userland/' + row['staged']).read() == original.read_bytes()
    print(f'PASS {len(files)} files read back from the live archive')


def fastrpc_rows(stage_dir):
    """([(row, bytes)], {name: identity}) for the _modver=1.0 FastRPC userland in STAGE_DIR: its SHA256SUMS verified,
    the three required files and any arm64e builds installed under FASTRPC_DEST, every Mach-O's signature read."""
    sums = stage_dir / 'SHA256SUMS'
    if not sums.is_file():
        raise SystemExit(f'--fastrpc-stage {stage_dir}: no SHA256SUMS')
    subprocess.run(['/usr/bin/shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=stage_dir, check=True)
    listed = {line.split(None, 1)[1].strip().lstrip('*') for line in sums.read_text().splitlines() if line.strip()}
    names = [*FASTRPC_FILES, *(name for name in FASTRPC_OPTIONAL if (stage_dir / name).is_file())]
    missing = [name for name in names if name not in listed]
    if missing:
        raise SystemExit(f'--fastrpc-stage {stage_dir}: not in its SHA256SUMS: {", ".join(missing)}')
    rows, record = [], {}
    for name in names:
        path = stage_dir / name
        data = path.read_bytes()
        if hashes(name, data):
            record[name] = identity(path)
        else:
            record[name] = {'bytes': len(data), 'sha256': stage.sha(data)}
        rows.append((file_row(FASTRPC_UNIT, f'{FASTRPC_DEST}/{name}', name, data), data))
    if not all(name in record and 'cdhash' in record[name] for name in FASTRPC_FILES[:2]):
        raise SystemExit(f'--fastrpc-stage {stage_dir}: piano-fastrpc-hello and libcdsprpc.dylib are signed Mach-Os')
    return rows, record


def historical_icd(record_path, icd):
    """Check the Step 36 producer record without requiring the retired Turnip build tree."""
    saved = json.loads(record_path.read_text())
    def checksum(fields):
        return hashlib.sha256(json.dumps(fields, sort_keys=True, separators=(',', ':')).encode()).hexdigest()

    # Digest of the original input map at DIRECT_SOURCE_36 (builder, staged ABI headers and Mesa patches).
    if checksum(saved['inputs']) != '7526210c7d3cef80051fed9292bd3cee58eaaa7646c726cabe5a285dabe3e36d':
        raise SystemExit('Step 36 ICD input mismatch')
    fields = {k: saved[k] for k in ('inputs', 'mesa_tree_sha256', 'bind_helper_sha256', 'arch')}
    if checksum(fields) != saved['key'] or digest(icd) != saved['icd_sha256']:
        raise SystemExit('Step 36 ICD record mismatch')
    return {'icd_key': saved['key'], 'icd_inputs': saved['inputs'], 'mesa_tree_sha256': saved['mesa_tree_sha256'],
            'icd_record_sha256': digest(record_path)}


def pinned_metal(directory, bench):
    """Check a cached producer against the verified release, including the standalone copies."""
    root = Path(subprocess.check_output([sys.executable, REPO / 'tooling/build/fetch-enhancement-packs.py',
                                         '--pack', 'directmetal'], text=True).strip())
    expected = {p.name: p for p in (root / 'metallib').glob('*.metallib')}
    for name in (COMPILER, 'libpiano_a830_direct.dylib'):
        expected[name] = root / BUNDLE / 'Contents/MacOS' / name
    def tree(folder):
        return {p.relative_to(folder): digest(p) for p in folder.rglob('*') if p.is_file() and p != bench / 'SHA256SUMS'}

    if tree(root / BUNDLE) != tree(directory / 'pure-direct' / BUNDLE):
        raise SystemExit('staged bundle differs from the pinned DirectMetal release')
    if tree(bench) != {Path(name): digest(p) for name, p in expected.items()}:
        raise SystemExit('standalone files differ from the pinned DirectMetal release')


def pinned_infer(build_dir):
    """Build the native NPU and FastRPC units with the same install paths, links and modes as a fresh userland stage."""
    built = [item for unit in INFER_UNITS for item in unit_rows(unit, build_dir, 'native NPU/FastRPC')]
    tools = {f['name']: identity(f['path']) for f, data in built
             if f['unit'] == FASTRPC_UNIT and f['kind'] == 'file' and hashes(f['name'], data)}
    return new_rows(built), tools


def staged_producer(directory):
    """(source commit, {variant: executable digest}, Direct dylib digest) of the staged GPU userland, from its SOURCE_COMMIT.txt and
    SHA256SUMS. main() checks every file of the set against that list."""
    sums = dict(reversed(line.split('  ', 1)) for line in (directory / 'SHA256SUMS').read_text().splitlines())
    commit = (directory / 'SOURCE_COMMIT.txt').read_text().strip()
    name = f'pure-direct/{BUNDLE}/Contents/MacOS/NativeAdrenoMetal'
    if not re.fullmatch('[0-9a-f]{40}', commit) or name not in sums or 'libpiano_a830_direct.dylib' not in sums:
        raise SystemExit(f'{directory}: no staged GPU userland (SOURCE_COMMIT.txt, {name}, libpiano_a830_direct.dylib)')
    return commit, {'pure-direct': sums[name]}, sums['libpiano_a830_direct.dylib']


def main():
    global DIRECT_SOURCE_92
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('predecessor', 'bundle_stage', 'bench_stage', 'out'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--step', type=int, choices=(16, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92), default=16)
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
    parser.add_argument('--fastrpc-stage', type=Path, metavar='DIR',
                        help=f'Step 3.6.{FASTRPC_STEP} on: the _modver=1.0 FastRPC userland (SHA256SUMS inside) '
                        f'installed under {FASTRPC_DEST}')
    parser.add_argument('--rebuild-unit', action='append', default=[], metavar='UNIT',
                        help='Step 3.6.23 on: rebuild a carried configs/userland.toml unit from this tree')
    parser.add_argument('--replace-bundle', action='append', default=[], metavar='UNIT=DIR',
                        help='Step 3.6.23 on: replace a carried signed bundle unit with DIR (a build.json beside it)')
    parser.add_argument('--accept-stale', action='append', default=[], metavar='UNIT=REASON',
                        help='Step 3.6.23 on: carry a unit whose sources changed, with the reason recorded')
    parser.add_argument('--drop-unit', action='append', default=[], metavar='UNIT',
                        help=f'Step 3.6.{DROP_STEP} on: leave a carried unit out of the release (its installed files are retired)')
    parser.add_argument('--add-unit', action='append', default=[], metavar='UNIT',
                        help='Step 3.6.23 on: stage a ready configs/userland.toml unit that the predecessor does not '
                             'carry, or that --drop-unit takes out because its files are others now, built from this tree')
    parser.add_argument('--carried-freeze', help='the commit the carried rows were built from '
                        '(default: the predecessor manifest\'s source_freeze)')
    parser.add_argument('--userland-tip', metavar='COMMIT',
                        help='carry userland from the installed kit and compare with this pinned trunk manifest')
    parser.add_argument('--recognizeme-dir', type=Path, metavar='DIR',
                        help='stage a local RecognizeMe-piano build kept outside this repository as unit recognizeme '
                             '(stage.py --recognizeme-dir): RecognizeMe.app, RecognizeMe.prefPane and '
                             'ryo.RecognizeMe.agent.plist in DIR')
    args = parser.parse_args()
    recognizeme = stage.recognizeme_dir(args)
    fresh_options = (args.rebuild_unit or args.replace_bundle or args.accept_stale or args.carried_freeze or args.add_unit
                     or recognizeme is not None)
    if args.step < FRESH_STEP and fresh_options:
        parser.error(f'--rebuild-unit, --replace-bundle, --accept-stale, --carried-freeze and --recognizeme-dir start at '
                     f'Step 3.6.{FRESH_STEP}')
    if recognizeme is not None and stage.RECOGNIZEME_UNIT in args.add_unit:
        parser.error(f'--recognizeme-dir stages unit {stage.RECOGNIZEME_UNIT} itself: no --add-unit {stage.RECOGNIZEME_UNIT}')
    replace_bundles = dict(split_pair(spec, '--replace-bundle') for spec in args.replace_bundle)
    accepted = dict(split_pair(spec, '--accept-stale') for spec in args.accept_stale)
    if args.drop_unit and args.step < DROP_STEP:
        parser.error(f'--drop-unit starts at Step 3.6.{DROP_STEP}')
    dropped_units = set(args.drop_unit)
    if dropped_units & set(STAGER_OWNED):
        parser.error(f'--drop-unit: the stager owns {sorted(dropped_units & set(STAGER_OWNED))}')
    overlap = (set(args.rebuild_unit) & set(replace_bundles)) | ((set(args.rebuild_unit) | set(replace_bundles)) & set(accepted)) \
        | (dropped_units & (set(args.rebuild_unit) | set(replace_bundles) | set(accepted)))
    if overlap or len(set(args.rebuild_unit)) != len(args.rebuild_unit) or len(dropped_units) != len(args.drop_unit):
        parser.error(f'a unit is rebuilt, replaced or accepted once: {sorted(overlap) or args.rebuild_unit}')
    if 22 <= args.step < 92 and (args.step not in UNIFIED_EXECUTABLES or args.step not in DIRECT_DYLIBS):
        # Several candidate producers can sit side by side in the staging volume: the release names its own.
        parser.error(f'pin the signed Step 3.6.{args.step} Unified and Pure executables and their Direct dylib '
                     '(UNIFIED_EXECUTABLES, DIRECT_DYLIBS) before staging it')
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
    if args.step < 92 and (args.step >= FASTRPC_STEP) != (args.fastrpc_stage is not None):
        parser.error(f'--fastrpc-stage is required only from Step 3.6.{FASTRPC_STEP} on')
    if args.step >= 92 and args.fastrpc_stage:
        parser.error('FastRPC builds natively from configs/userland.toml. Omit --fastrpc-stage.')
    installed_step = INSTALLED_PREDECESSOR.get(args.step)
    installed_kit = getattr(args, f'step{installed_step}') if installed_step else None
    if args.userland_tip and not installed_kit:
        parser.error('--userland-tip requires an installed predecessor kit')
    tip, plan = pinned_userland(args.userland_tip) if args.userland_tip else (None, None)
    release = f's36p{args.step}'
    out = args.out.resolve()
    base_live = args.predecessor / 'ul-s36p15/live'
    prior = installed_userland(installed_kit, installed_step) if tip else base_live
    prior_kit = installed_kit if tip else args.predecessor
    live = out / f'ul-{release}/live'
    live.mkdir(parents=True, exist_ok=True)
    old_record = json.loads((prior / 'live.json').read_text())
    assert digest(prior / 'userland-update.tar') == old_record['archive_sha256']
    rows, before = stage.read_staging(prior / 'staging')
    dropped_units |= retired_carried_units(rows, args.step)
    if recognizeme is not None:
        plan = stage.add_recognizeme(plan if plan is not None else stage.load_manifest(REPO / 'configs/userland.toml'),
                                     recognizeme)
    elif tip and plan is not None and any(row[0] == stage.RECOGNIZEME_UNIT for row in rows):
        # A carried add-on keeps its launchd job: the pinned manifest does not list the unit, so name its rows here.
        plan = {**plan, 'units': [*plan['units'], {
            'name': stage.RECOGNIZEME_UNIT, 'on': True, 'planned': False,
            'files': [{'dest': row[8]} for row in rows if row[0] == stage.RECOGNIZEME_UNIT and row[1] != 'link']}]}
    retired = launchd_handover(rows, plan, dropped_units) if tip else {}
    for entry in retired.values():
        print(f'retired {entry["unit"]}: {entry["dest"]}: {entry["reason"]}')

    subprocess.run(['/usr/bin/shasum', '-a', '256', '-c', 'SHA256SUMS'],
                   cwd=args.bundle_stage, check=True)
    no_vulkan = args.step >= NO_VULKAN_STEP
    source = args.bundle_stage / ('pure-direct' if no_vulkan else 'hybrid' if args.step >= 19 else '') / BUNDLE
    if args.step == 16:
        for name, wanted in EXPECTED.items():
            assert digest(source / name) == wanted, name
    if args.step == 92:
        pinned_metal(args.bundle_stage, args.bench_stage)
        DIRECT_SOURCE_92, UNIFIED_EXECUTABLES[92], DIRECT_DYLIBS[92] = staged_producer(args.bundle_stage)
    if args.step in UNIFIED_EXECUTABLES:
        for variant, wanted in UNIFIED_EXECUTABLES[args.step].items():
            path = args.bundle_stage / variant / BUNDLE / 'Contents/MacOS/NativeAdrenoMetal'
            assert digest(path) == wanted, path
    if args.step in DIRECT_DYLIBS:
        for variant in UNIFIED_EXECUTABLES[args.step]:
            path = args.bundle_stage / variant / BUNDLE / 'Contents/MacOS/libpiano_a830_direct.dylib'
            assert digest(path) == DIRECT_DYLIBS[args.step], path
    bundle = out / 'metal' / BUNDLE
    shutil.copytree(source, bundle, dirs_exist_ok=True)
    verify(bundle, '--deep')
    bundle_files = {path.relative_to(bundle).as_posix(): path for path in bundle.rglob('*') if path.is_file()}
    assert 'Contents/Info.plist' in bundle_files
    seal = 'Contents/_CodeSignature/CodeResources'
    base = f'{stage.GPU_APP_LIBRARY}/{stage.GPU_APP_DIR}/{BUNDLE}'
    seal_data = bundle_files[seal].read_bytes()
    gpu_rows = stage.gpu_app2_layer(GPU_UNIT, bundle.stem,
                                    [(name, path.read_bytes()) for name, path in bundle_files.items()
                                     if name != seal])
    gpu_rows.append((file_row(GPU_UNIT, f'{base}/{seal}', seal, seal_data), seal_data))
    subprocess.run([sys.executable, REPO / 'tooling/build/check-bundle-paths.py',
                    bundle, '--checkout', REPO], check=True)
    if no_vulkan:
        macho_names = (*MACHOS[:2], COMPILER)
        assert {path.name for path in (bundle / 'Contents/MacOS').iterdir()} == set(macho_names), 'not the Pure Direct bundle'
        assert not (args.bundle_stage / 'hybrid').exists() and not (args.bundle_stage / 'turnip-icd.inputs.json').exists()
    else:
        macho_names = (*MACHOS, 'nam-gl-compiler') if args.step >= 20 else MACHOS
    macho = {name: identity(bundle / 'Contents/MacOS' / name) for name in macho_names}
    assert all(macho[name]['architectures'] == ['arm64e'] for name in macho_names if name != 'nam-gl-compiler')
    linkage = subprocess.check_output(['/usr/bin/otool', '-L', bundle / 'Contents/MacOS/NativeAdrenoMetal'],
                                      text=True)
    assert any(line.strip().startswith('@loader_path/libpiano_a830_direct.dylib (')
               for line in linkage.splitlines())
    print('PASS bundle arm64e signatures, paths and local Direct Metal dependency')
    bundles = [(bundle, [row for row, _ in gpu_rows if row['dest'].startswith(base + '/')])]
    pure_rows = []
    pure_provenance = {}
    pure = bundle   # from Step 3.6.37 the GPU unit's bundle is the Pure one
    if 19 <= args.step < NO_VULKAN_STEP:
        pure = out / 'metal/pure-direct' / BUNDLE
        shutil.copytree(args.bundle_stage / 'pure-direct' / BUNDLE, pure, dirs_exist_ok=True)
        verify(pure, '--deep')
        subprocess.run([sys.executable, REPO / 'tooling/build/check-bundle-paths.py',
                        pure, '--checkout', REPO], check=True)
        pure_files = {path.relative_to(pure).as_posix(): path for path in pure.rglob('*') if path.is_file()}
        assert not any(Path(name).name == 'libvulkan_freedreno.dylib' for name in pure_files)
        pure_machos = {}
        for name, path in sorted(pure_files.items()):
            data = path.read_bytes()
            pure_rows.append((file_row('piano-direct-pure', f'{PURE_DEST}/{name}', name, data), data))
            if hashes(name, data):
                pure_machos[name] = identity(path)
        assert all(entry['architectures'] == ['arm64e'] for entry in pure_machos.values())
        assert {f'Contents/MacOS/{name}' for name in MACHOS[:2]} <= pure_machos.keys()
        pure_provenance = {'destination': PURE_DEST, 'mach_o': pure_machos,
                           'bundle_files': {name: digest(path) for name, path in pure_files.items()}}
        bundles.append((pure, [row for row, _ in pure_rows]))

    bench = args.bench_stage
    if args.step == 16:
        bench = out / 'tools/direct-a830'
        bench.mkdir(parents=True, exist_ok=True)
    bench_names = EXPECTED_BENCH
    bench_direct = {}
    if args.step >= 23:
        # The standalone and both plugin routes share the same build and
        # GPU BVH pass ABI. Do not silently carry an older benchmark kit.
        if (bench / 'SHA256SUMS').is_file():
            subprocess.run(['/usr/bin/shasum', '-a', '256', '-c', 'SHA256SUMS'], cwd=bench, check=True)
        assert digest(bench / 'gpu_bvh.metallib') == digest(bundle / 'Contents/Resources/gpu_bvh.metallib') \
            == digest(pure / 'Contents/Resources/gpu_bvh.metallib'), 'gpu_bvh.metallib'
        # The Direct dylib is one build in the benchmark set and in both bundles. From the Step 3.6.23 producer on the
        # benchmark set's copy carries the @rpath install name its standalone tools link and the bundles' copy the
        # @loader_path one the plugin links, so the files differ by that string, the link edit its rewrite re-lays and
        # the signature: the build itself is read (dylib_build) where the bytes differ.
        direct = 'Contents/MacOS/libpiano_a830_direct.dylib'
        assert digest(bundle / direct) == digest(pure / direct), direct
        builds = {name: dylib_build(path) for name, path in
                  (('benchmark set', bench / 'libpiano_a830_direct.dylib'), ('bundles', bundle / direct))}
        if digest(bench / 'libpiano_a830_direct.dylib') != digest(bundle / direct):
            assert builds['benchmark set'][0] == builds['bundles'][0] and \
                builds['benchmark set'][2:] == builds['bundles'][2:], 'the benchmark set\'s Direct dylib is another build'
            print('PASS the benchmark set\'s Direct dylib is the bundles\' build with another install name', flush=True)
        bench_direct = {'sha256': digest(bench / 'libpiano_a830_direct.dylib'),
                        'install_names': {name: build[1].decode() for name, build in builds.items()},
                        'one_build_with_the_bundles': True}
        if args.step >= 92:
            bench_names = ('libpiano_a830_direct.dylib', COMPILER)
        else:
            if (bench / 'piano-direct-metal-rt').is_file():
                bench_names += ('piano-direct-metal-rt',)
            if no_vulkan:
                bench_names += (COMPILER, 'libpiano_a830_direct_loopback.dylib')
    benchmark_files = sorted(set(args.bench_stage.glob('*.metallib')) |
                             {args.bench_stage / name for name in bench_names})
    bench_rows = []
    for path in benchmark_files:
        target = Path(shutil.copy2(path, bench / path.name)) if args.step == 16 else path
        assert digest(path) == digest(target)
        data = target.read_bytes()
        bench_rows.append((file_row('piano-direct-metal', f'{BENCH_DEST}/{path.name}', path.name, data), data))
    standalone = {name: identity(bench / name) for name in bench_names}
    assert all(entry['architectures'] == ['arm64e'] for entry in standalone.values())
    if args.step >= 23:
        # A standalone tool that links the Direct dylib names the install name of the benchmark set's copy, which is
        # the file installed beside it.
        for name in bench_names:
            linked = [line.strip().split(' (')[0] for line in subprocess.check_output(
                ['/usr/bin/otool', '-L', bench / name], text=True).splitlines()[1:]
                if line.strip().startswith('@') and 'libpiano_a830_direct.dylib (' in line]
            assert linked in ([], [bench_direct['install_names']['benchmark set']]), (name, linked)
    tools = args.predecessor / 'tools'
    probe = prior / 'staging/files/vtenc-probe/vtenc-probe'
    if args.step == 16:
        tools = out / 'tools'
        for name in ('fastrpc-probe', 'libcdsprpc.dylib', 'libcalculator_skel.so'):
            shutil.copy2(args.predecessor / 'tools' / name, tools / name)
        probe = tools / 'vtenc-probe'
    fastrpc = {} if args.step >= 92 else {name: identity(tools / name) for name in ('fastrpc-probe', 'libcdsprpc.dylib')}
    vtenc = identity(probe)
    probe_data = probe.read_bytes()
    dest = '/usr/local/bin/vtenc-probe'

    if args.step >= 92:
        fastrpc_stage_rows, fastrpc_tools = pinned_infer(out.parent / f'work/rebuild-{release}')
    else:
        fastrpc_stage_rows, fastrpc_tools = fastrpc_rows(args.fastrpc_stage) if args.fastrpc_stage else ([], {})
    kept = carried_without_current_gpu(rows, base, replace_stager_owned=bool(tip) or args.step >= 92)
    if args.step >= 92:
        kept = [row for row in kept if row[0] not in INFER_UNITS]
    if fastrpc_stage_rows:
        kept = [row for row in kept if not row[8].startswith(FASTRPC_DEST + '/')]
    if recognizeme is not None:
        kept = [row for row in kept if row[0] != stage.RECOGNIZEME_UNIT]
    dropped = {}
    for row in kept:
        if row[0] in dropped_units:
            dropped.setdefault(row[0], []).append(row[8])
    missing = sorted(dropped_units - set(dropped))
    if missing:
        parser.error(f'--drop-unit: no carried row has the unit {", ".join(missing)}')
    kept = [row for row in kept if row[0] not in dropped_units and row[8] not in retired]
    for unit, dests in sorted(dropped.items()):
        print(f'dropped {unit}: {len(dests)} carried row(s) leave the manifest: {", ".join(sorted(dests))}')
    by_unit = {}
    for row in kept:
        by_unit.setdefault(row[0], []).append(row[8])
    replacements, rebuilt = {}, []
    added_rows, added_units = [], {}
    if args.step >= FRESH_STEP:
        for unit in [*args.rebuild_unit, *replace_bundles, *accepted]:
            if unit not in by_unit:
                parser.error(f'{unit}: no carried row has this unit')
        build_dir = out.parent / f'work/rebuild-{release}'   # beside the kit, never inside it (its SHA256SUMS)
        for unit in args.rebuild_unit:
            replacements.update({target: (unit, 'rebuild', data)
                                 for target, data in rebuild_replacement(unit, by_unit[unit], build_dir).items()})
        # A kept unit whose /Library job is retired gets the job's plist in the App-cryptex view; its program stays as carried.
        for unit in sorted({entry['unit'] for entry in retired.values()} & by_unit.keys()):
            for row, data in new_rows(moved_jobs(unit, plan, by_unit[unit], build_dir)):
                added_rows.append((row, data))
                print(f'moved {unit}: its startup job is now {row["dest"]}')
        for unit, directory in replace_bundles.items():
            replacements.update({target: (unit, f'bundle {Path(directory).name}', data) for target, data in
                                 bundle_replacement(unit, by_unit[unit], Path(directory).resolve()).items()})
        for unit in args.add_unit:
            if unit in by_unit or unit in added_units or unit in STAGER_UNITS:
                parser.error(f'--add-unit {unit}: the predecessor carries it (one whose files are others now: '
                             f'--drop-unit {unit} beside it), the stager owns it or it is named twice')
            added = new_rows(unit_rows(unit, build_dir, '--add-unit', check=True))
            added_units[unit] = sorted(row['dest'] for row, _ in added)
            added_rows += added
            print(f'added {unit}: {len(added)} new row(s) from this tree: {", ".join(added_units[unit])}')
        if recognizeme is not None:
            added = new_rows(unit_rows(stage.RECOGNIZEME_UNIT, build_dir, '--recognizeme-dir', check=True,
                                       recognizeme=recognizeme))
            added_units[stage.RECOGNIZEME_UNIT] = sorted(row['dest'] for row, _ in added)
            added_rows += added
            print(f'added {stage.RECOGNIZEME_UNIT}: {len(added)} new row(s) from {recognizeme}: '
                  f'{", ".join(added_units[stage.RECOGNIZEME_UNIT])}')
        freeze = args.carried_freeze or json.loads((prior_kit / 'manifest.json').read_text())[
            'source_head' if tip else 'source_freeze']
        carried_units = set(by_unit) - set(STAGER_OWNED)
        report = freshness(carried_units, unit_sources(REPO / 'configs/userland.toml'),
                           set(args.rebuild_unit) | set(replace_bundles), accepted,
                           lambda paths: changed_paths(freeze, paths))
        for unit in report['unmapped']:
            print(f'NOTE carried {unit}: no recipe in configs/userland.toml or ADDON_SOURCES: carried as installed')
        for unit, entry in report['accepted'].items():
            print(f'NOTE carried {unit}: stale, accepted ({entry["reason"]}): {", ".join(entry["changed"])}')
        if report['stale']:
            raise SystemExit('carried units whose sources changed since ' + freeze[:12] + ' (--rebuild-unit, '
                             '--replace-bundle or --accept-stale UNIT=REASON):\n  ' +
                             '\n  '.join(f'{unit}: {", ".join(paths)}' for unit, paths in report['stale'].items()))
        report['freeze'] = freeze
    carried = []
    for unit, kind, on, mode, owner, group, checksum, staged, target, label in kept:
        data = before[staged]
        if target == dest:
            data, checksum = probe_data, vtenc['sha256']
        if target in replacements:
            _, source, new = replacements.pop(target)
            # A launchd row (daemon or agent) of a rebuilt unit must come out byte for byte as carried: its job definition is
            # not something a rebuild may change behind the release's back. A file row takes the new bytes.
            if kind != 'file' and (args.step < DROP_STEP or new != data):
                raise SystemExit(f'{target}: only a file row is rebuilt or replaced, not a {kind}'
                                 + (' (from Step 3.6.27 on a launchd row is rebuilt only to its carried bytes)'
                                    if args.step >= DROP_STEP else ''))
            check_replacement(target, data, new)
            cdhashes = sorted(hashes(target, new))
            rebuilt.append({'unit': unit, 'dest': target, 'from_sha256': checksum, 'sha256': stage.sha(new),
                            'cdhash': cdhashes[0] if len(cdhashes) == 1 else None, 'source': source})
            if new != data:
                print(f'replaced {unit}: {target}: {checksum[:16]} -> {stage.sha(new)[:16]} ({source})')
            data, checksum = new, stage.sha(new)
        carried.append((dict(unit=unit, kind=kind, on=on == '1', mode=mode, owner=f'{owner}:{group}',
                             sha256=checksum, staged=staged, dest=target, label=label), data))
    assert not replacements, sorted(replacements)
    if tip:
        shipped = {row['dest'] for row, _ in (*carried, *added_rows)}
        missing = [f'{f["dest"]} (--add-unit {u["name"]})' for u in plan['units']
                   if u['on'] and not u['planned'] and u['name'] not in dropped_units - added_units.keys()
                   for f in u['files'] if stage.view_job(f['dest']) and f['dest'] not in shipped]
        if missing:
            raise SystemExit('startup jobs of the pinned manifest that this release would leave out:\n  ' + '\n  '.join(missing))
    items = [*carried, *added_rows, *gpu_rows, *pure_rows, *bench_rows, *fastrpc_stage_rows]
    # The owner's recorded choices go on with the units they are about.
    units = {row['unit'] for row, _ in items}
    choices = {name: choice for name, choice in stage.staged_choices(before['manifest.tsv']).items()
               if name not in added_units and (name in units) == (choice in ('on', 'off'))}
    tree = stage.staging_tree({'choices': choices}, items)
    stage.sync_tree(live / 'staging', tree)
    installed_rows, installed_files = stage.read_staging(live / 'staging')
    assert len(installed_rows) == len(items)
    archive = stage.deterministic_tar(tree, 'userland')
    (live / 'userland-update.tar').write_bytes(archive)
    verify_archive(live, tree, bundles)
    apply = live / 'apply-update.sh'
    apply.write_text(stage.APPLY.format(staging=old_record['staging'], tar_sha=stage.sha(archive)))
    apply.chmod(0o755)
    if args.step == 16:
        shutil.copytree(prior / 'qualification', live / 'qualification', dirs_exist_ok=True)

    prior_cache = (base_live / 'kernel.macho.trustcache').read_bytes()
    assert prior_cache == (args.predecessor / 'K-s36p15.macho.trustcache').read_bytes()
    trust_base = 'Step 3.6.15'
    trust_predecessor = (getattr(args, f'step{INSTALLED_PREDECESSOR[args.step]}')
                         if args.step in INSTALLED_PREDECESSOR else None)
    if trust_predecessor:
        trust_step = INSTALLED_PREDECESSOR[args.step]
        trust_base = f'Step 3.6.{trust_step}'
        trust_live = trust_predecessor / f'ul-s36p{trust_step}/live'
        trust_file = trust_predecessor / f'K-s36p{trust_step}.macho.trustcache'
        trust_record = json.loads((trust_live / 'live.json').read_text())
        assert digest(trust_file) == digest(trust_live / 'kernel.macho.trustcache') == trust_record['trust']['sha256']
        cache = trust_file.read_bytes()
        assert stage.common.trust_hashes(prior_cache) <= stage.common.trust_hashes(cache)
        prior_cache = cache
    prior_hashes = stage.common.trust_hashes(prior_cache)
    # The separately signed capture client needs ordinary TCC consent. The
    # camera layer leaves it out of boot trust, including when carrying its row.
    capture_paths = {row[7] for row in installed_rows if tip and row[8] == CAMERA_CAPTURE}
    # The Face ID add-on's consent client is recorded as untrusted: a platform binary loses its Camera prompt too.
    untrusted_paths = {row[7] for row in installed_rows
                       if row[0] == stage.RECOGNIZEME_UNIT and row[8] == stage.RECOGNIZEME_CLIENT}
    overlay = set().union(*(hashes(name, data) for name, data in installed_files.items()
                            if name not in capture_paths and name not in untrusted_paths))
    wanted = overlay | {entry['cdhash'] for entry in fastrpc.values()}
    trust, added = stage.add_trust(prior_cache, wanted, rekey_release=True)
    installed = stage.common.trust_hashes(trust)
    assert installed == prior_hashes | {bytes.fromhex(cdhash) for cdhash in wanted}
    untrusted = sorted(cdhash for cdhash in overlay if bytes.fromhex(cdhash) not in installed)
    assert not untrusted
    manifest_sha = stage.sha(tree['manifest.tsv'][0])
    desktop = {}
    if tip and old_record.get('desktop'):
        desktop['desktop_bundle_cdhashes'] = stage.verify_archive(
            live / 'userland-update.tar', {value.hex() for value in installed}, manifest_sha=manifest_sha)
    if fastrpc_tools:
        # Every FastRPC Mach-O the release installs is in the trust cache it ships.
        assert all(bytes.fromhex(entry['cdhash']) in installed for entry in fastrpc_tools.values() if 'cdhash' in entry)
        fastrpc_tools = {'destination': FASTRPC_DEST, 'unit': FASTRPC_UNIT, 'files': fastrpc_tools,
                         **({'stage_sums_sha256': digest(args.fastrpc_stage / 'SHA256SUMS')} if args.fastrpc_stage else
                            {'source': 'in-tree'})}
    for path in (live / 'kernel.macho.trustcache', out / f'K-{release}.macho.trustcache'):
        path.write_bytes(trust)

    old_files = {entry['dest']: entry for entry in old_record['files']}
    files = []
    for row, data in items:
        cdhashes = sorted(hashes(row['dest'], data))
        previous = old_files.get(row['dest'], {})
        addon_client = (row['unit'] == stage.RECOGNIZEME_UNIT and row['dest'] == stage.RECOGNIZEME_CLIENT
                        and bool(cdhashes))
        recorded = ((stage.fat_cdhashes(row['dest'], data) if stage.fat_slices(data)
                     else {'thin': stage.macho_cdhash(data)}) if addon_client else None)
        files.append({**previous, **row,
                      'cdhash': None if addon_client else (cdhashes[0] if len(cdhashes) == 1 else None),
                      **({'slice_cdhashes': stage.fat_cdhashes(row['dest'], data)}
                         if data[:4] in stage.FAT_MAGICS and not addon_client else {}),
                      **({'untrusted_cdhashes': recorded} if recorded else {})})
    provenance = {'merge': {16: MERGE_91, 18: MERGE_101, 19: MERGE_103, 20: MERGE_114,
                            21: MERGE_127, 22: MERGE_132, 23: DIRECT_SOURCE_23, 24: DIRECT_SOURCE_24,
                            25: DIRECT_SOURCE_25, 26: DIRECT_SOURCE_26, 27: DIRECT_SOURCE_27,
                            28: DIRECT_SOURCE_28, 29: DIRECT_SOURCE_29,
                            30: DIRECT_SOURCE_30, 31: DIRECT_SOURCE_31,
                            32: DIRECT_SOURCE_32, 33: DIRECT_SOURCE_33, 34: DIRECT_SOURCE_34, 35: DIRECT_SOURCE_35,
                            36: DIRECT_SOURCE_36, 37: DIRECT_SOURCE_37, 38: DIRECT_SOURCE_38,
                            39: DIRECT_SOURCE_39, 40: DIRECT_SOURCE_40, 41: DIRECT_SOURCE_41, 42: DIRECT_SOURCE_42, 43: DIRECT_SOURCE_43, 44: DIRECT_SOURCE_44, 45: DIRECT_SOURCE_45, 46: DIRECT_SOURCE_46, 47: DIRECT_SOURCE_47, 48: DIRECT_SOURCE_48, 49: DIRECT_SOURCE_49, 50: DIRECT_SOURCE_50, 51: DIRECT_SOURCE_51, 52: DIRECT_SOURCE_52, 53: DIRECT_SOURCE_53, 54: DIRECT_SOURCE_54, 55: DIRECT_SOURCE_55, 56: DIRECT_SOURCE_56, 57: DIRECT_SOURCE_57, 58: DIRECT_SOURCE_58, 59: DIRECT_SOURCE_59, 60: DIRECT_SOURCE_60, 61: DIRECT_SOURCE_61, 62: DIRECT_SOURCE_62, 63: DIRECT_SOURCE_63, 64: DIRECT_SOURCE_64, 65: DIRECT_SOURCE_65, 66: DIRECT_SOURCE_66, 67: DIRECT_SOURCE_67, 68: DIRECT_SOURCE_68, 69: DIRECT_SOURCE_69, 70: DIRECT_SOURCE_70, 71: DIRECT_SOURCE_71, 72: DIRECT_SOURCE_72, 73: DIRECT_SOURCE_73, 74: DIRECT_SOURCE_74, 75: DIRECT_SOURCE_75, 76: DIRECT_SOURCE_76, 77: DIRECT_SOURCE_77, 78: DIRECT_SOURCE_78, 79: DIRECT_SOURCE_79, 80: DIRECT_SOURCE_80, 81: DIRECT_SOURCE_81, 82: DIRECT_SOURCE_82, 83: DIRECT_SOURCE_83, 84: DIRECT_SOURCE_84, 85: DIRECT_SOURCE_85, 86: DIRECT_SOURCE_86, 87: DIRECT_SOURCE_87, 88: DIRECT_SOURCE_88, 89: DIRECT_SOURCE_89, 90: DIRECT_SOURCE_90, 91: DIRECT_SOURCE_91, 92: DIRECT_SOURCE_92}[args.step],
                  'bundle_files': {name: digest(path) for name, path in bundle_files.items()},
                  'mach_o': macho}
    if args.step >= 92:
        provenance['packs'] = {p['name']: p['pack_sha256'] for p in tomllib.loads((REPO / 'feeds.toml').read_text())['pack']}
    if args.step >= 19:
        provenance['pure_direct'] = pure_provenance
        if args.step >= 22:
            # The Step 3.6.22 producer staged the two signed bundles and the Direct dylib they both carry, and no
            # bridge archive: the provenance names that dylib where the earlier steps named the archive.
            staged_direct = args.bundle_stage / 'libpiano_a830_direct.dylib'
            assert not (args.bundle_stage / 'bridge-direct.a').exists()
            assert digest(staged_direct) == macho['libpiano_a830_direct.dylib']['sha256']
            provenance.update(link_bridge_sha256=None, staged_direct_dylib_sha256=digest(staged_direct))
        else:
            provenance['link_bridge_sha256'] = digest(args.bundle_stage / 'bridge-direct.a')
    if args.step >= 23:
        provenance['benchmark_direct_dylib'] = bench_direct
    if no_vulkan:
        provenance['turnip'] = {'icd': None, 'no_vulkan_step': NO_VULKAN_STEP}
        print('PASS no Vulkan: the Pure Direct bundle, no Turnip ICD and no translator bridge', flush=True)
    elif args.step == 36:
        provenance['turnip'] = historical_icd(args.bundle_stage / 'turnip-icd.inputs.json',
                                              bundle / 'Contents/MacOS/libvulkan_freedreno.dylib')
    if args.step == 16 or args.step >= 19:
        dump(out / 'metal-provenance.json', provenance)
    dump(live / 'live.json', {**old_record, 'files': files, 'archive_sha256': stage.sha(archive),
                             'metal': provenance, 'direct_a830': standalone, 'vtenc_probe': vtenc,
                             'fastrpc_host_tools': fastrpc, 'installed_trust': trust_base,
                             'installed_trust_sha256': stage.sha(prior_cache),
                             'desktop_manifest_sha256': manifest_sha,
                             **desktop,
                             'predecessor': {'archive_sha256': old_record['archive_sha256'],
                                             'stage_sums_sha256': digest(prior / 'staging/SHA256SUMS')},
                             'stage_delta': {'gpu_bundle': BUNDLE, 'standalone_directory': BENCH_DEST,
                                             'rebuilt': dest},
                             **({'carried_freshness': report, 'rebuilt_carried': rebuilt}
                                if args.step >= FRESH_STEP else {}),
                             **({'fastrpc_m197_tools': fastrpc_tools} if fastrpc_tools else {}),
                             **({'dropped_carried': {unit: sorted(dests) for unit, dests in dropped.items()}}
                                if args.step >= DROP_STEP else {}),
                             **({'added_units': added_units} if added_units else {}),
                             **({'userland_tip': tip, 'retired_launchd': list(retired.values())} if tip else {}),
                             'untrusted': untrusted, 'untrusted_as_installed': len(untrusted),
                             'trust': {'path': 'kernel.macho.trustcache', 'sha256': stage.sha(trust),
                                       'predecessor_count': len(prior_hashes), 'count': len(installed),
                                       'overlay_count': len(overlay), 'added_cdhashes': added}})
    print(f'PASS {len(installed_rows)} install rows, {len(overlay)} overlay CDHashes, '
          f'{len(prior_hashes)} retained + {len(added)} added, untrusted_as_installed == {len(untrusted)}')


if __name__ == '__main__':
    main()
