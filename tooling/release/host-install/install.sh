#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host preflight launcher, dependency pre-downloader, and USB cache importer
# for Xiaomi Pad 8 Pro (piano) macOS Maintenance Linux.
# Checks fastboot, installer.img + SHA-256, Fastboot connection, board/unlock state,
# and active Slot A before RAM-booting installer.img (`fastboot boot`), then
# automatically imports ./cache/ into Maintenance Linux over USB if present.

set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
IMAGE="$SCRIPT_DIR/installer.img"
CACHE_DIR=""
SERIAL="${ANDROID_SERIAL:-}"
USB_PORT="${PIANO_USB_SERIAL_PORT:-}"
FIX_SLOT_A=0
SKIP_SHA256=0
PREFETCH=0
PREFETCH_APPLE=0
PREFETCH_ONLY=0
NO_PREFETCH=0
NO_USB_CACHE=0
LOG_ONLY=0

# Which release this folder has, for the photo or the copy of this window: "v1.3.12 build a1b2c3d", the build as on the tablet's screen.
release_label() {
  manifest="${CACHE_DIR:-$(dirname -- "$IMAGE")/cache}/prebuilt-manifest.json"
  version=$(sed -n '/^ *"version": *"[0-9A-Za-z.-]*"/{s/^[^:]*: *"\([^"]*\)".*/v\1/p;q;}' "$manifest" 2>/dev/null)
  build=$(dd if="$IMAGE" bs=4096 count=1 2>/dev/null | LC_ALL=C tr '\000' '\n' |
          LC_ALL=C sed -n '/piano\.initrd_sha256=[0-9a-f]\{7\}/{s/.*piano\.initrd_sha256=\(.\{7\}\).*/build \1/p;q;}')
  printf '%s' "$version${version:+${build:+ }}$build"
}

# The last line of every failure.
print_release() {
  label=$(release_label)
  [ -z "$label" ] || printf '       版本 Version: %s\n' "$label" >&2
}

print_banner() {
  label=$(release_label)
  printf '%s\n' '================================================================'
  printf '%s\n' "  Xiaomi Pad 8 Pro (piano) · macOS Installer Launcher${label:+ · $label}"
  printf '%s\n' '  © lenzhang · © yzddmr6'
  printf '%s\n' '================================================================'
}

usage() {
  print_banner
  cat <<'EOF'
用法: ./install.sh [选项]

选项:
  -s, --serial SERIAL   指定目标 Fastboot 设备序列号（也支持环境变量 ANDROID_SERIAL）
      --image PATH      指定 installer.img 路径（默认：脚本同目录下的 installer.img）
      --cache-dir DIR   指定本地安装依赖缓存目录（默认：installer.img 同目录下的 cache/）
      --prefetch        启动前在电脑上预下载并 SHA-256 校验全部 GitHub 依赖包、UEFI 模块及内核缓存到 cache/
      --prefetch-apple  在电脑上预下载全部安装文件（含约 13.5 GB Apple macOS 系统镜像与解密密钥到 cache/apple/）
      --no-prefetch     不在电脑上预取启动固件文件（约 8 MB）和 Apple 的内核文件（约 31 MiB），缺少的由平板联网获取
      --prefetch-only   仅在电脑上完成预下载与 SHA-256 校验（无需连接平板），可用于提前准备离线包或 U 盘
      --no-usb-cache    跳过 fastboot boot 后通过 USB 自动向平板导入 cache/ 缓存
      --usb-port PORT   指定维护环境 USB 串口路径（默认按序列号自动识别）
      --log             只取日志：安装程序正在平板上运行时，通过 USB 把它的日志存到本脚本旁边（不含序列号、网络名称和密码）
      --fix-slot-a      当活动槽位为 B 时强制执行 fastboot --set-active=a（仅限独立单系统 macOS，或确认 HyperOS 已移至 A 槽）
      --skip-sha256     跳过 PREBUILT-SHA256SUMS 中的 installer.img SHA-256 校验
  -h, --help            显示此帮助信息并退出

说明:
  本脚本仅在本地调用 fastboot 执行启动前检查，并以 `fastboot boot` 方式从内存启动
  installer.img（不会直接刷写任何分区）。若同目录存在预下载的 cache/ 目录（如整包 zip），
  启动后会自动通过 USB 将安装依赖包导入平板内存并校验 SHA-256，平板端免配代理即可安装。
  不打印、不上传、不保存任何凭据或私钥。
EOF
}

die() {
  printf '[错误] %s\n' "$1" >&2
  shift
  for line in "$@"; do
    printf '       %s\n' "$line" >&2
  done
  print_release
  exit 1
}

to_lower() {
  printf '%s' "$1" | tr 'A-Z' 'a-z'
}

find_python3() {
  if command -v python3 >/dev/null 2>&1; then
    command -v python3
  elif [ -x /usr/bin/python3 ]; then
    printf '%s\n' '/usr/bin/python3'
  else
    printf '%s' ''
  fi
}

# A computer without fastboot gets Google's own platform-tools beside this script (W-528); their licence lets nobody else hand them out.
fetch_fastboot() {
  case "$(uname -s 2>/dev/null)/$(uname -m 2>/dev/null)" in
    Darwin/*) pt_kind=darwin ;;
    Linux/x86_64) pt_kind=linux ;;
    *) return 1 ;;
  esac
  pt_url="https://dl.google.com/android/repository/platform-tools-latest-$pt_kind.zip"
  pt_work="$SCRIPT_DIR/platform-tools.part"
  printf '      这台电脑没有 fastboot，正在从 Google 官方下载（约 8 到 16 MB）...\n'
  printf '      No fastboot on this computer: fetching the platform-tools from Google, 8 to 16 MB.\n'
  rm -rf "$pt_work"
  mkdir "$pt_work" 2>/dev/null || return 1
  if command -v curl >/dev/null 2>&1; then
    curl -fL --retry 2 --connect-timeout 20 --progress-bar -o "$pt_work/pt.zip" "$pt_url"
  elif command -v wget >/dev/null 2>&1; then
    wget -q -T 20 -t 3 -O "$pt_work/pt.zip" "$pt_url"
  else
    false
  fi || { rm -rf "$pt_work"; return 1; }
  if command -v unzip >/dev/null 2>&1; then
    unzip -q "$pt_work/pt.zip" -d "$pt_work" </dev/null
  else
    pt_python=$(find_python3)
    [ -n "$pt_python" ] && "$pt_python" -I -m zipfile -e "$pt_work/pt.zip" "$pt_work"
  fi || { rm -rf "$pt_work"; return 1; }
  chmod 755 "$pt_work/platform-tools/fastboot" 2>/dev/null &&
    "$pt_work/platform-tools/fastboot" --version >/dev/null 2>&1 || { rm -rf "$pt_work"; return 1; }
  if [ -e "$SCRIPT_DIR/platform-tools" ]; then
    FASTBOOT="$pt_work/platform-tools/fastboot"          # a folder without a working fastboot is the user's: it stays
  else
    mv "$pt_work/platform-tools" "$SCRIPT_DIR/platform-tools" && rm -rf "$pt_work" || return 1
    FASTBOOT="$SCRIPT_DIR/platform-tools/fastboot"
  fi
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    -s|--serial)
      [ "$#" -ge 2 ] && [ -n "$2" ] || die "选项 $1 需要一个序列号参数。"
      SERIAL="$2"
      shift 2
      ;;
    --serial=*)
      SERIAL="${1#--serial=}"
      [ -n "$SERIAL" ] || die "选项 --serial 不能为空。"
      shift
      ;;
    --image)
      [ "$#" -ge 2 ] && [ -n "$2" ] || die "选项 --image 需要一个文件路径参数。"
      IMAGE="$2"
      shift 2
      ;;
    --image=*)
      IMAGE="${1#--image=}"
      [ -n "$IMAGE" ] || die "选项 --image 不能为空。"
      shift
      ;;
    --cache-dir)
      [ "$#" -ge 2 ] && [ -n "$2" ] || die "选项 --cache-dir 需要一个目录路径参数。"
      CACHE_DIR="$2"
      shift 2
      ;;
    --cache-dir=*)
      CACHE_DIR="${1#--cache-dir=}"
      [ -n "$CACHE_DIR" ] || die "选项 --cache-dir 不能为空。"
      shift
      ;;
    --usb-port)
      [ "$#" -ge 2 ] && [ -n "$2" ] || die "选项 --usb-port 需要一个串口路径参数。"
      USB_PORT="$2"
      shift 2
      ;;
    --usb-port=*)
      USB_PORT="${1#--usb-port=}"
      [ -n "$USB_PORT" ] || die "选项 --usb-port 不能为空。"
      shift
      ;;
    --prefetch)
      PREFETCH=1
      shift
      ;;
    --no-prefetch)
      NO_PREFETCH=1
      shift
      ;;
    --prefetch-apple)
      PREFETCH=1
      PREFETCH_APPLE=1
      shift
      ;;
    --prefetch-only)
      PREFETCH=1
      PREFETCH_ONLY=1
      shift
      ;;
    --no-usb-cache)
      NO_USB_CACHE=1
      shift
      ;;
    --log)
      LOG_ONLY=1
      shift
      ;;
    --fix-slot-a)
      FIX_SLOT_A=1
      shift
      ;;
    --skip-sha256)
      SKIP_SHA256=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      printf '[错误] 未知参数：%s\n' "$1" >&2
      printf '使用 --help 查看用法。\n' >&2
      exit 2
      ;;
  esac
done

print_banner

check_installer_image() {
  [ -f "$IMAGE" ] || die "未找到启动镜像：$IMAGE" \
                         "installer.img was not found. Nothing was written to the tablet: unpack the whole download and start this script from its folder." \
                         "请确认 installer.img 与本脚本在同一目录，或通过 --image PATH 指定。"

  IMG_DIR=$(CDPATH= cd -- "$(dirname -- "$IMAGE")" && pwd)
  IMG_NAME=$(basename -- "$IMAGE")
  IMAGE="$IMG_DIR/$IMG_NAME"
  [ -n "$CACHE_DIR" ] || CACHE_DIR="$IMG_DIR/cache"
  SUMS_FILE="$IMG_DIR/PREBUILT-SHA256SUMS"
  [ -f "$SUMS_FILE" ] || [ ! -f "$CACHE_DIR/PREBUILT-SHA256SUMS" ] || SUMS_FILE="$CACHE_DIR/PREBUILT-SHA256SUMS"

  if [ "$SKIP_SHA256" -eq 1 ]; then
    printf '      已按 --skip-sha256 跳过 SHA-256 校验。\n'
  elif [ -f "$SUMS_FILE" ]; then
    EXPECTED_HASH=$(awk -v target="installer.img" '
      {
        line = $0
        sub(/\r$/, "", line)
        if (length(line) >= 67) {
          h = substr(line, 1, 64)
          sep = substr(line, 65, 2)
          f = substr(line, 67)
          if (h ~ /^[0-9A-Fa-f]+$/ && (sep == "  " || sep == " *") && f == target) {
            print tolower(h)
            found = 1
            exit
          }
        }
      }
      END { if (!found) exit 1 }
    ' "$SUMS_FILE") || EXPECTED_HASH=""

    [ -n "$EXPECTED_HASH" ] || die "在 $SUMS_FILE 中未找到 installer.img 的校验记录。" \
                                   "The checksum list has no line for installer.img. Nothing was written to the tablet: download the complete release again." \
                                   "请重新下载完整的发布包，或仅在确认镜像可信时使用 --skip-sha256。"

    if command -v shasum >/dev/null 2>&1; then
      ACTUAL_HASH=$(shasum -a 256 "$IMAGE" | awk '{print tolower($1)}')
    elif command -v sha256sum >/dev/null 2>&1; then
      ACTUAL_HASH=$(sha256sum "$IMAGE" | awk '{print tolower($1)}')
    else
      die "未找到 shasum 或 sha256sum 工具，无法校验 installer.img。" \
          "No shasum or sha256sum to check installer.img with. Nothing was written to the tablet: install coreutils and run this again." \
          "请安装 coreutils/perl-Digest-SHA，或仅在确认镜像可信时使用 --skip-sha256。"
    fi

    if [ "$ACTUAL_HASH" != "$EXPECTED_HASH" ]; then
      die "installer.img SHA-256 校验失败！" \
          "installer.img does not match its SHA-256. Nothing was written to the tablet: the download is incomplete or damaged, download it again." \
          "期望值：$EXPECTED_HASH" \
          "实际值：$ACTUAL_HASH" \
          "镜像可能下载不完整或已损坏，请重新下载发布包中的 installer.img 后重试。"
    fi
    printf '      SHA-256 校验通过：%s\n' "$ACTUAL_HASH"
  else
    printf '      提示：未在镜像旁找到 PREBUILT-SHA256SUMS，跳过 SHA-256 校验。\n'
  fi
}

run_host_prefetch() {
  PY_BIN=$(find_python3)
  [ -n "$PY_BIN" ] || die "执行 --prefetch 需要 Python 3（python3）。" \
                          "macOS: xcode-select --install 或 brew install python" \
                          "Linux: sudo apt install python3"
  printf '\n[预下载] 正在电脑上预下载并校验安装依赖至：%s\n' "$CACHE_DIR"
  PIANO_HOST_IMAGE="$IMAGE" \
  PIANO_HOST_CACHE="$CACHE_DIR" \
  PIANO_HOST_APPLE_FULL="$PREFETCH_APPLE" \
  "$PY_BIN" - <<'PY' || die "预下载安装依赖未完成，请检查电脑网络或代理设置后重试（支持断点续传）。"
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import lzma
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib

IMAGE = Path(os.environ['PIANO_HOST_IMAGE'])
CACHE = Path(os.environ['PIANO_HOST_CACHE'])
APPLE_FULL = os.environ.get('PIANO_HOST_APPLE_FULL') == '1'
RELEASE_BASE_OVERRIDE = os.environ.get('PIANO_HOST_RELEASE_BASE', '').strip()
APPLE_MIRROR = os.environ.get('PIANO_HOST_APPLE_MIRROR', '').strip()

PAGE = 4096
READ_CHUNK = 256 << 10
RANGE_CHUNK = 32 << 20
GITHUB_PREFIXES = ('https://github.com/', 'https://raw.githubusercontent.com/')
GITHUB_MIRRORS = ('https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net')
COMMIT_MIRRORS = ('https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net')
ARCHIVE_NAMES = (
    'piano-prebuilt-kernel.tar.zst',
    'piano-prebuilt-kexts.tar.zst',
    'piano-prebuilt-setup.tar.zst',
    'piano-prebuilt-userland.tar.zst',
)
UPDATE_APPLE = ('KernelCache', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache')
FULL_APPLE = ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS',
              'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache', 'KernelCache')


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def parse_sums(text):
    out = {}
    for line in text.splitlines():
        m = re.fullmatch(r'([0-9a-fA-F]{64}) [ *](\S+)', line.strip())
        if m:
            out[m.group(2)] = m.group(1).lower()
    return out


def cpio_files(data):
    files, at = {}, 0
    while at + 110 <= len(data) and data[at:at + 6] == b'070701':
        fields = [int(data[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
        mode, fsize, nsize = fields[1], fields[6], fields[11]
        name = data[at + 110:at + 110 + nsize - 1].decode('utf-8', 'replace')
        start = (at + 110 + nsize + 3) & ~3
        if name == 'TRAILER!!!':
            break
        if (mode & 0o170000) == 0o100000:
            files[name] = data[start:start + fsize]
        at = (start + fsize + 3) & ~3
    return files


def read_embedded(image_path):
    raw = image_path.read_bytes()
    if len(raw) < PAGE or raw[:8] != b'ANDROID!' or struct.unpack_from('<I', raw, 40)[0] != 2:
        raise RuntimeError('installer.img 不是有效的 Android v2 启动镜像')
    ksize = struct.unpack_from('<I', raw, 8)[0]
    rsize = struct.unpack_from('<I', raw, 16)[0]
    roff = PAGE + (-(-ksize // PAGE) * PAGE)
    ramdisk = raw[roff:roff + rsize]
    embedded = cpio_files(lzma.decompress(ramdisk))
    release = json.loads(embedded['opt/piano/release.json'].decode('utf-8'))
    sums = parse_sums(embedded['opt/piano/prebuilt.sha256'].decode('utf-8'))
    pins = json.loads(embedded['opt/piano/src/tooling/repro/pins.json'].decode('utf-8')) \
        if 'opt/piano/src/tooling/repro/pins.json' in embedded else None
    feeds_text = embedded['opt/piano/src/feeds.toml'].decode('utf-8') \
        if 'opt/piano/src/feeds.toml' in embedded else ''
    return release, sums, pins, feeds_text


def mirror_urls(url):
    text = str(url)
    if not text.startswith(GITHUB_PREFIXES):
        return [text]
    pinned = re.fullmatch(r'https://raw[.]githubusercontent[.]com/([^/]+/[^/]+)/([0-9a-f]{40})/([^?]+)', text)
    at_commit = [f'{p}/gh/{pinned[1]}@{pinned[2]}/{pinned[3]}' for p in COMMIT_MIRRORS] if pinned else []
    return [text, *(f'{p.rstrip("/")}/{text}' for p in GITHUB_MIRRORS), *at_commit]


def has_env_proxy():
    return any(os.environ.get(k, '').strip() for k in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY'))


def download_checked(url, dest, expected_sha, expected_size=None):
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file():
        if (expected_size is None or dest.stat().st_size == expected_size) and sha256_file(dest) == expected_sha:
            return dest
        dest.unlink(missing_ok=True)
    part = dest.with_name(dest.name + '.part')
    if not re.match(r'^https?://', str(url)):
        src = Path(url)
        shutil.copyfile(src, part)
        if sha256_file(part) != expected_sha:
            part.unlink(missing_ok=True)
            raise RuntimeError(f'{dest.name}: SHA-256 校验失败')
        os.replace(part, dest)
        return dest
    last_err = None
    for idx, cand in enumerate(mirror_urls(url)):
        opener = (urllib.request.build_opener(urllib.request.ProxyHandler({}))
                  if (idx > 0 and has_env_proxy()) else urllib.request.build_opener())
        for attempt in range(1, 4):
            try:
                at = part.stat().st_size if part.is_file() else 0
                hdrs = {'User-Agent': 'piano-host-prefetch/1.2'}
                if at > 0:
                    hdrs['Range'] = f'bytes={at}-'
                with opener.open(urllib.request.Request(cand, headers=hdrs), timeout=45) as resp:
                    mode = 'ab' if (at > 0 and getattr(resp, 'status', 200) == 206) else 'wb'
                    with open(part, mode) as out:
                        while True:
                            blk = resp.read(READ_CHUNK)
                            if not blk:
                                break
                            out.write(blk)
                if (expected_size is not None and part.stat().st_size != expected_size) or sha256_file(part) != expected_sha:
                    part.unlink(missing_ok=True)
                    raise ValueError(f'{dest.name}: SHA-256 不匹配')
                os.replace(part, dest)
                return dest
            except (OSError, http.client.HTTPException, ValueError) as err:
                last_err = err
                if isinstance(err, urllib.error.HTTPError) and err.code == 416:
                    part.unlink(missing_ok=True)
                    continue
                if isinstance(err, urllib.error.HTTPError) and err.code == 404 and idx == 0:
                    raise
                if isinstance(err, ValueError):
                    break
                time.sleep(attempt)
    raise RuntimeError(f'{dest.name}: 下载失败 ({last_err})')


def read_uefi_rows(setup_zst, manifest_path=None):
    if manifest_path is not None and Path(manifest_path).is_file():
        try:
            manifest = json.loads(Path(manifest_path).read_text('utf-8'))
            if isinstance(manifest.get('remote_uefi'), list):
                return [(r['url'], r['sha256'], int(r['bytes'])) for r in manifest['remote_uefi']]
        except Exception:
            pass
    recipe = None
    has_img = False
    try:
        from compression import zstd as _py_zstd
    except ImportError:
        _py_zstd = None
    if _py_zstd is not None:
        import io as _io
        with tarfile.open(fileobj=_io.BytesIO(_py_zstd.decompress(Path(setup_zst).read_bytes())), mode='r:') as tar:
            for m in tar.getmembers():
                if not m.isfile():
                    continue
                if m.name == 'setup/uefi.img':
                    has_img = True
                elif m.name == 'setup/uefi.recipe.json':
                    recipe = json.loads(tar.extractfile(m).read().decode('utf-8'))
    else:
        zstd_bin = shutil.which('zstd', path=os.environ.get('PATH', '') + ':/opt/homebrew/bin:/usr/local/bin')
        if zstd_bin:
            proc = subprocess.Popen([zstd_bin, '-d', '-q', '-c', str(setup_zst)], stdout=subprocess.PIPE)
            try:
                with tarfile.open(fileobj=proc.stdout, mode='r|') as tar:
                    for m in tar:
                        if not m.isfile():
                            continue
                        if m.name == 'setup/uefi.img':
                            has_img = True
                        elif m.name == 'setup/uefi.recipe.json':
                            recipe = json.loads(tar.extractfile(m).read().decode('utf-8'))
            finally:
                proc.stdout.close()
                if proc.wait() != 0:
                    raise RuntimeError('解压 piano-prebuilt-setup.tar.zst 失败')
        else:
            tar_bin = '/usr/bin/tar' if Path('/usr/bin/tar').is_file() else (shutil.which('tar') or 'tar')
            names = {ln.strip() for ln in subprocess.check_output([tar_bin, '-tf', str(setup_zst)], text=True).splitlines()}
            if 'setup/uefi.img' in names:
                has_img = True
            elif 'setup/uefi.recipe.json' in names:
                raw = subprocess.check_output([tar_bin, '-xOf', str(setup_zst), 'setup/uefi.recipe.json'])
                recipe = json.loads(raw.decode('utf-8'))
    if has_img or not recipe:
        return []
    out = []
    for row in recipe.get('files', ()):
        u = f"{recipe['sources'][row['source']]}/{row['path']}"
        if not u.startswith('tablet://stock/'):
            out.append((u, row['sha256'], int(row['bytes'])))
    return out


def parse_pack_feeds(text):
    packs = []
    for blk in re.split(r'^\s*\[\[pack\]\]\s*$', text, flags=re.M)[1:]:
        kv = dict(re.findall(r'^\s*([a-z0-9_]+)\s*=\s*"([^"]+)"', blk, flags=re.M))
        if {'name', 'archive_url', 'manifest_url', 'pack_sha256', 'manifest_sha256'} <= set(kv):
            packs.append(kv)
    return packs


def official_apple(url):
    p = urllib.parse.urlsplit(url)
    h = p.hostname or ''
    if p.scheme != 'https' or not (h in ('apple.com', 'cdn-apple.com') or h.endswith(('.apple.com', '.cdn-apple.com'))):
        raise RuntimeError(f'非 Apple 官方地址: {url}')
    return url


def open_apple(req, timeout=60):
    if has_env_proxy():
        try:
            return urllib.request.build_opener(urllib.request.ProxyHandler({})).open(req, timeout=min(timeout, 12))
        except OSError:
            pass
    return urllib.request.urlopen(req, timeout=timeout)


def apple_range(url, start, end, total):
    hdrs = {'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1', 'Range': f'bytes={start}-{end}'}
    last = None
    for attempt in range(1, 6):
        try:
            with open_apple(urllib.request.Request(official_apple(url), headers=hdrs), timeout=60) as resp:
                official_apple(resp.geturl())
                if resp.status != 206:
                    raise OSError(f'HTTP {resp.status}')
                data = resp.read()
                if len(data) != end - start + 1:
                    raise OSError('short range')
                return data
        except (OSError, http.client.HTTPException) as err:
            last = err
            time.sleep(min(10, attempt * 2))
    raise RuntimeError(f'Apple CDN 分段下载失败: {last}')


def prefetch_apple(pins, components):
    ipsw = pins['ipsw']
    build = ipsw['build']
    by_comp = {m['component']: m for m in pins['members']}
    out_dir = CACHE / 'apple' / build
    out_dir.mkdir(parents=True, exist_ok=True)
    entries = None
    for comp in components:
        pin = by_comp[comp]
        final = out_dir / pin['file']
        sidecar = final.with_name(final.name + '.sha256')
        present = False
        if final.is_file() and final.stat().st_size == pin['size']:
            if sidecar.is_file():
                try:
                    st = final.stat()
                    if json.loads(sidecar.read_text()) == {'bytes': st.st_size, 'mtime_ns': st.st_mtime_ns, 'sha256': pin['sha256']}:
                        present = True
                except ValueError:
                    pass
            if not present and sha256_file(final) == pin['sha256']:
                st = final.stat()
                sidecar.write_text(json.dumps({'bytes': st.st_size, 'mtime_ns': st.st_mtime_ns, 'sha256': pin['sha256']}) + '\n')
                present = True
        if not present:
            if APPLE_MIRROR:
                cand = Path(APPLE_MIRROR) / build / pin['file']
                if not cand.is_file():
                    cand = Path(APPLE_MIRROR) / pin['file']
                download_checked(cand, final, pin['sha256'], pin['size'])
            else:
                if entries is None:
                    req = urllib.request.Request(official_apple(ipsw['url']),
                                                 headers={'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1'},
                                                 method='HEAD')
                    with open_apple(req, timeout=60) as resp:
                        size = int(resp.headers['Content-Length'])
                        ssha = resp.headers.get('x-amz-meta-digest-sha256')
                    if (size, ssha) != (ipsw['size'], ipsw['server_sha256']):
                        raise RuntimeError('Apple CDN IPSW 元数据与固定校验值不一致')
                    tail = apple_range(ipsw['url'], max(0, size - (1 << 16) - 22), size - 1, size)
                    at = tail.rfind(b'PK\x05\x06')
                    cnt, cdsz, cdoff = struct.unpack_from('<HII', tail, at + 10)
                    if cnt == 0xffff or cdsz == 0xffffffff or cdoff == 0xffffffff:
                        loc = tail.rfind(b'PK\x06\x07', 0, at)
                        rec_at, = struct.unpack_from('<Q', tail, loc + 8)
                        rec = apple_range(ipsw['url'], rec_at, rec_at + 55, size)
                        cnt, cdsz, cdoff = struct.unpack_from('<QQQ', rec, 32)
                    cd = apple_range(ipsw['url'], cdoff, cdoff + cdsz - 1, size)
                    entries, pos = {}, 0
                    while pos < len(cd):
                        mth, crc, csz, usz = struct.unpack_from('<H4xIII', cd, pos + 10)
                        nl, el, cl = struct.unpack_from('<HHH', cd, pos + 28)
                        off, = struct.unpack_from('<I', cd, pos + 42)
                        nm = cd[pos + 46:pos + 46 + nl].decode('utf-8')
                        ex, e = cd[pos + 46 + nl:pos + 46 + nl + el], 0
                        while e + 4 <= len(ex):
                            tg, ln = struct.unpack_from('<HH', ex, e)
                            if tg == 1:
                                vs = list(struct.unpack_from('<' + 'Q' * (ln // 8), ex, e + 4))
                                if usz == 0xffffffff:
                                    usz = vs.pop(0)
                                if csz == 0xffffffff:
                                    csz = vs.pop(0)
                                if off == 0xffffffff:
                                    off = vs.pop(0)
                            e += 4 + ln
                        entries[nm] = {'header': off, 'method': mth, 'compressed': csz, 'bytes': usz, 'crc32': f'{crc:08x}'}
                        pos += 46 + nl + el + cl
                ent = entries[pin['path']]
                lh = apple_range(ipsw['url'], ent['header'], ent['header'] + 29, ipsw['size'])
                nl, el = struct.unpack_from('<HH', lh, 26)
                dstart = ent['header'] + 30 + nl + el
                total = ent['compressed']
                part = out_dir / (pin['file'] + '.part')
                st_path = out_dir / (pin['file'] + '.part.json')
                st_obj = json.loads(st_path.read_text()) if (part.is_file() and st_path.is_file()) else {}
                if st_obj.get('path') != pin['path'] or st_obj.get('bytes') != total or st_obj.get('chunk') != RANGE_CHUNK:
                    st_obj = {}
                chunks = (total + RANGE_CHUNK - 1) // RANGE_CHUNK
                done = set(st_obj.get('done', ()))
                missing = [i for i in range(chunks) if i not in done]
                print(f'      正在下载 Apple {comp} ({pin["file"]}, {total >> 20} MiB)...', flush=True)
                lock, errs, q = threading.Lock(), [], list(missing)
                fd = os.open(part, os.O_RDWR | os.O_CREAT, 0o644)

                def save_st():
                    tmp = st_path.with_name(st_path.name + '.new')
                    tmp.write_text(json.dumps({'path': pin['path'], 'chunk': RANGE_CHUNK, 'bytes': total, 'done': sorted(done)}))
                    os.replace(tmp, st_path)

                def work():
                    while not errs:
                        with lock:
                            if not q:
                                return
                            idx = q.pop(0)
                        first = idx * RANGE_CHUNK
                        ln = min(RANGE_CHUNK, total - first)
                        try:
                            b = apple_range(ipsw['url'], dstart + first, dstart + first + ln - 1, ipsw['size'])
                            os.pwrite(fd, b, first)
                            with lock:
                                done.add(idx)
                                save_st()
                        except Exception as exc:  # noqa: BLE001
                            errs.append(exc)
                            return

                try:
                    os.ftruncate(fd, total)
                    save_st()
                    ts = [threading.Thread(target=work, daemon=True) for _ in range(max(1, min(6, len(missing) or 1)))]
                    for t in ts:
                        t.start()
                    for t in ts:
                        t.join()
                    os.fsync(fd)
                finally:
                    os.close(fd)
                if errs or len(done) != chunks:
                    raise RuntimeError(f'{pin["file"]} 下载中断，再次运行可断点续传')
                crc, sha, sz = 0, hashlib.sha256(), 0
                if ent['method'] == 8:
                    inf = final.with_name(final.name + '.inflate')
                    eng = zlib.decompressobj(-15)
                    with open(part, 'rb') as s, open(inf, 'wb') as d:
                        while True:
                            blk = s.read(16 << 20)
                            if not blk:
                                break
                            dec = eng.decompress(blk)
                            crc, sz = zlib.crc32(dec, crc), sz + len(dec)
                            sha.update(dec)
                            d.write(dec)
                        dec = eng.flush()
                        crc, sz = zlib.crc32(dec, crc), sz + len(dec)
                        sha.update(dec)
                        d.write(dec)
                    cpath = inf
                else:
                    cpath = part
                    with open(part, 'rb') as s:
                        while True:
                            blk = s.read(16 << 20)
                            if not blk:
                                break
                            crc, sz = zlib.crc32(blk, crc), sz + len(blk)
                            sha.update(blk)
                if sz != pin['size'] or f'{crc:08x}' != pin['crc32'] or sha.hexdigest() != pin['sha256']:
                    for p in {part, cpath, st_path}:
                        Path(p).unlink(missing_ok=True)
                    raise RuntimeError(f'{pin["file"]} SHA-256 或 CRC-32 校验失败')
                os.replace(cpath, final)
                part.unlink(missing_ok=True)
                st_path.unlink(missing_ok=True)
            st = final.stat()
            sidecar.write_text(json.dumps({'bytes': st.st_size, 'mtime_ns': st.st_mtime_ns, 'sha256': pin['sha256']}) + '\n')
        final.with_name(final.name + '.deflate').unlink(missing_ok=True)   # the raw piece of an earlier run: the tablet needs one of the two

        if pin['file'].endswith('.aea'):
            kdir = out_dir / 'keys'
            kdir.mkdir(exist_ok=True)
            kpem = kdir / (pin['file'] + '.fcs.pem')
            if not kpem.is_file():
                if APPLE_MIRROR:
                    for c in (Path(APPLE_MIRROR) / build / 'keys' / kpem.name, Path(APPLE_MIRROR) / 'keys' / kpem.name):
                        if c.is_file():
                            shutil.copyfile(c, kpem)
                            break
                if not kpem.is_file():
                    with open(final, 'rb') as f:
                        mg, _pf, msz = struct.unpack('<4sII', f.read(12))
                        auth = f.read(msz)
                    at, vals = 0, {}
                    while at < len(auth):
                        ln, = struct.unpack_from('<I', auth, at)
                        k, _, v = auth[at + 4:at + ln].partition(b'\0')
                        vals[k.decode('utf-8', 'replace')] = v
                        at += ln
                    kurl = official_apple(vals['com.apple.wkms.fcs-key-url'].decode('utf-8'))
                    with open_apple(urllib.request.Request(kurl, headers={'Accept-Encoding': 'identity'}), timeout=60) as r:
                        pem = r.read(1 << 16)
                    kpem.write_bytes(pem)


release, sums, pins, feeds_text = read_embedded(IMAGE)
CACHE.mkdir(parents=True, exist_ok=True)
base = RELEASE_BASE_OVERRIDE or release['assets']
is_local = not re.match(r'^https?://', str(base))

for name in ('prebuilt-manifest.json', *ARCHIVE_NAMES):
    want = sums[name]
    src = (Path(base) / name) if is_local else f'{base.rstrip("/")}/{name}'
    print(f'      校验/下载 {name}...', flush=True)
    download_checked(src, CACHE / name, want)

sums_lines = [f'{sums[n]}  {n}\n' for n in sorted(sums)] + [f'{sha256_file(IMAGE)}  installer.img\n']
(CACHE / 'PREBUILT-SHA256SUMS').write_text(''.join(sums_lines), encoding='utf-8')

uefi_rows = read_uefi_rows(CACHE / 'piano-prebuilt-setup.tar.zst', CACHE / 'prebuilt-manifest.json')
unique_uefi = {}
for row in uefi_rows:
    unique_uefi.setdefault(row[1], row)
if unique_uefi:
    (CACHE / 'uefi').mkdir(exist_ok=True)
    print(f'      校验/下载 {len(unique_uefi)} 个 UEFI 固件组件...', flush=True)

    def get_uefi(row):
        u, d, sz = row
        if is_local and (Path(base) / 'uefi' / d).is_file():
            u = Path(base) / 'uefi' / d
        download_checked(u, CACHE / 'uefi' / d, d, sz)

    with ThreadPoolExecutor(max_workers=8) as pool:
        list(pool.map(get_uefi, unique_uefi.values()))

if feeds_text and not is_local:
    for pack in parse_pack_feeds(feeds_text):
        m_name = f"{pack['name']}.manifest.json"
        a_name = Path(urllib.parse.urlsplit(pack['archive_url']).path).name
        print(f'      校验/下载增强包 {pack["name"]}...', flush=True)
        download_checked(pack['manifest_url'], CACHE / m_name, pack['manifest_sha256'])
        download_checked(pack['archive_url'], CACHE / a_name, pack['pack_sha256'])

if pins:
    prefetch_apple(pins, FULL_APPLE if APPLE_FULL else UPDATE_APPLE)

cache_records = []
for p in sorted(CACHE.rglob('*')):
    if p.is_file() and p.name != 'CACHE-SHA256SUMS' and not p.name.endswith(('.part', '.part.json', '.sha256')):
        rel = p.relative_to(CACHE).as_posix()
        cache_records.append(f'{sha256_file(p)}  {rel}\n')
(CACHE / 'CACHE-SHA256SUMS').write_text(''.join(cache_records), encoding='utf-8')
print(f'      预下载完成：共校验 {len(cache_records)} 个缓存文件 -> {CACHE}', flush=True)
PY
}

# The 175 UEFI modules of other people's public repositories (7.6 MB, not in the zip) are fetched here, before the tablet starts: an
# installation must not wait for GitHub (W-469). Answers 0: all are in the cache; 3: some are not.
fetch_uefi_modules() {
  PIANO_HOST_CACHE="$CACHE_DIR" "$PY_BIN" - <<'PY'
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import sys
import threading
import urllib.request

CACHE = Path(os.environ['PIANO_HOST_CACHE'])
MIRRORS = ('https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net')
COMMIT_MIRRORS = ('https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net')
WAIT = 8
lock, first, done = threading.Lock(), [None], [0]


def right(path, row):
    return path.is_file() and path.stat().st_size == row['bytes'] and hashlib.sha256(path.read_bytes()).hexdigest() == row['sha256']


def routes(url):
    by_name = {'': url, **{m: f'{m}/{url}' for m in MIRRORS}}
    pinned = re.fullmatch(r'https://raw[.]githubusercontent[.]com/([^/]+/[^/]+)/([0-9a-f]{40})/([^?]+)', url)
    if pinned:
        by_name.update({m: f'{m}/gh/{pinned[1]}@{pinned[2]}/{pinned[3]}' for m in COMMIT_MIRRORS})
    return sorted(by_name.items(), key=lambda route: route[0] != first[0])   # the one that worked last, then in this order


def fetch(row):
    path = CACHE / 'uefi' / row['sha256']
    for name, address in routes(row['url']):
        # A mirror is asked without the proxy, which may be the broken part.
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({})) if name else urllib.request.build_opener()
        try:
            with opener.open(urllib.request.Request(address, headers={'User-Agent': 'piano-host-prefetch/1.3'}), timeout=WAIT) as answer:
                data = answer.read(row['bytes'] + 1)
        except (OSError, http.client.HTTPException, ValueError):
            continue
        if len(data) == row['bytes'] and hashlib.sha256(data).hexdigest() == row['sha256']:
            part = path.with_name(path.name + '.part')
            part.write_bytes(data)
            os.replace(part, path)
            with lock:
                first[0], done[0] = name, done[0] + 1
                if done[0] % 25 == 0:
                    print(f'      已取 {done[0]}/{len(rows)}', flush=True)
            return None
    return row


rows = list({row['sha256']: row for row in json.loads((CACHE / 'prebuilt-manifest.json').read_text('utf-8')).get('remote_uefi', [])
             if re.fullmatch('[0-9a-f]{64}', row['sha256'])}.values())
(CACHE / 'uefi').mkdir(exist_ok=True)
missing = [row for row in rows if not right(CACHE / 'uefi' / row['sha256'], row)]
done[0] = len(rows) - len(missing)
if missing:
    print(f'      还缺 {len(missing)}/{len(rows)} 个启动固件文件，正在从公开仓库获取（共约 8 MB）...', flush=True)
for workers in (8, 1):
    if missing:
        with ThreadPoolExecutor(max_workers=workers) as pool:
            missing = [row for row in pool.map(fetch, missing) if row]
if missing:
    print(f'      还有 {len(missing)}/{len(rows)} 个没有取到，已取到的会保留。', flush=True)
    sys.exit(3)
print(f'      启动固件文件齐全（{len(rows)} 个，SHA-256 校验通过）。', flush=True)
PY
}

prepare_uefi_modules() {
  [ "$NO_PREFETCH" -eq 0 ] && [ -f "$CACHE_DIR/prebuilt-manifest.json" ] || return 0
  printf '\n[预取] 在电脑上取好启动固件文件，安装时就不用再连 GitHub...\n'
  while :; do
    PY_BIN=$(find_python3)
    if [ -z "$PY_BIN" ]; then
      printf '      这台电脑没有 python3，不能预取，也不能通过 USB 把安装包传给平板，平板要自己联网下载。\n'
      printf '      No python3 here: the tablet would have to download everything itself. macOS: xcode-select --install; Linux: install python3.\n'
    elif fetch_uefi_modules; then
      return 0
    else
      printf '      连不上 GitHub 和备用线路。平板还没有写入任何内容。可以打开代理或换一个网络再试。\n'
      printf '      GitHub and its mirrors cannot be reached. Nothing was written to the tablet: turn on a proxy or use another network.\n'
    fi
    if [ ! -t 0 ]; then
      printf '      没有可以回答的终端，继续安装，缺少的由平板联网获取。\n'
      return 0
    fi
    printf '      按回车重试；输入 c 继续（由平板联网获取）；输入 q 退出：'
    read -r answer || answer=c
    case "$answer" in
      c|C) return 0 ;;
      q|Q) printf '      已退出，没有写入任何内容。 Nothing was written to the tablet.\n'; exit 1 ;;
    esac
  done
}

# The four files an update takes from Apple's IPSW (about 31 MiB): with them here, the tablet needs no network (W-476). Fetched as they
# lie in the IPSW, from Apple's own server and nowhere else; the tablet inflates and checks them. Never a reason to stop or to ask.
prepare_apple_pieces() {
  [ "$NO_PREFETCH" -eq 0 ] && [ -f "$CACHE_DIR/prebuilt-manifest.json" ] || return 0
  PY_BIN=$(find_python3)
  [ -n "$PY_BIN" ] || return 0
  PIANO_HOST_CACHE="$CACHE_DIR" "$PY_BIN" -I - <<'PY' || printf '      [提示] 没有预取到 Apple 的内核文件，由平板自己连 Wi-Fi 获取（约 31 MiB），继续。 / The tablet fetches these 31 MiB from Apple itself over Wi-Fi.\n'
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import socket
import sys
import time
import urllib.parse
import urllib.request

CACHE = Path(os.environ['PIANO_HOST_CACHE'])
WAIT, TRIES = 8, 2   # seconds without a byte; attempts in a row that bring nothing


def right(path, size, sha256):
    if not path.is_file() or path.stat().st_size != size:
        return False
    with open(path, 'rb') as stream:
        found = hashlib.sha256()
        while block := stream.read(1 << 20):
            found.update(block)
    return found.hexdigest() == sha256


def official(url):
    parts = urllib.parse.urlsplit(url)
    host = parts.hostname or ''
    if parts.scheme != 'https' or not host.endswith(('.apple.com', '.cdn-apple.com')):
        raise ValueError('not a server of Apple\'s')
    return url


class ApplesOnly(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return super().redirect_request(req, fp, code, msg, headers, official(newurl))


# The name has eight addresses, each good for WAIT seconds of silence when the network swallows everything: one of each family is enough.
lookup = socket.getaddrinfo
socket.getaddrinfo = lambda *args, **options: list({row[0]: row for row in reversed(lookup(*args, **options))}.values())[::-1]

# Apple's server is reached best without the proxy, which is asked second.
routes = [urllib.request.build_opener(urllib.request.ProxyHandler({}), ApplesOnly())]
if urllib.request.getproxies():
    routes.append(urllib.request.build_opener(ApplesOnly()))
until = time.monotonic() + 300   # slower than 100 KB/s, or cut off again and again: the tablet's own Wi-Fi does no worse


def fetch(row, path):
    """The piece into PATH.part, which an interrupted run goes on with, then PATH. False: Apple's server does not deliver it."""
    global told
    part = path.with_name(path.name + '.part')
    path.parent.mkdir(parents=True, exist_ok=True)
    failed = wrong = 0
    while failed < TRIES * len(routes) and wrong < 2 and time.monotonic() < until:
        at = part.stat().st_size if part.is_file() else 0
        if at >= row['bytes']:
            if right(part, row['bytes'], row['sha256']):
                os.replace(part, path)
                return True
            part.unlink()
            wrong += 1
            continue
        first, last, start = row['offset'] + at, row['offset'] + row['bytes'] - 1, at
        request = urllib.request.Request(official(row['url']), headers={
            'Accept-Encoding': 'identity', 'User-Agent': 'piano-host-prefetch/1.3', 'Range': f'bytes={first}-{last}'})
        try:
            with routes[0].open(request, timeout=WAIT) as answer:
                if answer.status != 206 or not (answer.headers.get('Content-Range') or '').startswith(f'bytes {first}-{last}/'):
                    raise ValueError('not the requested range')
                with open(part, 'ab') as out:
                    while at < row['bytes'] and time.monotonic() < until and (block := answer.read1(min(1 << 18, row['bytes'] - at))):
                        out.write(block)
                        at += len(block)
                        if time.monotonic() - told >= 5:
                            told = time.monotonic()
                            print(f'      已取 {before + at >> 20}/{total >> 20} MiB', flush=True)
        except (OSError, http.client.HTTPException, ValueError):
            pass
        if at > start:
            failed = 0
        else:
            failed += 1
            routes.append(routes.pop(0))
    return False


try:
    rows = json.loads((CACHE / 'prebuilt-manifest.json').read_text('utf-8')).get('remote_apple', [])
    if not all(re.fullmatch(r'apple/\w+/[\w-][\w.-]*[.]deflate', row['path']) for row in rows):
        raise ValueError('path')
    missing = [row for row in rows if not right(CACHE / row['path'], row['bytes'], row['sha256'])
               and not right(CACHE / row['path'][:-len('.deflate')], row['file_bytes'], row['file_sha256'])]
    total, before, told = sum(row['bytes'] for row in missing), 0, time.monotonic()
    if missing:
        print(f'\n[预取] 在电脑上从 Apple 的服务器取好内核文件（约 {total >> 20} MiB），更新时平板就不用联网...', flush=True)
    for row in missing:
        if not fetch(row, CACHE / row['path']):
            sys.exit(3)
        before += row['bytes']
    if rows:
        print(f'      Apple 的内核文件齐全（{len(rows)} 个，SHA-256 校验通过）。', flush=True)
except (OSError, ValueError, KeyError, TypeError):   # a manifest without the list has nothing to fetch; a full disk is no reason to stop
    sys.exit(3)
PY
}

# With the installer on the tablet, over its USB serial port. push: give it ./cache/, then fetch its log. log: only the log, saved beside
# this script; fails where there is no such tablet.
run_usb_session() {
  PY_BIN=$(find_python3)
  if [ -z "$PY_BIN" ]; then
    printf '\n[提示] 未检测到 python3，不能通过 USB 与平板通信：不导入本地 cache/（平板仍可连接 Wi-Fi 在线下载），也不取安装日志。\n'
    return 1
  fi
  if [ "$1" = push ]; then
    printf '\n[USB 缓存导入] 正在等待平板维护环境就绪并导入本地安装依赖包（请暂勿拔线）...\n'
  fi
  PIANO_HOST_JOB="$1" \
  PIANO_HOST_LOG_DIR="$SCRIPT_DIR" \
  PIANO_HOST_IMAGE="$IMAGE" \
  PIANO_HOST_CACHE="$CACHE_DIR" \
  PIANO_HOST_SERIAL="${SELECTED_SERIAL:-$SERIAL}" \
  PIANO_HOST_PORT="$USB_PORT" \
  PIANO_USB_WAIT_SECONDS="${PIANO_USB_WAIT_SECONDS:-$2}" \
  "$PY_BIN" - <<'PY'
import base64
from collections import deque
import glob
import hashlib
import os
from pathlib import Path
import plistlib
import re
import secrets
import select
import shlex
import subprocess
import sys
import tempfile
import termios
import time
import tty

JOB = os.environ['PIANO_HOST_JOB']
LOG_DIR = Path(os.environ['PIANO_HOST_LOG_DIR'])
IMAGE = Path(os.environ['PIANO_HOST_IMAGE'])
CACHE = Path(os.environ['PIANO_HOST_CACHE'])
SERIAL_NO = os.environ.get('PIANO_HOST_SERIAL', '').strip()
EXPLICIT_PORT = os.environ.get('PIANO_HOST_PORT', '').strip()
WAIT_SECONDS = float(os.environ.get('PIANO_USB_WAIT_SECONDS', '35'))
REMOTE_RUN = os.environ.get('PIANO_REMOTE_RUN_DIR', '/run').rstrip('/') or '/run'
MAX_FILE_BYTES = 128 << 20
HEADROOM_BYTES = 1536 << 20
CHUNK = 2 << 20
PRODUCT = 'Piano RAM installer'
# What the installer says about itself, without serial numbers, network names, addresses and passwords. One from before installer-log has the
# parts of it, and the filter. The same line is in install.cmd.
LOG_COMMAND = r'''if [ -x /bin/installer-log ]; then installer-log; else cd /run/piano && { for f in touch.log firmware.log setup.log; do echo "==== $f"; tail -n 80 $f; done; echo "==== kernel"; dmesg | grep -iE "nt36532|THP|panel_follower|input: " | tail -n 80; grep N: /proc/bus/input/devices; grep "spi[0-9.]*$" /proc/interrupts; } 2>&1 | python3 -c 'import re,sys; sys.path.insert(0, "/opt/piano/src/tooling/installer"); import feedback; known = re.findall(r"serialno=(\S+)", open("/run/piano/abl-cmdline").read()); print(feedback.sanitize(sys.stdin.read(), [(s, "<SERIAL>") for s in known]))'; fi'''


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def parse_sums(path):
    out = {}
    if not path.is_file():
        return out
    for line in path.read_text(errors='ignore').splitlines():
        m = re.fullmatch(r'([0-9a-fA-F]{64}) [ *](\S+)', line.strip())
        if m:
            out[m.group(2)] = m.group(1).lower()
    return out


def is_installer(tty_name):
    """By the serial number where one is known, else by the name the installer gives itself: another device is never spoken to."""
    name, want = ('serial', SERIAL_NO) if SERIAL_NO else ('product', PRODUCT)
    try:
        return Path('/sys/class/tty', tty_name, 'device', '..', name).read_text().strip() == want
    except OSError:
        return False


def macos_ports():
    try:
        out = subprocess.check_output(['/usr/sbin/ioreg', '-alir', '-c', 'IOUSBHostDevice'], stderr=subprocess.DEVNULL)
        roots = plistlib.loads(out) if out else []
    except Exception:
        return set()
    ports = set()
    pending = [(r, None) for r in (roots if isinstance(roots, list) else ())]
    while pending:
        entry, owner = pending.pop()
        if 'IOUSBHostDevice' in entry.get('IOObjectInheritance', ()):
            owner = (entry.get('USB Serial Number', entry.get('kUSBSerialNumberString')) if SERIAL_NO
                     else entry.get('USB Product Name', entry.get('kUSBProductString')))
        if owner == (SERIAL_NO or PRODUCT) and 'IOCalloutDevice' in entry:
            ports.add(entry['IOCalloutDevice'])
        pending.extend((c, owner) for c in entry.get('IORegistryEntryChildren', ()))
    return ports


def find_ports():
    if EXPLICIT_PORT:
        return [EXPLICIT_PORT] if Path(EXPLICIT_PORT).exists() else []
    linux = [p for p in glob.glob('/dev/ttyACM*') if is_installer(Path(p).name)]
    if linux and Path('/run/udev/control').exists():
        done = {os.path.realpath(lk) for lk in glob.glob('/dev/serial/by-id/*')}
        linux = [p for p in linux if p in done]
    mac = glob.glob('/dev/cu.usbmodem*')
    if mac:
        matches = macos_ports()
        mac = [p for p in mac if p in matches]
    return [p for p in (linux + mac) if Path(p).exists()]


class UsbChannel:
    """installer-server's commands. I: the tablet shows that a computer is working on it. L: it goes on with what it does; an installer from
    before 2027 does not answer those."""

    def __init__(self, port, kind):
        self.kind = kind
        self.settled = False
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(self.fd)
        st = termios.tcgetattr(self.fd)
        st[4] = st[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, st)
        self.partial = b''
        self.lines = deque()
        self.seq = 0
        self.session = secrets.randbits(32)

    def close(self):
        os.close(self.fd)

    def write_all(self, data, deadline):
        view = memoryview(data)
        while view:
            rem = max(0.0, deadline - time.monotonic())
            if not select.select([], [self.fd], [], rem)[1]:
                raise TimeoutError('USB 写入超时')
            view = view[os.write(self.fd, view):]

    def read_line(self, deadline):
        while not self.lines:
            rem = max(0.0, deadline - time.monotonic())
            if not select.select([self.fd], [], [], rem)[0]:
                raise TimeoutError('USB 响应超时')
            chunk = os.read(self.fd, 1 << 20)
            if not chunk:
                raise ConnectionError('USB 连接已断开')
            *complete, self.partial = (self.partial + chunk).split(b'\n')
            self.lines.extend(complete)
        return self.lines.popleft().rstrip(b'\r')

    def settle(self, deadline):
        """Until the server answers this session. It may only just be starting: asked again every second."""
        tok = f'{self.kind}{self.session}-0'
        probe = f'\n{tok} :\n'.encode()
        while True:
            self.write_all(probe, deadline)
            again = min(deadline, time.monotonic() + 1)
            try:
                while True:
                    line = self.read_line(again)
                    if line == f'END {tok} 0'.encode():
                        self.settled = True
                        return
                    if line.startswith(b'END '):
                        break
            except TimeoutError:
                if time.monotonic() >= deadline:
                    raise

    def run(self, command, data=None, timeout=120):
        self.seq += 1
        tok = f'{self.kind}{self.session}-{self.seq}'
        deadline = time.monotonic() + timeout
        if not self.settled:
            self.settle(deadline)
        self.write_all((tok + ' ' + command + '\n').encode(), deadline)
        out = bytearray()
        started = False
        while True:
            line = self.read_line(deadline)
            if line == f'BEGIN {tok}'.encode():
                started = True
                continue
            if not started:
                continue
            if data is not None and line == b'READY':
                self.write_all(data, deadline)
                data = None
                continue
            if line.startswith(f'END {tok} '.encode()):
                rc = int(line.split()[-1])
                if rc != 0:
                    raise RuntimeError(out.decode('utf-8', 'replace').strip() or f'exit {rc}')
                return out.decode('utf-8', 'replace').strip()
            out += line + b'\n'


def fetch_log(chan):
    """The installer's log into a file beside the script."""
    chan.kind, chan.settled = 'L', False
    try:
        chan.settle(time.monotonic() + 5)
    except TimeoutError:
        chan.kind = 'I'
    try:
        text = chan.run(LOG_COMMAND, timeout=60)
    finally:
        if chan.kind == 'I':
            run = shlex.quote(REMOTE_RUN)
            chan.run(f'(sleep 0.2; rm -f {run}/installer-host; : >{run}/piano/host-cache-done) >/dev/null 2>&1 &')
    if len(SERIAL_NO) >= 4:
        text = re.sub(re.escape(SERIAL_NO), '<SERIAL>', text, flags=re.I)
    name = time.strftime('installer-log-%Y%m%d-%H%M%S.txt')
    for folder in (LOG_DIR, Path(tempfile.gettempdir())):
        try:
            (folder / name).write_text(text + '\n', encoding='utf-8')
        except OSError:
            continue
        print(f'\n[日志] 已保存平板上安装程序的日志（不含序列号、网络名称、地址和密码），反馈问题时请附上它：\n       {folder / name}', flush=True)
        print('       The installer\'s log was saved there. Please attach it when you report a problem.', flush=True)
        return
    raise RuntimeError('日志无法写入磁盘')


known_sums = {}
known_sums.update(parse_sums(IMAGE.parent / 'PREBUILT-SHA256SUMS'))
known_sums.update(parse_sums(CACHE / 'PREBUILT-SHA256SUMS'))
known_sums.update(parse_sums(CACHE / 'CACHE-SHA256SUMS'))

items = []
large_skipped = []
if JOB == 'push' and IMAGE.is_file() and IMAGE.stat().st_size <= MAX_FILE_BYTES:
    img_sha = sha256_file(IMAGE)
    want_img = known_sums.get('installer.img')
    if not want_img or want_img == img_sha:
        items.append((IMAGE, 'installer.img', img_sha, IMAGE.stat().st_size))

for path in sorted(CACHE.rglob('*')) if JOB == 'push' else ():
    if not path.is_file() or path.is_symlink():
        continue
    if path.name.endswith(('.part', '.part.json', '.NEW', '.tmp')):
        continue
    rel = path.relative_to(CACHE).as_posix()
    if rel == 'installer.img' and any(r == 'installer.img' for _, r, _, _ in items):
        continue
    size = path.stat().st_size
    if size > MAX_FILE_BYTES:
        large_skipped.append((rel, size))
        continue
    actual = sha256_file(path)
    expected = known_sums.get(rel) or known_sums.get(path.name)
    if rel.startswith('uefi/') and re.fullmatch(r'[0-9a-f]{64}', path.name):
        expected = path.name
    if expected and actual != expected:
        print(f'      [警告] 跳过本地校验不匹配的文件: cache/{rel}', flush=True)
        continue
    items.append((path, rel, actual, size))

deadline = time.monotonic() + WAIT_SECONDS
port = None
while time.monotonic() < deadline:
    ports = find_ports()
    if len(ports) == 1:
        port = ports[0]
        break
    time.sleep(1.0)

if not port:
    if JOB == 'log':
        sys.exit(3)
    print('      [提示] 未在超时时间内检测到维护环境 USB 通道，已跳过电脑缓存导入；平板可连接 Wi-Fi 继续安装。', flush=True)
    sys.exit(0)

if JOB == 'log' or not items:
    chan = UsbChannel(port, 'L')
    try:
        fetch_log(chan)
    except Exception as error:
        print(f'      [提示] 没有取到安装日志：{error}', flush=True)
        sys.exit(1)
    finally:
        chan.close()
    sys.exit(0)

chan = UsbChannel(port, 'I')
try:
    q_run = shlex.quote(REMOTE_RUN)
    q_cache = shlex.quote(f'{REMOTE_RUN}/piano/cache')
    sha_cmd = '(command -v sha256sum >/dev/null 2>&1 && sha256sum "$1" || shasum -a 256 "$1") | cut -d" " -f1'
    free_raw = chan.run(f"mkdir -p {q_cache} && df -Pk {q_run} | awk 'NR==2 {{print $4}}'")
    try:
        free_bytes = int(free_raw.strip().splitlines()[-1]) * 1024
    except (ValueError, IndexError):
        free_bytes = 4 << 30
    budget = max(256 << 20, free_bytes - HEADROOM_BYTES)
    total_bytes = sum(sz for *_, sz in items)
    if total_bytes > budget:
        trimmed, acc = [], 0
        for row in items:
            if acc + row[3] <= budget:
                trimmed.append(row)
                acc += row[3]
        items = trimmed
        total_bytes = acc

    sent_bytes = 0
    for src, rel, sha, size in items:
        remote_final = f'{REMOTE_RUN}/piano/cache/{rel}'
        remote_part = f'{remote_final}.part'
        parent = str(Path(remote_final).parent)
        have = chan.run(
            f'mkdir -p {shlex.quote(parent)}; '
            f'if [ -f {shlex.quote(remote_final)} ]; then sh -c {shlex.quote(sha_cmd)} -- {shlex.quote(remote_final)}; fi'
        )
        if have.strip() == sha:
            sent_bytes += size
            continue
        chan.run(f': > {shlex.quote(remote_part)}')
        with open(src, 'rb') as stream:
            while True:
                chunk = stream.read(CHUNK)
                if not chunk:
                    break
                payload = base64.b64encode(chunk) + b'\n'
                chan.run(
                    f"printf 'READY\\n'; head -n 1 | (base64 -d 2>/dev/null || base64 -D) >> {shlex.quote(remote_part)}",
                    data=payload,
                )
                sent_bytes += len(chunk)
        got = chan.run(f'sh -c {shlex.quote(sha_cmd)} -- {shlex.quote(remote_part)}').strip()
        if got != sha:
            chan.run(f'rm -f {shlex.quote(remote_part)}')
            raise RuntimeError(f'{rel}: 平板端 SHA-256 校验失败 ({got} != {sha})')
        chan.run(f'mv -f {shlex.quote(remote_part)} {shlex.quote(remote_final)}')
        pct = sent_bytes * 100 // max(1, total_bytes)
        print(f'      已导入 [{pct:3d}%] {rel} ({size >> 10} KiB)', flush=True)

    q_ready = shlex.quote(f'{REMOTE_RUN}/piano/cache/CACHE-READY')
    q_host = shlex.quote(f'{REMOTE_RUN}/installer-host')
    q_done = shlex.quote(f'{REMOTE_RUN}/piano/host-cache-done')
    chan.run(
        f"printf 'ok\\n' >{q_ready}; "
        f"(sleep 0.2; rm -f {q_host}; : >{q_done}) >/dev/null 2>&1 &"
    )
except BaseException:
    chan.close()
    raise

print(f'      [完成] 已通过 USB 导入 {len(items)} 个安装依赖文件（{total_bytes >> 20} MiB，100% SHA-256 校验通过）！', flush=True)
if large_skipped:
    print('      [提示] cache/apple/ 中的超大系统镜像（>128 MiB）未写入平板内存；如需全离线全新安装，可将整个目录拷入 USB-C 闪存盘插到平板上自动读取。', flush=True)
try:
    time.sleep(0.5)   # the tablet has its page back first
    fetch_log(chan)
except Exception as error:
    print(f'      [提示] 没有取到安装日志：{error}', flush=True)
finally:
    chan.close()
PY
  session_rc=$?
  if [ "$session_rc" -ne 0 ] && [ "$1" = push ]; then
    printf '      [提示] USB 缓存导入中断，平板仍可通过 Wi-Fi 在线完成下载。\n'
  fi
  return "$session_rc"
}

# A tablet that is not in fastboot mode may be at the installer already: then somebody is back for its log.
fetch_log_instead() {
  run_usb_session log 3 || return 0
  printf '\n       平板上的安装程序正在运行，没有重新启动它。要从头再来，请关机后按住电源键 + 音量下进入 Fastboot，再运行本脚本。\n'
  printf '       The installer is running on the tablet and was left alone. To start it anew, bring the tablet to fastboot mode and run this again.\n'
  exit 0
}

if [ "$PREFETCH_ONLY" -eq 1 ]; then
  printf '\n[1/2] 检查 installer.img 与 SHA-256 校验...\n'
  check_installer_image
  printf '\n[2/2] 预下载并校验安装依赖包...\n'
  run_host_prefetch
  printf '\n[完成] 安装依赖包已准备就绪：%s\n' "$CACHE_DIR"
  exit 0
fi

if [ "$LOG_ONLY" -eq 1 ]; then
  printf '\n[日志] 正在通过 USB 读取平板上安装程序的日志...\n'
  run_usb_session log 15 && exit 0
  die "没有取到日志：没有找到正在运行安装程序的平板，或它没有应答。" \
      "No log: no tablet with the installer on its screen was found, or it did not answer. Nothing was written to the tablet: leave the installer on the screen, connect the tablet with a USB data cable and run ./install.sh --log again." \
      "请让平板停在安装程序的页面，用 USB 数据线直连电脑，再运行 ./install.sh --log"
fi

# [1/5] fastboot check
printf '\n[1/5] 检查 fastboot 工具...\n'
FASTBOOT=""
if command -v fastboot >/dev/null 2>&1; then
  FASTBOOT=$(command -v fastboot)
elif [ -x "$SCRIPT_DIR/platform-tools/fastboot" ]; then
  FASTBOOT="$SCRIPT_DIR/platform-tools/fastboot"
elif ! fetch_fastboot; then
  die "未找到 fastboot 工具，也没能从 Google 下载。" \
      "fastboot was not found. Nothing was written to the tablet: install Android platform-tools, or unpack them next to this script, and run this again." \
      "macOS: brew install android-platform-tools" \
      "Linux: 使用包管理器安装 fastboot（如 Debian/Ubuntu: sudo apt install android-tools-fastboot；Fedora: sudo dnf install android-tools）" \
      "通用官方压缩包：https://developer.android.com/tools/releases/platform-tools （解压到此脚本旁的 platform-tools/ 目录也可自动识别）"
fi
printf '      已找到：%s\n' "$FASTBOOT"

# [2/5] installer.img & SHA-256 check
printf '\n[2/5] 检查 installer.img 与 SHA-256 校验...\n'
check_installer_image

if [ "$PREFETCH" -eq 1 ]; then
  run_host_prefetch
else
  prepare_uefi_modules
  prepare_apple_pieces
fi

# [3/5] Connected Fastboot device check
printf '\n[3/5] 检查已连接的 Fastboot 设备...\n'
DEV_RAW=$("$FASTBOOT" devices 2>&1) || die "执行 fastboot devices 失败：$DEV_RAW" \
                                           "fastboot devices failed. Nothing was written to the tablet: check the USB driver or permissions and the cable, then run this again."
DEVICES=$(printf '%s\n' "$DEV_RAW" | tr -d '\r' | awk '$2 == "fastboot" { print $1 }')

if [ -z "$DEVICES" ]; then
  DEV_COUNT=0
else
  DEV_COUNT=$(printf '%s\n' "$DEVICES" | awk 'END { print NR }')
fi

SELECTED_SERIAL=""
if [ -n "$SERIAL" ]; then
  if printf '%s\n' "$DEVICES" | awk -v s="$SERIAL" '$0 == s { found = 1; exit } END { exit !found }'; then
    SELECTED_SERIAL="$SERIAL"
  else
    if [ "$DEV_COUNT" -eq 0 ]; then
      fetch_log_instead
      die "未检测到任何 Fastboot 设备（指定序列号不可用）。" \
          "No tablet in fastboot mode. Nothing was written to the tablet: turn it off, hold power and volume down, and connect it with a USB data cable." \
          "请将平板关机后按住电源键 + 音量下进入 Fastboot，并确认使用支持数据传输的 USB 线直连电脑。"
    else
      die "未在已连接的 Fastboot 设备中找到指定序列号。" \
          "No connected tablet has the serial number you gave. Nothing was written to the tablet: check the -s option." \
          "当前检测到 $DEV_COUNT 台设备：" \
          "$(printf '%s' "$DEVICES" | tr '\n' ' ')" \
          "请检查 -s / --serial 或环境变量 ANDROID_SERIAL。"
    fi
  fi
elif [ "$DEV_COUNT" -eq 0 ]; then
  fetch_log_instead
  die "未检测到已连接的 Fastboot 设备。" \
      "No tablet in fastboot mode. Nothing was written to the tablet: turn it off, hold power and volume down, and connect it with a USB data cable." \
      "请将平板关机后按住电源键 + 音量下进入 Fastboot。" \
      "请检查 USB 数据线连接（避免仅充电线或供电不足的扩展坞），Linux 上必要时配置 udev 规则或权限。"
elif [ "$DEV_COUNT" -gt 1 ]; then
  printf '[错误] 检测到 %s 台 Fastboot 设备，请使用 -s <serial> 指定目标设备：\n' "$DEV_COUNT" >&2
  printf '       More than one tablet is connected. Nothing was written to the tablet: disconnect the others, or name one with the -s option.\n' >&2
  printf '%s\n' "$DEVICES" | sed 's/^/       - /' >&2
  printf '       示例：./install.sh -s <serial>\n' >&2
  print_release
  exit 1
else
  SELECTED_SERIAL="$DEVICES"
fi

if [ -n "$SELECTED_SERIAL" ]; then
  printf '      已选定 1 台 Fastboot 设备。\n'
fi

fb() {
  if [ -n "$SELECTED_SERIAL" ]; then
    "$FASTBOOT" -s "$SELECTED_SERIAL" "$@"
  else
    "$FASTBOOT" "$@"
  fi
}

get_var() {
  gv_name="$1"
  gv_raw=$(fb getvar "$gv_name" 2>&1) || true
  printf '%s\n' "$gv_raw" | tr -d '\r' | awk -v k="$(to_lower "$gv_name")" '
    {
      line = $0
      sub(/^[ \t]+/, "", line)
      sub(/^\(bootloader\)[ \t]*/, "", line)
      # The name first: that of slot-unbootable:a has a colon of its own.
      val = substr(line, length(k) + 1)
      if (tolower(substr(line, 1, length(k))) == k && sub(/^[ \t]*:[ \t]*/, "", val)) {
        sub(/[ \t]+$/, "", val)
        print val
        exit
      }
    }
  '
}

# [4/5] Board & Bootloader Unlock check
printf '\n[4/5] 检查机型与 Bootloader 解锁状态...\n'
PRODUCT_RAW=$(get_var product)
PRODUCT=$(to_lower "$PRODUCT_RAW")
if [ -z "$PRODUCT" ]; then
  printf '[警告] fastboot 没有返回机型（product 为空）：继续启动，平板上的安装程序会再次核对机型。\n' >&2
elif [ "$PRODUCT" != "piano" ]; then
  die "目标设备不是 Xiaomi Pad 8 Pro (piano)！（读取到的 product: ${PRODUCT_RAW:-<空>}）" \
      "This is not a Xiaomi Pad 8 Pro, piano. Nothing was written to the tablet: connect the right tablet." \
      "为避免误操作其他设备，已中止启动。"
else
  printf '      机型检查通过：product = %s\n' "$PRODUCT"
fi

UNLOCKED_RAW=$(get_var unlocked)
UNLOCKED=$(to_lower "$UNLOCKED_RAW")
if [ -z "$UNLOCKED" ]; then
  printf '[警告] fastboot 没有返回解锁状态（unlocked 为空）：继续启动；若未解锁，平板会拒绝启动镜像，不会写入任何数据。\n' >&2
elif [ "$UNLOCKED" != "yes" ]; then
  die "Bootloader 尚未解锁！（读取到的 unlocked: ${UNLOCKED_RAW:-<空>}）" \
      "The bootloader is locked. Nothing was written to the tablet: unlock it with the official Xiaomi tool, then run this again." \
      "请先完成小米官方 Bootloader 解锁：" \
      "1) 在小米社区申请解锁资格并等待审核通过；" \
      "2) 在平板“开发者选项 -> 设备解锁状态”中绑定账号与设备；" \
      "3) 使用小米官方解锁工具解锁后再运行本脚本。"
else
  printf '      解锁检查通过：unlocked = yes\n'
fi

# [5/5] Active Slot A check
printf '\n[5/5] 检查活动槽位 (Slot A)...\n'
SLOT_RAW=$(get_var current-slot)
SLOT=$(to_lower "$SLOT_RAW" | sed 's/^_//')

if [ "$SLOT" = "b" ]; then
  printf '[警告] 当前活动槽位为 B（读取到的 current-slot: %s），说明 HyperOS OTA 系统当前安装在 B 槽。\n' "$SLOT_RAW" >&2
  printf '       注意：仅用 fastboot 切换活动槽位并不会把 HyperOS 移到 A 槽，直接装双系统会导致 HyperOS 无法启动！\n' >&2

  if [ "$FIX_SLOT_A" -ne 1 ]; then
    die "当前活动槽位为 B，为保护 HyperOS 可正常启动，已中止启动。" \
        "Slot B is active: HyperOS is in slot B after a system update. Nothing was written to the tablet. To keep HyperOS, run fastboot reboot and install one official update in System update: any update moves it to slot A (the full package only when no update is offered). Wait 5 minutes on the desktop, then run this again. Only for macOS alone, run this again with --fix-slot-a: HyperOS will not start afterwards." \
        "请根据你的安装需求选择以下方式之一：" \
        "① 保留 HyperOS 双系统：运行 fastboot reboot 回到 HyperOS，在“系统更新”里装一次官方更新，任何一次更新都会把 HyperOS 换到 A 槽；没有新版本时才本地刷入完整包。更新后在桌面等 5 分钟，再运行本脚本；" \
        "② 仅安装独立单系统 macOS（不保留 HyperOS，之后它无法启动），或确认 HyperOS 已移至 A 槽：运行 ./install.sh --fix-slot-a （自动执行 fastboot --set-active=a 切换到槽位 A）；" \
        "③ 若此前误切过槽位想直接回到 Android / HyperOS：运行 fastboot --set-active=b && fastboot reboot"
  fi

  # Android marks the slot an update goes to before it writes there: until that update ends, slot A may hold half of its boot firmware.
  A_UNBOOTABLE=$(to_lower "$(get_var slot-unbootable:a)")
  if [ "$A_UNBOOTABLE" = "yes" ]; then
    die "A 槽里是没有完成的系统更新（slot-unbootable:a = yes），没有切换槽位。" \
        "Slot A holds an unfinished system update. Nothing was written to the tablet: run fastboot reboot to start HyperOS, let the update in System update end (if none is offered, install the full package there), wait 5 minutes on the desktop, then run this again." \
        "现在切到 A 槽，平板可能无法启动。请运行 fastboot reboot 回到 HyperOS，在“系统更新”里把更新装完并重启；没有新版本时才本地刷入完整包。" \
        "更新后在桌面等 5 分钟，再重新运行本脚本。"
  fi

  printf '      已指定 --fix-slot-a，正在切换到槽位 A (fastboot --set-active=a)...\n'
  SET_SLOT_OUT=$(fb --set-active=a 2>&1) || die "切换槽位失败：$SET_SLOT_OUT" \
                                                "The active slot could not be changed. No system partition was written: restart the tablet into fastboot mode and run this again." \
                                                "请重新进入 fastboot 后再运行本脚本；要回到 HyperOS，运行 fastboot --set-active=b && fastboot reboot。"
  SLOT_AFTER_RAW=$(get_var current-slot)
  SLOT_AFTER=$(to_lower "$SLOT_AFTER_RAW" | sed 's/^_//')
  if [ "$SLOT_AFTER" != "a" ]; then
    die "切换后复查活动槽位仍不是 A！（读取到的 current-slot: ${SLOT_AFTER_RAW:-<空>}）" \
        "The active slot is still not A. No system partition was written: restart the tablet into fastboot mode and run this again." \
        "已中止启动，请重新进入 fastboot 后再运行本脚本。"
  fi
  SLOT="$SLOT_AFTER"
fi
if [ "$SLOT" = "a" ]; then
  printf '      槽位检查通过：current-slot = %s\n' "$SLOT"
else
  printf '[警告] 没有读到可识别的活动槽位（current-slot: %s）：继续启动，平板上的安装程序会再次核对槽位。\n' "${SLOT_RAW:-<空>}" >&2
fi

# Boot
printf '\n----------------------------------------------------------------\n'
printf '检查全部通过，即将内存启动维护环境：\n'
printf '  镜像：%s\n' "$IMAGE"
printf '  机型：%s | 解锁：%s | 槽位：%s\n' "${PRODUCT:-未知}" "${UNLOCKED:-未知}" "${SLOT:-未知}"
printf -- '----------------------------------------------------------------\n'

fb boot "$IMAGE" || die "fastboot boot 失败，请检查 USB 连接与平板屏幕状态后重试。" \
                        "The start failed. Nothing was written to the tablet: check the cable and the screen, bring the tablet back to fastboot mode and run this again."

printf '\n[完成] installer.img 已发送至平板。\n'
if [ "$NO_USB_CACHE" -eq 0 ]; then
  if [ -d "$CACHE_DIR" ] && [ -n "$(find "$CACHE_DIR" -maxdepth 3 -type f 2>/dev/null | head -n 1)" ]; then
    run_usb_session push 35
  else
    run_usb_session log 35 || :
  fi
  printf '\n       以后触摸没有反应或安装出错时：让平板停在那一页、连着 USB 线，运行 ./install.sh --log 取得日志。\n'
  printf '       If the touch screen does nothing or the installation stops: leave that page on, keep the cable in, and run ./install.sh --log\n'
fi
printf '       维护环境仅在内存中启动，不改写分区；平板亮屏进入触屏向导后即可\n'
printf '       在平板上完成后续安装或更新（可保留数据线充电或拔线）。\n'
