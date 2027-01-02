#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""The userland of native macOS on piano, staged in one reproducible step (docs/userland.md): configs/userland.toml's files built
(xcrun clang, arm64/arm64e, ad hoc signed by the linker) or copied, put into a copy of the Data seed under the manifest's staging
directory with the on-tablet installer (tooling/userland/install.sh), the seed's boot job told to run it, the Mach-Os' CDHashes added
to the trust cache, and a record of every file's sha256.

    stage.py [--seed out/turnip-a830/stage/scratch-data.img] [--trust out/turnip-a830/stage/kernel.macho.trustcache]
             [--out out/userland/stage] [--manifest configs/userland.toml] [--on UNIT]... [--off UNIT]... [--force]
    stage.py --live out/userland/live [--installed-trust FILE]     the same files as a live update's bundle, no seed (docs/userland.md 7)
             (--carry STAGING [--carry-unit UNIT]... [--drop UNIT]... | --no-carry) [--exclude UNIT]...
    stage.py --plan                                                the manifest, checked, as a table; nothing built
    --gpu-bundle BUNDLE (with any mode, repeatable)                a Metal plugin bundle as one more unit, gpu-<name>: every file of
                                                                   BUNDLE at /Library/GPUBundles/<name>.bundle/..., Mach-Os trusted
    --hal-bundle DRIVER (with any mode, repeatable)                a Core Audio HAL plug-in (AudioServerPlugIn) as one more unit,
                                                                   audio-<name>: every file of DRIVER at
                                                                   /Library/Audio/Plug-Ins/HAL/<name>.driver/..., Mach-Os trusted
--carry STAGING (live mode)                                        the installed addons, carried byte for byte: STAGING is a copy of the
                                                                   tablet's installed staging directory (/private/var/piano/userland,
                                                                   checked against its SHA256SUMS); the manifest's `addons` units (and
                                                                   --carry-unit) are taken from it row for row, file for file. Every other
                                                                   unit installed there must be in the plan or named by --drop, else the
                                                                   update is refused (install.sh --live would prune it). A manifest with
                                                                   `addons` refuses --live without --carry or --no-carry.
--carry-file DEST=FILE (live, with --carry; repeatable)      one carried row's file replaced by FILE's bytes (a new sha256 and,
                                                                   for a Mach-O, its CDHash added to the trust cache the ESP takes):
                                                                   the way to ship a rebuilt addon Mach-O (e.g. the Metal plugin's
                                                                   Turnip libvulkan_freedreno.dylib) into the carried unit's exact
                                                                   installed path (install.sh replaces it by install + mv: a new file)
--exclude UNIT (any mode, repeatable)                              leave a manifest unit out of this build (the installed line's choice,
                                                                   e.g. one the installed line opted out of)
Choices (--on, --off, --exclude, --drop of an addon) are written into manifest.tsv as `# choice` lines. A later --carry of that staging
keeps them until the command line says otherwise for the same unit (--on UNIT takes an off or excluded unit back in).
    stage.py --check-rollback INST --unit PAD --store DIR [--live-sums SHA256]
                                                                   change nothing: INST (a kit's inst-<release>) returns PAD to what it runs
                                                                   now, and both pairs (ESP image, userland) fit together. DIR is the unit's
                                                                   persistent directory, SHA256 that of the live stage's SHA256SUMS
    stage.py --same-record A.json B.json                           whether two image records describe the same image (build paths aside)
In seed mode GPU bundle and HAL plug-in files are also put at their final paths before packing. WindowServer can load Metal (and
coreaudiod its HAL plug-ins) before the boot installer runs; staging an updated executable only beside install.sh would leave its
first process using the seed's old binary.
Live mode keeps the existing installer and rollback path.
PIANO_USERLAND_COMPACT=1 opts into compact-seed's free-space zero fill on the
copied seed. Its large temporary raw file goes under this worktree's out/; the
mount point stays under OUT. Only verified-zero raw ranges are made sparse.

The system layer (docs/data-store.md section 9): the files that change are installed on the running system, never staged into the
seed of an ESP that keeps the owner's Data (that seed is the store's base, tooling/persist/base-seed.py). `stage.py --live DIR
--gpu-bundle out/turnip-a830/pure-direct/NativeAdrenoMetal6.bundle --installed-trust <the base's trust cache>` is that layer: the userland and the
plugin, and the trust cache an ESP takes with --layer DIR. install.sh keeps a copy of every file it replaces that it did not put
there itself (the base's plugin) and puts it back when the unit goes, so taking the layer out restores the base's files.

Outputs (seed mode; the input seed and trust cache are only read):
  OUT/scratch-data.img          the input seed plus STAGING (default /private/var/piano/userland: install.sh, manifest.tsv,
                                SHA256SUMS, files/<unit>/<name>) and the boot job's extra command `sh STAGING/install.sh --boot`
  OUT/kernel.macho.trustcache   the input trust cache plus missing CDHashes, using the Piano release module at the 40-module limit
  OUT/userland.json             the record: inputs, every file (unit, dest, owner, mode, sha256, CDHash, on), outputs, identities
  OUT/stamp                     what the outputs were made from

Idempotent: the build of a file is skipped when its stamp (its sources' bytes, the command, the toolchain) is unchanged, and the
staging when its stamp (the input seed's and trust cache's sha256, every staged file's sha256 and mode, the boot command, FORMAT) is:
then the outputs are left byte for byte as they are and the seed keeps its identity. A restage starts from the input seed again
(never from an earlier output): files of the staging directory that the manifest no longer has are removed, the boot command is
added once, CDHashes the input already has are not added again.

The seed mechanics are tooling/k27/stage-soft-metal.py's (imported, not changed: its sha256 is in build-native-image.sh's stamp):
the packed DBRDISK1 disk unpacked to a sparse raw file in OUT, attached and its APFS volume mounted in one hdiutil step (no
diskutil: this Mac's diskutil mount hangs some days; no sudo: ownership is ignored, the copies are stored as uid/gid 99 with their
modes), the files written, the disk detached and packed again. Every external command runs under a timeout (sh). The owners and
modes of configs/userland.toml are applied by install.sh, as root, from the boot job. A desktop seed without the legacy job
gets a new job, installed as root:wheel on the copied seed with noninteractive sudo.

Every run that changes the staging makes a new seed identity (APFS writes times and transaction ids): docs/data-store.md applies.
An ESP with this seed meets the installed store as another seed's (the store guard keeps it, Data runs volatile) unless the store is
flattened (then the seed is not read at all and none of these files reach Data: the live update path, docs/userland.md section 7).
"""
import argparse
import contextlib
import errno
import fcntl
import functools
import glob
import hashlib
import importlib.util
import io
import json
import os
import plistlib
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import uuid
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        # The macOS Python 3.9 distribution ships Tomli with pip.
        from pip._vendor import tomli as tomllib

D = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(D / 'tooling/userland'))
from battery_history import seed as history_seed  # noqa: E402
from services import seed as job_seed  # noqa: E402
sys.path.insert(0, str(D / 'tooling/pipeline'))
import ccache as ccache_rule  # noqa: E402
from pipelib import clone_file  # noqa: E402
sys.path.insert(0, str(D / 'tooling/persist'))
import common  # noqa: E402  (tooling/persist/common.py: seed identity, trust cache hashes, the installed seed)
sys.path.insert(0, str(D / 'tooling/adt'))
from boot_args import merged_reader_destinations  # noqa: E402

sys.path.insert(0, str(D / 'tooling/w49-ultimate-installer'))
from packaged_desktop import AGENT_DIR, MONITOR, MONITOR_APP, desktop_destination, directory_entries, verify_archive, verify_bundles  # noqa: E402

DESKTOP_UNITS = frozenset(('piano-monitor-app', 'piano-first-login'))
FORMAT = 4   # checksum-bound desktop staging sidecar for a packed seed
SEED_CHARGE_LIMIT = 'off'   # factory preference; the live installer leaves the owner's setting alone
INSTALLER = D / 'tooling/userland/install.sh'
# Piano's launchd jobs (docs/startup-jobs.md): one system service, one session helper and the USB recovery shell. Their plists live in
# kernel 0074's App-cryptex view source (GPU_APP_LIBRARY below), which launchd scans itself as /System/Cryptexes/App/System/Library/
# Launch{Daemons,Agents}: Background Task Management never records such a job (no banner, no Login Items row). They are plain files to
# the installer (kind file: never bootstrapped live; launchd reads them at the next boot).
VIEW_JOB_DIRS = {'/private/var/ngpu/app-library/LaunchDaemons': 'system', '/private/var/ngpu/app-library/LaunchAgents': 'session'}
DIRS = {'/Library/LaunchDaemons': 'daemon', '/Library/LaunchAgents': 'agent', '/usr/local/bin': 'file', '/usr/local/libexec': 'file',
        '/usr/local/lib': 'file',
        '/usr/local/include/piano-fastrpc': 'file',
        '/usr/local/libexec/piano-fastrpc': 'file',
        '/usr/local/libexec/piano-unlock': 'file',
        '/usr/local/libexec/piano-update': 'file',   # standalone pack installer and manifest reader
        **{f'/usr/local/libexec/piano-update/python{part}': 'file' for part in ('', '/bin', '/lib', '/lib/python3.14/lib-dynload')},
        '/private/etc/bluetool': 'file',   # what BlueTool looks for before it updates a controller's serial flash
        '/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610': 'file',   # the built-in panel's desktop sizes
        '/Library/Preferences/SystemConfiguration': 'file',   # DiskArbitration system configuration plist (unit piano-diskarbitration)
        '/usr/local/share/piano/wallpaper': 'file',   # the still wallpaper's data files (unit piano-still-wallpaper)
        '/usr/local/share/piano-touchid': 'file',     # the service's job (unit piano-touchid): launchd loads none from /usr/local/lib*
        **{directory: 'file' for directory in VIEW_JOB_DIRS}}
# A Metal plugin bundle's files (IOGPU looks for <MetalPluginName>.bundle in /Library/GPUBundles first; docs/data-store.md section 5):
# Contents/Info.plist, Contents/MacOS/<file>, Contents/Resources/<file>.
GPU_BUNDLES = '/Library/GPUBundles'
GPU_BUNDLE_FILE = re.compile(r'/Library/GPUBundles/[A-Za-z0-9_-]+\.bundle/Contents/(?:Info\.plist|(?:MacOS|Resources)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)')
# A Core Audio HAL plug-in's files (coreaudiod's driver service loads <name>.driver from /Library/Audio/Plug-Ins/HAL at its launch;
# audio/ns4's PianoMicNS.driver, "Mic (noise reduced)"): Contents/Info.plist, Contents/MacOS/<file>, Contents/Resources/<file> and
# the ad hoc signature's Contents/_CodeSignature/<file> (the driver service refuses a bundle whose seal is missing).
HAL_PLUGINS = '/Library/Audio/Plug-Ins/HAL'
HAL_BUNDLE_FILE = re.compile(r'/Library/Audio/Plug-Ins/HAL/[A-Za-z0-9_-]+\.driver/Contents/(?:Info\.plist|(?:MacOS|Resources|_CodeSignature)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)')
AUTH_PLUGINS = '/Library/Security/SecurityAgentPlugins'
AUTH_PLUGIN_FILE = re.compile(r'/Library/Security/SecurityAgentPlugins/[A-Za-z0-9_-]+\.bundle/Contents/(?:Info\.plist|(?:MacOS|Resources|_CodeSignature)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)')
# An encoder bundle's files (VideoToolbox scans this directory; unit piano-video-encoders), sealed like the two above.
VIDEO_PLUGINS = '/Library/Video/Plug-Ins'
VIDEO_PLUGIN_FILE = re.compile(r'/Library/Video/Plug-Ins/[A-Za-z0-9_-]+\.bundle/Contents/(?:Info\.plist|(?:MacOS|_CodeSignature)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)')
# The device's own CDSP files PianoFastrpc opens (package/PianoFastrpc/PianoFastrpcPlan.h, PF_LIBDIR_STAGED: the unsigned PD's
# shell and the libc++ pair, the driver's second library directory when piano-fastrpc-libdir's has none). Only the owner's
# local copy of the stock dsp_a set may use these Data destinations (add_npu_runtime): the bytes are never in this checkout,
# including its ignored out/.
NPU_ROOT = '/private/var/piano/npu-dsp'
NPU_UNIT = 'piano-npu-dsp'
NPU_FILES = ('fastrpc_shell_unsigned_3', 'libc++.so.1', 'libc++abi.so.1')
NPU_DATA = frozenset(f'{NPU_ROOT}/{name}' for name in NPU_FILES)
NPU_SKEL = f'{NPU_ROOT}/libpiano_npu_skel.so'   # ours, built from tooling/native/npu/dsp-skel (unit piano-ane-helper), in the same directory
NPU_SOURCE = Path('xiaomipad-8pro-mainline/firmware/npu')   # the Ubuntu port's clone: source.json and the stock dsp_a files
# Bundle path rules. The preference-pane rule remains for RecognizeMe; the settings-app rule lets an older kit be read while its
# retired standalone app is cleaned up. Contents/Info.plist, MacOS/<file>, Resources/<file>, and _CodeSignature/CodeResources.
CODE_RESOURCES = '_CodeSignature/CodeResources'
PREFPANE_FILE = re.compile(r'/Library/PreferencePanes/[A-Za-z0-9_-]+\.prefPane/Contents/(?:Info\.plist|(?:MacOS|Resources|_CodeSignature)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)')
SETTINGS_APP_FILE = re.compile(r'/Applications/PianoTabletSettings\.app/Contents/(?:Info\.plist|MacOS/[A-Za-z0-9_+-][A-Za-z0-9._+-]*|_CodeSignature/CodeResources)')
# Piano Remote's app bundle (docs/drivers/ir.md): the SwiftUI IR-blaster app over PianoIR's user client; the exe, its Info.plist and
# its Resources (irlib.bin, LICENCES.txt) and their seal.
REMOTE_APP_FILE = re.compile(r'/Applications/PianoRemote\.app/Contents/(?:Info\.plist|MacOS/PianoRemote|Resources/[A-Za-z0-9_+-][A-Za-z0-9._+-]*|_CodeSignature/CodeResources)')
# The touch keyboard (docs/on-screen-keyboard.md): the system looks for input methods in this directory alone, so its space is the only
# one a destination may have (install.sh valid_rows and pad_userland.py safe_path take the same path).
INPUT_METHOD = '/Library/Input Methods/PianoTouchKeyboard.app'
INPUT_METHOD_FILE = re.compile(re.escape(INPUT_METHOD) + r'/Contents/(?:Info\.plist|MacOS/PianoTouchKeyboard|'
                               r'Resources/[A-Za-z-]+\.lproj/InfoPlist\.strings|_CodeSignature/CodeResources)')
MONITOR_RESOURCE = re.compile(
    r'/Applications/PianoMonitor[.]app/Contents/Resources/(?:[A-Za-z-]+[.]lproj/)?[A-Za-z0-9_+-][A-Za-z0-9._+-]*')
CAMERA_BUNDLE_FILE = re.compile(
    r'/Applications/(?:PianoCamera|PianoCameraCapture|PianoMonitor)\.app/Contents/'
    r'(?:Library/SystemExtensions/com\.unixnu\.PianoCamera\.Extension\.systemextension/Contents/)?'
    r'(?:Info\.plist|PkgInfo|MacOS/[A-Za-z0-9._-]+|Resources/[A-Za-z0-9_+-][A-Za-z0-9._+-]*|_CodeSignature/CodeResources)')
# RecognizeMe-piano ("Face ID", docs/userland.md): an owner's separately built add-on, GPL-3.0-only with non-commercial models. Its files
# are never in this repository; --recognizeme-dir (PIANO_RECOGNIZEME_DIR) names a local build outside it (add_recognizeme).
RECOGNIZEME_UNIT = 'recognizeme'
RECOGNIZEME_BUNDLES = {'RecognizeMe.app': '/Applications/RecognizeMe.app',
                       'RecognizeMe.prefPane': '/Library/PreferencePanes/RecognizeMe.prefPane'}
# Its CDHash is recorded but not trusted: a trust cache entry makes it a platform binary, and tccd then refuses its Camera and
# Accessibility prompts ("Platform binary prompting is 'Deny'", measured on pad2 2026-12-27; PianoCameraCapture has the same rule).
RECOGNIZEME_CLIENT = '/Applications/RecognizeMe.app/Contents/MacOS/RecognizeMe'
RECOGNIZEME_JOB = '/Library/LaunchAgents/ryo.RecognizeMe.agent.plist'
RECOGNIZEME_FILE = re.compile(r'(?:/Applications/RecognizeMe\.app|/Library/PreferencePanes/RecognizeMe\.prefPane)/Contents'
                              r'(?:/[A-Za-z0-9_+-][A-Za-z0-9._+@-]*)+')
# A framework's own links are relative; one stays inside its bundle because it has no '..' (install.sh bundle_link takes the same set).
# Same-directory SONAME links in /usr/local/lib (e.g. libcdsprpc.so -> libcdsprpc.dylib) also carry no '/' or '..'.
RECOGNIZEME_LINK = re.compile(r'/Applications/RecognizeMe\.app/Contents/Frameworks/[A-Za-z0-9_-]+\.framework'
                              r'(?:/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)+')
RELATIVE_TARGET = re.compile(r'[A-Za-z0-9_+][A-Za-z0-9._+-]*(?:/[A-Za-z0-9_+][A-Za-z0-9._+-]*)*')
USR_LOCAL_LIB_LINK = re.compile(r'/usr/local/lib/[A-Za-z0-9_+-][A-Za-z0-9._+-]*')
SIBLING_TARGET = re.compile(r'[A-Za-z0-9_+][A-Za-z0-9._+-]*')
BUNDLED_AGENT = re.compile(re.escape(AGENT_DIR) + r'com\.unixnu\.piano-[a-z0-9-]+\.plist')
# With PianoHelper's unit these units of an installed kit are gone: the supervisor layout's three, the handover script of the 34-job
# layout and the deleted tasks. A live update drops them from the carried staging by itself.
STARTUP_UNIT = 'piano-helper'
STARTUP_SUPERSEDED_UNITS = frozenset(('piano-system-support', 'piano-session-support', 'piano-loginwindow-support',
                                      'piano-startup-aqua-handover', 'piano-coreimage-compat', 'piano-coreimage-restore',
                                      'piano-login-front', 'piano-aerial-idle-still', 'piano-slim-session',
                                      'piano-pen-rate'))   # its task is piano-panel-rate's (W-509)
# The Bluetooth runtime of earlier kits: the installed bluetoothd replaces it, and its receipt never brings it back.
RETIRED_BT = 'piano-bluetooth-path1'
# White-icon /Applications standalone apps retired in v1.1.0 (PianoRemote held back for redesign; PianoCameraCapture diagnostic bundle
# dropped from /Applications), and the legacy Cover & Power preference pane retired when its settings moved into Piano Monitor.
RETIRED_DESKTOP_UNITS = frozenset(('piano-tablet-settings-app', 'piano-remote-app', 'piano-tablet-settings-pane'))
# macOS records every plist here and announces it (Background Task Management): with PianoHelper no kit of ours has one.
OWN_LIBRARY_JOB = re.compile(r'/Library/Launch(?:Daemons|Agents)/com\.unixnu\.piano[a-z0-9.-]*\.plist')


def announced_job(dest):
    """A startup job of ours in a place macOS records: /Library, or sealed in Piano Monitor's bundle (an earlier kit's agents)."""
    return bool(OWN_LIBRARY_JOB.fullmatch(dest) or BUNDLED_AGENT.fullmatch(dest))


def has_login_item(files):
    return any(BUNDLED_AGENT.fullmatch(f['dest']) or f['dest'] == MONITOR for f in files)


def view_job(dest):
    """'system' or 'session' for a startup job plist in the App-cryptex view source, else None."""
    parent, _, base = dest.rpartition('/')
    return VIEW_JOB_DIRS.get(parent) if base.endswith('.plist') else None


SYSTEM_PROGRAMS = ('/bin/', '/usr/bin/', '/sbin/', '/usr/sbin/', '/usr/libexec/')
WORD = re.compile(r'[A-Za-z0-9._+@/-]+')


def row_field(value):
    """Whether VALUE may be a field of manifest.tsv: plain characters, or the one destination with a space."""
    return bool(WORD.fullmatch(value) or INPUT_METHOD_FILE.fullmatch(value))


MODE = re.compile(r'0[0-7]{3}')
OWNER = re.compile(r'[a-z_][a-z0-9_]*:[a-z_][a-z0-9_]*')
UNIT = re.compile(r'[a-z0-9][a-z0-9-]*')
_SSM = None


def soft_metal():
    """tooling/k27/stage-soft-metal.py as a module: cdhash, trust_bundle, data_volume, run, BOOT_JOB, SETTIME, and the pinned DarwinBoot packer."""
    global _SSM
    if _SSM is None:
        sys.path.insert(0, str(D / 'tooling/k27'))
        spec = importlib.util.spec_from_file_location('stage_soft_metal', D / 'tooling/k27/stage-soft-metal.py')
        _SSM = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_SSM)
    return _SSM


def sha(data):
    return hashlib.sha256(data).hexdigest()


def rel(path):
    """PATH relative to the repository when it is inside it (records and messages carry no home directories)."""
    path = Path(path).resolve()
    return path.relative_to(D).as_posix() if path.is_relative_to(D) else str(path)


def sh(command, *, timeout=600, **kw):
    """subprocess.run for every external command this tool starts, always bounded: one that stops answering (this Mac's disk tools
    have hung on some days) fails the run with a clear message instead of hanging it forever. TIMEOUT is per command."""
    try:
        return subprocess.run(command, timeout=timeout, **kw)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'{command[0]}: no answer within {timeout} s ({shlex.join(command)}); giving up on it') from None


# ---- the manifest ------------------------------------------------------------------------------------------------------------

def load_board_runtime(board_path, os_profile):
    """Resolve the manifest and launchd settings for an explicitly selected OS profile."""
    try:
        board = tomllib.loads(board_path.read_text(encoding='utf-8'))
        base = board.get('payload', {}).get('runtime', {})
        selected = board.get('os_overrides', {}).get(os_profile, {}).get('payload', {}).get('runtime')
    except (OSError, ValueError, AttributeError) as exc:
        raise SystemExit(f'{board_path}: invalid board runtime profile ({exc})') from None
    if not isinstance(selected, dict):
        raise SystemExit(f'{board_path}: no [payload.runtime] override for {os_profile}')
    if not isinstance(base, dict) or base.get('enabled') is not False:
        raise SystemExit(f'{board_path}: set payload.runtime.enabled = false for the Piano stager')
    if unknown := ((base.keys() - {'enabled', 'userland_manifest'})
                   | (selected.keys() - {'userland_manifest', 'launchd_job_environment'})):
        raise SystemExit(f'{board_path}: unknown runtime keys {", ".join(sorted(unknown))}')
    manifest = selected.get('userland_manifest', base.get('userland_manifest'))
    if not isinstance(manifest, str) or not manifest or '\0' in manifest or Path(manifest).is_absolute():
        raise SystemExit(f'{board_path}: userland_manifest must be a checkout-relative path')
    manifest = (board_path.parent / manifest).resolve()
    if not manifest.is_relative_to(board_path.parent.resolve()):
        raise SystemExit(f'{board_path}: userland_manifest must stay inside the checkout')
    environment = selected.get('launchd_job_environment', {})
    if not isinstance(environment, dict):
        raise SystemExit(f'{board_path}: launchd_job_environment must be a table of job labels')
    for label, variables in environment.items():
        if not isinstance(variables, dict) or not variables or any(
                not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', key) or not isinstance(value, str) or '\0' in value
                for key, value in variables.items()):
            raise SystemExit(f'{board_path}: launchd environment for {label} needs variable names and string values')
    return manifest, environment


def set_job_environment(plan, environment):
    """Bind each override to one standalone job in the selected source manifest."""
    for label, variables in environment.items():
        jobs = [f for u in plan['units'] if not u['planned']
                for f in u['files'] if (f['kind'] in ('daemon', 'agent') or view_job(f['dest'])) and f['name'] == label + '.plist']
        if not label.startswith('com.unixnu.') or len(jobs) != 1:
            raise SystemExit(f'launchd_job_environment: expected one standalone Piano job for {label}')
        jobs[0]['environment'] = variables


def load_manifest(path, on=(), off=()):
    """configs/userland.toml as a checked plan: {'staging', 'units': [{name, about, on, planned, files: [...]}]}. SystemExit with
    every problem found."""
    try:
        doc = tomllib.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError) as e:
        raise SystemExit(f'{path}: {e}')
    problems = []
    if doc.get('format') != 1:
        problems.append(f'format {doc.get("format")!r}: this tool reads format 1')
    staging = doc.get('staging', '')
    if not (isinstance(staging, str) and staging.startswith('/private/var/') and WORD.fullmatch(staging)
            and all(part not in ('', '.', '..') for part in staging[1:].split('/'))):
        problems.append(f'staging {staging!r}: an absolute path under /private/var/ (Data), plain characters')
    units, names, dests = [], set(), {}
    for u in doc.get('unit', []):
        name = u.get('name', '')
        where = f'unit {name or "?"}'
        if not UNIT.fullmatch(name) or name in names:
            problems.append(f'{where}: the name must be lower case letters, digits and dashes, and unique')
        names.add(name)
        unknown = set(u) - {'name', 'about', 'default_on', 'status', 'file', 'link'}
        if unknown:
            problems.append(f'{where}: unknown keys {sorted(unknown)}')
        if u.get('status', 'ready') not in ('ready', 'planned'):
            problems.append(f'{where}: status {u.get("status")!r} (ready or planned)')
        if not isinstance(u.get('default_on'), bool):
            problems.append(f'{where}: default_on must be true or false')
        unit = {'name': name, 'about': u.get('about', ''), 'on': bool(u.get('default_on')), 'default_on': bool(u.get('default_on')),
                'planned': u.get('status') == 'planned', 'files': [], 'links': []}
        for f in u.get('file', []):
            if str(f.get('dest', '')).startswith('@startup/'):
                root = doc.get('startup_job_root')
                if not isinstance(root, str):
                    problems.append(f'{where}: @startup/ needs a startup_job_root')
                else:
                    f = dict(f, dest=root + f['dest'][len('@startup'):])
            unit['files'].append(check_file(f, unit, problems))
        file_dests = {f['dest'] for f in unit['files']}
        for lnk in u.get('link', []):
            lwhere = f'unit {name}, link {lnk.get("dest", "?")}'
            lunknown = set(lnk) - {'dest', 'target'}
            if lunknown:
                problems.append(f'{lwhere}: unknown keys {sorted(lunknown)}')
            ldest, ltarget = lnk.get('dest', ''), lnk.get('target', '')
            if not (isinstance(ldest, str) and isinstance(ltarget, str)
                    and USR_LOCAL_LIB_LINK.fullmatch(ldest) and SIBLING_TARGET.fullmatch(ltarget)
                    and ldest.rpartition('/')[2] != ltarget):
                problems.append(f'{lwhere}: link must map /usr/local/lib/<name> to a sibling filename')
            elif not unit['planned'] and f'{ldest.rpartition("/")[0]}/{ltarget}' not in file_dests:
                problems.append(f'{lwhere}: target {ltarget!r} is not staged beside {ldest}')
            unit['links'].append((ldest, ltarget))
        if not unit['files'] and not unit['links'] and not unit['planned']:
            problems.append(f'{where}: no files')
        jobs = [f for f in unit['files'] if f['kind'] != 'file']
        if len(jobs) > 1:
            problems.append(f'{where}: {len(jobs)} launchd jobs; one unit has at most one')
        if not jobs and not has_login_item(unit['files']) and not unit['default_on']:
            problems.append(f'{where}: default_on false needs a launchd job to turn off (a command-line tool is always installed)')
        if not unit['default_on'] and any(view_job(f['dest']) for f in unit['files']):
            problems.append(f'{where}: a startup job in the App-cryptex view is always on (no Login Items switch, no Disabled)')
        staged_entries = set()
        for f in unit['files']:
            dest = f['dest'].casefold()
            if dest in dests:
                problems.append(f'{where}: {f["dest"]} is also unit {dests[dest]}\'s')
            dests[dest] = name
            staged = f['staged'] or f'files/{name}/{f["name"]}'
            if not isinstance(staged, str):
                continue  # check_file has already diagnosed the invalid path.
            key = staged.casefold()  # The staging volume can be case-insensitive.
            if any(p == key or p.startswith(key + '/') or key.startswith(p + '/') for p in staged_entries):
                problems.append(f'{where}: staging path conflicts with another file: {staged}')
            staged_entries.add(key)
        for ldest, _ in unit['links']:
            if not isinstance(ldest, str) or not USR_LOCAL_LIB_LINK.fullmatch(ldest):
                continue
            dest = ldest.casefold()
            if dest in dests:
                problems.append(f'{where}: {ldest} is also unit {dests[dest]}\'s')
            dests[dest] = name
            staged = f'files/{name}/links{ldest}'
            key = staged.casefold()
            if any(p == key or p.startswith(key + '/') or key.startswith(p + '/') for p in staged_entries):
                problems.append(f'{where}: staging path conflicts with another file: {staged}')
            staged_entries.add(key)
        units.append(unit)
    # The apps and preference panes declared here are signed as bundles. Keep
    # their seal even when Contents/Resources is empty or absent.
    ready_files = {f['dest']: f for unit in units if not unit['planned'] for f in unit['files']}
    bundles = {dest.split('/Contents/', 1)[0] for dest in ready_files
               if dest.startswith(('/Applications/', '/Library/PreferencePanes/', '/Library/Input Methods/',
                                   f'{AUTH_PLUGINS}/', f'{VIDEO_PLUGINS}/')) and '/Contents/' in dest}
    for bundle in sorted(bundles):
        seal = f'{bundle}/Contents/{CODE_RESOURCES}'
        if seal not in ready_files:
            problems.append(f'{bundle}: missing {seal} for the signed bundle')
        elif ready_files[seal]['mode'] != '0644' or ready_files[seal]['trust'] is not False:
            problems.append(f'{seal}: the bundle seal needs mode 0644 and trust = false')
    for name, value in [(n, True) for n in on] + [(n, False) for n in off]:
        match = [u for u in units if u['name'] == name]
        if not match:
            problems.append(f'--{"on" if value else "off"} {name}: no such unit')
        elif not [f for f in match[0]['files'] if f['kind'] != 'file'] and not has_login_item(match[0]['files']) and not value:
            problems.append(f'--off {name}: a command-line tool has no job to turn off')
        else:
            match[0]['on'] = value
    addons = doc.get('addons', [])
    if not isinstance(addons, list) or not all(isinstance(n, str) and UNIT.fullmatch(n) for n in addons) or \
            len(set(addons)) != len(addons):
        problems.append(f'addons {addons!r}: a list of distinct unit names')
        addons = []
    if problems:
        raise SystemExit(f'{path}:\n  ' + '\n  '.join(problems))
    return {'path': Path(path), 'staging': staging, 'units': units, 'camera': doc.get('camera_package'), 'addons': addons,
            'desktop': doc.get('desktop') is True or Path(path).resolve() == D / 'configs/userland.toml'}


CHOICES = ('on', 'off', 'exclude', 'drop')


def staged_choices(manifest):
    """{unit: choice} of the `# choice` lines in the bytes of a manifest.tsv."""
    rows = [line.split('\t') for line in manifest.decode().splitlines() if line.startswith('# choice\t')]
    return {row[2]: row[1] for row in rows if len(row) == 3 and row[1] in CHOICES and UNIT.fullmatch(row[2])}


def apply_choices(plan, asked, carried):
    """The command line's choices (ASKED), and the installed staging's (CARRIED) for every unit ASKED does not name. PLAN['choices']
    is what this build's manifest.tsv records. A carried choice about a unit or a job this plan no longer has ends here."""
    units = {u['name']: u for u in plan['units']}
    for name, choice in sorted(carried.items()):
        unit = units.get(name)
        if name in asked:
            continue
        if choice == 'drop':
            if name not in plan['addons'] or unit:
                continue
        elif unit is None:
            continue
        elif choice in ('on', 'off'):
            if choice == 'off' and not has_login_item(unit['files']) and not any(f['kind'] != 'file' for f in unit['files']):
                continue
            unit['on'] = choice == 'on'
        asked[name] = choice
        print(f'{name}: {choice}, as chosen for the installed staging')
    plan['choices'] = asked


def dest_kind(dest):
    """What a destination is: daemon, agent or file (directly in one of DIRS, or a Metal plugin bundle's file); None when refused."""
    if INPUT_METHOD_FILE.fullmatch(dest) or MONITOR_RESOURCE.fullmatch(dest):
        return 'file'
    parent, _, base = dest.rpartition('/')
    if not WORD.fullmatch(dest) or not base or base.startswith('.') or '..' in dest.split('/'):
        return None
    return DIRS.get(parent) or ('file' if GPU_BUNDLE_FILE.fullmatch(dest) or HAL_BUNDLE_FILE.fullmatch(dest) or
                                AUTH_PLUGIN_FILE.fullmatch(dest) or VIDEO_PLUGIN_FILE.fullmatch(dest) or
                                CAMERA_BUNDLE_FILE.fullmatch(dest) or PREFPANE_FILE.fullmatch(dest) or SETTINGS_APP_FILE.fullmatch(dest) or
                                REMOTE_APP_FILE.fullmatch(dest) or RECOGNIZEME_FILE.fullmatch(dest) or BUNDLED_AGENT.fullmatch(dest) or
                                dest in NPU_DATA or dest == NPU_SKEL else None)


# cc arch for a bundle code that must load in an arm64e host (System Settings' legacy loader) and in an arm64 one: both slices, one
# lipo'd file, ad hoc signed over both. Trusted per slice: a fat file has no single CDHash, so every slice's CDHash is derived from
# the staged file (fat_cdhashes) and each one goes into the trust cache.
FAT_ARCH = 'arm64e+arm64'


def check_file(f, unit, problems):
    where = f'unit {unit["name"]}, {f.get("dest", "?")}'
    unknown = set(f) - {'source', 'sources', 'build', 'arch', 'min_os', 'cflags', 'frameworks', 'command', 'output', 'inputs',
                        'dest', 'owner', 'mode', 'trust', 'staged'}
    if unknown:
        problems.append(f'{where}: unknown keys {sorted(unknown)}')
    dest = f.get('dest', '')
    base = dest.rpartition('/')[2]
    kind = dest_kind(dest)
    if not kind:
        problems.append(f'{where}: dest must be a file directly in {", ".join(DIRS)}, or a Metal plugin bundle\'s '
                        f'({GPU_BUNDLES}/<name>.bundle/Contents/Info.plist, MacOS/<file>, Resources/<file>), or a HAL plug-in\'s '
                        f'({HAL_PLUGINS}/<name>.driver/Contents/Info.plist, MacOS/<file>, Resources/<file>, _CodeSignature/<file>), or an '
                        f'authorization plugin\'s ({AUTH_PLUGINS}/<name>.bundle/Contents/...), or an encoder bundle\'s ({VIDEO_PLUGINS}/<name>.bundle/Contents/...), or a '
                        f'preference pane\'s (/Library/PreferencePanes/<name>.prefPane/Contents/...) or the settings app\'s or the '
                        f'remote app\'s (/Applications/PianoRemote.app/Contents/...), or the touch keyboard\'s ({INPUT_METHOD}/Contents/...)')
        kind = 'file'
    owner, mode = f.get('owner', 'root:wheel'), f.get('mode', '')
    if not OWNER.fullmatch(owner):
        problems.append(f'{where}: owner {owner!r} (user:group)')
    if not MODE.fullmatch(mode) or int(mode, 8) & 0o022:
        problems.append(f'{where}: mode {mode!r}: four octal digits, not writable by group or others')
    if kind != 'file' or BUNDLED_AGENT.fullmatch(dest) or view_job(dest):
        if not base.endswith('.plist') or mode != '0644' or owner != 'root:wheel':
            problems.append(f'{where}: a launchd job is <Label>.plist, root:wheel 0644 (launchd refuses any other)')
    build = f.get('build', 'copy')
    sources = [f['source']] if 'source' in f else list(f.get('sources', []))
    if build in ('copy', 'cc'):
        if not sources or (build == 'copy' and len(sources) != 1):
            problems.append(f'{where}: build {build} needs source' + ('' if build == 'copy' else ' or sources'))
        if not unit['planned']:
            for s in sources:
                if not (D / s).is_file():
                    problems.append(f'{where}: no source {s}')
        if build == 'cc' and f.get('arch', 'arm64') not in ('arm64', 'arm64e', FAT_ARCH):
            problems.append(f'{where}: arch {f.get("arch")!r} (arm64, arm64e or {FAT_ARCH})')
    elif build == 'script':
        if not f.get('command') or not isinstance(f.get('command'), list) or not f.get('output') or not f.get('inputs'):
            problems.append(f'{where}: build script needs command (a list), output and inputs')
    else:
        problems.append(f'{where}: build {build!r} (copy, cc or script)')
    staged = f.get('staged')
    prefix = f'files/{unit["name"]}/'
    if staged is not None and (
        not isinstance(staged, str) or not staged.startswith(prefix) or not WORD.fullmatch(staged)
        or any(part in ('', '.', '..') for part in staged[len(prefix):].split('/'))
    ):
        problems.append(f'{where}: staged must be a relative path under {prefix}')
    return {'unit': unit['name'], 'dest': dest, 'name': base, 'kind': kind, 'owner': owner, 'mode': mode, 'build': build,
            'staged': staged,
            'sources': sources, 'arch': f.get('arch', 'arm64'), 'min_os': f.get('min_os', '14.0'), 'cflags': list(f.get('cflags', [])),
            'frameworks': list(f.get('frameworks', [])), 'command': list(f.get('command', [])), 'output': f.get('output'),
            'inputs': list(f.get('inputs', [])), 'trust': f.get('trust', True)}


BUNDLE_KINDS = {
    # option, install directory, bundle suffix, unit prefix, what it is
    'gpu': ('--gpu-bundle', GPU_BUNDLES, '.bundle', 'gpu-', 'the Metal plugin'),
    'hal': ('--hal-bundle', HAL_PLUGINS, '.driver', 'audio-', 'the Core Audio HAL plug-in'),
}


def add_bundles(plan, bundles, kind):
    """--gpu-bundle / --hal-bundle: each plugin bundle as one more unit of PLAN, <prefix><its name in lower case>, without a job (always
    installed): every file of the bundle at <directory>/<name><suffix>/<its path>, root:wheel, 0755 for a Mach-O or an executable,
    0644 otherwise, its Mach-Os' CDHashes into the trust cache. Staged as files/<unit>/<its path in the bundle>."""
    option, directory, suffix, prefix, what = BUNDLE_KINDS[kind]
    problems = []
    dests = {f['dest']: u['name'] for u in plan['units'] for f in u['files']}
    for bundle in bundles:
        bundle = Path(bundle).resolve()
        if not re.fullmatch(r'[A-Za-z0-9_-]+' + re.escape(suffix), bundle.name) or not (bundle / 'Contents/Info.plist').is_file():
            raise SystemExit(f'{option} {bundle}: not a plugin bundle (<name>{suffix} with Contents/Info.plist)')
        name = prefix + bundle.stem.lower().replace('_', '-')
        if name in {u['name'] for u in plan['units']}:
            raise SystemExit(f'{option} {bundle}: unit {name} twice')
        unit = {'name': name, 'about': f'{what} {bundle.name} in {directory} (the system layer, docs/data-store.md section 9)',
                'on': True, 'default_on': True, 'planned': False, 'files': []}
        for path in sorted(bundle.rglob('*')):
            if path.is_symlink() or (not path.is_file() and not path.is_dir()):
                raise SystemExit(f'{option} {bundle}: {path.relative_to(bundle)} is neither a file nor a directory')
            if not path.is_file():
                continue
            inside = path.relative_to(bundle).as_posix()
            data = path.read_bytes()
            executable = data[:4] == b'\xcf\xfa\xed\xfe' or os.access(path, os.X_OK)
            f = check_file({'source': str(path), 'build': 'copy', 'dest': f'{directory}/{bundle.name}/{inside}',
                            'mode': '0755' if executable else '0644', 'staged': f'files/{name}/{inside}'}, unit, problems)
            if f['dest'] in dests:
                problems.append(f'{f["dest"]}: also unit {dests[f["dest"]]}\'s')
            dests[f['dest']] = name
            unit['files'].append(f)
        if not unit['files']:
            problems.append(f'{option} {bundle}: no files')
        plan['units'].append(unit)
    if problems:
        raise SystemExit(f'{option}:\n  ' + '\n  '.join(problems))
    return plan


def add_gpu_bundles(plan, bundles):
    """--gpu-bundle: Metal plugin bundles (add_bundles, kind gpu: /Library/GPUBundles/<name>.bundle, unit gpu-<name>)."""
    return add_bundles(plan, bundles, 'gpu')


def add_hal_bundles(plan, bundles):
    """--hal-bundle: Core Audio HAL plug-ins (add_bundles, kind hal: /Library/Audio/Plug-Ins/HAL/<name>.driver, unit audio-<name>)."""
    return add_bundles(plan, bundles, 'hal')

def add_camera_package(plan):
    """Opt-in signed apps from this commit. Copy their files byte for byte."""
    supplied = os.environ.get('PIANO_CAMERA_PACKAGE')
    if not supplied:
        if os.environ.get('PIANO_CAMERA_APPROVAL'):
            raise SystemExit('PIANO_CAMERA_APPROVAL requires a final signed PIANO_CAMERA_PACKAGE')
        return plan
    package = Path(supplied).resolve(strict=True)
    if not package.is_relative_to(D / 'out'):
        raise SystemExit('PIANO_CAMERA_PACKAGE must be built under this worktree’s out/')
    apps = (plan.get('camera') or {}).get('apps')
    if apps not in (['PianoCamera.app'], ['PianoCamera.app', 'PianoCameraCapture.app']):
        raise SystemExit('The camera package apps list in the manifest must be ["PianoCamera.app"] (or include "PianoCameraCapture.app")')
    verify = ['python3', '-I', str(D / 'tooling/camera/extension/package-camera.py'), str(package), '--verify']
    try:
        declared = json.loads((package / 'cdhashes.json').read_text())
        entries = declared.get('executables') if isinstance(declared, dict) else None
        if isinstance(entries, list) and entries and all(isinstance(e, dict) and e.get('team') is None for e in entries):
            verify.append('--adhoc')
    except (OSError, ValueError, TypeError):
        pass
    sh(verify, timeout=60, check=True)
    record = json.loads((package / 'cdhashes.json').read_text())
    hashes = {f['path']: f['cdhash'] for f in record['executables']}
    expected_hashes = {p for p in hashes if any(p.startswith(app + '/') for app in apps)}
    unit = {'name': 'piano-camera-apps', 'about': 'signed Piano camera publisher and AVFoundation client',
            'on': True, 'default_on': True, 'planned': False, 'files': []}
    problems = []
    dests = {f['dest'] for u in plan['units'] for f in u['files']}
    found = set()
    for app in apps:
        bundle = package / app
        if bundle.is_symlink():
            raise SystemExit(f'Camera bundle is a symlink: {app}')
        for path in sorted(bundle.rglob('*')):
            inside = path.relative_to(package).as_posix()
            if path.is_symlink() or not (path.is_file() or path.is_dir()):
                raise SystemExit(f'Unsupported camera bundle entry: {inside}')
            if path.is_dir():
                continue
            dest = f'/Applications/{inside}'
            if dest in dests:
                raise SystemExit(f'Camera bundle destination already staged: {dest}')
            # The capture app uses ordinary TCC consent, which requires a non-platform identity.
            file = check_file({'source': str(path), 'dest': dest, 'build': 'copy',
                               'mode': '0755' if inside in hashes else '0644',
                               'trust': app == 'PianoCamera.app',
                               'staged': f'files/{unit["name"]}/{inside}'}, unit, problems)
            file['verified_cdhash'] = hashes.get(inside)
            if inside in hashes:
                found.add(inside)
            unit['files'].append(file)
    if problems or found != expected_hashes:
        raise SystemExit('Camera bundle layout:\n  ' + '\n  '.join(problems))
    plan['units'].append(unit)
    if os.environ.get('PIANO_CAMERA_APPROVAL'):
        if (plan.get('camera') or {}).get('approval_env') != 'PIANO_CAMERA_APPROVAL':
            raise SystemExit('The manifest does not enable the private camera approval input')
        spec = importlib.util.spec_from_file_location('camera_bake', D / 'tooling/camera/extension/bake-sysext.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        plan['camera_bake'] = module.prepare(os.environ['PIANO_CAMERA_APPROVAL'], package, record)
        plan['camera_bake_module'] = module
    return plan


def recognizeme_dir(a):
    """The add-on's build directory: --recognizeme-dir, else PIANO_RECOGNIZEME_DIR; None without either."""
    named = getattr(a, 'recognizeme_dir', None) or os.environ.get('PIANO_RECOGNIZEME_DIR')
    return Path(named) if named else None


def add_recognizeme(plan, directory):
    """--recognizeme-dir: RecognizeMe.app, RecognizeMe.prefPane and the agent's plist of DIRECTORY as one more unit of PLAN. The
    CDHash of every Mach-O, nested frameworks and XPC services included, goes into the trust cache; the consent client's is only
    recorded (RECOGNIZEME_CLIENT). The bytes are the owner's local build and stay out of this repository, its ignored out/ included."""
    if directory is None:
        return plan
    where = f'--recognizeme-dir {directory}'
    if not directory.is_dir():
        raise SystemExit(f'{where}: not a directory')
    directory = directory.resolve()
    if directory.is_relative_to(D):
        raise SystemExit(f'{where}: the add-on (GPL-3.0-only, non-commercial models) must stay outside this repository')
    if RECOGNIZEME_UNIT in {u['name'] for u in plan['units']}:
        raise SystemExit(f'{where}: unit {RECOGNIZEME_UNIT} twice')
    unit = {'name': RECOGNIZEME_UNIT, 'about': 'RecognizeMe-piano (Face ID), a local add-on built outside this repository',
            'on': True, 'default_on': True, 'planned': False, 'files': [], 'links': []}
    problems = []

    def add(path, dest, mode, macho):
        f = check_file({'source': str(path), 'build': 'copy', 'dest': dest, 'mode': mode, 'trust': macho and dest != RECOGNIZEME_CLIENT,
                        'staged': f'files/{RECOGNIZEME_UNIT}{dest}'}, unit, problems)
        if dest == RECOGNIZEME_CLIENT and macho:
            data = path.read_bytes()
            f['untrusted_cdhashes'] = fat_cdhashes(dest, data) if fat_slices(data) else {'thin': macho_cdhash(data)}
        unit['files'].append(f)

    for name, root in RECOGNIZEME_BUNDLES.items():
        bundle = directory / name
        if bundle.is_symlink() or not all((bundle / 'Contents' / part).is_file() for part in ('Info.plist', CODE_RESOURCES)):
            raise SystemExit(f'{where}: {name} is not a signed bundle (Contents/Info.plist, Contents/{CODE_RESOURCES})')
        signed = sh(['/usr/bin/codesign', '--verify', '--deep', '--strict', str(bundle)], capture_output=True, text=True)
        if signed.returncode:
            raise SystemExit(f'{where}: {name}: {signed.stderr.strip()}')
        for path in sorted(bundle.rglob('*')):
            dest = f'{root}/{path.relative_to(bundle).as_posix()}'
            if path.is_symlink():
                target = os.readlink(path)
                if not RECOGNIZEME_LINK.fullmatch(dest) or not RELATIVE_TARGET.fullmatch(target) or not path.exists():
                    problems.append(f'{dest} -> {target}: only a framework\'s own relative link, without "..", is staged')
                unit['links'].append((dest, target))
            elif path.is_file():
                with path.open('rb') as handle:
                    macho = handle.read(4) in (MACHO, *FAT_MAGICS)
                add(path, dest, '0755' if macho or os.access(path, os.X_OK) else '0644', macho)
            elif not path.is_dir():
                problems.append(f'{dest}: neither a file, a directory nor a link')
    job = directory / RECOGNIZEME_JOB.rpartition('/')[2]
    if job.is_symlink() or not job.is_file():
        raise SystemExit(f'{where}: no {job.name}')
    add(job, RECOGNIZEME_JOB, '0644', False)
    if problems:
        raise SystemExit(f'{where}:\n  ' + '\n  '.join(problems))
    plan['units'].append(unit)
    return plan


def link_rows(unit):
    """[(file, bytes)] of a unit's symbolic links (install.sh kind link: the staged file holds the target)."""
    return [({'unit': unit['name'], 'dest': dest, 'name': dest.rpartition('/')[2], 'kind': 'link', 'owner': 'root:wheel',
              'mode': '0755', 'build': 'link', 'record_from': f'link:{target}', 'staged': f'files/{unit["name"]}/links{dest}',
              'on': unit['on'], 'label': '-', 'sha256': sha(target.encode()), 'cdhash': None, 'trust': False}, target.encode())
            for dest, target in unit.get('links', [])]


def npu_runtime_defaults():
    firmware = os.environ.get('PIANO_GPU_FW')
    return (Path(firmware) / 'npu',) if firmware else (D.parent / NPU_SOURCE,)


def npu_runtime_root(a):
    """The directory add_npu_runtime stages from: --npu-runtime [DIR] (alone: the default place), else PIANO_NPU_RUNTIME (off or
    empty: none), else the first of npu_runtime_defaults() that exists. None when there is none or the step is off."""
    if getattr(a, 'no_npu_runtime', False):
        return None
    requested = getattr(a, 'npu_runtime', None)
    if requested is None:
        requested = os.environ.get('PIANO_NPU_RUNTIME')
    if requested not in (None, 'default'):
        if requested in ('off', ''):
            return None
        try:
            root = Path(requested).resolve(strict=True)
        except OSError:
            raise SystemExit(f'NPU DSP runtime: {requested}: no such directory (--npu-runtime DIR, PIANO_NPU_RUNTIME=DIR)') from None
        if not root.is_dir():
            raise SystemExit(f'NPU DSP runtime: {requested}: not a directory')
        return root
    found = next((root for root in npu_runtime_defaults() if root.is_dir()), None)
    if found is None and requested == 'default':
        raise SystemExit(f'--npu-runtime: no {NPU_SOURCE.as_posix()} found; name the directory or set PIANO_NPU_RUNTIME')
    return found.resolve() if found else None


def add_npu_runtime(plan, root):
    """The NPU DSP runtime as one more unit (NPU_UNIT): the device's own CDSP files PianoFastrpc opens, root:wheel 0644 under
    NPU_ROOT. ROOT is the owner's local copy of the stock dsp_a set, the Ubuntu port's firmware/npu: its source.json names each
    file with its device path, size and sha256; every row is checked (fastrpc_shell_3, the signed shell, too: it is not
    staged), and the three files are staged byte for byte. Nothing of it is ever in this checkout. ROOT None: no unit."""
    if root is None:
        return plan
    root = Path(root).resolve()
    where = f'NPU DSP runtime ({NPU_SOURCE.as_posix()})'
    if root.is_relative_to(D):
        raise SystemExit(f'{where}: the directory is inside this checkout; the DSP files are never in git')
    if NPU_UNIT in {u['name'] for u in plan['units']}:
        raise SystemExit(f'NPU DSP runtime: unit {NPU_UNIT} twice')
    try:
        source = json.loads((root / 'source.json').read_text())
    except (OSError, ValueError) as exc:
        raise SystemExit(f'{where}: no readable source.json ({exc})') from None
    rows = source.get('files') if isinstance(source, dict) else None
    if not isinstance(source, dict) or source.get('schema') != 1 or not isinstance(rows, list) or not rows:
        raise SystemExit(f'{where}: source.json is not schema 1 with a files list')
    problems, digests = [], {}
    for row in rows:
        name = row.get('name') if isinstance(row, dict) else None
        if not isinstance(name, str) or not WORD.fullmatch(name) or name.startswith('.'):
            problems.append(f'source.json: a file row without a plain name: {name!r}')
            continue
        if name in digests:
            problems.append(f'{name}: listed twice')
            continue
        path = root / name
        if path.is_symlink() or not path.is_file():
            problems.append(f'{name}: not a regular file')
            continue
        data = path.read_bytes()
        if len(data) != row.get('bytes'):
            problems.append(f'{name}: {len(data)} bytes, source.json says {row.get("bytes")}')
        if sha(data) != row.get('sha256'):
            problems.append(f'{name}: sha256 differs from source.json')
        if row.get('source') != f'dsp_a:/cdsp/{name}':
            problems.append(f'{name}: source.json names {row.get("source")!r}, not dsp_a:/cdsp/{name}')
        digests[name] = row.get('sha256')
    unit = {'name': NPU_UNIT, 'about': "the device's own CDSP files for PianoFastrpc: the unsigned PD's shell and the libc++ pair",
            'on': True, 'default_on': True, 'planned': False, 'files': []}
    for name in NPU_FILES:
        if name not in digests:
            problems.append(f'{name}: not in source.json (a file PianoFastrpc opens)')
            continue
        f = check_file({'source': str(root / name), 'dest': f'{NPU_ROOT}/{name}', 'build': 'copy', 'mode': '0644',
                        'staged': f'files/{NPU_UNIT}/{name}'}, unit, problems)
        f['record_from'] = f'{NPU_SOURCE.as_posix()}/{name}'
        unit['files'].append(f)
    if problems:
        raise SystemExit(f'{where}:\n  ' + '\n  '.join(problems))
    plan['units'].append(unit)
    plan['npu_runtime'] = {'source': f'{NPU_SOURCE.as_posix()}/source.json', 'stock_build': source.get('stock_build'),
                           'files': {name: digests[name] for name in NPU_FILES}}
    print(f'{NPU_UNIT}: {len(unit["files"])} files from {NPU_SOURCE.as_posix()} (stock build {source.get("stock_build")}), every '
          f'file of source.json checked, staged root:wheel 0644 under {NPU_ROOT}')
    return plan


# ---- carried addons (--carry) ------------------------------------------------------------------------------------------------
# The addon units (the Metal plugin's app2 layer, the signed camera apps, the PianoMicNS HAL plug-in, the v13.1 diagnostics) were
# built by per-release tools and are not all reproducible from this checkout. A routine live update built without them made
# install.sh --live prune them (v10-daily, 2026-11-28: restored by hand from userland.prev). --carry takes them from the installed
# staging directory itself, so the next layer installs the same rows and the same bytes (install.sh: unchanged file, no write).
CARRY_DEST = re.compile(r'/private/var/ngpu/(?:(?:addons|app-library/Frameworks)/[A-Za-z0-9_-]+\.bundle/Contents/'
                        r'(?:Info\.plist|(?:MacOS|Resources)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)|'
                        r'app-library/FrameworksInOS/[A-Za-z0-9_-]+\.bundle)')
CARRY_KINDS = ('file', 'link', 'daemon', 'agent')
SUM_LINE = re.compile(r'([0-9a-f]{64})  (\S+)')


def read_staging(staging):
    """A copy of an installed staging directory: (rows, files) where rows are manifest.tsv's rows as lists of 10 fields and files
    {staged path: bytes} every file SHA256SUMS lists, each checked. SystemExit on any mismatch."""
    staging = Path(staging)
    if staging.is_symlink() or not staging.is_dir():
        raise SystemExit(f'--carry {staging}: not a directory')
    sums_path = staging / 'SHA256SUMS'
    if sums_path.is_symlink() or not sums_path.is_file():
        raise SystemExit(f'--carry {staging}: no SHA256SUMS')
    files, problems = {}, []
    for line in sums_path.read_text().splitlines():
        m = SUM_LINE.fullmatch(line)
        if not m or not WORD.fullmatch(m[2]) or any(p in ('', '.', '..') for p in m[2].split('/')):
            problems.append(f'SHA256SUMS: malformed line {line!r}')
            continue
        path = staging / m[2]
        if path.is_symlink() or not path.is_file():
            problems.append(f'{m[2]}: listed in SHA256SUMS, missing')
            continue
        data = path.read_bytes()
        if sha(data) != m[1]:
            problems.append(f'{m[2]}: sha256 {sha(data)[:16]}, SHA256SUMS says {m[1][:16]}')
        files[m[2]] = data
    if 'manifest.tsv' not in files:
        problems.append('manifest.tsv: not listed in SHA256SUMS')
    if problems:
        raise SystemExit(f'--carry {staging}:\n  ' + '\n  '.join(problems))
    rows = []
    for number, line in enumerate(files['manifest.tsv'].decode().splitlines(), 1):
        if not line or line.startswith('#'):
            continue
        fields = line.split('\t')
        if len(fields) != 10 or not all(map(row_field, fields)):
            problems.append(f'manifest.tsv line {number}: not 10 plain fields')
            continue
        unit, kind, on, mode, user, group, digest, staged, dest, label = fields
        overlay_job = (kind in ('daemon', 'agent') and staged == 'files/pad-install' + dest
                       and dest_kind(dest) == kind and Path(dest).name == label + '.plist')
        if not UNIT.fullmatch(unit) or kind not in CARRY_KINDS or on not in ('0', '1') or not MODE.fullmatch(mode) or \
                int(mode, 8) & 0o022 or not re.fullmatch(r'[0-9a-f]{64}', digest) or not (staged.startswith(f'files/{unit}/') or overlay_job):
            problems.append(f'manifest.tsv line {number}: invalid row for {dest}')
        elif files.get(staged) is None or sha(files[staged]) != digest:
            problems.append(f'manifest.tsv line {number}: {staged} is not the row\'s sha256 {digest[:16]}')
        rows.append(fields)
    if problems:
        raise SystemExit(f'--carry {staging}:\n  ' + '\n  '.join(problems))
    return rows, files


MACHO = b'\xcf\xfa\xed\xfe'


def macho_cdhash(data):
    """The CDHash (hex) of a thin Mach-O's bytes, as stage-soft-metal.py computes it."""
    with tempfile.NamedTemporaryFile() as handle:
        handle.write(data)
        handle.flush()
        return soft_metal().cdhash(Path(handle.name)).hex()


# A fat file's header: the magic, one u32 count, then one 20-byte fat_arch per slice (cputype, cpusubtype, offset, size, align),
# big-endian on disk; the byte-swapped magic is accepted where a fat Mach-O is accepted, and read little-endian then.
FAT_MAGICS = {b'\xca\xfe\xba\xbe': '>', b'\xbe\xba\xfe\xca': '<'}
ARM64_CPU = 0x0100000c
ARM64E_SUBTYPE = 2
# The subtype's capability bits (CPU_SUBTYPE_MASK, the arm64e slice's ptrauth ABI among them): lipo's name ignores them.
CPU_SUBTYPE_MASK = 0xff000000


def macho_arch_name(cputype, cpusubtype):
    """The arch name lipo prints for a fat_arch entry (only what our fat files can carry; the rest spelled out)."""
    if cputype == ARM64_CPU:
        return 'arm64e' if cpusubtype & 0xffffffff & ~CPU_SUBTYPE_MASK == ARM64E_SUBTYPE else 'arm64'
    return f'cpu-0x{cputype:08x}-0x{cpusubtype & 0xffffffff:08x}'


def fat_slices(data):
    """[(arch name, slice bytes)] of a fat Mach-O, in the file's order; None when DATA is not a fat Mach-O."""
    endian = FAT_MAGICS.get(data[:4])
    if endian is None:
        return None
    count, = struct.unpack_from(endian + 'I', data, 4)
    return [(macho_arch_name(*struct.unpack_from(endian + 'II', data, at)),
             bytes(data[slice_at:slice_at + size]))
            for at in range(8, 8 + 20 * count, 20)
            for slice_at, size in [struct.unpack_from(endian + 'II', data, at + 8)]]


def fat_cdhashes(dest, data):
    """{arch: CDHash (hex)} of EVERY slice of a fat Mach-O, each thin slice hashed by macho_cdhash (the same code path a thin
    staged Mach-O uses) — derived from the staged bytes, never carried from a previous build."""
    slices = fat_slices(data)
    if not slices:
        raise SystemExit(f'{dest}: a fat Mach-O whose header gives no slices (the trust cache takes every slice\'s CDHash)')
    bad = [arch for arch, slice_bytes in slices if slice_bytes[:4] != MACHO]
    if bad:
        raise SystemExit(f'{dest}: slice(s) {", ".join(bad)} are not thin Mach-Os (the trust cache takes every slice\'s CDHash)')
    return {arch: macho_cdhash(slice_bytes) for arch, slice_bytes in slices}


def add_os_links(rows, files):
    """The link into the OS cryptex (GPU_OS_LINKS) for every carried plugin bundle that was installed before there was one (W-581),
    as the last row of its unit: the row gpu_app2_layer writes. Without it the kernel goes on showing the driver in the App cryptex."""
    have = {r[8] for r in rows}
    inside = re.compile(re.escape(GPU_ADDONS) + r'/([A-Za-z0-9_-]+)\.bundle/Contents/MacOS/[^/]+')
    for unit, name in dict.fromkeys((r[0], m[1]) for r in rows if r[1] == 'link' and (m := inside.fullmatch(r[8]))):
        dest = f'{GPU_APP_LIBRARY}/{GPU_OS_LINKS}/{name}.bundle'
        if dest in have:
            continue
        staged, target = f'files/{unit}/{GPU_LINK_DIR}/{name}.bundle', f'{GPU_OS_POINT}/{GPU_APP_DIR}/{name}.bundle'.encode()
        files[staged] = target
        last = max(i for i, r in enumerate(rows) if r[0] == unit)
        rows.insert(last + 1, [unit, 'link', '1', '0755', 'root', 'wheel', sha(target), staged, dest, '-'])


def carry_units(a, plan, built):
    """--carry: the rows [(file, bytes)] of the addon units (plan['addons'] + --carry-unit) from the installed staging copy, byte for
    byte; a plan unit of the same name wins (an addon rebuilt from this commit, e.g. PIANO_CAMERA_PACKAGE). Refuses when an installed
    unit would be pruned without --drop. The carried Mach-Os' trust is left as it is (never added: the installed trust cache
    decides, as it did before); their CDHashes are recorded."""
    names = {u['name'] for u in plan['units']}
    wanted = [u for u in dict.fromkeys([*plan.get('addons', []), *a.carry_unit]) if u != RETIRED_BT]
    if not a.carry:
        if a.carry_unit or a.drop or a.carry_file or getattr(a, 'carry_dest', []) or getattr(a, 'keep_loose_agents', False):
            raise SystemExit('--carry-unit, --carry-file, --carry-dest, --keep-loose-agents and --drop need --carry STAGING')
        if wanted and not a.no_carry:
            raise SystemExit(f'{rel(plan["path"])} has addons ({", ".join(wanted)}): a live update without them prunes them from the '
                             'tablet. Pass --carry <a copy of the installed /private/var/piano/userland> (or --no-carry to drop '
                             'them on purpose)')
        return [], {}
    if a.no_carry:
        raise SystemExit('--carry and --no-carry exclude each other')
    rows, files = read_staging(a.carry)
    add_os_links(rows, files)
    installed = list(dict.fromkeys(r[0] for r in rows))
    choices = plan.setdefault('choices', {})
    report = {'from_manifest_sha256': sha(files['manifest.tsv']), 'from_sums_sha256': sha((Path(a.carry) / 'SHA256SUMS').read_bytes()),
              'carried': [], 'replaced_by_plan': [], 'dropped': [n for n in installed if n in a.drop or (choices.get(n) == 'drop' and n not in names)],
              'new_units': sorted({u['name'] for u in plan['units'] if not u['planned']} - set(installed)),
              'files': []}
    problems = []
    for name in wanted:
        if name in names:
            report['replaced_by_plan'].append(name)
            if choices.get(name) == 'drop':
                del choices[name]   # built again: no longer left out
        elif name in a.drop or choices.get(name) == 'drop':
            choices[name] = 'drop'
        elif name not in installed:
            problems.append(f'addon {name}: not installed in the carried staging (--drop {name} to go on without it)')
        else:
            report['carried'].append(name)
    for name in a.drop:
        if name not in installed and name not in wanted:
            problems.append(f'--drop {name}: not installed in the carried staging')
        elif name in names:
            problems.append(f'--drop {name}: the plan has it (use --exclude {name} to leave it out)')
    superseded = ({RETIRED_BT}
                  | (STARTUP_SUPERSEDED_UNITS if STARTUP_UNIT in names else set())
                  | ((RETIRED_DESKTOP_UNITS - set(a.carry_unit)) if 'piano-monitor-app' in names else set()))
    report['dropped'].extend(sorted(superseded.intersection(installed) - names - set(a.drop)))
    pruned = [n for n in installed if n not in names and n not in report['carried'] and n not in report['dropped']]
    if pruned:
        problems.append('installed units this update would prune: ' + ', '.join(pruned) + ' (put them in the manifest\'s addons, '
                        '--carry-unit them, or --drop them on purpose)')
    dests = {f['dest'].casefold() for f, _ in built}
    replace = {}
    for spec in a.carry_file:
        dest, sep, src = spec.partition('=')
        if not sep or not dest.startswith('/') or not Path(src).is_file() or Path(src).is_symlink():
            problems.append(f'--carry-file {spec!r}: DEST=FILE with an absolute DEST and a regular FILE')
        elif dest.casefold() in replace:
            problems.append(f'--carry-file {dest}: given twice')
        else:
            replace[dest.casefold()] = Path(src)
    monitor_overrides = {dest for dest in replace if dest.startswith(MONITOR_APP.casefold() + '/')}
    # --carry-dest: single installed rows by destination; --keep-loose-agents: the installed loose overlay copies of the plan's
    # bundled Aqua agents (r5u3 coexistence layout: loose jobs on, bundled copies off; r5u9z lead decision R1 b, 12-09).
    extra = {d.casefold(): d for d in getattr(a, 'carry_dest', [])}
    extra.update({dest: dest for dest in monitor_overrides})
    bundled = {f['dest'].rpartition('/')[2]: f for f, _ in built if BUNDLED_AGENT.fullmatch(f['dest'])}
    keep_loose = getattr(a, 'keep_loose_agents', False)
    loose_kept = []
    installed_dests = {r[8].casefold() for r in rows}
    installed_unit = {r[8].casefold(): r[0] for r in rows}
    for d in extra.values():
        if d.casefold() not in installed_dests:
            problems.append(f'--carry-dest {d}: no installed row has this destination')
    camera_apps = set((plan.get('camera') or {}).get('apps') or ('PianoCamera.app', 'PianoCameraCapture.app'))
    out = []
    for unit, kind, on, mode, user, group, digest, staged, dest, label in rows:
        if unit == RETIRED_BT or (STARTUP_UNIT in names and announced_job(dest)):
            continue   # an earlier layout's startup job (a loose overlay copy): its task is a row of tasks.h
        if unit == 'piano-camera-apps' and dest.startswith('/Applications/PianoCameraCapture.app/') and \
                'PianoCameraCapture.app' not in camera_apps and dest.casefold() not in extra:
            continue   # v1.1.0 retires diagnostic PianoCameraCapture.app from /Applications
        loose = (keep_loose and kind == 'agent' and staged == 'files/pad-install' + dest and dest.startswith('/Library/LaunchAgents/')
                 and dest.rpartition('/')[2] in bundled)
        if unit not in report['carried'] and dest.casefold() not in extra and not loose:
            continue
        if loose:
            loose_kept.append(dest)
        elif unit not in report['carried']:
            report.setdefault('carried_dests', []).append(dest)
        if dest.casefold() in dests and not (dest.casefold() in extra and dest.startswith(MONITOR_APP + '/')):
            problems.append(f'{unit}: {dest} is also a plan file\'s')
        dests.add(dest.casefold())
        if kind == 'link':
            target = files[staged].decode('utf-8', 'replace')
            own = ((RECOGNIZEME_LINK.fullmatch(dest) and RELATIVE_TARGET.fullmatch(target))
                   or (USR_LOCAL_LIB_LINK.fullmatch(dest) and SIBLING_TARGET.fullmatch(target)))
            if not own and (not CARRY_DEST.fullmatch(dest) or not target.startswith('/') or not WORD.fullmatch(target)):
                problems.append(f'{unit}: link {dest} -> {target!r}: only a plugin bundle\'s link to an absolute plain path')
        # --carry-dest names an installed row on purpose (a hand-deployed file the plan has no recipe for): any plain absolute path
        elif not (dest_kind(dest) == kind or (kind == 'file' and CARRY_DEST.fullmatch(dest))
                  or (kind == 'file' and dest.casefold() in extra and row_field(dest) and dest.startswith('/')
                      and not any(x in ('', '.', '..') for x in dest[1:].split('/')))):
            problems.append(f'{unit}: {kind} {dest}: not a destination this tool installs')
        if kind in ('daemon', 'agent'):
            try:
                job = plistlib.loads(files[staged])
            except Exception:
                job = {}
            if job.get('Label') != label or Path(dest).name != f'{label}.plist' or mode != '0644' or f'{user}:{group}' != 'root:wheel':
                problems.append(f'{unit}: {dest}: a launchd job whose Label is {label}, root:wheel 0644')
        elif label != '-':
            problems.append(f'{unit}: {dest}: label {label!r} on a {kind} row')
        data = files[staged]
        cdhash = None
        if kind != 'link' and data[:4] == b'\xcf\xfa\xed\xfe':
            cdhash = macho_cdhash(data)
        f = {'unit': unit, 'dest': dest, 'name': dest.rpartition('/')[2], 'kind': kind, 'owner': f'{user}:{group}', 'mode': mode,
             'build': 'carry', 'staged': staged, 'on': on == '1', 'label': label, 'path': Path(a.carry) / staged,
             'sha256': digest, 'cdhash': None, 'carried_cdhash': cdhash, 'trust': False}
        swap = replace.pop(dest.casefold(), None)
        if swap is not None:
            # --carry-file: the row stays (unit, kind, mode, owner, staged path, dest); the bytes, sha256 and trust are the new file's.
            new = swap.read_bytes()
            if kind != 'file' or not (CARRY_DEST.fullmatch(dest) or dest.startswith(MONITOR_APP + '/')):
                problems.append(f'--carry-file {dest}: only a carried plugin bundle file or a regular Piano Monitor bundle file can be replaced')
            elif (data[:4] == MACHO) != (new[:4] == MACHO):
                problems.append(f'--carry-file {dest}: {swap} and the carried file are not both thin Mach-Os (or both not)')
            else:
                new_cd = macho_cdhash(new) if new[:4] == MACHO else None
                f.update({'build': 'carry-file', 'path': swap, 'sha256': sha(new), 'cdhash': new_cd, 'trust': new_cd is not None,
                          'replaced_sha256': digest, 'carried_cdhash': None})
                report.setdefault('replaced_files', []).append({'unit': unit, 'dest': dest, 'from_sha256': digest,
                                                                'sha256': sha(new), 'cdhash': new_cd, 'source': swap.name})
                data = new
        report['files'].append({'unit': unit, 'dest': dest, 'kind': kind, 'sha256': f['sha256'], 'cdhash': f['cdhash'] or cdhash})
        out.append((f, data))
    for dest in replace:
        problems.append(f'--carry-file {dest}: no carried row has this destination')
    if keep_loose:
        if not loose_kept:
            problems.append('--keep-loose-agents: the carried staging has no loose overlay copy of a bundled agent')
        carried_by_dest = {f['dest']: f for f, _ in out}
        for dest in loose_kept:
            planned = bundled[dest.rpartition('/')[2]]
            copy = carried_by_dest.get(planned['dest'], planned)
            copy['on'] = False   # the bundled copy stays off (its bytes do not change: a file row)
            # ... and stays in the unit the installed staging lists it under: the coexistence layout files the passd copy under
            # piano-monitor-app (install.sh policy_unit_on accepts piano-passd-policy only as ONE helper + ONE job row; r5u9z pad2
            # 12-09 17:21 'passd policy: incomplete or invalid unit; hook refused' with the copy under piano-passd-policy).
            was = installed_unit.get(copy['dest'].casefold())
            if was and was != copy['unit']:
                report.setdefault('bundled_unit_as_installed', []).append({'dest': copy['dest'], 'unit': was, 'plan_unit': copy['unit']})
                copy['unit'] = was
                copy['staged'] = None if copy.get('staged') is None else f'files/{was}/{copy["name"]}'
        report['loose_agents_kept'] = sorted(loose_kept)
    if problems:
        raise SystemExit(f'--carry {a.carry}:\n  ' + '\n  '.join(problems))
    for r in report.get('replaced_files', []):
        print(f'carried {r["unit"]}: {r["dest"]} replaced: {r["from_sha256"][:16]} -> {r["sha256"][:16]}'
              + (f', CDHash {r["cdhash"][:16]} (to the trust cache)' if r['cdhash'] else ''))
    for name in report['carried']:
        print(f'carried {name}: {sum(1 for f, _ in out if f["unit"] == name)} file(s) byte for byte from the installed staging')
    for dest in report.get('carried_dests', []):
        print(f'carried row {dest}: byte for byte from the installed staging (--carry-dest)')
    for dest in report.get('loose_agents_kept', []):
        print(f'kept loose agent {dest} (on as installed); its bundled copy stays off (--keep-loose-agents)')
    for name in report['replaced_by_plan']:
        print(f'addon {name}: built by this plan (replaces the installed rows)')
    for name in report['new_units']:
        print(f'new unit {name}: not installed now')
    for name in report['dropped']:
        print(f'dropped {name}: install.sh --live removes it')
    installed_off = {r[0] for r in rows if r[1] in ('daemon', 'agent') and r[2] == '0'}
    for unit in plan['units']:
        if unit['name'] in installed_off and unit['on'] and choices.get(unit['name']) != 'on':
            print(f'{unit["name"]}: off in the installed staging with no recorded choice, on in this plan (--off {unit["name"]} keeps it off)')
    return out, report


def check_jobs(plan, built):
    """Each launchd job of the plan against the plan: its Label is its file name, its program is installed by the manifest (or a
    system path), the paths under /usr/local it names are the manifest's, Disabled is not set by hand."""
    problems = []
    dests = {f['dest'] for u in plan['units'] if not u['planned'] for f in u['files']}
    payload = {f['dest']: (f, data) for f, data in built}
    for f, data in built:
        embedded = bool(BUNDLED_AGENT.fullmatch(f['dest']))
        view = view_job(f['dest'])
        if f['kind'] == 'file' and not embedded and not view:
            continue
        try:
            job = plistlib.loads(data)
        except Exception as e:  # noqa: BLE001 (plistlib raises several types)
            problems.append(f'{f["dest"]}: not a property list ({e})')
            continue
        label = job.get('Label')
        if label != f['name'][:-len('.plist')]:
            problems.append(f'{f["dest"]}: Label {label!r} is not the file name')
        argv = job.get('ProgramArguments') or ([job['Program']] if job.get('Program') else [])
        if embedded:
            if (job.get('BundleProgram') != 'Contents/MacOS/PianoMonitor' or MONITOR not in dests
                    or job.get('LimitLoadToSessionType') != 'Aqua' or 'Program' in job
                    or argv[:2] != ['PianoMonitor', '--run-agent'] or len(argv) < 3):
                problems.append(f'{f["dest"]}: invalid Piano Monitor bundle job')
            argv = argv[2:]
        if not argv:
            problems.append(f'{f["dest"]}: no Program or ProgramArguments')
        elif argv[0] not in dests and not argv[0].startswith(SYSTEM_PROGRAMS):
            problems.append(f'{f["dest"]}: runs {argv[0]}, neither installed by the manifest nor a system program')
        for word in argv:
            if isinstance(word, str) and word.startswith('/usr/local/') and word not in dests:
                problems.append(f'{f["dest"]}: names {word}, which the manifest does not install')
        if 'Disabled' in job:
            problems.append(f'{f["dest"]}: has Disabled; on/off is default_on in the manifest (stage.py writes Disabled for off)')
        if view:
            problems.extend(view_job_problems(f['dest'], view, job, argv, payload))
        elif not embedded:
            f['label'] = label or '-'
    if any(u['name'] == STARTUP_UNIT for u in plan['units']):
        problems.extend(f'{f["dest"]}: a startup job of ours under /Library or in an app is announced by macOS and listed in Login Items; '
                        'make it a task (tooling/userland/startup-jobs/tasks.h)' for f, _ in built if announced_job(f['dest']))
    if problems:
        raise SystemExit('launchd jobs:\n  ' + '\n  '.join(problems))


def view_job_problems(dest, scope, job, argv, payload):
    """A view job runs in launchd's system or session domains from the first boot scan, so it must say which session and its
    program must already be trusted: an Apple program (SYSTEM_PROGRAMS), a staged Mach-O whose CDHash goes into the trust cache, or a
    staged script whose #! interpreter is an Apple program. No BTM keys: nothing here is a login item."""
    problems = []
    sessions = job.get('LimitLoadToSessionType')
    sessions = [sessions] if isinstance(sessions, str) else sessions
    if scope == 'session' and (not isinstance(sessions, list) or not sessions or not set(sessions) <= {'Aqua', 'LoginWindow'}):
        problems.append(f'{dest}: a view LaunchAgent names LimitLoadToSessionType Aqua and/or LoginWindow')
    if scope == 'system' and sessions is not None:
        problems.append(f'{dest}: a view LaunchDaemon has no LimitLoadToSessionType')
    for key in ('BundleProgram', 'AssociatedBundleIdentifiers', 'Program'):
        if key in job:
            problems.append(f'{dest}: {key} has no place in a view job (ProgramArguments only)')
    program = argv[0] if argv else ''
    if program.startswith(SYSTEM_PROGRAMS):
        return problems
    if program not in payload:
        return problems + [f'{dest}: runs {program}, neither an Apple program nor a staged file']
    f, data = payload[program]
    if data[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
        if not f['trust']:
            problems.append(f'{dest}: runs the Mach-O {program}, which is not in the trust cache (trust = false)')
    elif not (data.startswith(b'#!') and data.partition(b'\n')[0][2:].split(b' ')[0].decode('utf-8', 'replace').startswith(SYSTEM_PROGRAMS)):
        problems.append(f'{dest}: runs {program}, neither a trusted Mach-O nor a script with an Apple #! interpreter')
    return problems


def name_script(job, scripts):
    """Use the installed executable script directly when its shebang selects the same interpreter."""
    argv = job.get('ProgramArguments', [])
    if ('Program' not in job and len(argv) >= 2 and argv[0] in ('/bin/sh', '/bin/bash')
            and scripts.get(argv[1]) == ('#!' + argv[0]).encode()):
        job['ProgramArguments'] = argv[1:]
        return True
    return False


# ---- building ----------------------------------------------------------------------------------------------------------------

_TOOLCHAIN = None


def sdk_version(sdk_path):
    """The SDK's Version from its SDKSettings.json or SDKSettings.plist, without invoking xcodebuild."""
    root = Path(sdk_path)
    for name, loader in (('SDKSettings.json', lambda p: json.loads(p.read_text(encoding='utf-8'))),
                         ('SDKSettings.plist', lambda p: plistlib.loads(p.read_bytes()))):
        settings = root / name
        if settings.is_file():
            try:
                version = loader(settings).get('Version')
            except (OSError, ValueError):
                continue
            if isinstance(version, str) and version:
                return version
    return ''


def toolchain():
    """What a build depends on beyond its sources: clang, Swift, ld and the SDK."""
    global _TOOLCHAIN
    if _TOOLCHAIN is None:
        parts = []
        # Query --sdk macosx explicitly: plain `xcrun --show-sdk-version` invokes xcodebuild on the default
        # CommandLineTools SDK path when xcode-select points to Xcode, failing with a timestamped ResultBundle
        # error path that would invalidate every build stamp on every run.
        for command in (['xcrun', 'clang', '--version'],
                        ['xcrun', '--sdk', 'macosx', '--show-sdk-path'],
                        ['xcrun', '--sdk', 'macosx', '--show-sdk-version'],
                        ['xcrun', 'ld', '-v'],
                        ['xcrun', 'swiftc', '--version']):
            r = sh(command, timeout=60, capture_output=True, text=True)
            if r.returncode:
                raise SystemExit(f'toolchain check failed ({shlex.join(command)}): {(r.stdout + r.stderr).strip()}')
            parts.append((r.stdout + r.stderr).strip())
        default_sdk = sh(['xcrun', '--show-sdk-path'], timeout=60, capture_output=True, text=True)
        if default_sdk.returncode == 0 and default_sdk.stdout.strip():
            sdk_path = Path(default_sdk.stdout.strip()).resolve()
            parts.append(str(sdk_path))
            if version := sdk_version(sdk_path):
                parts.append(version)
        _TOOLCHAIN = '\n'.join(parts)
    return _TOOLCHAIN


def unit_cache(directory=None):
    """Where compiled userland outputs are kept by their own source blob SHAs and toolchain (SDK version)."""
    return Path(directory) if directory is not None else Path(os.environ.get('PIANO_UNIT_CACHE') or D / 'out/userland-unit-cache')


def blob_sha(path):
    """The Git blob SHA-1 of a file's bytes, whether or not the file is committed."""
    data = Path(path).read_bytes()
    return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()


_COMMIT = None


def bundle_commit(f):
    """The commit the desktop app scripts write into their bundle's sealed VERSION: an input of every file of the bundle. Without it, a
    program cached at one commit met the seal of the next, and the bundle did not verify (v1.3.3, 12-31)."""
    global _COMMIT
    if f['build'] != 'script' or not desktop_destination(f['dest']):
        return ''
    if _COMMIT is None:
        r = sh(['git', '-C', str(D), 'rev-parse', '--short=10', 'HEAD'], timeout=60, capture_output=True, text=True)
        _COMMIT = r.stdout.strip() if r.returncode == 0 else ''
    return _COMMIT


def unit_key(f, inputs):
    """A compiled file's cache key: its unit, build recipe and output, its inputs' Git blob SHAs, and the toolchain."""
    parts = [f['unit'], f['name'], f['build'], f['arch'], f['min_os'], f.get('output') or '',
             *f['cflags'], *f['frameworks'], toolchain()]
    if f['build'] == 'script':
        parts += ['command', *f['command']]
    if commit := bundle_commit(f):
        parts += ['commit', commit]
    for path in inputs:
        parts += [rel(path), blob_sha(path)]
    return hashlib.sha256('\n'.join(parts).encode()).hexdigest()


def build_file(f, build_dir):
    """The bytes FILE installs: its source (copy) or its build output, rebuilt only when its stamp changed or reused
    from PIANO_UNIT_CACHE (keyed on its sources' blob SHAs and SDK version). Returns a Path."""
    if f['build'] == 'copy':
        return D / f['sources'][0]
    out = build_dir / f['unit'] / f['name']
    out.parent.mkdir(parents=True, exist_ok=True)
    stamp_file = out.with_name(out.name + '.stamp')
    if f['build'] == 'cc':
        compiler = ccache_rule.wrap(['xcrun', 'clang'], os.environ)
        command = [*compiler, '-arch', f['arch'], f'-mmacosx-version-min={f["min_os"]}', '-O2', '-Wall', '-Wextra', '-Werror',
                   *f['cflags'], *f['sources'], *[x for fw in f['frameworks'] for x in ('-framework', fw)], '-o', str(out)]
        inputs = [D / s for s in f['sources']]
        inputs += sorted({Path(p) for pattern in f['inputs'] for p in glob.glob(str(D / pattern)) if Path(p).is_file()})
    else:
        command = f['command']
        # The Piano Remote script takes IR_LIB in place of its checkout-local library.
        patterns = [os.environ.get('IR_LIB') or name if name == 'out/ir/irlib.bin' else name for name in f['inputs']]
        inputs = sorted({Path(p) for pattern in patterns for p in glob.glob(str(D / pattern)) if Path(p).is_file()})
        if not inputs:
            raise SystemExit(f'{f["dest"]}: no file matches its inputs {f["inputs"]}')
    h = hashlib.sha256(json.dumps([command if f['build'] == 'script' else command[:-1], toolchain()]).encode())
    h.update(bundle_commit(f).encode())
    for path in inputs:
        h.update(rel(path).encode() + b'\0' + path.read_bytes())
    stamp = h.hexdigest()
    try:
        old = json.loads(stamp_file.read_text())
    except (OSError, ValueError):
        old = {}
    if old.get('stamp') == stamp and out.is_file() and sha(out.read_bytes()) == old.get('sha256'):
        return out
    entry = unit_cache() / unit_key(f, inputs)
    try:
        meta = json.loads((entry / 'meta.json').read_text())
        cached = entry / 'file'
        if cached.is_file() and sha(cached.read_bytes()) == meta.get('sha256'):
            clone_file(cached, out)
            out.chmod(meta['mode'])
            stamp_file.write_text(json.dumps({'stamp': stamp, 'sha256': meta['sha256']}) + '\n')
            return out
    except (OSError, ValueError, KeyError):
        pass
    produced, made = D / f['output'] if f['build'] == 'script' else out, None
    if f['build'] == 'script' and desktop_destination(f['dest']):
        script_output = D / command[-1]
        if produced.is_relative_to(script_output):
            # The stock app builders produce several rows in one bundle. Keep
            # their temporary outputs inside this stage's own build directory.
            private_output = build_dir / '.desktop-bundles' / script_output.name
            produced = private_output / produced.relative_to(script_output)
            command = [*command[:-1], str(private_output)]
            made = private_output.with_name(private_output.name + '.stamp')   # which inputs the whole bundle there was made from
    ready = made is not None and produced.is_file() and made.is_file() and made.read_text() == stamp
    if made is not None and not ready:
        made.unlink(missing_ok=True)
    log = out.with_name(out.name + '.log')
    with log.open('w') as handle:
        if ready:
            result = subprocess.CompletedProcess(command, 0)   # another row of this bundle ran the script: one run, one seal
        elif f['build'] == 'cc' and f['arch'] == FAT_ARCH:
            # one thin file per slice (the same command with -arch each), lipo, then one ad hoc signature over the fat file
            slices = []
            result = None
            for arch in FAT_ARCH.split('+'):
                part = out.with_name(f'{out.name}.{arch}')
                slices.append(part)
                cmd = [str(part) if i == command.index('-o') + 1 else (arch if i == command.index('-arch') + 1 else x) for i, x in enumerate(command)]
                result = sh(cmd, timeout=600, cwd=D, stdout=handle, stderr=subprocess.STDOUT)
                if result.returncode:
                    break
            if not result.returncode:
                result = sh(['xcrun', 'lipo', '-create', *map(str, slices), '-output', str(out)], timeout=60, cwd=D, stdout=handle,
                            stderr=subprocess.STDOUT)
            if not result.returncode:
                result = sh(['codesign', '--force', '--sign', '-', str(out)], timeout=60, cwd=D, stdout=handle, stderr=subprocess.STDOUT)
            for part in slices:
                part.unlink(missing_ok=True)
        else:
            result = sh(command, timeout=600, cwd=D, stdout=handle, stderr=subprocess.STDOUT)
    if result.returncode:
        tail = log.read_text().strip().splitlines()[-15:]
        raise SystemExit(f'{f["dest"]}: the build failed ({shlex.join(command)}); {rel(log)}:\n  ' + '\n  '.join(tail))
    if f['build'] == 'script':
        if not produced.is_file():
            raise SystemExit(f'{f["dest"]}: {shlex.join(command)} made no {f["output"]}')
        if made is not None:
            made.write_text(stamp)
        shutil.copyfile(produced, out)
        os.chmod(out, 0o755)
    digest, mode = sha(out.read_bytes()), out.stat().st_mode & 0o777
    stamp_file.write_text(json.dumps({'stamp': stamp, 'sha256': digest}) + '\n')
    new = entry.with_name(entry.name + f'.{os.getpid()}.new')
    shutil.rmtree(new, ignore_errors=True)
    try:
        new.mkdir(parents=True)
        clone_file(out, new / 'file')
        (new / 'file').chmod(mode)
        (new / 'meta.json').write_text(json.dumps({'sha256': digest, 'mode': mode}) + '\n')
        if entry.exists():
            shutil.rmtree(entry)
        new.rename(entry)
    except OSError:
        shutil.rmtree(new, ignore_errors=True)
    return out


def build_all(plan, build_dir):
    """Every file of the units that are not planned: [(file, bytes)], each Mach-O's CDHash in file['cdhash'] (hex) when trusted, and
    a fat file's every slice's CDHash in file['slice_cdhashes'] ({arch: hex}) when trusted."""
    built = []
    for unit in plan['units']:
        if unit['planned']:
            continue
        for f in unit['files']:
            path = build_file(f, build_dir)
            f['on'] = unit['on']
            f['path'] = path
            data = path.read_bytes()
            cdhash = None
            if data[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca'):
                if data[:4] != b'\xcf\xfa\xed\xfe':
                    if f['trust']:
                        # a fat file is trusted per slice: derive every slice's CDHash from these staged bytes
                        f['slice_cdhashes'] = fat_cdhashes(f['dest'], data)
                else:
                    cdhash = soft_metal().cdhash(path).hex()
            elif f['build'] in ('cc', 'script') and f['trust']:
                raise SystemExit(f'{f["dest"]}: built, but not a Mach-O ({rel(path)})')
            if 'verified_cdhash' in f and cdhash != f['verified_cdhash']:
                raise SystemExit(f'{f["dest"]}: signing manifest and staged CodeDirectory differ')
            f['cdhash'] = cdhash if f['trust'] else None
            built.append((f, data))
    check_jobs(plan, built)
    scripts = {f['dest']: data.partition(b'\n')[0] for f, data in built
               if data.startswith(b'#!') and int(f['mode'], 8) & 0o111}
    out = []
    for f, data in built:
        if f['kind'] != 'file' or view_job(f['dest']):
            job = plistlib.loads(data)
            # A view job keeps /bin/sh SCRIPT: its program is Apple's (no row name to care about).
            changed = not view_job(f['dest']) and name_script(job, scripts)
            if environment := f.get('environment'):
                old = job.get('EnvironmentVariables', {})
                if not isinstance(old, dict):
                    raise SystemExit(f'{f["dest"]}: EnvironmentVariables must be a dictionary')
                merged = {**old, **environment}
                if merged != old:
                    job['EnvironmentVariables'] = merged
                    changed = True
            if not f['on']:
                job['Disabled'] = True   # off in this profile: launchd loads it only once the owner says launchctl enable
                changed = True
            if changed:
                data = plistlib.dumps(job, fmt=plistlib.FMT_XML)
        f['sha256'] = sha(data)
        out.append((f, data))
    return out + [row for unit in plan['units'] if not unit['planned'] for row in link_rows(unit)]


# ---- the staging tree --------------------------------------------------------------------------------------------------------

def seal_desktop(plan, built, *, reseal=False):
    try:
        hashes, changed = verify_bundles(
            ((f['dest'], f['mode'], data) for f, data in built if f['kind'] == 'file'),
            required=plan.get('desktop', False), reseal_monitor=reseal)
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        raise SystemExit(str(exc)) from None
    for i, (f, data) in enumerate(built):
        if f['dest'] in changed:
            data = changed[f['dest']]
            f.update(sha256=sha(data), resealed=True)
            built[i] = (f, data)
        if f['dest'] in hashes:
            # The signature over the assembled bundle determines the trust
            # entries, including every architecture of the preference pane.
            cds = hashes[f['dest']]
            f.update(trust=True, cdhash=next(iter(cds.values())) if len(cds) == 1 else None,
                     slice_cdhashes=cds if len(cds) > 1 else {}, carried_cdhash=None)
    return hashes


def check_desktop_trust(hashes, trust):
    if not hashes:
        return
    if trust is None:
        raise SystemExit('Desktop userland needs the paired trust cache (pass --installed-trust for a live stage)')
    allowed = common.trust_hashes(trust)
    for dest, architectures in hashes.items():
        for arch, cdhash in architectures.items():
            if bytes.fromhex(cdhash) not in allowed:
                raise SystemExit(f'{dest}: {arch} CDHash {cdhash} absent from kernel.macho.trustcache')


def staging_tree(plan, built):
    """{path relative to the staging directory: (bytes, mode)}: install.sh, manifest.tsv, SHA256SUMS, files/<unit>/<name>."""
    tree = {'install.sh': (INSTALLER.read_bytes(), 0o755)}
    destinations, staged_paths = set(), {}
    lines = ['# unit\tkind\ton\tmode\towner\tgroup\tsha256\tstaged\tdest\tlabel (configs/userland.toml, tooling/userland/stage.py)']
    lines += [f'# choice\t{choice}\t{name}' for name, choice in sorted(plan.get('choices', {}).items())]
    for f, data in built:
        staged = f.get('staged') or f'files/{f["unit"]}/{f["name"]}'
        key = staged.casefold()
        dest = f['dest'].casefold()
        entry = (data, 0o755 if int(f['mode'], 8) & 0o111 else 0o644)
        if (dest in destinations or any(p.startswith(key + '/') or key.startswith(p + '/') for p in staged_paths)
                or (key in staged_paths and (staged_paths[key] != staged or tree[staged] != entry))):
            raise SystemExit(f'conflicting destination or staged path for {f["dest"]}')
        destinations.add(dest)
        staged_paths[key] = staged
        tree[staged] = entry
        user, group = f['owner'].split(':')
        fields = [f['unit'], f['kind'], '1' if f['on'] else '0', f['mode'], user, group, f['sha256'], staged, f['dest'],
                  f.get('label', '-')]
        assert all(map(row_field, fields)), fields
        lines.append('\t'.join(fields))
    tree['manifest.tsv'] = (('\n'.join(lines) + '\n').encode(), 0o644)
    sums = ''.join(f'{sha(data)}  {name}\n' for name, (data, _) in sorted(tree.items()))
    tree['SHA256SUMS'] = (sums.encode(), 0o644)
    return tree


def sync_tree(root, tree):
    """Make ROOT hold exactly TREE: files written only when their bytes differ, modes set, anything else under ROOT removed.
    Returns (written, removed) relative paths."""
    if root.is_symlink():
        raise SystemExit('staging directory must not be a symlink')
    root.mkdir(parents=True, exist_ok=True)
    written, removed = [], []
    for path in sorted(root.rglob('*'), key=lambda p: len(p.parts), reverse=True):
        name = path.relative_to(root).as_posix()
        if path.is_symlink() or (path.is_file() and name not in tree):
            path.unlink()
            removed.append(name)
        elif path.is_dir() and not any(k.startswith(name + '/') for k in tree):
            shutil.rmtree(path)
            removed.append(name + '/')
    for name, (data, mode) in sorted(tree.items()):
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if not (path.is_file() and path.stat().st_nlink == 1 and path.read_bytes() == data):
            # mkstemp creates the file with mode 0600 before it contains any bytes.
            fd, temporary = tempfile.mkstemp(dir=path.parent)
            try:
                with os.fdopen(fd, 'wb') as handle:
                    handle.write(data)
                    handle.flush()
                    os.fchmod(handle.fileno(), mode)
                os.replace(temporary, path)
            finally:
                Path(temporary).unlink(missing_ok=True)
            written.append(name)
        else:
            os.chmod(path, mode)
    for path in [root, *[p for p in root.rglob('*') if p.is_dir()]]:
        os.chmod(path, 0o755)
    # the build Mac's com.apple.provenance tag (its sandboxed tools write it) is not carried into the tablet's volume
    sh(['xattr', '-cr', str(root)], timeout=60, check=False)
    return written, removed


def boot_command(plan):
    return f'sh {plan["staging"]}/install.sh --boot'


def boot_wifi_profile(tree, command):
    """Optional RAM-only fixture, never a manifest/live-layer file or a logged
    credential. The source must live outside this checkout; only seed mode calls
    this. Boot fixes ownership before any Wi-Fi LaunchDaemon is loaded."""
    source = os.environ.get('PIANO_BOOT_WIFI_PROFILE')
    if not source:
        return command
    path = Path(source)
    limit = 4096
    try:
        if path.resolve(strict=True).is_relative_to(D):
            raise SystemExit('boot Wi-Fi profile must be outside the checkout')
        # Check the opened file and bound the read even if it grows after fstat.
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, 'rb') as profile:
            st = os.fstat(profile.fileno())
            if not stat.S_ISREG(st.st_mode) or st.st_mode & 0o077 or st.st_size > limit:
                raise SystemExit('boot Wi-Fi profile must be a private regular file of at most 4 KiB')
            data = profile.read(limit + 1)
    except (OSError, RuntimeError):
        raise SystemExit('cannot open the external private boot Wi-Fi profile') from None
    if len(data) > limit:
        raise SystemExit('boot Wi-Fi profile exceeds 4 KiB')
    if not data or not data.endswith(b'\n'):
        raise SystemExit('boot Wi-Fi profile must be nonempty and newline terminated')
    tree['boot-wifi-profile'] = (data, 0o600)
    staging = command.removeprefix('sh ').removesuffix('/install.sh --boot')
    staged = shlex.quote(f'{staging}/boot-wifi-profile')
    directory = '/private/var/db/piano-wifi'
    dest = f'{directory}/profile'
    return (f'if [ -f {staged} ] && [ ! -L {staged} ]; then (umask 077; '
            f'[ ! -L {directory} ] && install -d -o root -g wheel -m 700 {directory} && '
            f'[ ! -L {dest} ] && [ ! -d {dest} ] && '
            f'install -S -o root -g wheel -m 600 {staged} {dest} && rm -f {staged}); fi; {command}')


def seed_charge_limit(mount):
    """Set the factory choice in the offline Data copy. Live installs never own this mutable plist."""
    path = mount.resolve() / 'Library/Preferences/com.unixnu.piano.plist'
    if path.resolve() != path:
        raise SystemExit('charge default: symbolic link in seed preferences path')
    path.parent.mkdir(parents=True, exist_ok=True)
    original = path.read_bytes() if path.exists() else None
    prefs = plistlib.loads(original) if original is not None else {}
    if not isinstance(prefs, dict):
        raise SystemExit('charge default: expected a dictionary in com.unixnu.piano.plist')
    if prefs.get('ChargeLimit') == SEED_CHARGE_LIMIT:
        return
    prefs['ChargeLimit'] = SEED_CHARGE_LIMIT
    fmt = plistlib.FMT_BINARY if original and original.startswith(b'bplist00') else plistlib.FMT_XML
    path.write_bytes(plistlib.dumps(prefs, fmt=fmt, sort_keys=False))
    if original is None:
        path.chmod(0o644)


def seed_startup_files(built):
    """The destinations launchd needs at its first scan of a new Data store: the plists in the App-cryptex view and their programs."""
    jobs = [(f['dest'], plistlib.loads(data)) for f, data in built if view_job(f['dest'])]
    return {dest for dest, _ in jobs} | {job['ProgramArguments'][0] for _, job in jobs}


def seed_early_files(mount, staging, built):
    """Put the startup jobs in place before launchd, and GPU files (and HAL plug-in files: coreaudiod loads them at its launch) in the
    loaders' paths before the first WindowServer and coreaudiod. Retain omitted bundle resources.
    Clone from the staged APFS files, so the installer and loader share data extents rather than doubling the RAM image.
    Other userland files still go through the root boot installer; live layers never call this function.
    """
    installed = []
    if any(f.get('unit') == 'piano-battery-history' for f, _ in built):
        history_seed.restore(mount)
    startup = seed_startup_files(built)
    for f, data in built:
        if not (f['dest'] in startup or f['dest'].startswith('/Library/Preferences/') or
                GPU_BUNDLE_FILE.fullmatch(f['dest']) or HAL_BUNDLE_FILE.fullmatch(f['dest'])):
            continue
        source = mount / staging / (f.get('staged') or f'files/{f["unit"]}/{f["name"]}')
        target = mount / f['dest'].lstrip('/')
        target.parent.mkdir(parents=True, exist_ok=True)
        if not (target.is_file() and target.read_bytes() == data):
            temporary = target.with_name(target.name + '.userland-new')
            temporary.unlink(missing_ok=True)
            sh(['cp', '-c', str(source), str(temporary)], timeout=60, check=True)
            os.replace(temporary, target)
        os.chmod(target, int(f['mode'], 8))
        if common.sha(target) != f['sha256']:
            raise SystemExit(f'{f["dest"]}: seed file differs from the staged manifest')
        sh(['xattr', '-c', str(target)], timeout=60, check=False)
        installed.append(f['dest'])
    return installed


# gpu/safari1 (2026-11-24, the private evidence notes section 10): PIANO_GPU_ADDON=copy|move (seed mode
# only) puts a clone of the seed's own Metal plugin, /Library/GPUBundles/<PIANO_GPU_ADDON_NAME, default NativeAdrenoMetal>.bundle, at
# /private/var/ngpu/addons/<name>.bundle before launchd. With boot-arg sheng-gpu-addon=1 the k27 kernel mounts that directory read-only
# as a bindfs union view over /System/Library/Extensions after the Data mount (kern_exec.c native_gpu_addon_prepare, patches 0002/0038/
# 0039): the one plugin directory WebKit's GPU process may map executable (GPUProcess.sb `file-map-executable (subpath
# "/System/Library/Extensions")`; /Library/GPUBundles has no such rule). copy keeps the /Library/GPUBundles copy, which is searched
# first (libsystem_sandbox GPU_BUNDLE_SEARCH_PATHS), so a test hides it at run time on the volatile Data for an A/B in one boot; move
# removes it from the seed, so every process, WindowServer included, loads the view. The bytes are the seed's own (clones): their
# Mach-Os' CDHashes must already be in the output trust cache, else the copy is refused. Nothing else changes; unset, nothing happens.
GPU_ADDONS = '/private/var/ngpu/addons'
# LT-B3 (ANALYSIS.md section 11): PIANO_GPU_ADDON_PLACE=app puts the bundle's real files in /private/var/ngpu/app-library/Frameworks/,
# which kernel patch 0074 shows as a union view over the App cryptex's System/Library, and makes the /S/L/E view's entry an absolute
# symlink to /System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/<name>.bundle. Chrome's GPU sandbox maps code only from
# cryptex paths and matches a symlink's real path. Needs a 0074 kernel: without the view the symlink dangles (no Metal device).
GPU_APP_LIBRARY = '/private/var/ngpu/app-library'
GPU_APP_POINT = '/System/Volumes/Preboot/Cryptexes/App/System/Library'
# Frameworks, not Extensions (cryptex1-qual1, 11-25 10:5x: under App/System/Library/Extensions Safari's GPU process lost WebGPU): the one
# App-cryptex directory both sandboxes map code from: Chrome common.sb (subpath Preboot/Cryptexes/App/System), WebKit GPUProcess.sb
# (subpath Preboot/Cryptexes/App/System/Library/Frameworks).
GPU_APP_DIR = 'Frameworks'
GPU_ADDON_NAME = re.compile(r'[A-Za-z0-9_-]+')


# LT-B3 (gpu/cryptex2, the private evidence notes section 14): the INSTALLED layer's app2 layout, the one
# cryptex1-ctl3 qualified (seed mode PIANO_GPU_ADDON_PLACE=app2 with the /Library/GPUBundles copy gone): the whole bundle real under
# kernel 0074's view source (GPU_APP_LIBRARY/GPU_APP_DIR, shown at GPU_APP_POINT/GPU_APP_DIR), and in the /S/L/E view's source
# (GPU_ADDONS) the same bundle with its Info.plist real (what Metal's discovery and CFBundle read) and every Mach-O a link (install.sh
# kind link) to that file's App-cryptex path (what dyld maps: both browsers' GPU sandboxes allow file-map-executable there, judged on the
# view's mount path). Needs a 0074 kernel and sheng-gpu-addon=1: without the App view the links dangle (no Metal device).
GPU_LINK_DIR = 'links'
# The driver's one place (W-581): the OS cryptex's Frameworks. Kernel 0074 (from 1.3.8) shows GPU_APP_LIBRARY/GPU_APP_DIR there and, over
# GPU_APP_POINT/GPU_APP_DIR, the folder GPU_OS_LINKS, whose link <name>.bundle leads to it. So every path that ends in the App view, the
# links in GPU_ADDONS too, leads on to the OS cryptex. An older kernel does not know GPU_OS_LINKS and shows the files in the App cryptex,
# and the new kernel does the same with files that have no such link: each start agrees with itself, in an update (new kernel, old files)
# and in a rollback (old kernel, new files).
GPU_OS_LINKS = 'FrameworksInOS'
GPU_OS_POINT = '/System/Volumes/Preboot/Cryptexes/OS/System/Library'


def gpu_app2_layer(unit, name, files):
    """FILES: [(path inside the bundle, bytes)] of the plugin bundle NAME (Contents/Info.plist, Contents/MacOS/<file>, ...). Returns the
    rows [(f, data)] for staging_tree: first every file real at GPU_APP_LIBRARY/GPU_APP_DIR/<name>.bundle/<path> (staged
    files/<unit>/<path>, root:wheel, 0755 for a Mach-O, 0644 otherwise), then at GPU_ADDONS/<name>.bundle/<path> the same staged file
    for a non-Mach-O and, for a Mach-O, a link to GPU_APP_POINT/GPU_APP_DIR/<name>.bundle/<path> (kind link, staged
    files/<unit>/links/<path> holding the target, its sha256 the target's), and last the bundle's link into the OS cryptex."""
    if not GPU_ADDON_NAME.fullmatch(name):
        raise SystemExit(f'gpu_app2_layer: bundle name {name!r}')
    real, links = [], []
    for inside, data in sorted(files):
        if not re.fullmatch(r'Contents/(?:Info\.plist|(?:MacOS|Resources)/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)', inside):
            raise SystemExit(f'gpu_app2_layer: {inside} is not a plugin bundle file')
        macho = data[:4] == b'\xcf\xfa\xed\xfe'
        staged = f'files/{unit}/{inside}'
        mode = '0755' if macho else '0644'
        row = {'unit': unit, 'name': inside.rsplit('/', 1)[1], 'owner': 'root:wheel', 'on': True, 'label': '-'}
        real.append(({**row, 'kind': 'file', 'mode': mode, 'staged': staged, 'sha256': sha(data),
                      'dest': f'{GPU_APP_LIBRARY}/{GPU_APP_DIR}/{name}.bundle/{inside}'}, data))
        if macho:
            target = f'{GPU_APP_POINT}/{GPU_APP_DIR}/{name}.bundle/{inside}'.encode()
            links.append(({**row, 'kind': 'link', 'mode': '0755', 'staged': f'files/{unit}/{GPU_LINK_DIR}/{inside}',
                           'sha256': sha(target), 'dest': f'{GPU_ADDONS}/{name}.bundle/{inside}'}, target))
        else:
            links.append(({**row, 'kind': 'file', 'mode': mode, 'staged': staged, 'sha256': sha(data),
                           'dest': f'{GPU_ADDONS}/{name}.bundle/{inside}'}, data))
    if not any(f['kind'] == 'link' for f, _ in links):
        raise SystemExit(f'gpu_app2_layer: {name}.bundle has no Mach-O')
    target = f'{GPU_OS_POINT}/{GPU_APP_DIR}/{name}.bundle'.encode()
    links.append(({'unit': unit, 'name': f'{name}.bundle', 'owner': 'root:wheel', 'on': True, 'label': '-', 'kind': 'link', 'mode': '0755',
                   'staged': f'files/{unit}/{GPU_LINK_DIR}/{name}.bundle', 'sha256': sha(target),
                   'dest': f'{GPU_APP_LIBRARY}/{GPU_OS_LINKS}/{name}.bundle'}, target))
    return real + links


def gpu_addon_request():
    """(mode, name) from PIANO_GPU_ADDON / PIANO_GPU_ADDON_NAME; mode None when unset."""
    mode = os.environ.get('PIANO_GPU_ADDON', '')
    name = os.environ.get('PIANO_GPU_ADDON_NAME', 'NativeAdrenoMetal6')
    if not mode:
        return None, name
    if mode not in ('copy', 'move'):
        raise SystemExit(f'PIANO_GPU_ADDON={mode!r}: copy or move')
    if os.environ.get('PIANO_GPU_ADDON_PLACE', 'sle') not in ('sle', 'app', 'app2', 'view3'):
        raise SystemExit('PIANO_GPU_ADDON_PLACE: sle, app, app2 or view3')
    if not GPU_ADDON_NAME.fullmatch(name):
        raise SystemExit(f'PIANO_GPU_ADDON_NAME={name!r}: letters, digits, _ and - only')
    return mode, name


def seed_gpu_addon(mount, mode, name, trust, built):
    """The PIANO_GPU_ADDON step on the mounted seed (after seed_early_files, so a staged --gpu-bundle is what gets copied). Returns the
    record: mode, name, every file with its sha256 (and CDHash for a Mach-O), and whether the /Library/GPUBundles copy stays."""
    place = os.environ.get('PIANO_GPU_ADDON_PLACE', 'sle')
    source = mount / GPU_BUNDLES.lstrip('/') / f'{name}.bundle'
    link = mount / GPU_ADDONS.lstrip('/') / f'{name}.bundle'
    target = mount / GPU_APP_LIBRARY.lstrip('/') / GPU_APP_DIR / f'{name}.bundle' if place in ('app', 'app2') else link
    if not (source / 'Contents/Info.plist').is_file():
        raise SystemExit(f'PIANO_GPU_ADDON: the seed has no {GPU_BUNDLES}/{name}.bundle (Contents/Info.plist)')
    reinstalled = [f['dest'] for f, _ in built if f['dest'].startswith(f'{GPU_BUNDLES}/{name}.bundle/')]
    if mode == 'move' and reinstalled:
        raise SystemExit(f'PIANO_GPU_ADDON=move: the boot installer would put {GPU_BUNDLES}/{name}.bundle back ({reinstalled[0]}); '
                         'use copy, or stage the plugin without --gpu-bundle')
    have = common.trust_hashes(trust)
    files = []
    for path in sorted(p for p in source.rglob('*') if p.is_file()):
        cd = soft_metal().cdhash(path)
        if cd is not None and bytes(cd) not in have:
            raise SystemExit(f'PIANO_GPU_ADDON: {path.relative_to(mount)} has CDHash {bytes(cd).hex()}, not in the trust cache')
        files.append({'path': path.relative_to(source).as_posix(), 'sha256': common.sha(path),
                      'cdhash': bytes(cd).hex() if cd is not None else None})
    for old in {target, link}:
        if old.is_symlink():
            old.unlink()
        elif old.exists():
            shutil.rmtree(old)
    target.parent.mkdir(parents=True, exist_ok=True)
    for directory in (target.parent.parent, target.parent):
        os.chmod(directory, 0o755)
    if place in ('app', 'app2'):
        link.parent.mkdir(parents=True, exist_ok=True)
        os.chmod(link.parent, 0o755)
    sh(['cp', '-cR', str(source), str(target)], timeout=120, check=True)
    # the seed's com.apple.macl tag stays with the original; this macOS puts its com.apple.provenance tag back on what it writes
    # (the recipe seed's plugin carries it too)
    sh(['xattr', '-cr', str(target)], timeout=60, check=False)
    for path in [target, *target.rglob('*')]:
        if path.is_dir():
            os.chmod(path, 0o755)
    for f in files:
        if common.sha(target / f['path']) != f['sha256']:
            raise SystemExit(f'PIANO_GPU_ADDON: {GPU_ADDONS}/{name}.bundle/{f["path"]} differs from the seed\'s plugin')
    record = {'mode': mode, 'name': name, 'dest': f'{GPU_ADDONS}/{name}.bundle', 'boot_arg': 'sheng-gpu-addon=1',
              'gpu_bundles_copy_kept': mode == 'copy', 'files': files, 'place': place}
    if place == 'app2':
        # cryptex1-qual2..4: with the whole bundle a symlink, late Metal clients (system_profiler, Safari) never dlopen it (discovery
        # refuses the resolved bundle). app2 keeps the bundle a real directory in the /S/L/E view (what Metal's discovery and trust check
        # see) and makes only its Mach-Os symlinks into the App-cryptex view (what dyld maps: the sandboxes' realpath rule).
        view = f'{GPU_APP_POINT}/{GPU_APP_DIR}/{name}.bundle'
        for path in sorted(p for p in target.rglob('*') if p.is_file()):
            rel = path.relative_to(target)
            dest = link / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            for d in [dest.parent, *dest.parent.parents]:
                if d == link.parent: break
                os.chmod(d, 0o755)
            if soft_metal().cdhash(path) is not None:
                os.symlink(f'{view}/{rel.as_posix()}', dest)
            else:
                shutil.copy2(path, dest); os.chmod(dest, 0o644)
        record.update({'real': f'{GPU_APP_LIBRARY}/{GPU_APP_DIR}/{name}.bundle', 'link': f'{GPU_ADDONS}/{name}.bundle: Mach-Os -> {view}',
                       'kernel': '0074 (app-library view)'})
    if place == 'app':
        view = f'{GPU_APP_POINT}/{GPU_APP_DIR}/{name}.bundle'
        os.symlink(view, link)
        if os.readlink(link) != view:
            raise SystemExit(f'PIANO_GPU_ADDON_PLACE=app: {link} is not a symlink to {view}')
        record.update({'real': f'{GPU_APP_LIBRARY}/{GPU_APP_DIR}/{name}.bundle', 'link': f'{GPU_ADDONS}/{name}.bundle -> {view}',
                       'kernel': '0074 (app-library view)'})
    if place == 'view3':
        # LT-B3 control (ANALYSIS.md 11, cryptex1-ctl2): the plugin stays a REAL bundle in the /S/L/E view (the layout Safari's WebGPU works
        # with, ctl1), and a copy goes to the app-library source so kernel 0074 still mounts its view over App/System/Library. Safari WebGPU
        # false here = the view itself (over WebKit's own directory) costs it; true = the plugin's code resolving into the view does.
        copy = mount / GPU_APP_LIBRARY.lstrip('/') / GPU_APP_DIR / f'{name}.bundle'
        if copy.exists():
            shutil.rmtree(copy)
        copy.parent.mkdir(parents=True, exist_ok=True)
        for directory in (copy.parent.parent, copy.parent):
            os.chmod(directory, 0o755)
        sh(['cp', '-cR', str(target), str(copy)], timeout=120, check=True)
        sh(['xattr', '-cr', str(copy)], timeout=60, check=False)
        for f in files:
            if common.sha(copy / f['path']) != f['sha256']:
                raise SystemExit(f'PIANO_GPU_ADDON_PLACE=view3: {copy}/{f["path"]} differs')
        record.update({'view_copy': f'{GPU_APP_LIBRARY}/{GPU_APP_DIR}/{name}.bundle (not used by Metal: the view only)',
                       'kernel': '0074 (app-library view)'})
    if mode == 'move':
        shutil.rmtree(source)
    return record


def seed_camera_apps(mount, staging, built):
    """The origin app must exist when sysextd decodes its container at startup."""
    installed = []
    applications = mount / 'Applications'
    for f, _ in built:
        if f['unit'] != 'piano-camera-apps':
            continue
        source = mount / staging / f['staged']
        target = mount / f['dest'].lstrip('/')
        parent = target.parent.relative_to(applications)
        for relative in reversed([parent, *parent.parents]):
            directory = applications / relative
            existed = directory.exists()
            directory.mkdir(exist_ok=True)
            if not stat.S_ISDIR(directory.lstat().st_mode):
                raise SystemExit(f'{directory.relative_to(mount)}: expected a camera directory')
            if directory != applications or not existed:
                directory.chmod(0o755)
        if target.is_symlink():
            raise SystemExit(f'{f["dest"]}: expected a regular camera file')
        sh(['cp', '-c', str(source), str(target)], timeout=60, check=True)
        os.chmod(target, int(f['mode'], 8))
        if sha(target.read_bytes()) != f['sha256']:
            raise SystemExit('seed camera app differs from final signed package')
        installed.append(f['dest'])
    return installed


def check_camera_seed_directories(mount, apps):
    """Verify the public path with ownership enabled, after the metadata writes."""
    applications = mount / 'Applications'
    for directory in (applications, *apps, *(p for app in apps for p in app.rglob('*') if p.is_dir())):
        st = directory.lstat()
        # The recipe already has a public /Applications with mode 0775.
        # Preserve its mode while requiring 0755 inside each signed bundle.
        modes = (0o755, 0o775) if directory == applications else (0o755,)
        if (not stat.S_ISDIR(st.st_mode) or (st.st_uid, st.st_gid) != (0, 0)
                or stat.S_IMODE(st.st_mode) not in modes):
            expected = ' or '.join(f'{mode:04o}' for mode in modes)
            raise SystemExit(f'{directory.relative_to(mount)}: expected root:wheel camera directory with mode {expected}')


def seed_ownership(raw, mount, *, camera, plists=(), directories=()):
    """Reopen only the temporary seed with ownership enabled; persist real root IDs.

    A noowners mount stores new files as uid 99. sysextd checks its staging
    area's owner/mode before serving requests, so a late boot chown is a race.
    launchd likewise checks the owner of every plist it reads (the bootstrap job, the startup jobs' view plists).
    """
    entities = sh(['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-owners', 'on', '-nobrowse',
                   '-mountpoint', str(mount), '-plist', str(raw)], timeout=120, check=True, capture_output=True).stdout
    attached = plistlib.loads(entities)['system-entities']
    whole = min((e['dev-entry'] for e in attached), key=lambda d: (len(d), d))
    try:
        if not any(e.get('mount-point') == str(mount.resolve()) for e in attached):
            raise SystemExit('seed ownership: wrong mounted volume')
        if plists:
            jobs = [mount / name for name in plists]
            directories = [mount / name for name in directories]
            for job in jobs:
                if not stat.S_ISREG(job.lstat().st_mode) or not job.parent.resolve().is_relative_to(mount.resolve()):
                    raise SystemExit(f'seed launchd job: unsafe path {job.relative_to(mount)}')
            if sh(['sudo', '-n', 'chown', '-h', '0:0', *map(str, [*jobs, *directories])], timeout=60).returncode:
                raise SystemExit('Noninteractive sudo is required to install the root:wheel launchd jobs on the copied seed')
            for job in jobs:
                st = job.lstat()
                if not stat.S_ISREG(st.st_mode) or (st.st_uid, st.st_gid, stat.S_IMODE(st.st_mode)) != (0, 0, 0o644):
                    raise SystemExit(f'seed launchd job must be root:wheel with mode 0644: {job.relative_to(mount)}')
            for directory in directories:
                st = directory.lstat()
                if not stat.S_ISDIR(st.st_mode) or st.st_uid != 0 or st.st_mode & 0o022:
                    raise SystemExit('desktop seed bootstrap directory must be owned by root and writable only by root')
        if camera:
            paths = [mount / 'Library/SystemExtensions',
                     *(mount / p for p in ('Applications/PianoCamera.app', 'Applications/PianoCameraCapture.app')
                       if (mount / p).exists())]
            # /Applications can also be newly created on a sparse Data seed.
            sh(['sudo', '-n', 'chown', '0:0', str(mount / 'Applications')], timeout=60, check=True)
            sh(['sudo', '-n', 'chown', '-R', '0:0', *map(str, paths)], timeout=60, check=True)
            sh(['sudo', '-n', 'xattr', '-cr', *map(str, paths)], timeout=60, check=True)
            if (mount / 'Applications/PianoCamera.app').is_dir():
                sh(['sudo', '-n', '/usr/bin/chflags', '-h', 'hidden', str(mount / 'Applications/PianoCamera.app')],
                   timeout=60, check=True)
            for root in paths:
                for path in (root, *root.rglob('*')):
                    st = path.lstat()
                    if path.is_symlink() or (st.st_uid, st.st_gid) != (0, 0):
                        raise SystemExit('camera seed ownership did not persist as root:wheel')
            check_camera_seed_directories(mount, paths[1:])
    finally:
        sh(['hdiutil', 'detach', whole], timeout=120, check=True, stdout=subprocess.DEVNULL)


SEED_BOOTSTRAP = 'Library/LaunchDaemons/com.unixnu.piano-userland-bootstrap.plist'


def seed_boot_job(mount, legacy, command, settime, *, desktop, record):
    legacy_job = mount / legacy
    job = mount / SEED_BOOTSTRAP
    if job.parent.resolve() != mount.resolve() / 'Library/LaunchDaemons' or legacy_job.is_symlink():
        raise SystemExit('seed boot job: unsafe LaunchDaemons path')
    if legacy_job.is_file() or not desktop:
        return add_boot_command(legacy_job, command, settime)
    if job.exists() or job.is_symlink():
        if job.is_symlink() or not job.is_file():
            raise SystemExit('desktop seed bootstrap: expected a regular LaunchDaemon plist')
        previous = plistlib.loads(job.read_bytes())
        if previous.get('Label') != job.stem:
            raise SystemExit('desktop seed bootstrap: existing LaunchDaemon has a different label')
    directories = []
    for directory in (job.parent.parent, job.parent):
        if not directory.exists():
            directory.mkdir()
            directory.chmod(0o755)
            directories.append(directory.relative_to(mount).as_posix())
    data = plistlib.dumps({'Label': job.stem, 'ProgramArguments': ['/bin/sh', '-c', command], 'RunAtLoad': True})
    with job.open('wb') as handle:
        handle.write(data)
        os.fchmod(handle.fileno(), 0o644)
    sh(['xattr', '-c', str(job)], timeout=60, check=False)
    record['bootstrap_ownership'] = SEED_BOOTSTRAP
    record['bootstrap_directories'] = directories
    return command, True


def add_boot_command(job, command, settime):
    """The seed's boot job, rewritten in place (same file, so the same owner): COMMAND right after settime.sh, once; the commands
    already there (stage-soft-metal.py --boot-run, --log-errors loops, which never end) stay, after it. Returns (script, changed)."""
    if not job.is_file():
        raise SystemExit(f'{job}: the seed has no boot job; a new plist would not be root\'s and launchd would refuse it')
    record = plistlib.loads(job.read_bytes())
    argv = record.get('ProgramArguments', [])
    if len(argv) != 3 or argv[:2] != ['/bin/sh', '-c'] or settime not in argv[2]:
        raise SystemExit(f'{job}: not the expected boot job ({argv}); check it by hand')
    if command in argv[2]:
        return argv[2], False
    script = argv[2].replace(settime, f'{settime}; {command}', 1)
    record['ProgramArguments'] = ['/bin/sh', '-c', script]
    job.write_bytes(plistlib.dumps(record, fmt=plistlib.FMT_XML))
    sh(['xattr', '-c', str(job)], timeout=60, check=False)
    return script, True


def sparsify_zero_ranges(raw):
    """Deallocate only ranges read back as entirely zero, before DBRDISK1 scans them.

    F_PUNCHHOLE's layout is the Darwin SDK's fpunchhole_t. File contents and
    logical size stay unchanged. This operates on our detached temporary raw
    image, never on the input seed or an attached device.
    """
    freed = 0
    with raw.open('r+b', buffering=0) as stream:
        for start, end in soft_metal().packed_ramdisk.data_ranges(stream, raw.stat().st_size):
            for offset in range(start, end, 8 << 20):
                stream.seek(offset)
                data = stream.read(min(8 << 20, end - offset))
                if data and not (offset % 4096 or len(data) % 4096) and data.count(0) == len(data):
                    fcntl.fcntl(stream.fileno(), 99, struct.pack('=IIqq', 0, 0, offset, len(data)))
                    freed += len(data)
        os.fsync(stream.fileno())
    return freed


def zero_seed_free_space(mount):
    """The existing compact-seed zero-fill method, inside our copied seed mount."""
    folder = next((mount / p for p in ('private/var/tmp', 'private/tmp')
                   if (mount / p).is_dir() and os.access(mount / p, os.W_OK)), None)
    if folder is None:
        raise SystemExit('seed compaction: no writable temporary directory in the copied volume')
    fill = folder / '.piano-userland-zero-fill'
    written = 0
    try:
        with fill.open('xb', buffering=0) as stream:
            zero = bytes(8 << 20)
            try:
                while True:
                    written += stream.write(zero)
            except OSError as error:
                if error.errno != errno.ENOSPC:
                    raise
            os.fsync(stream.fileno())
    finally:
        fill.unlink(missing_ok=True)
    sh(['sync'], timeout=60, check=True)
    return written


@contextlib.contextmanager
def mounted_seed(seed, out, result):
    """SEED's Data volume, mounted read-write from a sparse raw copy under OUT; packed again to OUT/scratch-data.img afterwards
    (RESULT gets packed_ramdisk.pack's metadata). stage-soft-metal.py's unpack/pack steps, in its order; the attach and mount are
    hdiutil's in one step (no diskutil: this Mac's diskutil mount hangs some days, hdiutil does not). Non-sudo like the old
    `diskutil mount`, so the volume ignores ownership the same way: the copies are stored as uid/gid 99 with their modes (inferred
    from the mount running as this uid either way; the staging's checks below would catch a mount of the wrong volume: the seed's
    boot job would be missing)."""
    ssm = soft_metal()
    logical, extents = ssm.packed_ramdisk.regions(seed.read_bytes())
    compact = os.environ.get('PIANO_USERLAND_COMPACT') == '1'
    raw_parent = D / 'out' if compact else out
    raw_parent.mkdir(parents=True, exist_ok=True)
    if compact and shutil.disk_usage(raw_parent).free < logical + (1 << 30):
        raise SystemExit('seed compaction: worktree out/ needs the logical seed size plus 1 GiB free')
    # The mount point remains under OUT (hdiutil's approved local mount path).
    # The potentially large zero-filled raw file belongs to this worktree's out/.
    with tempfile.TemporaryDirectory(prefix='seed-', dir=str(out)) as scratch, \
            tempfile.TemporaryDirectory(prefix='userland-raw-', dir=str(raw_parent)) as raw_scratch:
        raw = Path(raw_scratch) / 'seed.raw'
        with raw.open('wb') as handle:   # sparse: only the extents are written
            handle.truncate(logical)
            for offset, data in extents:
                handle.seek(offset)
                handle.write(data)
        mount = Path(scratch) / 'mnt'
        mount.mkdir()
        entities = sh(['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nobrowse', '-mountpoint', str(mount),
                       '-plist', str(raw)], timeout=300, check=True, capture_output=True).stdout
        attached = plistlib.loads(entities)['system-entities']
        disks = [e['dev-entry'] for e in attached]
        whole = min(disks, key=lambda d: (len(d), d)).removeprefix('/dev/')   # the image's disk, before its synthesized container
        detached = False
        # hdiutil reports the mount point through its realpath (/private/... for a /tmp/... request; confirmed on the host
        # 2026-11-14), so compare the resolved form of MOUNT:
        mount_real = str(mount.resolve())
        try:
            volume = next((e['dev-entry'].removeprefix('/dev/') for e in attached if e.get('mount-point') == mount_real), None)
            if volume is None:   # attached but nothing mounted here: refuse before any write
                raise SystemExit(f'{raw.name}: hdiutil attached the seed but mounted no volume at {mount}; refusing to stage')
            try:
                yield mount, volume
                if compact:
                    result['zero_filled_bytes'] = zero_seed_free_space(mount)
            finally:
                sh(['hdiutil', 'detach', '/dev/' + whole], timeout=120, check=True, stdout=subprocess.DEVNULL)
                detached = True
        finally:
            if not detached:   # the refusal above, or a detach that failed: force the image off so nothing is left attached
                sh(['hdiutil', 'detach', '-force', '/dev/' + whole], timeout=120, check=False, stdout=subprocess.DEVNULL)
        plists = [*filter(None, [result.get('bootstrap_ownership')]), *result.get('startup_plists', ())]
        if result.get('camera_ownership') or plists:
            seed_ownership(raw, mount, camera=result.get('camera_ownership'), plists=plists,
                           directories=result.get('bootstrap_directories', ()))
        if compact:
            result['zero_sparsified_bytes'] = sparsify_zero_ranges(raw)
        packed = out / 'scratch-data.img.new'
        packed.unlink(missing_ok=True)
        result.update(ssm.packed_ramdisk.pack(raw, packed))
        os.replace(packed, out / 'scratch-data.img')


def rekey_release_module(trust_bytes, need):
    """A full (40-module) cache whose first module is a Piano release module that an earlier set re-keyed (r5u9r-b, v3nam: the
    module's identity is a uuid5 of the previous one, so trust_bundle cannot reproduce it). Merge NEED into that module only:
    modules 1..39 stay byte for byte, no hash is dropped, the hashes stay sorted, and the identity is a pure function of the old
    identity and the added hashes (the same input gives the same bytes)."""
    count, = struct.unpack_from('<I', trust_bytes)
    offsets = list(struct.unpack_from(f'<{count}I', trust_bytes, 4))
    ends = offsets[1:] + [len(trust_bytes)]
    modules = [trust_bytes[o:e] for o, e in zip(offsets, ends)]
    first = modules[0]
    version, ident, n = struct.unpack_from('<I16sI', first)
    if version != 2 or len(first) != 24 + 24 * n:
        raise SystemExit('ESP trust cache: the first module is not a version 2 Piano module')
    entries = [first[i:i + 24] for i in range(24, len(first), 24)]
    if any(e[20:] != bytes([2, 0, 0, 0]) for e in entries) or [e[:20] for e in entries] != sorted(e[:20] for e in entries):
        raise SystemExit('ESP trust cache: the first module is not a sorted SHA-256 (hash type 2, flags 0) Piano release module')
    hashes = sorted({e[:20] for e in entries} | set(need))
    identifier = uuid.uuid5(uuid.UUID(bytes=ident), 'unixnu-piano-userland-trust:' + ''.join(h.hex() for h in sorted(need)))
    own = struct.pack('<I16sI', 2, identifier.bytes, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes)
    modules[0] = own
    offsets, cursor = [], 4 + 4 * len(modules)
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def add_trust(trust_bytes, cdhashes, rekey_release=False):
    """Add missing hashes in a Piano module, merging the release module at the 40-module limit. rekey_release (--trust-rekey-release):
    the full cache's first module is a re-keyed Piano release module (see rekey_release_module) instead of the one trust_bundle makes."""
    ssm = soft_metal()
    count, = struct.unpack_from('<I', trust_bytes)
    if count > 40:
        raise SystemExit('ESP trust cache exceeds 40 modules')
    have = common.trust_hashes(trust_bytes)
    need = sorted({bytes.fromhex(h) for h in cdhashes} - have)
    if not need:
        return trust_bytes, []
    additions = need
    if count == 40:
        # kext12 has 39 pinned input modules and our deterministic release module first.
        # Reproduce the entire input before merging into that module. Never edit a
        # vendor module or discard an old hash needed to run a rollback.
        offsets = struct.unpack_from('<40I', trust_bytes, 4)
        start, end = offsets[:2]
        base = struct.pack('<40I', 39, *(o - (end - start + 4) for o in offsets[1:])) + trust_bytes[end:]
        release = [trust_bytes[i:i + 20] for i in range(start + 24, end, 24)]
        if ssm.trust_bundle(release, base) != trust_bytes:
            if rekey_release:
                return rekey_release_module(trust_bytes, need), [h.hex() for h in need]
            raise SystemExit('ESP is full and the first module is not the reproducible Piano release module '
                             '(a module re-keyed by an earlier set: --trust-rekey-release merges into it)')
        trust_bytes = base
        additions = release + need
    return ssm.trust_bundle(additions, trust_bytes), [h.hex() for h in need]


def files_record(built):
    merged_readers = merged_reader_destinations({f['dest']: data for f, data in built})
    return [{'unit': f['unit'], 'dest': f['dest'], 'kind': f['kind'], 'label': f.get('label', '-'), 'on': f['on'],
             'owner': f['owner'], 'mode': f['mode'], 'build': f['build'], 'from': f.get('record_from') or rel(f['path']),
             'sha256': f['sha256'],
             'cdhash': f['cdhash'],
             **({'slice_cdhashes': f['slice_cdhashes']} if f.get('slice_cdhashes') else {}),
             **({'untrusted_cdhashes': f['untrusted_cdhashes']} if f.get('untrusted_cdhashes') else {}),
             **({'carried': True, 'carried_cdhash': f['carried_cdhash'], 'from': 'carry:' + f['staged']} if f['build'] == 'carry' else {}),
             **({'carried': True, 'replaced_sha256': f['replaced_sha256'], 'from': 'carry-file:' + f['path'].name}
                if f['build'] == 'carry-file' else {}),
             **({'resealed': True} if f.get('resealed') else {}),
             **({'merged_bootargs': True} if f['dest'] in merged_readers else {})} for f, _ in built]


def store_notes(identity, input_identity, seed):
    """What this seed means for the tablet's Data store (docs/data-store.md), as lines."""
    installed, source = common.installed_seed()
    lines = [f'seed identity {identity[:16]} (input {input_identity[:16]}): a new seed, as every restage makes.']
    if installed and common.same_seed(identity, installed):
        lines.append(f'it is the installed seed ({source}).')
    else:
        lines += [f'the installed seed is {(installed or "unknown")[:16]} ({source}). An ESP or RAM image with this seed:',
                  '  - store of the installed seed, not flattened: kept untouched, Data VOLATILE (these files installed every boot, '
                  'gone at the next); build-esp.py --replace-data would start the store over from this seed (the owner\'s Data '
                  'changes dropped)',
                  '  - flattened (self-contained) store: resumed, the seed NOT read: none of these files reach Data; use the live '
                  'update (docs/userland.md section 7)',
                  '  - blank store, data-store-replace, sheng-data-reset: a new store from this seed: everything installed at its '
                  'first boot and kept']
    if seed['pages'] != common.INSTALLED_STORE_PAGES:
        lines.append(f'note: {seed["pages"]} pages, not the installed store\'s {common.INSTALLED_STORE_PAGES}: build-esp.py and '
                     'build-ram-images.py refuse data-persist=2 for it (docs/data-store.md section 8)')
    return lines


# ---- the modes ---------------------------------------------------------------------------------------------------------------

def stage_seed(a, plan):
    if a.carry or a.carry_unit or a.drop or a.carry_file or a.carry_dest or a.keep_loose_agents:
        raise SystemExit('--carry, --carry-unit, --carry-file, --carry-dest, --keep-loose-agents and --drop are for a live update (--live): '
                         'a seed starts from its own staging')
    seed_in, trust_in, out = a.seed.resolve(), a.trust.resolve(), a.out.resolve()
    if (out / 'scratch-data.img') in (seed_in,) or (out / 'kernel.macho.trustcache') in (trust_in,):
        raise SystemExit(f'--out {rel(out)} would overwrite the input seed or trust cache: stage into another directory')
    for path in (seed_in, trust_in):
        if not path.is_file():
            raise SystemExit(f'{rel(path)}: no such file')
    out.mkdir(parents=True, exist_ok=True)
    bake = plan.get('camera_bake')
    if bake and sh(['sudo', '-n', 'true'], timeout=10, capture_output=True).returncode:
        raise SystemExit('camera approval bake requires noninteractive sudo for ownership on the copied seed')
    built = build_all(plan, out.parent / 'build')
    desktop_hashes = seal_desktop(plan, built)
    tree = staging_tree(plan, built)
    command = boot_wifi_profile(tree, boot_command(plan))
    addon_mode, addon_name = gpu_addon_request()
    seed_info_in = common.seed_info(seed_in)
    trust_bytes = trust_in.read_bytes()
    trusted_cdhashes = sorted({f['cdhash'] for f, _ in built if f['cdhash']} |
                              {h for f, _ in built for h in f.get('slice_cdhashes', {}).values()})
    charge_default = any(u['name'] == 'piano-power-settings' and not u['planned'] for u in plan['units'])
    stamp = sha(json.dumps({'format': FORMAT, 'seed': seed_info_in['file_sha256'], 'trust': sha(trust_bytes), 'boot': command,
                            **plan.get('runtime_record', {}),
                            **({'retired_history_jobs': history_seed.JOBS} if plan['desktop'] else {}),
                            **({'seed_charge_limit': SEED_CHARGE_LIMIT} if charge_default else {}),
                            'compact_free_space': os.environ.get('PIANO_USERLAND_COMPACT') == '1',
                            'camera_approval': bake['record'] if bake else None,
                            **({'camera_directory_mode': '0755'} if bake else {}),
                            'trusted_cdhashes': trusted_cdhashes,
                            **({'gpu_addon': [addon_mode, addon_name]} if addon_mode else {}),
                            'staging': plan['staging'], 'tree': {k: [sha(v), m] for k, (v, m) in sorted(tree.items())}},
                           sort_keys=True).encode())
    record_path, seed_out, trust_out = out / 'userland.json', out / 'scratch-data.img', out / 'kernel.macho.trustcache'
    try:
        record = json.loads(record_path.read_text())
    except (OSError, ValueError):
        record = {}
    if not a.force and (out / 'stamp').is_file() and (out / 'stamp').read_text().strip() == stamp and seed_out.is_file() and \
            trust_out.is_file() and common.sha(seed_out) == record.get('outputs', {}).get('seed', {}).get('file_sha256') and \
            common.sha(trust_out) == record.get('outputs', {}).get('trust', {}).get('sha256'):
        check_desktop_trust(desktop_hashes, trust_out)
        if plan.get('desktop'):
            sync_tree(out / 'staging', tree)
        identity = record['outputs']['seed']['identity_sha256']
        print(f'{rel(seed_out)}: up to date (stamp {stamp[:16]}): seed identity {identity[:16]} unchanged; '
              f'{rel(trust_out)} unchanged')
        return record

    trust_new, added = add_trust(trust_bytes, trusted_cdhashes, getattr(a, 'trust_rekey_release', False))
    check_desktop_trust(desktop_hashes, trust_new)
    camera_files = [f for f, _ in built if f['unit'] == 'piano-camera-apps']
    if camera_files:
        have = common.trust_hashes(trust_new)
        for f in camera_files:
            cdhash = f['verified_cdhash']
            if cdhash and (bytes.fromhex(cdhash) in have) != f['trust']:
                raise SystemExit(f'{f["dest"]}: camera CDHash has unexpected trust-cache membership')

    ssm = soft_metal()
    packed, staging = {}, plan['staging'].lstrip('/')
    (out / 'stamp').unlink(missing_ok=True)   # a run cut short below leaves no stamp: the next one restages
    with mounted_seed(seed_in, out, packed) as (mount, volume):
        script, changed = seed_boot_job(mount, ssm.BOOT_JOB, command, ssm.SETTIME,
                                        desktop=plan.get('desktop'), record=packed)
        written, removed = sync_tree(mount / staging, tree)
        if desktop_hashes:
            verify_bundles(directory_entries((mount / staging).resolve(), sha(tree['manifest.tsv'][0])),
                           required=plan.get('desktop', False), trusted={h.hex() for h in common.trust_hashes(trust_new)})
        if camera_files:
            for f in camera_files:
                if common.sha(mount / staging / f['staged']) != f['sha256']:
                    raise SystemExit(f'{f["dest"]}: staged camera bytes differ')
            print('Camera app seals, staged bytes and trust-cache policy verified')
        if charge_default:
            seed_charge_limit(mount)
        early_files = seed_early_files(mount, staging, built)
        if any(f.get('unit') == 'piano-fastrpc-tools' and f.get('on') for f, _ in built):
            dsp_dir = mount / 'usr/local/lib/piano-dsp'
            dsp_dir.mkdir(parents=True, exist_ok=True)
            os.chmod(dsp_dir.parent, 0o755)
            os.chmod(dsp_dir, 0o775)
        # A new install's launchd overrides, before launchd reads them. The lists are the staged ones, so the stamp has them.
        staged = {f['dest']: data for f, data in built}
        if job_seed.HELPER in staged:
            for path in job_seed.seed(mount, staged[job_seed.DISABLED].decode(), staged[job_seed.RESTORED].decode()):
                print(f'{path}: the job list applied')
        packed['startup_plists'] = [f['dest'].lstrip('/') for f, _ in built if view_job(f['dest'])]
        addon = seed_gpu_addon(mount, addon_mode, addon_name, trust_new, built) if addon_mode else None
        camera_files = seed_camera_apps(mount, staging, built) if bake else []
        if bake:
            plan['camera_bake_module'].seed(mount, bake)
            packed['camera_ownership'] = True
        listing = sh(['ls', '-lnR', str(mount / staging)], timeout=60, capture_output=True, text=True).stdout
        listing = listing.replace(str(mount), '')
        print(f'{volume}: /{staging}: {len(written)} written, {len(removed)} removed{": " + " ".join(removed) if removed else ""}\n'
              f'{listing.strip()}')
        print(f'seed files ready before launchd: {len(early_files)}')
        if addon:
            print(f'seed GPU addon ({addon["mode"]}): {addon["dest"]}, {len(addon["files"])} files; boot with '
                  f'{addon["boot_arg"]}' + ('' if addon['gpu_bundles_copy_kept'] else f'; {GPU_BUNDLES}/{addon_name}.bundle removed'))
        print(f'the boot job {"now runs" if changed else "already ran"}: {script}')
    tmp = trust_out.with_name(trust_out.name + '.new')
    tmp.write_bytes(trust_new)
    os.replace(tmp, trust_out)
    print(f'{rel(trust_out)}: ' + (f'+ {len(added)} CDHash(es) {" ".join(added)}' if added else 'the input\'s CDHashes already '
                                     'cover every Mach-O: unchanged'))
    seed_info_out = common.seed_info(seed_out)
    if plan.get('desktop'):
        sync_tree(out / 'staging', tree)
    record = {
        'format': FORMAT, 'stamp': stamp, 'manifest': rel(plan['path']), 'staging': plan['staging'], 'boot_command': command,
        **plan.get('runtime_record', {}),
        'inputs': {'seed': {'path': rel(seed_in), **{k: seed_info_in[k] for k in ('file_sha256', 'identity_sha256', 'logical_bytes')}},
                   'trust': {'path': rel(trust_in), 'sha256': sha(trust_bytes)}},
        'files': files_record(built),
        **({'desktop_bundle_cdhashes': desktop_hashes, 'desktop_manifest_sha256': sha(tree['manifest.tsv'][0])}
           if plan.get('desktop') else {}),
        **({'seed_bootstrap': packed['bootstrap_ownership']} if packed.get('bootstrap_ownership') else {}),
        'seed_early_files': early_files,
        **({'seed_gpu_addon': addon} if addon else {}),
        'seed_camera_files': camera_files,
        **({'npu_runtime': plan['npu_runtime']} if plan.get('npu_runtime') else {}),
        'camera_approval': bake['record'] if bake else None,
        'compaction': {key: packed[key] for key in ('zero_filled_bytes', 'zero_sparsified_bytes') if key in packed},
        'planned': [u['name'] for u in plan['units'] if u['planned']],
        'outputs': {'seed': {'path': rel(seed_out), **{k: seed_info_out[k] for k in ('file_sha256', 'identity_sha256',
                                                                                     'logical_bytes', 'bytes')}},
                    'trust': {'path': rel(trust_out), 'sha256': common.sha(trust_out), 'added_cdhashes': added}},
    }
    record_path.write_text(json.dumps(record, indent=1) + '\n')
    (out / 'stamp').write_text(stamp + '\n')
    print(f'{rel(seed_out)}: {seed_info_out["bytes"]} bytes packed, logical {seed_info_out["logical_bytes"]}, identity '
          f'{seed_info_out["identity_sha256"][:16]} (input {seed_info_in["identity_sha256"][:16]})')
    print('\n'.join(store_notes(seed_info_out['identity_sha256'], seed_info_in['identity_sha256'], seed_info_out)))
    print(f'{rel(record_path)}: the record; then e.g. PIANO_SEED={rel(seed_out)} PIANO_TRUST={rel(trust_out)} '
          'tooling/k27/build-native-image.sh, or build-esp.py --seed/--trust with them')
    return record


def deterministic_tar(tree, prefix):
    """TREE as a tar archive: sorted, owner root:wheel, time 0, the modes of TREE, directories 0755."""
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode='w', format=tarfile.USTAR_FORMAT) as tar:
        dirs = sorted({'/'.join(k.split('/')[:i]) for k in tree for i in range(1, k.count('/') + 1)})
        for name in ['', *dirs]:
            info = tarfile.TarInfo(f'{prefix}/{name}'.rstrip('/'))
            info.type, info.mode, info.mtime, info.uname, info.gname = tarfile.DIRTYPE, 0o755, 0, 'root', 'wheel'
            tar.addfile(info)
        for name, (data, mode) in sorted(tree.items()):
            info = tarfile.TarInfo(f'{prefix}/{name}')
            info.size, info.mode, info.mtime, info.uname, info.gname = len(data), mode, 0, 'root', 'wheel'
            tar.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


APPLY_HEADER = r'''#!/bin/sh
# piano-userland apply-update.sh (written by tooling/userland/stage.py --live; docs/userland.md section 7): on the tablet, as root,
# with userland-update.tar next to it. Checks the archive, swaps it in as {staging} (the one before stays as .prev)
# and runs its install.sh --live detached, so a restart of the shell it came through does not stop it.
#   sh apply-update.sh [ARCHIVE]        then: cat /private/var/db/piano-userland/live.log
set -eu
umask 077
A=${{1:-$(dirname "$0")/userland-update.tar}}
[ "$(id -u)" = 0 ] || {{ echo "apply-update.sh: run as root" >&2; exit 1; }}
S=${{PIANO_USERLAND_ROOT:-}}{staging}
STATE=${{PIANO_USERLAND_ROOT:-}}/private/var/db/piano-userland
mkdir -p "$(dirname "$S")" "$STATE"
work=$(mktemp -d "$(dirname "$S")/.piano-update.XXXXXXXX")
trap 'exit 1' HUP INT TERM
'''

APPLY_VERIFY = r'''
cp "$A" "$work/update.tar"
[ "$(shasum -a 256 "$work/update.tar" | cut -d' ' -f1)" = {tar_sha} ] ||
    {{ echo "apply-update.sh: archive SHA-256 mismatch" >&2; exit 1; }}
mkdir "$work/new"
tar -xpf "$work/update.tar" -C "$work/new" --strip-components 1
chmod 0755 "$work/new"
(cd "$work/new" && shasum -a 256 -c -s SHA256SUMS) ||
    {{ echo "apply-update.sh: the unpacked archive is damaged" >&2; exit 1; }}
exec 9>> "$STATE/install.lock"
# Another install (the boot job's install.sh --boot, an earlier apply) may hold the lock: wait for it (PIANO_USERLAND_LOCK_WAIT
# seconds, 300 by default) and name what holds it; only after the wait stop, with nothing changed.
lock_holders() {{
    holders=$(exec 9>&-; /usr/sbin/lsof -t -- "$STATE/install.lock" 2>/dev/null | grep -vx "$$" | tr '\n' ',') || holders=
    holders=${{holders%,}}
    if [ -z "$holders" ]; then echo 'unknown (no process found with the lock file open)'; return 0; fi
    # Our own command substitution (a child of this shell) has the descriptor too: not a holder.
    ps -o pid=,ppid=,etime=,command= -p "$holders" 2>/dev/null | awk -v me="$$" '
        NF && $2 != me {{sub(/^ */, ""); $2 = ""; line = substr($0, 1, 160); printf "%s[%s]", (n++ ? "; " : ""), line}}
        END {{if (!n) printf "unknown (no other process found with the lock file open)"}}'
}}
lock_wait=${{PIANO_USERLAND_LOCK_WAIT:-300}}
lock_waited=0
until /usr/bin/lockf -s -t 0 9; do
    if [ "$lock_waited" -ge "$lock_wait" ]; then
        echo "apply-update.sh: the install lock is still held after $lock_waited s by $(lock_holders); nothing changed: run it again when that install has ended" >&2
        exit 1
    fi
    if [ $((lock_waited % 30)) = 0 ]; then
        echo "apply-update.sh: waiting for the install lock ($lock_waited of $lock_wait s), held by $(lock_holders)"
    fi
    /usr/bin/lockf -s -t 5 9 && break
    lock_waited=$((lock_waited + 5))
done
[ "$lock_waited" = 0 ] || echo "apply-update.sh: install lock taken after waiting about $lock_waited s"
for candidate in "$S" "$S.prev"; do
    if [ -L "$candidate" ] || {{ [ -e "$candidate" ] && [ ! -d "$candidate" ]; }}; then
        echo "apply-update.sh: invalid staging directory" >&2; exit 1
    fi
done
'''

APPLY = APPLY_HEADER + r'''
saved_stage=
saved_prev=
active=0
cleanup() {{
    if [ "$active" = 0 ]; then
        if [ -n "$saved_stage" ] && [ -d "$saved_stage" ] && [ ! -e "$S" ]; then mv "$saved_stage" "$S" || return; fi
        if [ -n "$saved_prev" ] && [ -d "$saved_prev" ] && [ ! -e "$S.prev" ]; then mv "$saved_prev" "$S.prev" || return; fi
    fi
    rm -rf "$work"
}}
trap cleanup 0
''' + APPLY_VERIFY + r'''
PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" PIANO_USERLAND_STAGE="$work/new" \
    sh "$work/new/install.sh" --check-retirements
exec 3> "$STATE/live.log"
if [ -d "$S" ]; then
    (cd "$S" && shasum -a 256 -c -s SHA256SUMS) ||
        {{ echo "apply-update.sh: the stage in place is damaged: $S" >&2; exit 1; }}
fi
if [ -d "$S" ] && cmp -s "$work/new/SHA256SUMS" "$S/SHA256SUMS"; then
    rm -f "$S/manifest.packs.tsv"      # a full update brings its own driver, which its kernel trusts
    active=1
else
    # The new stage names the one it replaces: a rollback compares its archive with this. No active stage: an apply was cut
    # between its two renames, and .prev is the one that ran.
    replaced=$S
    [ -d "$S" ] || replaced=$S.prev
    if [ -f "$replaced/SHA256SUMS" ]; then
        shasum -a 256 "$replaced/SHA256SUMS" | cut -d' ' -f1 > "$work/new/previous-stage"
        chmod 0644 "$work/new/previous-stage"
    fi
    if [ -d "$S" ]; then
        if [ -d "$S.prev" ]; then
            saved_prev=$work/previous
            mv "$S.prev" "$saved_prev"
        fi
        saved_stage=$S.prev
        mv "$S" "$saved_stage"
    fi
    mv "$work/new" "$S"
    active=1
fi
# Ensure the application DSP skeleton directory exists with root:admin 0775 when piano-fastrpc-tools is active.
if awk -F '\t' '!/^#/ && $1 == "piano-fastrpc-tools" && $3 == "1" {{found=1}} END {{exit !found}}' "$S/manifest.tsv"; then
    dsp_root=${{PIANO_USERLAND_ROOT:-}}
    if [ ! -L "$dsp_root/usr" ] && [ ! -L "$dsp_root/usr/local" ] && [ ! -L "$dsp_root/usr/local/lib" ] &&
       [ ! -L "$dsp_root/usr/local/lib/piano-dsp" ]; then
        if [ "${{PIANO_USERLAND_NOCHOWN:-0}}" = 1 ]; then
            install -d -m 0755 "$dsp_root/usr" "$dsp_root/usr/local" "$dsp_root/usr/local/lib"
            install -d -m 0775 "$dsp_root/usr/local/lib/piano-dsp"
            chmod 0775 "$dsp_root/usr/local/lib/piano-dsp"
        else
            install -d -o root -g wheel -m 0755 "$dsp_root/usr" "$dsp_root/usr/local" "$dsp_root/usr/local/lib"
            install -d -o root -g admin -m 0775 "$dsp_root/usr/local/lib/piano-dsp"
            chown root:admin "$dsp_root/usr/local/lib/piano-dsp"
            chmod 0775 "$dsp_root/usr/local/lib/piano-dsp"
        fi
    fi
fi
# piano-update restarts the tablet once more when this stage needs a start. The default can be HyperOS or Ubuntu with nothing pending
# (firmware/selector/bootflag.h): that start would then leave macOS in the middle of its update. It is macOS's, once; the default stays.
case $(sysctl -n machdep.piano_bootflag 2>/dev/null) in
    164|228|232) sysctl -w machdep.piano_bootflag=2 >/dev/null 2>&1 || : ;;
esac
# The detached installer inherits the locked descriptor, including across HUP and parent exit.
# Do not invoke /usr/bin/nohup: on macOS 27.3.1 _vprocmgr_detach_from_console fails with ESRCH inside launchd jobs.
trap '' HUP
PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" sh "$S/install.sh" --live \
    >&3 2>&1 < /dev/null &
echo "apply-update.sh: install.sh --live runs (pid $!): $STATE/live.log"
'''


ROLLBACK_INSTALLER = r'''
source_installer="$(cd "$(dirname "$0")" && pwd -P)/install-rollback.sh"
[ -f "$source_installer" ] && [ ! -L "$source_installer" ] &&
    cp "$source_installer" "$work/install-rollback.sh" &&
    [ "$(shasum -a 256 "$work/install-rollback.sh" | cut -d' ' -f1)" = {installer_sha} ] ||
    {{ echo "apply-update.sh: rollback installer checksum mismatch" >&2; exit 1; }}
installer=$work/install-rollback.sh
'''

ROLLBACK_APPLY = r'''
cp "$work/new/SHA256SUMS" "$work/target-sums"
# The archive restores one stage and belongs to one update. The stage it would replace has to be that update, and the one that update
# replaced has to be the archived one. Only a known difference stops: a stage without a record of what it replaced (an older apply,
# a first install, a rollback before this one) is restored from the archive, which is complete.
stage_id() {{ if [ -f "$1/SHA256SUMS" ]; then shasum -a 256 "$1/SHA256SUMS" | cut -d' ' -f1; fi; }}
stale() {{
    echo "apply-update.sh: stale rollback: $1; nothing changed" >&2
    exit 1
}}
target=$(shasum -a 256 "$work/target-sums" | cut -d' ' -f1)
selection={selection}
active=$(stage_id "$S")
replaced=
if [ -n "$active" ]; then
    if [ -f "$S/previous-stage" ]; then replaced=$(cat "$S/previous-stage"); fi
elif [ ! -e "$S" ]; then
    replaced=$(stage_id "$S.prev")
fi
if [ "$active" != "$target" ]; then
    if [ -n "$active" ] && [ -n "$selection" ] && [ "$active" != "$selection" ]; then
        stale "the tablet runs stage $active, this archive takes back $selection"
    fi
    if [ -n "$replaced" ] && [ "$replaced" != "$target" ]; then
        stale "the stage before this one was $replaced, this archive holds $target"
    fi
    [ -n "$replaced" ] || echo "apply-update.sh: no record of the stage before this one; restoring the archived $target"
fi
# The restored stage keeps its own record of what it replaced.
if [ "$(stage_id "$S.prev")" = "$target" ] && [ -f "$S.prev/previous-stage" ]; then
    cp "$S.prev/previous-stage" "$work/new/previous-stage"
fi
PIANO_USERLAND_LOCK_HELD="$STATE/install.lock" PIANO_USERLAND_STAGE="$work/new" \
    sh "$installer" --check-retirements
if [ -d "$S" ] && ! (cd "$S" && shasum -a 256 -c -s SHA256SUMS); then
    echo "apply-update.sh: the stage being taken back is damaged; the archived one does not need it"
fi

# A separate shell makes stage publication retryable after an interrupted
# rename. The directory locations record which renames already completed.
cat > "$work/publish.sh" <<'PUBLISH'
set -eu
S=$1
work=$2
if [ -d "$S" ] && cmp -s "$work/target-sums" "$S/SHA256SUMS"; then
    exit 0
fi
if [ -d "$S" ]; then
    if [ -d "$S.prev" ]; then mv "$S.prev" "$work/previous"; fi
    mv "$S" "$S.prev"
fi
mv "$work/new" "$S"
PUBLISH

# The coordinator keeps the install lock and the verified target across
# worker death. Drain any inherited worker descriptors before replaying.
retry_interrupted() {{
    while :; do
        status=0
        (
            exec 8>> "$work/attempt.lock"
            /usr/bin/lockf -s 8 || exit 1
            exec "$@"
        ) || status=$?
        [ "$status" -gt 128 ] || return "$status"
        echo "apply-update.sh: worker interrupted ($status), resuming under the install lock"
        sleep 1
    done
}}

publish() {{
    if retry_interrupted sh "$work/publish.sh" "$S" "$work"; then return 0; fi
    # Restore the previous directory layout if a rename actually failed.
    if [ ! -e "$S" ] && [ -d "$S.prev" ]; then
        mv "$S.prev" "$S" || {{ trap - 0; return 1; }}
    fi
    if [ ! -e "$S.prev" ] && [ -d "$work/previous" ]; then
        mv "$work/previous" "$S.prev" || {{ trap - 0; return 1; }}
    fi
    return 1
}}

# files_differ STAGE: how many of STAGE's rows are not in place with the manifest's bytes (link: target string).
files_differ() {{
    n=0
    while IFS=$(printf '\t') read -r unit kind on mode owner group want staged dest label; do
        case "$unit" in ''|'#'*) continue ;; esac
        case "$kind" in
            file|daemon|agent) if [ -f "${{PIANO_USERLAND_ROOT:-}}$dest" ] && [ ! -L "${{PIANO_USERLAND_ROOT:-}}$dest" ]; then
                      have=$(shasum -a 256 "${{PIANO_USERLAND_ROOT:-}}$dest" | cut -d' ' -f1)
                  else have=none; fi ;;
            link) if [ -L "${{PIANO_USERLAND_ROOT:-}}$dest" ]; then
                      have=$(printf '%s' "$(readlink "${{PIANO_USERLAND_ROOT:-}}$dest")" | shasum -a 256 | cut -d' ' -f1)
                  else have=none; fi ;;
            *) continue ;;
        esac
        [ "$have" = "$want" ] || n=$((n + 1))
    done < "$1/manifest.tsv"
    echo "$n"
}}

# An explicit subshell runs the cleanup trap when the background worker ends.
# Invariant: the stage ends equal to the files in place, both new or both old. The current stage stays active until the archived
# files are in place: a boot before that completes the current layout again. The handoff line (its prefix is what the wrappers wait
# for) says how the live install ended.
supervise() (
    trap 'rm -rf "$work"' 0
    export PIANO_USERLAND_LOCK_HELD="$STATE/install.lock"
    live=ok
    published=1
    target=$(shasum -a 256 "$work/target-sums" | cut -c1-8)
    if ! retry_interrupted env PIANO_USERLAND_STAGE="$work/new" sh "$installer" --live; then
        echo "apply-update.sh: install.sh --live reported failures; once more"
        if retry_interrupted env PIANO_USERLAND_STAGE="$work/new" sh "$installer" --live; then live='ok on the second run'; else live=failed; fi
    fi
    if [ "$live" = failed ] && [ "$(files_differ "$work/new")" != 0 ]; then published=0; else publish || published=0; fi
    if [ "$published" = 0 ]; then
        echo "apply-update.sh: the stage stays $(shasum -a 256 "$S/SHA256SUMS" | cut -c1-8): its files go back in place"
        retry_interrupted env PIANO_USERLAND_STAGE="$S" sh "$installer" --live || live=failed
        target=$(shasum -a 256 "$S/SHA256SUMS" | cut -c1-8)
        live="$live, not published"
    fi
    differ=$(files_differ "$S") || differ=unknown
    if [ "$differ" = 0 ]; then
        echo "apply-update.sh: startup handoff complete (live: $live; files and stage both $target; see $STATE/live.log)"
    else
        echo "apply-update.sh: startup handoff complete (live: $live; stage $target, $differ files differ from it; see $STATE/live.log)"
    fi
    case "$published:$live:$differ" in 1:ok*:0) ;; *) exit 1 ;; esac
)

exec 3> "$STATE/live.log"
trap '' HUP
trap - 0 INT TERM
supervise >&3 2>&1 < /dev/null &
worker=$!
echo "apply-update.sh: startup handoff runs (pid $worker): $STATE/live.log"
wait "$worker"
'''


def rollback_apply(staging, tar_sha, installer_sha, selection=''):
    """The apply script of a rollback archive: the archived stage, installed by the newer install-rollback.sh beside it. SELECTION is
    the SHA-256 of the SHA256SUMS of the stage this archive takes back (the update it was made for)."""
    template = APPLY_HEADER + 'trap \'rm -rf "$work"\' 0\n' + APPLY_VERIFY + ROLLBACK_INSTALLER + ROLLBACK_APPLY
    return template.format(staging=shlex.quote(staging), tar_sha=tar_sha, installer_sha=installer_sha, selection=selection)


def stage_live(a, plan):
    """The live update's bundle (docs/userland.md section 7): the same staging tree, as a deterministic tar and its apply script,
    and the trust check against the trust cache the running kernel has (the installed ESP's)."""
    if plan.get('camera_bake'):
        raise SystemExit('Camera approval baking is seed-only; it cannot modify the installed system through --live')
    if gpu_addon_request()[0]:
        raise SystemExit('PIANO_GPU_ADDON is seed-only (a RAM test of the /System/Library/Extensions view); not in a live layer')
    out = a.live.resolve()
    out.mkdir(parents=True, exist_ok=True)
    built = build_all(plan, out.parent / 'build')
    carried, carry_report = carry_units(a, plan, built)
    carried_dests = {f['dest'].casefold() for f, _ in carried}
    built = [(f, data) for f, data in built if f['dest'].casefold() not in carried_dests] + carried
    reseal = any(f['dest'].startswith(MONITOR_APP + '/') for f, _ in carried)
    desktop_hashes = seal_desktop(plan, built, reseal=reseal)
    if reseal:
        final = {f['dest']: f for f, _ in built}
        for row in carry_report['files']:
            f = final[row['dest']]
            row.update(sha256=f['sha256'], cdhash=f['cdhash'] or f['carried_cdhash'])
        for row in carry_report.get('replaced_files', ()):
            f = final[row['dest']]
            row.update(sha256=f['sha256'], cdhash=f['cdhash'])
    tree = staging_tree(plan, built)
    archive = deterministic_tar(tree, 'userland')
    archive_sha = sha(archive)
    apply = APPLY.format(staging=shlex.quote(plan['staging']), tar_sha=archive_sha)
    installed = a.installed_trust or common.installed_trust()
    installed_bytes = installed.read_bytes() if installed else None
    report = {'format': FORMAT, 'manifest': rel(plan['path']), 'staging': plan['staging'], 'archive_sha256': archive_sha,
              'files': files_record(built), 'installed_trust': rel(installed) if installed else None,
              'installed_trust_sha256': sha(installed_bytes) if installed_bytes is not None else None,
              **plan.get('runtime_record', {}),
              **({'carry': carry_report} if carry_report else {}),
              **({'npu_runtime': plan['npu_runtime']} if plan.get('npu_runtime') else {})}
    trust_new = None
    # (file, CDHash) per trusted thin Mach-O and per slice of a trusted fat one: every hash the bundle must carry
    machos = [(f, h) for f, _ in built
              for h in ([f['cdhash']] if f['cdhash'] else []) + sorted(f.get('slice_cdhashes', {}).values())]
    if not installed:
        print('the installed trust cache is unknown (--installed-trust, or PIANO_INSTALLED_SEED=<the ESP record>.json): which '
              'Mach-Os the running kernel trusts cannot be told; ' + ', '.join(dict.fromkeys(f['dest'] for f, _ in machos)))
    else:
        have = common.trust_hashes(installed_bytes)
        new = [fh for fh in machos if bytes.fromhex(fh[1]) not in have]
        for f, h in machos:
            print(f'  {f["dest"]}: CDHash {h[:16]} ' + ('in the installed trust cache: live' if (f, h) not in new else
                                                        'NOT in the installed trust cache'))
        report['untrusted'] = list(dict.fromkeys(f['dest'] for f, _ in new))
        carried_untrusted = [f['dest'] for f, _ in carried if f['carried_cdhash'] and bytes.fromhex(f['carried_cdhash']) not in have]
        if carry_report:
            carry_report['untrusted_as_installed'] = carried_untrusted
        for dest in carried_untrusted:
            print(f'  {dest}: carried, CDHash not in the installed trust cache (as installed; not added)')
        if new:
            trust_new, added = add_trust(installed_bytes, [h for _, h in new], getattr(a, 'trust_rekey_release', False))
            report['trust'] = {'path': rel(out / 'kernel.macho.trustcache'), 'sha256': sha(trust_new), 'added_cdhashes': added}
            print(f'{rel(out / "kernel.macho.trustcache")}: the installed trust cache + {len(added)} CDHash(es). An ESP with it '
                  'and the INSTALLED seed (the store\'s base: the same identity, the store resumes) makes them trusted from its first '
                  'boot: tooling/persist/build-esp.py --profile daily --layer ' + rel(out) +
                  ' (the daily profile takes the pinned base; docs/data-store.md section 9, docs/userland.md section 7)')
    paired_trust = trust_new if trust_new is not None else installed_bytes
    check_desktop_trust(desktop_hashes, paired_trust)
    if plan.get('desktop'):
        report.update(desktop=True, desktop_bundle_cdhashes=desktop_hashes,
                      desktop_manifest_sha256=sha(tree['manifest.tsv'][0]))
    with tempfile.TemporaryDirectory(prefix='.live-', dir=out) as scratch:
        bundle = Path(scratch)
        (bundle / 'userland-update.tar').write_bytes(archive)
        if plan.get('desktop'):
            verify_archive(bundle / 'userland-update.tar', {cd.hex() for cd in common.trust_hashes(paired_trust)},
                           manifest_sha=report['desktop_manifest_sha256'])
        (bundle / 'apply-update.sh').write_text(apply)
        (bundle / 'apply-update.sh').chmod(0o755)
        (bundle / 'live.json').write_text(json.dumps(report, indent=1) + '\n')
        paths = ['userland-update.tar', 'apply-update.sh']
        if trust_new is not None:
            (bundle / 'kernel.macho.trustcache').write_bytes(trust_new)
            paths.append('kernel.macho.trustcache')
        # live.json is the receipt of the files beside it: it goes first and comes back last, so a run that is cut leaves none.
        (out / 'live.json').unlink(missing_ok=True)
        if trust_new is None:
            (out / 'kernel.macho.trustcache').unlink(missing_ok=True)
        sync_tree(out / 'staging', tree)
        for filename in (*paths, 'live.json'):
            (bundle / filename).replace(out / filename)
    print(f'{rel(out / "userland-update.tar")}: {len(archive)} bytes, sha256 {archive_sha[:16]}; {rel(out / "apply-update.sh")}')
    return report


# ---- the pair a kit returns a unit to ------------------------------------------------------------------------------------------
# W-259 (2026-12-27): --check rehearsed on a copy of the persistent directory without its image records, so the install itself was the
# first to compare them. It stopped with the tablet already in its bootloader, over a rollback record that described the same image and
# differed only in the folder it had been built in. check_rollback compares the real files before anything is switched.
BUILD_TRACES = frozenset(('path', 'base_path', 'source', 'fsck', 'written'))   # where and when a record was made, not what it describes
IMAGE_FACTS = ('image', 'sha256', 'files', 'trust', 'images', 'signed', 'rollback')


def record_facts(value):
    """An image record without its build traces."""
    if isinstance(value, dict):
        return {k: record_facts(v) for k, v in value.items() if k not in BUILD_TRACES}
    return [record_facts(v) for v in value] if isinstance(value, list) else value


def record_differences(first, second):
    """The keys in which two image records disagree. A key only one of them has is an annotation, unless it is one of IMAGE_FACTS."""
    first, second = record_facts(first), record_facts(second)
    if not any(k in first and k in second for k in ('sha256', 'images')):
        return ['no image digest to compare']
    return sorted(k for k in first.keys() | second.keys()
                  if first.get(k) != second.get(k) and (k in IMAGE_FACTS or (k in first and k in second)))


def archived_stage(live):
    """(SHA-256 of its SHA256SUMS, manifest rows, {staged path: bytes} of the Metal bundles) of LIVE/userland-update.tar."""
    with tarfile.open(live / 'userland-update.tar') as tar:
        def member(name):
            stream = tar.extractfile('userland/' + name)
            if stream is None:
                raise ValueError(f'{name}: not a regular file in the archive')
            return stream.read()
        sums = member('SHA256SUMS')
        rows = [line.split('\t') for line in member('manifest.tsv').decode().splitlines() if line and not line.startswith('#')]
        metal = [r for r in rows if r[1] == 'file' and r[8].startswith(f'{GPU_APP_LIBRARY}/{GPU_APP_DIR}/') and CARRY_DEST.fullmatch(r[8])]
        return sha(sums), rows, {r[7]: member(r[7]) for r in metal}


def pair_problems(name, esp, esp_sha, live):
    """What keeps the ESP image ESP and the userland release LIVE from running together, and the identity of LIVE's stage."""
    abi = common.by_path('gpu_abi', D / 'tooling/k27/check-gpu-abi-match.py')
    fat = common.fat32_read(esp, expected_sha=esp_sha)
    if fat['problems']:
        raise ValueError(f'{esp.name}: ' + ', '.join(fat['problems']))
    kernels = [n for n in fat['files'] if n.endswith('/kernel.macho') and n + '.trustcache' in fat['files']]
    if len(kernels) != 1:
        raise ValueError(f'{esp.name}: {len(kernels)} kernel collections with a trust cache, expected one')
    kernel, trust = fat['files'][kernels[0]], fat['files'][kernels[0] + '.trustcache']
    stage_id, rows, metal = archived_stage(live)
    problems = []
    missing = common.trust_hashes(live / 'kernel.macho.trustcache') - common.trust_hashes(trust)
    if missing:
        problems.append(f'{name}: {len(missing)} CDHash(es) of its userland are not in the trust cache of {esp.name}')
    with tempfile.TemporaryDirectory(prefix='pair-') as scratch:
        scratch = Path(scratch)
        kc, cache = scratch / 'kernel.macho', scratch / 'kernel.macho.trustcache'
        kc.write_bytes(kernel)
        cache.write_bytes(trust)
        bundle = scratch / (abi.PLUGIN_NAME.name_for(abi.kc_version(kc)[0]) + '.bundle')
        prefix = f'{GPU_APP_LIBRARY}/{GPU_APP_DIR}/{bundle.name}/'
        for row in rows:
            if row[7] in metal and row[8].startswith(prefix):
                path = bundle / row[8][len(prefix):]
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(metal[row[7]])
        try:
            if not bundle.is_dir():
                raise abi.Refused(f'the userland has no {bundle.name}, the Metal plugin the kernel collection names')
            abi.run(kc, bundle, quiet=True, trust_cache=cache)
        except (abi.Refused, abi.Unreadable) as error:
            problems.append(f'{name}: {str(error).replace(str(scratch) + "/", "")}')
    return problems, stage_id


def check_rollback(inst, unit, store, live_sums=None):
    """Whether the kit INST (inst-<release>) returns UNIT to the pair it runs now, before anything is switched. STORE is the unit's
    persistent directory (installed.json and the images and records kept there), LIVE_SUMS the SHA-256 of the live stage's SHA256SUMS
    when the caller has read it. Reads only. Returns (problems, stage the kit returns to)."""
    pins = json.loads((inst / 'pins.json').read_text())
    pad = pins['pads'][unit]
    persist, archive = inst / 'persist' / unit, inst / 'rollback-userland' / unit
    update = inst.parent / ('ul-' + inst.name.removeprefix('inst-')) / 'live'
    back, boot = pad['rollback'], pad['rollback_boot']
    problems = []
    records = {}
    for path in sorted(persist.glob('*.json')):
        records[path.name] = json.loads(path.read_text())
    forward = [r['image'] for r in records.values() if r.get('sha256') == pad['new'] and 'image' in r]
    if len(forward) != 1:
        raise ValueError(f'{inst.name}: {len(forward)} image records of the new ESP {pad["new"][:16]}, expected one')
    forward = forward[0]
    if boot['esp'] != back['image']:
        problems.append(f'the rollback boot_a belongs to {boot["esp"]}, the rollback ESP is {back["image"]}')
    if common.sha(persist / boot['boot_a']) != boot['sha256']:
        problems.append(f'{boot["boot_a"]}: not the pinned rollback boot_a')
    for name, digest in pad['userland_rollback'].items():
        if not (archive / name).is_file() or common.sha(archive / name) != digest:
            problems.append(f'userland rollback {name}: missing or not the pinned file')

    # What the unit runs now: the ledger's ESP. A logo ESP over the predecessor is listed under the predecessor's step; the new image
    # is what an install that was cut after its ESP write left.
    ledger = json.loads((store / 'installed.json').read_text())
    known = {back['sha256'], pad['new'], *(e['sha256'] for step, e in pad.get('live_esps', {}).items() if step != '15')}
    if ledger.get('sha256') not in known:
        problems.append(f'stale rollback: the unit runs {ledger.get("image")} {str(ledger.get("sha256"))[:16]}, this kit returns it to '
                        f'{back["image"]} {back["sha256"][:16]}')

    # The unit's own copies of the images and records this kit works with.
    images = {back['image']: back['sha256'], forward: pad['new'], boot['boot_a']: boot['sha256']}
    for name in [*images, *(n for n, r in records.items() if n.startswith('boot-') or r.get('image') in (back['image'], forward))]:
        kept = store / name
        if not kept.exists():
            continue
        if name in records:
            differ = record_differences(records[name], json.loads(kept.read_text()))
            if differ:
                problems.append(f'{name}: the kept record describes another image ({", ".join(differ)})')
        elif common.sha(kept) != images[name]:
            problems.append(f'{name}: the kept image has other bytes')

    found, previous = pair_problems('previous pair', persist / back['image'], back['sha256'], archive)
    problems += found
    found, selected = pair_problems('new pair', persist / forward, pad['new'], update)
    problems += found
    # A live stage that is the new one already: the userland half of this kit is in place.
    planned = [v for step, v in pins.get('live_predecessors', {}).items() if step != '15']
    if live_sums is None and planned and previous not in planned:
        problems.append(f'the kit was made for a unit on stage {planned[0][:16]}, its rollback archive holds {previous[:16]}')
    elif live_sums is not None and live_sums not in (previous, selected):
        problems.append(f'stale rollback: the unit runs stage {live_sums[:16]}, this kit replaces it by {selected[:16]} and returns it '
                        f'to {previous[:16]}')
    return problems, previous


def show_plan(plan):
    if record := plan.get('runtime_record'):
        print(f'board runtime profile {record["runtime_profile"]}')
    print(f'{rel(plan["path"])}: staging {plan["staging"]}')
    for u in plan['units']:
        state = 'planned' if u['planned'] else ('on' if u['on'] else 'off')
        print(f'{u["name"]} [{state}]: {u["about"]}')
        for f in u['files']:
            how = {'copy': f'copy of {f["sources"][0] if f["sources"] else "?"}',
                   'cc': f'cc {f["arch"]} {" ".join(f["sources"])}' + (f' -framework {" ".join(f["frameworks"])}' if f['frameworks']
                                                                       else ''),
                   'script': f'{" ".join(f["command"])} -> {f["output"]}'}[f['build']]
            print(f'  {f["dest"]}  {f["owner"]} {f["mode"]}  {f["kind"]}  {how}')
            if environment := f.get('environment'):
                print('    launchd environment: ' + ', '.join(sorted(environment)))
        for dest, target in u.get('links', []):
            print(f'  {dest}  root:wheel 0755  link  -> {target}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    manifests = p.add_mutually_exclusive_group()
    manifests.add_argument('--manifest', type=Path)
    manifests.add_argument('--board-runtime', metavar='OS_PROFILE', help='stage the runtime settings for this OS from board.toml')
    p.add_argument('--seed', type=Path, default=D / 'out/turnip-a830/stage/scratch-data.img')
    p.add_argument('--trust', type=Path, default=D / 'out/turnip-a830/stage/kernel.macho.trustcache')
    p.add_argument('--out', type=Path, default=D / 'out/userland/stage')
    p.add_argument('--on', action='append', default=[], metavar='UNIT', help='this unit\'s job on in this build')
    p.add_argument('--off', action='append', default=[], metavar='UNIT', help='this unit\'s job off (Disabled) in this build')
    p.add_argument('--force', action='store_true', help='restage even when the stamp says the outputs are up to date')
    p.add_argument('--live', type=Path, metavar='DIR', help='write a live update\'s bundle to DIR instead of a seed')
    p.add_argument('--installed-trust', type=Path, help='the trust cache of the installed ESP (default: from its record)')
    p.add_argument('--verify-desktop-archive', type=Path, metavar='TAR',
                   help='verify a desktop userland archive against the trust cache given by --trust')
    p.add_argument('--check-rollback', type=Path, metavar='INST',
                   help='whether this kit (its inst-<release> directory) returns --unit to the pair it runs now; changes nothing')
    p.add_argument('--unit', help='with --check-rollback: the unit\'s name in the kit\'s pins.json')
    p.add_argument('--store', type=Path, help='with --check-rollback: the unit\'s persistent directory (installed.json, images, records)')
    p.add_argument('--live-sums', metavar='SHA256', help='with --check-rollback: SHA-256 of the live stage\'s SHA256SUMS')
    p.add_argument('--same-record', nargs=2, type=Path, metavar='RECORD', help='whether two image records describe the same image')
    p.add_argument('--desktop-apps', action='store_true',
                   help='stage the desktop app and its login and power helpers')
    p.add_argument('--plan', action='store_true', help='check the manifest and print it; build nothing')
    p.add_argument('--gpu-bundle', action='append', default=[], type=Path, metavar='BUNDLE',
                   help='a Metal plugin bundle as one more unit (/Library/GPUBundles/<name>.bundle), its Mach-Os trusted')
    p.add_argument('--hal-bundle', action='append', default=[], type=Path, metavar='DRIVER',
                   help='a Core Audio HAL plug-in as one more unit (/Library/Audio/Plug-Ins/HAL/<name>.driver), its Mach-Os trusted')
    p.add_argument('--carry', type=Path, metavar='STAGING',
                   help='live: a copy of the installed staging directory; the addon units are carried from it byte for byte')
    p.add_argument('--carry-unit', action='append', default=[], metavar='UNIT', help='live: carry this installed unit too')
    p.add_argument('--carry-file', action='append', default=[], metavar='DEST=FILE',
                   help='live, with --carry: replace the carried row of DEST by FILE (its CDHash to the trust cache)')
    p.add_argument('--drop', action='append', default=[], metavar='UNIT', help='live: let install.sh remove this installed unit')
    p.add_argument('--carry-dest', action='append', default=[], metavar='DEST',
                   help='live, with --carry: carry the installed row of DEST byte for byte (its unit as installed, even a dropped one); '
                        'refused when the plan also installs DEST')
    p.add_argument('--keep-loose-agents', action='store_true',
                   help='live, with --carry: the coexistence layout. The installed loose /Library/LaunchAgents copies of the bundled Piano '
                        'Monitor agents are carried byte for byte (on as installed) and the bundled copies stay off (same bytes)')
    p.add_argument('--trust-rekey-release', action='store_true',
                   help='the installed trust cache is full and its first module is a Piano release module re-keyed by an earlier set '
                        '(r5u9r-b, v3nam): merge the new CDHashes into that module only (modules 1..39 byte for byte, deterministic identity)')
    p.add_argument('--no-carry', action='store_true', help='live: build without the manifest\'s addons (they get pruned)')
    p.add_argument('--npu-runtime', nargs='?', const='default', default=None, metavar='DIR',
                   help='stage the device\'s own CDSP files for PianoFastrpc under /private/var/piano/npu-dsp from DIR, the Ubuntu '
                        'port\'s firmware/npu (source.json checks every file). Unset, the first of the clone next to this '
                        'checkout or under PIANO_GPU_FW is used; alone, that default place is required')
    p.add_argument('--no-npu-runtime', action='store_true',
                   help='leave the NPU DSP runtime out, also when the Ubuntu port\'s firmware/npu is on this Mac (PIANO_NPU_RUNTIME=off)')
    p.add_argument('--recognizeme-dir', type=Path, metavar='DIR',
                   help='also stage a local RecognizeMe-piano build kept outside this repository: RecognizeMe.app, RecognizeMe.prefPane '
                        'and ryo.RecognizeMe.agent.plist in DIR (default: PIANO_RECOGNIZEME_DIR; without either, nothing is added)')
    p.add_argument('--exclude', action='append', default=[], metavar='UNIT', help='leave this manifest unit out of the build')
    a = p.parse_args()
    if os.geteuid() == 0 and os.environ.get('SUDO_UID', '0') != '0':
        import pwd

        uid = int(os.environ['SUDO_UID'])
        caller = pwd.getpwuid(uid)
        os.initgroups(caller.pw_name, caller.pw_gid)
        os.setgid(caller.pw_gid)
        os.setuid(uid)
        os.environ['HOME'] = caller.pw_dir
    if a.verify_desktop_archive:
        try:
            hashes = verify_archive(a.verify_desktop_archive, {h.hex() for h in common.trust_hashes(a.trust)})
        except (ValueError, OSError, subprocess.SubprocessError, tarfile.TarError) as exc:
            raise SystemExit(str(exc)) from None
        for dest, architectures in hashes.items():
            print(f'{dest}: sealed and trusted ({architectures})')
        return
    if a.same_record:
        differ = record_differences(*(json.loads(path.read_text()) for path in a.same_record))
        if differ:
            raise SystemExit(f'{a.same_record[1]}: describes another image than {a.same_record[0]} ({", ".join(differ)})')
        return
    if a.check_rollback:
        if not a.unit or not a.store:
            p.error('--check-rollback needs --unit and --store')
        try:
            problems, previous = check_rollback(a.check_rollback.resolve(), a.unit, a.store, a.live_sums)
        except (OSError, ValueError, KeyError, tarfile.TarError) as exc:
            raise SystemExit(f'ROLLBACK-PAIR {a.unit}: cannot compare ({type(exc).__name__}: {exc})') from None
        if problems:
            raise SystemExit(f'ROLLBACK-PAIR {a.unit}: REFUSED, nothing changed\n  ' + '\n  '.join(problems))
        print(f'ROLLBACK-PAIR {a.unit}: PASS, returns to stage {previous[:16]}' + ('' if a.live_sums else ' (live stage not given)'))
        return
    manifest, environment = a.manifest or D / 'configs/userland.toml', {}
    if a.board_runtime is not None:
        manifest, environment = load_board_runtime(D / 'board.toml', a.board_runtime)
    plan = load_manifest(manifest, a.on, a.off)
    asked = {**{n: 'exclude' for n in a.exclude}, **{n: 'on' for n in a.on}, **{n: 'off' for n in a.off}}
    asked.update((n, 'drop') for n in a.drop if n in plan['addons'])
    carried = {}
    if a.live and a.carry and (a.carry / 'manifest.tsv').is_file():
        carried = staged_choices((a.carry / 'manifest.tsv').read_bytes())   # the staging itself is verified by carry_units
    unknown = [n for n in a.exclude if n not in {u['name'] for u in plan['units']}]
    if unknown:
        raise SystemExit(f'--exclude {" ".join(unknown)}: no such manifest unit')
    apply_choices(plan, asked, carried)
    a.exclude.extend(n for n, choice in asked.items() if choice == 'exclude' and n not in a.exclude)
    if a.desktop_apps:
        plan['desktop'] = True
        a.exclude.extend(u['name'] for u in plan['units']
                         if u['name'] not in DESKTOP_UNITS | {'piano-power-settings', 'piano-battery-history'})
    if plan['desktop']:
        selected = {u['name']: u for u in plan['units'] if not u['planned'] and u['name'] not in a.exclude}
        missing = DESKTOP_UNITS - selected.keys()
        if missing:
            raise SystemExit('Desktop userland requires ' + ', '.join(sorted(missing)))
        if not selected['piano-first-login']['on']:
            raise SystemExit('Desktop userland requires piano-first-login enabled')
    plan['units'] = [u for u in plan['units'] if u['name'] not in a.exclude]
    if a.board_runtime is not None:
        plan['runtime_record'] = {'runtime_profile': a.board_runtime}
        set_job_environment(plan, environment)
    plan = add_npu_runtime(add_camera_package(
        add_hal_bundles(add_gpu_bundles(plan, a.gpu_bundle), a.hal_bundle)), npu_runtime_root(a))
    plan = add_recognizeme(plan, recognizeme_dir(a))
    if a.plan:
        show_plan(plan)
    elif a.live:
        stage_live(a, plan)
    else:
        stage_seed(a, plan)


if __name__ == '__main__':
    main()
