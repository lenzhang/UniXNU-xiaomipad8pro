#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host preflight launcher for Xiaomi Pad 8 Pro (piano) macOS Maintenance Linux.
# Checks fastboot, installer.img + SHA-256, Fastboot connection, board/unlock state,
# and active Slot A before RAM-booting installer.img (`fastboot boot`).

set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
IMAGE="$SCRIPT_DIR/installer.img"
SERIAL="${ANDROID_SERIAL:-}"
FIX_SLOT_A=0
SKIP_SHA256=0

print_banner() {
  printf '%s\n' '================================================================'
  printf '%s\n' '  Xiaomi Pad 8 Pro (piano) · macOS Installer Launcher'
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
      --fix-slot-a      当活动槽位为 B 时强制执行 fastboot --set-active=a（仅限独立单系统 macOS，或确认 HyperOS 已移至 A 槽）
      --skip-sha256     跳过 PREBUILT-SHA256SUMS 中的 installer.img SHA-256 校验
  -h, --help            显示此帮助信息并退出

说明:
  本脚本仅在本地调用 fastboot 执行启动前检查，并以 `fastboot boot` 方式从内存启动
  installer.img（不会直接刷写任何分区）。不打印、不上传、不保存任何凭据或私钥。
EOF
}

die() {
  printf '[错误] %s\n' "$1" >&2
  shift
  for line in "$@"; do
    printf '       %s\n' "$line" >&2
  done
  exit 1
}

to_lower() {
  printf '%s' "$1" | tr 'A-Z' 'a-z'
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

# [1/5] fastboot check
printf '\n[1/5] 检查 fastboot 工具...\n'
FASTBOOT=""
if command -v fastboot >/dev/null 2>&1; then
  FASTBOOT=$(command -v fastboot)
elif [ -x "$SCRIPT_DIR/platform-tools/fastboot" ]; then
  FASTBOOT="$SCRIPT_DIR/platform-tools/fastboot"
else
  die "未找到 fastboot 工具。" \
      "macOS: brew install android-platform-tools" \
      "Linux: 使用包管理器安装 fastboot（如 Debian/Ubuntu: sudo apt install android-tools-fastboot；Fedora: sudo dnf install android-tools）" \
      "通用官方压缩包：https://developer.android.com/tools/releases/platform-tools （解压到此脚本旁的 platform-tools/ 目录也可自动识别）"
fi
printf '      已找到：%s\n' "$FASTBOOT"

# [2/5] installer.img & SHA-256 check
printf '\n[2/5] 检查 installer.img 与 SHA-256 校验...\n'
[ -f "$IMAGE" ] || die "未找到启动镜像：$IMAGE" \
                       "请确认 installer.img 与本脚本在同一目录，或通过 --image PATH 指定。"

IMG_DIR=$(CDPATH= cd -- "$(dirname -- "$IMAGE")" && pwd)
IMG_NAME=$(basename -- "$IMAGE")
IMAGE="$IMG_DIR/$IMG_NAME"
SUMS_FILE="$IMG_DIR/PREBUILT-SHA256SUMS"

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
                                 "请重新下载完整的发布包，或仅在确认镜像可信时使用 --skip-sha256。"

  if command -v shasum >/dev/null 2>&1; then
    ACTUAL_HASH=$(shasum -a 256 "$IMAGE" | awk '{print tolower($1)}')
  elif command -v sha256sum >/dev/null 2>&1; then
    ACTUAL_HASH=$(sha256sum "$IMAGE" | awk '{print tolower($1)}')
  else
    die "未找到 shasum 或 sha256sum 工具，无法校验 installer.img。" \
        "请安装 coreutils/perl-Digest-SHA，或仅在确认镜像可信时使用 --skip-sha256。"
  fi

  if [ "$ACTUAL_HASH" != "$EXPECTED_HASH" ]; then
    die "installer.img SHA-256 校验失败！" \
        "期望值：$EXPECTED_HASH" \
        "实际值：$ACTUAL_HASH" \
        "镜像可能下载不完整或已损坏，请重新下载发布包中的 installer.img 后重试。"
  fi
  printf '      SHA-256 校验通过：%s\n' "$ACTUAL_HASH"
else
  printf '      提示：未在镜像旁找到 PREBUILT-SHA256SUMS，跳过 SHA-256 校验。\n'
fi

# [3/5] Connected Fastboot device check
printf '\n[3/5] 检查已连接的 Fastboot 设备...\n'
DEV_RAW=$("$FASTBOOT" devices 2>&1) || die "执行 fastboot devices 失败：$DEV_RAW"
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
      die "未检测到任何 Fastboot 设备（指定序列号不可用）。" \
          "请将平板关机后按住电源键 + 音量下进入 Fastboot，并确认使用支持数据传输的 USB 线直连电脑。"
    else
      die "未在已连接的 Fastboot 设备中找到指定序列号。" \
          "当前检测到 $DEV_COUNT 台设备：" \
          "$(printf '%s' "$DEVICES" | tr '\n' ' ')" \
          "请检查 -s / --serial 或环境变量 ANDROID_SERIAL。"
    fi
  fi
elif [ "$DEV_COUNT" -eq 0 ]; then
  die "未检测到已连接的 Fastboot 设备。" \
      "请将平板关机后按住电源键 + 音量下进入 Fastboot。" \
      "请检查 USB 数据线连接（避免仅充电线或供电不足的扩展坞），Linux 上必要时配置 udev 规则或权限。"
elif [ "$DEV_COUNT" -gt 1 ]; then
  printf '[错误] 检测到 %s 台 Fastboot 设备，请使用 -s <serial> 指定目标设备：\n' "$DEV_COUNT" >&2
  printf '%s\n' "$DEVICES" | sed 's/^/       - /' >&2
  printf '       示例：./install.sh -s <serial>\n' >&2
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
      idx = index(line, ":")
      if (idx > 0) {
        key = tolower(substr(line, 1, idx - 1))
        sub(/^[ \t]+/, "", key)
        sub(/[ \t]+$/, "", key)
        sub(/^\(bootloader\)[ \t]*/, "", key)
        if (key == k) {
          val = substr(line, idx + 1)
          sub(/^[ \t]+/, "", val)
          sub(/[ \t]+$/, "", val)
          print val
          exit
        }
      }
    }
  '
}

# [4/5] Board & Bootloader Unlock check
printf '\n[4/5] 检查机型与 Bootloader 解锁状态...\n'
PRODUCT_RAW=$(get_var product)
PRODUCT=$(to_lower "$PRODUCT_RAW")
if [ "$PRODUCT" != "piano" ]; then
  die "目标设备不是 Xiaomi Pad 8 Pro (piano)！（读取到的 product: ${PRODUCT_RAW:-<空>}）" \
      "为避免误操作其他设备，已中止启动。"
fi
printf '      机型检查通过：product = %s\n' "$PRODUCT"

UNLOCKED_RAW=$(get_var unlocked)
UNLOCKED=$(to_lower "$UNLOCKED_RAW")
if [ "$UNLOCKED" != "yes" ]; then
  die "Bootloader 尚未解锁！（读取到的 unlocked: ${UNLOCKED_RAW:-<空>}）" \
      "请先完成小米官方 Bootloader 解锁：" \
      "1) 在小米社区申请解锁资格并等待审核通过；" \
      "2) 在平板“开发者选项 -> 设备解锁状态”中绑定账号与设备；" \
      "3) 使用小米官方解锁工具解锁后再运行本脚本。"
fi
printf '      解锁检查通过：unlocked = yes\n'

# [5/5] Active Slot A check
printf '\n[5/5] 检查活动槽位 (Slot A)...\n'
SLOT_RAW=$(get_var current-slot)
SLOT=$(to_lower "$SLOT_RAW" | sed 's/^_//')

if [ "$SLOT" = "b" ]; then
  printf '[警告] 当前活动槽位为 B（读取到的 current-slot: %s），说明 HyperOS OTA 系统当前安装在 B 槽。\n' "$SLOT_RAW" >&2
  printf '       注意：仅用 fastboot 切换活动槽位并不会把 HyperOS 移到 A 槽，直接装双系统会导致 HyperOS 无法启动！\n' >&2

  if [ "$FIX_SLOT_A" -ne 1 ]; then
    die "当前活动槽位为 B，为保护 HyperOS 可正常启动，已中止启动。" \
        "请根据你的安装需求选择以下方式之一：" \
        "① 保留 HyperOS 双系统：运行 fastboot reboot 回到 HyperOS，在“系统更新”中手动选择并本地刷入一次最新完整 ROM 包，使 HyperOS 落到 A 槽后再运行本脚本；" \
        "② 仅安装独立单系统 macOS（不保留 HyperOS），或确认 HyperOS 已移至 A 槽：运行 ./install.sh --fix-slot-a （自动执行 fastboot --set-active=a 切换到槽位 A）；" \
        "③ 若此前误切过槽位想直接回到 Android / HyperOS：运行 fastboot --set-active=b && fastboot reboot"
  fi

  printf '      已指定 --fix-slot-a，正在切换到槽位 A (fastboot --set-active=a)...\n'
  SET_SLOT_OUT=$(fb --set-active=a 2>&1) || die "切换槽位失败：$SET_SLOT_OUT" \
                                                "请手动排查 fastboot --set-active=a，或运行 fastboot --set-active=b && fastboot reboot 回到 HyperOS。"
  SLOT_AFTER_RAW=$(get_var current-slot)
  SLOT_AFTER=$(to_lower "$SLOT_AFTER_RAW" | sed 's/^_//')
  if [ "$SLOT_AFTER" != "a" ]; then
    die "切换后复查活动槽位仍不是 A！（读取到的 current-slot: ${SLOT_AFTER_RAW:-<空>}）" \
        "已中止启动，请手动排查 fastboot --set-active=a。"
  fi
  SLOT="$SLOT_AFTER"
elif [ "$SLOT" != "a" ]; then
  die "无法识别的活动槽位！（读取到的 current-slot: ${SLOT_RAW:-<空>}）" \
      "期望为 a（或 _a）；已中止启动。"
fi
printf '      槽位检查通过：current-slot = %s\n' "$SLOT"

# Boot
printf '\n----------------------------------------------------------------\n'
printf '检查全部通过，即将内存启动维护环境：\n'
printf '  镜像：%s\n' "$IMAGE"
printf '  机型：piano | 解锁：yes | 槽位：%s\n' "$SLOT"
printf -- '----------------------------------------------------------------\n'

fb boot "$IMAGE" || die "fastboot boot 失败，请检查 USB 连接与平板屏幕状态后重试。"

printf '\n[完成] installer.img 已发送至平板。\n'
printf '       维护环境仅在内存中启动，不改写分区；平板亮屏进入触屏向导后即可\n'
printf '       在平板上完成后续安装或更新（可保留数据线充电或拔线）。\n'
