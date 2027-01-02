/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 yzddmr6
 * Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
 * boot/installer/ui/ui.c. Changed: names, this panel's size (PX), the volume Shared among the sizes, the default account. */
/* Screens of the installer. Geometry is in units of 0.89 px of the 3200x2136 panel (239x163 mm, about
 * 15 units/mm), 2400 to its height: touch targets are at least 120 units (about 8 mm). Colours are the donor's
 * boot menu's, the face is Noto Sans CJK SC. */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ui.h"
#include "xiaohongshu.h"
#include "xiaohongshu_avatar.h"

/* The screens were laid out for a panel 2400 px high. PX is a length of theirs on this one, UNITS the way back. */
#define PANEL_W 3200
#define PANEL_H 2136
#define PX(v) (LV_COORD_IS_SPEC(v) ? (v) : (v) * PANEL_H / H)
#define UNITS(v) ((v) * H / PANEL_H)
#define H 2400
#define W UNITS(PANEL_W)
#define M 200
#define MIN_BATTERY 30

/* LVGL's setters below take these units. */
#define lv_obj_set_pos(o, x, y) lv_obj_set_pos(o, PX(x), PX(y))
#define lv_obj_set_x(o, x) lv_obj_set_x(o, PX(x))
#define lv_obj_set_size(o, w, h) lv_obj_set_size(o, PX(w), PX(h))
#define lv_obj_align(o, a, x, y) lv_obj_align(o, a, PX(x), PX(y))
#define lv_obj_set_ext_click_area(o, n) lv_obj_set_ext_click_area(o, PX(n))
#define lv_obj_set_style_radius(o, n, s) lv_obj_set_style_radius(o, PX(n), s)
#define lv_obj_set_style_border_width(o, n, s) lv_obj_set_style_border_width(o, PX(n), s)
#define lv_obj_set_style_pad_all(o, n, s) lv_obj_set_style_pad_all(o, PX(n), s)
#define lv_obj_set_style_pad_hor(o, n, s) lv_obj_set_style_pad_hor(o, PX(n), s)
#define lv_obj_set_style_pad_ver(o, n, s) lv_obj_set_style_pad_ver(o, PX(n), s)
#define lv_obj_set_style_pad_row(o, n, s) lv_obj_set_style_pad_row(o, PX(n), s)
#define lv_obj_set_style_pad_column(o, n, s) lv_obj_set_style_pad_column(o, PX(n), s)
#define lv_obj_set_style_pad_bottom(o, n, s) lv_obj_set_style_pad_bottom(o, PX(n), s)
#define lv_obj_set_width(o, w) lv_obj_set_width(o, PX(w))

#define C_BG 0x0A0B0E
#define C_IDLE 0x14161B
#define C_SEL 0x20242D
#define C_BDR 0x262A33
#define C_BDR_SEL 0xE8ECF4
#define C_WELL 0x1B1E26
#define C_FG 0xF2F4F8
#define C_MUTED 0x8E94A0
#define C_AMBER 0xF5B971
#define C_PRESSED 0xC9CED8

#define REPO_URL "github.com/lenzhang/UniXNU-xiaomipad8pro"
#define LINUX_URL "github.com/yzddmr6/xiaomipad-8pro-mainline"

/* ---- text ---- */

enum {
    S_HEADER, S_FOOTER, S_RED, S_HERO, S_PROJECT_VERSION, S_START, S_OTHER_LANG, S_THIS_TABLET, S_MODEL,
    S_PRODUCT, S_MEMORY, S_SYSTEMS, S_DEFAULT_SYSTEM, S_AUTO_SAVE, S_SAVED, S_RESTART_NOW, S_NONE,
    S_BATTERY, S_PLUGGED, S_USB, S_USB_UNPLUG_OK, S_USB_CACHED_OK, S_USB_LOW_CHARGING, S_USB_LOW_NEED_PWR, S_UNFINISHED,
    S_MAINTAIN, S_INSTALLED, S_THIS_RELEASE, S_LAYOUT_TITLE, S_OS_KEEP_HYPEROS, S_OS_RESERVE_WINDOWS,
    S_OS_RESERVE_UBUNTU, S_OS_REQUIRED_MACOS, S_OS_KEEP_HYPEROS_NOTE, S_OS_NO_ANDROID_NOTE, S_OS_RESERVE_WINDOWS_NOTE,
    S_OS_RESERVE_UBUNTU_NOTE, S_OS_REQUIRED_MACOS_NOTE, S_OS_OFF, S_TOTAL_GB, S_RESIZE,
    S_RESIZE_TITLE, S_RESIZE_NOTE, S_RANGE, S_REST, S_REGION, S_CONTINUE, S_BACK, S_WIFI_TITLE,
    S_ACCOUNT, S_USER, S_REPEAT, S_DEFAULT, S_PUBLIC, S_RESERVED, S_BAD_USER, S_BAD_PASSWORD,
    S_WIFI_NEED, S_SCAN, S_NO_NETWORKS, S_OPEN, S_OPEN_WIFI_NOTE, S_NETWORK, S_PICK_NETWORK, S_PASSWORD, S_SHOW, S_HIDE,
    S_PROXY, S_PROXY_HINT, S_CONNECT, S_CONNECTING, S_ERR_AUTH, S_ERR_DHCP, S_ERR_DNS, S_ERR_PROXY, S_ERR_TIMEOUT,
    S_CONFIRM_TITLE, S_CONFIRM_REINSTALL, S_CONFIRM_RESTORE, S_CONFIRM_INSTALLER, S_ERASE, S_KEEP, S_SHARED_KEEP_BTN, S_SHARED_MERGE_BTN,
    S_SIZES, S_CHANGE, S_WINDOWS_LATER, S_LINUX_LATER, S_MINUTES, S_HOLD, S_STARTING, S_INSTALLING, S_UPDATING, S_RESTORING, S_ETA_MIN,
    S_ETA_TOTAL_STAGE, S_ETA_TOTAL_ONLY, S_ETA_ESTIMATING_STAGE, S_STEP_EST_MIN, S_STEP_EST_LESS, S_STEP_ELAPSED, S_STEP_LEFT, S_STEP_DONE_TOOK,
    S_CHANGE_NETWORK, S_STOPPING_DOWNLOAD,
    S_ETA_LESS, S_PROGRESS_USB_OK, S_PROGRESS_USB_LOW, S_DONE, S_RESTORED, S_DONE_INSTALLER, S_INSTALLER_REBOOT_NOTE, S_REBOOT, S_REBOOT_ANDROID,
    S_REBOOT_CHARGE_ANDROID, S_REBOOT_HYPEROS, S_REBOOT_MENU, S_START_MENU, S_REPAIR, S_REBOOT_IN, S_UNMARKED, S_INACTIVE, S_SLOT_B, S_REPAIRED, S_CHECK_UPDATE, S_CHECKING, S_UP_TO_DATE, S_CHECK_ERR, S_ERR_TITLE, S_ERR_STEP,
    S_ERR_HELP_LOG, S_ERR_HELP, S_VIEW_LOG, S_HIDE_LOG, S_FEEDBACK, S_FEEDBACK_HELP,
    S_FEEDBACK_SENDING, S_FEEDBACK_SENT, S_FEEDBACK_FAILED, S_RETRY, S_STOPPED_TITLE, S_FEEDBACK_WIFI, S_POWEROFF, S_HOST_BUSY_TITLE, S_HOST_BUSY_USB, S_HOST_BUSY_NOTE,
    S_NO_TOUCH, S_COUNT
};

static const char *const STR[S_COUNT][2] = {
    [S_HEADER] = { "小米平板 8 Pro · macOS 安装", "Xiaomi Pad 8 Pro · macOS Installer" },
    [S_FOOTER] = { "© lenzhang · © yzddmr6 · " REPO_URL, "© lenzhang · © yzddmr6 · " REPO_URL },
    [S_RED] = { "爸爸的魔法工坊（小红书号：947800577）", "爸爸的魔法工坊 · RED ID: 947800577" },
    [S_HERO] = { "在这台平板上安装 macOS", "Install macOS on this tablet" },
    [S_PROJECT_VERSION] = { "项目版本 %s", "Project version %s" },
    [S_START] = { "开始", "Start" },
    [S_OTHER_LANG] = { "English", "中文" },
    [S_THIS_TABLET] = { "这台平板", "This tablet" },
    [S_MODEL] = { "型号", "Model" },
    [S_PRODUCT] = { "小米平板 8 Pro", "Xiaomi Pad 8 Pro" },
    [S_MEMORY] = { "内存与存储", "Memory and storage" },
    [S_SYSTEMS] = { "现有系统", "Installed systems" },
    [S_DEFAULT_SYSTEM] = { "默认系统", "Default system" },
    [S_AUTO_SAVE] = { "点选即保存", "Tap to save" },
    [S_SAVED] = { "已保存", "Saved" },
    [S_RESTART_NOW] = { "立即重启", "Restart now" },
    [S_NONE] = { "无", "None" },
    [S_BATTERY] = { "电量", "Battery" },
    [S_PLUGGED] = { "已接电源", "power connected" },
    [S_USB] = { "电脑 USB", "Computer USB" },
    [S_USB_UNPLUG_OK] = { "已可拔下（独立完成）", "Safe to unplug (standalone)" },
    [S_USB_CACHED_OK] = { "依赖已导入 · 数据线已可拔下", "Cache imported · Safe to unplug" },
    [S_USB_LOW_CHARGING] = { "可拔电脑，请保持充电", "Unplug PC OK; keep charging" },
    [S_USB_LOW_NEED_PWR] = { "低于 30%，请接充电器", "Below 30% — plug in charger" },
    [S_MAINTAIN] = { "安装、更新与修复", "Install, update or repair" },
    [S_INSTALLED] = { "已安装 %s · %s", "Installed %s · %s" },
    [S_UNFINISHED] = { "上次没有装完 · %s", "Not finished last time · %s" },
    [S_THIS_RELEASE] = { "本版 %s · macOS %s", "This release %s · macOS %s" },
    [S_LAYOUT_TITLE] = { "选择布局", "Choose a layout" },
    [S_OS_KEEP_HYPEROS] = { "保留 HyperOS", "Keep HyperOS" },
    [S_OS_RESERVE_WINDOWS] = { "预留 Windows", "Reserve Windows" },
    [S_OS_RESERVE_UBUNTU] = { "预留 Ubuntu", "Reserve Ubuntu" },
    [S_OS_REQUIRED_MACOS] = { "macOS（必选）", "macOS (required)" },
    [S_OS_KEEP_HYPEROS_NOTE] = { "保留 Android 系统（将清空用户数据）", "Keeps Android system (erases user data)" },
    [S_OS_NO_ANDROID_NOTE] = { "未检测到澎湃 OS 内核，已为您规划纯 macOS 布局",
                               "No Android boot kernel found; offering macOS layouts directly" },
    [S_OS_RESERVE_WINDOWS_NOTE] = { "Basic Data 分区，后续可装 ARM64 Windows", "Basic Data partition; install ARM64 Windows later" },
    [S_OS_RESERVE_UBUNTU_NOTE] = { "预留分区，之后用小米平板 Linux 项目安装", "Reserved; install later via the Linux project" },
    [S_OS_REQUIRED_MACOS_NOTE] = { "自动使用剩余全部存储空间", "Uses all remaining storage" },
    [S_OS_OFF] = { "未启用", "Off" },
    [S_TOTAL_GB] = { "共 %d GB", "%d GB total" },
    [S_RESIZE] = { "调整大小", "Adjust sizes" },
    [S_RESIZE_TITLE] = { "分配空间", "Divide the storage" },
    [S_RESIZE_NOTE] = { "拖动分隔条，或选一个系统输入数字，其余归 macOS。",
                        "Drag a divider, or choose a system and enter its size. macOS takes the rest." },
    [S_RANGE] = { "%d–%d GB", "%d–%d GB" },
    [S_REST] = { "其余空间", "The rest" },
    [S_REGION] = { "语言与地区", "Language and region" },
    [S_CONTINUE] = { "继续", "Continue" },
    [S_BACK] = { "返回", "Back" },
    [S_WIFI_TITLE] = { "连接 Wi‑Fi", "Connect to Wi‑Fi" },
    [S_WIFI_NEED] = { "安装需要下载约 %s，请连接可以上网的网络。",
                      "The installer downloads about %s. Join a network with internet access." },
    [S_SCAN] = { "刷新", "Refresh" },
    [S_NO_NETWORKS] = { "没有找到网络", "No networks found" },
    [S_OPEN] = { "开放", "Open" },
    [S_OPEN_WIFI_NOTE] = { "开放网络，无需输入密码", "Open network — no password required" },
    [S_NETWORK] = { "网络", "Network" },
    [S_PICK_NETWORK] = { "在左边选择网络", "Choose a network on the left" },
    [S_ACCOUNT] = { "macOS 管理员", "macOS administrator" },
    [S_USER] = { "用户名", "Username" },
    [S_REPEAT] = { "确认密码", "Confirm password" },
    [S_DEFAULT] = { "使用默认账户", "Use default account" },
    [S_PUBLIC] = { "默认密码公开，请登录后立即更改。", "The default password is public. Change it after login." },
    [S_RESERVED] = { "系统账户名已占用，请换一个。", "Choose a name other than a system account." },
    [S_BAD_USER] = { "以小写字母开头，限小写字母、数字和下划线，最多 31 位。",
                     "Start with a lowercase letter. Use up to 31 lowercase letters, digits or underscores." },
    [S_BAD_PASSWORD] = { "密码不能为空，两次输入须一致。", "Enter the same nonempty password twice." },
    [S_PASSWORD] = { "密码", "Password" },
    [S_SHOW] = { "显示", "Show" },
    [S_HIDE] = { "隐藏", "Hide" },
    [S_PROXY] = { "HTTP 代理（可选，国内直连一般无需填写）", "HTTP proxy (optional)" },
    [S_PROXY_HINT] = { "主机:端口", "host:port" },
    [S_CONNECT] = { "连接", "Connect" },
    [S_CONNECTING] = { "正在连接 %s…", "Connecting to %s…" },
    [S_ERR_AUTH] = { "密码不对，请重新输入。", "The password is not correct." },
    [S_ERR_DHCP] = { "已连上，但没有拿到网络地址。", "Joined, but no network address was assigned." },
    [S_ERR_DNS] = { "已连上，但这个网络没有提供 DNS。请换一个网络，或填写 IP 地址形式的 HTTP 代理。",
                    "Joined, but this network provides no DNS. Choose another network, or enter an HTTP proxy by its IP address." },
    [S_ERR_PROXY] = { "连不上这个 HTTP 代理，请检查地址和端口。", "Cannot reach this HTTP proxy. Check its address and port." },
    [S_ERR_TIMEOUT] = { "连接超时。", "The connection timed out." },
    [S_CONFIRM_TITLE] = { "确认安装", "Confirm installation" },
    [S_CONFIRM_REINSTALL] = { "确认重装 macOS", "Confirm reinstalling macOS" },
    [S_CONFIRM_RESTORE] = { "确认恢复 Android", "Confirm restoring Android" },
    [S_CONFIRM_INSTALLER] = { "更新安装环境到 %s", "Update installer to %s" },
    [S_ERASE] = { "将清空，无法恢复", "Will be erased and cannot be recovered" },
    [S_KEEP] = { "保留", "Kept" },
    [S_SHARED_KEEP_BTN] = { "共享分区（%d GB）：保留现有 Shared  ·  点此改为合并回系统盘",
                            "Shared (%d GB): Keep Shared  ·  Tap to merge into OS" },
    [S_SHARED_MERGE_BTN] = { "共享分区（%d GB）：删除并合并回系统盘  ·  点此改为保留",
                             "Shared (%d GB): Delete & merge into OS  ·  Tap to keep Shared" },
    [S_SIZES] = { "分配：%s", "Sizes: %s" },
    [S_CHANGE] = { "macOS %s，需要两段各 %d GiB 的空闲空间", "macOS %s; needs two free pieces of %d GiB" },
    [S_WINDOWS_LATER] = { "Windows：预留分区（Microsoft Basic Data），后续可自行安装 ARM64 Windows",
                          "Windows: partition reserved (Microsoft Basic Data); install ARM64 Windows later" },
    [S_LINUX_LATER] = { "Ubuntu：预留分区，之后用小米平板 Linux 项目安装\n" LINUX_URL,
                        "Ubuntu: partitions reserved; install it later with the Xiaomi Pad Linux project\n" LINUX_URL },
    [S_MINUTES] = { "预计约 %d 分钟", "About %d min" },
    [S_HOLD] = { "按住 2 秒开始", "Hold 2 s to start" },
    [S_STARTING] = { "正在开始…", "Starting…" },
    [S_INSTALLING] = { "正在安装", "Installing" },
    [S_UPDATING] = { "正在更新", "Updating" },
    [S_RESTORING] = { "正在恢复 Android", "Restoring Android" },
    [S_ETA_MIN] = { "剩余约 %d 分钟", "About %d min left" },
    [S_ETA_LESS] = { "剩余不到 1 分钟", "Less than a minute left" },
    [S_ETA_TOTAL_STAGE] = { "总剩余约 %s  ·  当前环节已用 %s", "About %s left  ·  Stage %s" },
    [S_ETA_TOTAL_ONLY] = { "总剩余约 %s", "About %s left" },
    [S_ETA_ESTIMATING_STAGE] = { "正在估算剩余时间…  ·  当前环节已用 %s", "Estimating time left…  ·  Stage %s" },
    [S_STEP_EST_MIN] = { "预计约 %d 分钟", "Est. ~%d min" },
    [S_STEP_EST_LESS] = { "预计 < 1 分钟", "Est. < 1 min" },
    [S_STEP_ELAPSED] = { "已用 %s", "Elapsed %s" },
    [S_STEP_LEFT] = { "约剩 %s", "~%s left" },
    [S_STEP_DONE_TOOK] = { "用时 %s", "Took %s" },
    [S_CHANGE_NETWORK] = { "更换网络或代理", "Change network or proxy" },
    [S_STOPPING_DOWNLOAD] = { "正在停止下载…", "Stopping download…" },
    [S_PROGRESS_USB_OK] = { "电脑 USB 数据线已可拔下（平板独立完成）；完成前请勿关机。",
                            "Safe to unplug the computer USB cable (runs standalone). Do not power off." },
    [S_PROGRESS_USB_LOW] = { "无需连接电脑，但电量低于 30%，请保持接通充电器且不要关机。",
                             "No computer needed, but battery is below 30%: keep a charger connected and do not power off." },
    [S_DONE] = { "安装完成", "Installation complete" },
    [S_RESTORED] = { "已恢复 Android", "Android restored" },
    [S_DONE_INSTALLER] = { "安装环境已更新", "Installer updated" },
    [S_INSTALLER_REBOOT_NOTE] = { "即将自动重启并进入新版安装与更新环境继续执行，无需手动操作。",
                                  "Restarting automatically into the updated installer environment to continue." },
    [S_REBOOT] = { "重启进入 macOS", "Restart into macOS" },
    [S_REBOOT_ANDROID] = { "重启进入 Android", "Restart into Android" },
    [S_REBOOT_CHARGE_ANDROID] = { "重启到 Android 充电", "Restart to Android to charge" },
    [S_REBOOT_HYPEROS] = { "重启到澎湃 OS", "Reboot to Android" },
    [S_REBOOT_MENU] = { "重启", "Restart" },
    [S_START_MENU] = { "回到启动菜单", "Back to start menu" },
    [S_REPAIR] = { "修复：重新安装 %s", "Repair: install %s again" },
    [S_REBOOT_IN] = { "%d 秒后自动重启", "Restarting in %d s" },
    [S_CHECK_UPDATE] = { "检查新版本", "Check for update" },
    [S_CHECKING] = { "正在检查新版本…", "Checking for a new version…" },
    [S_UP_TO_DATE] = { "当前已是最新版本 (%s)", "Already on the latest version (%s)" },
    [S_CHECK_ERR] = { "无法检查更新：%s", "Could not check for updates: %s" },
    [S_UNMARKED] = { "没能把 A 槽标记为“启动成功”。平板照常启动；以后如果停在 fastboot，在电脑上运行：\n"
                     "fastboot --set-active=a\nfastboot reboot",
                     "Slot A could not be marked as started successfully. The tablet starts as usual; if it later stops "
                     "in fastboot, run on a computer:\nfastboot --set-active=a\nfastboot reboot" },
    [S_REPAIRED] = { "安装途中，这台平板的内存或存储返回过错误的数据；出错的部分都已重做并核对。\n"
                     "在 macOS 里也可能因此出现应用闪退或重启，重要的文件请留备份。",
                     "This tablet's memory or storage returned wrong data; the wrong parts were done again and checked.\n"
                     "macOS may be affected too: apps that quit, or a restart. Keep copies of important files." },
    [S_INACTIVE] = { "安装内容已全部写入，但没能把 A 槽设为启动槽。重启后平板停在 fastboot，在电脑上运行：\n"
                     "fastboot --set-active=a\nfastboot reboot",
                     "Everything is written, but slot A could not be made the slot that starts. The tablet restarts into "
                     "fastboot; run on a computer:\nfastboot --set-active=a\nfastboot reboot" },
    [S_SLOT_B] = { "Android 在 B 槽，要由引导程序切换。重启后平板停在 fastboot，在电脑上运行：\n"
                   "fastboot --set-active=b\nfastboot reboot",
                   "Android is in slot B, which only the bootloader can switch to. The tablet restarts into fastboot; "
                   "run on a computer:\nfastboot --set-active=b\nfastboot reboot" },
    [S_ERR_TITLE] = { "安装没有完成", "Installation did not finish" },
    [S_ERR_STEP] = { "停在：%s", "Stopped at: %s" },
    [S_ERR_HELP_LOG] = { "可点下方「查看日志」拍照，连同上方原因反馈到 " REPO_URL "/issues。",
                         "Tap 'View log' below and include a photo at " REPO_URL "/issues." },
    [S_ERR_HELP] = { "请拍照记录上方原因，反馈到 " REPO_URL "/issues。",
                     "Please include a photo of the reason above at " REPO_URL "/issues." },
    [S_VIEW_LOG] = { "查看日志", "View log" },
    [S_HIDE_LOG] = { "收起日志", "Hide log" },
    [S_FEEDBACK] = { "提交反馈", "Send feedback" },
    [S_FEEDBACK_HELP] = { "点「提交反馈」把安装日志发给开发者。发送前会去掉序列号、网络名称、地址、账户和密码；不点就不会上传。",
                          "'Send feedback' sends the installation log to the developers, without serial numbers, network names, addresses, "
                          "accounts and passwords. Nothing is sent unless you tap it." },
    [S_FEEDBACK_SENDING] = { "正在提交反馈…", "Sending feedback…" },
    [S_FEEDBACK_SENT] = { "✓ 反馈已提交，感谢帮助改进！", "✓ Feedback sent. Thank you for helping!" },
    [S_FEEDBACK_FAILED] = { "反馈没有提交成功。可以再试一次，或拍照反馈到 " REPO_URL "/issues。",
                            "The feedback was not sent. Try again, or include a photo at " REPO_URL "/issues." },
    [S_STOPPED_TITLE] = { "上次安装中途停止了", "The last installation stopped" },
    [S_FEEDBACK_WIFI] = { "联网并提交", "Connect and send" },
    [S_RETRY] = { "重试", "Try again" },
    [S_POWEROFF] = { "关机", "Power off" },
    [S_HOST_BUSY_TITLE] = { "电脑正在操作这台平板", "A computer is working on this tablet" },
    [S_HOST_BUSY_USB] = { "请勿拔下 USB 数据线，也不要关机或重启",
                          "Do NOT unplug the USB cable, power off, or restart" },
    [S_HOST_BUSY_NOTE] = { "电脑正通过 USB 操作这台平板，请在电脑上查看进度，完成后会自动继续。",
                           "The computer is operating this tablet over USB. Follow progress on the computer until it finishes." },
    [S_NO_TOUCH] = { "触摸没有反应？音量键移动，电源键确定（开始安装时按住 2 秒），也可插 USB 鼠标 · T%d",
                     "No touch? Volume keys move, the power key selects (hold it 2 s to start), a USB mouse works too · T%d" },
};

struct name { const char *id, *zh, *en; };

static const struct name SYSTEM_NAMES[] = {
    { "android", "Android", "Android" }, { "windows", "Windows", "Windows" }, { "linux", "Ubuntu", "Ubuntu" },
    { "shared", "共享卷", "Shared" }, { "macos", "macOS", "macOS" }, { NULL, NULL, NULL },
};
static const struct name DATA_NAMES[] = {
    { "android_data", "Android 的应用和数据", "Android apps and data" },
    { "android_system", "Android 系统", "The Android system" },
    { "macos_data", "macOS 的全部数据", "All macOS data" },
    { "windows_data", "Windows 预留分区", "The Windows reservation" },
    { "linux_data", "Ubuntu 的全部数据", "All Ubuntu data" },
    { "shared_data", "共享卷里的文件", "The files on Shared" },
    { "other_partitions", "其他工具创建的分区", "Partitions another tool made" },
    { "all", "这台平板上的全部数据", "Everything on this tablet" },
    { NULL, NULL, NULL },
};
static const struct name STEP_NAMES[] = {
    { "check", "检查设备", "Check the tablet" }, { "partition", "分区", "Partition storage" },
    { "download", "下载", "Download" }, { "assemble", "组装系统文件", "Assemble system files" },
    { "boot", "写入启动", "Install the boot files" },
    { NULL, NULL, NULL },
};
static const struct name MODE_NAMES[] = {
    { "update", "更新到 %s", "Update to %s" }, { "reinstall-macos", "重装 macOS", "Reinstall macOS" },
    { "install", "全新安装", "Clean install" }, { "restore-android", "恢复 Android", "Restore Android" },
    { NULL, NULL, NULL },
};
static const struct name MODE_NOTES[] = {
    { "update", "数据全部保留，更换内核、启动文件和本项目的程序", "Keeps all data; replaces kernel, boot files and programs" },
    { "reinstall-macos", "清空 macOS，其他系统和共享卷不动", "Erases macOS; the other systems and Shared stay" },
    { "install", "清空全部数据，包括 Android、Ubuntu、macOS 和共享卷", "Erases all data on Android, Ubuntu, macOS and Shared" },
    { "restore-android", "移除 macOS，回到原厂 Android 布局", "Removes macOS and returns to the stock Android layout" },
    { NULL, NULL, NULL },
};
/* Shown in each region's own language. */
static const struct name REGION_NAMES[] = {
    { "zh_CN", "简体中文 · 中国大陆", NULL }, { "zh_TW", "繁體中文 · 台灣", NULL },
    { "en_US", "English · US", NULL }, { "en_GB", "English · UK", NULL },
    { "ja_JP", "日本語 · 日本", NULL }, { "ko_KR", "한국어 · 대한민국", NULL }, { NULL, NULL, NULL },
};

static int lang;

#define T(s) STR[s][lang]

static const char *name_of(const struct name *t, const char *id)
{
    if (!id)
        return "";
    for (; t->id; t++)
        if (!strcmp(t->id, id))
            return (lang && t->en) ? t->en : t->zh;
    return id;
}

/* ---- JSON ---- */

static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static double jnum(const cJSON *o, const char *k, double def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static void send_action(const char *action, const char *k1, const char *v1, const char *k2, const char *v2)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "action", action);
    if (k1)
        cJSON_AddStringToObject(m, k1, v1 ? v1 : "");
    if (k2)
        cJSON_AddStringToObject(m, k2, v2 ? v2 : "");
    ui_send(m);
}

/* ---- widgets ---- */

enum { F36, F44, F52, F64, F96, F128, F300, F_COUNT };
static const int FONT_PX[F_COUNT] = { 36, 44, 52, 64, 96, 128, 300 };
static lv_font_t *font[F_COUNT];

static lv_obj_t *root;

/* A bare object: no theme styles apply, so every visible property is set here. */
static lv_obj_t *bare(lv_obj_t *p)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_scrollable(o, false);
    return o;
}

static lv_obj_t *box(lv_obj_t *p, int x, int y, int w, int h, int32_t bg, int32_t border, int bw, int radius)
{
    lv_obj_t *o = bare(p);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    if (bg >= 0) {
        lv_obj_set_style_bg_color(o, lv_color_hex((uint32_t)bg), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    }
    if (border >= 0) {
        lv_obj_set_style_border_color(o, lv_color_hex((uint32_t)border), 0);
        lv_obj_set_style_border_width(o, bw, 0);
    }
    lv_obj_set_style_radius(o, radius, 0);
    return o;
}

/* A transparent flex column or row that sizes to its content. */
static lv_obj_t *stack(lv_obj_t *p, lv_flex_flow_t flow, int gap)
{
    lv_obj_t *o = bare(p);
    lv_obj_set_size(o, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(o, flow);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START,
                          flow == LV_FLEX_FLOW_ROW ? LV_FLEX_ALIGN_CENTER : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(o, gap, 0);
    lv_obj_set_style_pad_column(o, gap, 0);
    return o;
}

static lv_obj_t *text(lv_obj_t *p, const char *s, int f, uint32_t color, int width)
{
    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, font[f], 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    if (width > 0) {
        lv_obj_set_width(l, width);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    }
    return l;
}

static lv_group_t *input_group;

static void focus_style(lv_obj_t *o)
{
    static const lv_state_t STATES[] = { LV_STATE_FOCUSED, LV_STATE_FOCUS_KEY };
    for (size_t i = 0; i < sizeof STATES / sizeof STATES[0]; i++) {
        lv_obj_set_style_outline_color(o, lv_color_hex(C_BDR_SEL), STATES[i]);
        lv_obj_set_style_outline_width(o, PX(3), STATES[i]);
        lv_obj_set_style_outline_pad(o, PX(4), STATES[i]);
        lv_obj_set_style_outline_opa(o, LV_OPA_COVER, STATES[i]);
    }
}

static void focusable(lv_obj_t *o)
{
    focus_style(o);
    if (input_group)
        lv_group_add_obj(input_group, o);
}

static lv_obj_t *button(lv_obj_t *p, int w, int h, const char *s, int primary, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = box(p, 0, 0, w, h, primary ? C_FG : C_IDLE, primary ? -1 : C_BDR, 2, 24);
    lv_obj_set_clickable(b, true);
    lv_obj_set_style_bg_color(b, lv_color_hex(primary ? C_PRESSED : C_SEL), LV_STATE_PRESSED);
    lv_obj_t *l = text(b, s, F52, primary ? C_BG : C_FG, 0);
    lv_obj_center(l);
    if (cb) {
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
        focusable(b);
    }
    return b;
}

static lv_obj_t *amber_button(lv_obj_t *p, int w, int h, const char *s, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = box(p, 0, 0, w, h, 0x261B12, C_AMBER, 2, 24);
    lv_obj_set_clickable(b, true);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x3B2A1A), LV_STATE_PRESSED);
    lv_obj_t *l = text(b, s, F52, C_AMBER, 0);
    lv_obj_center(l);
    if (cb) {
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
        focusable(b);
    }
    return b;
}

static void disable(lv_obj_t *b)
{
    lv_obj_set_clickable(b, false);
    lv_obj_set_style_opa(b, LV_OPA_40, 0);
    if (input_group)
        lv_group_remove_obj(b);
}

/* A check mark drawn in a circle of the given size. */
static void check(lv_obj_t *circle, int size)
{
    static lv_point_precise_t pts[3][3];
    int i = size > 100 ? 2 : size > 60 ? 1 : 0;
    pts[i][0] = (lv_point_precise_t){ PX(size * 27 / 100), PX(size * 52 / 100) };
    pts[i][1] = (lv_point_precise_t){ PX(size * 44 / 100), PX(size * 68 / 100) };
    pts[i][2] = (lv_point_precise_t){ PX(size * 74 / 100), PX(size * 35 / 100) };
    lv_obj_t *l = lv_line_create(circle);
    lv_line_set_points(l, pts[i], 3);
    lv_obj_set_style_line_width(l, PX(size / 10 + 2), 0);
    lv_obj_set_style_line_color(l, lv_color_hex(C_BG), 0);
    lv_obj_set_style_line_rounded(l, true, 0);
}

static void hline(lv_obj_t *p, int w)
{
    box(p, 0, 0, w, 2, C_BDR, -1, 0, 0);
}

/* Draw whole runs in physical pixels, with four blank modules on every side. */
enum { QR_SIDE = sizeof xhs_rows / sizeof *xhs_rows, QR_PX = 7, QR_SIZE = (QR_SIDE + 8) * QR_PX };

static void draw_qr(lv_event_t *e)
{
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target_obj(e), &area);
    lv_draw_rect_dsc_t ink;
    lv_draw_rect_dsc_init(&ink);
    ink.bg_color = lv_color_black();
    ink.bg_opa = LV_OPA_COVER;
    for (int y = 0; y < QR_SIDE; y++) {
        int top = area.y1 + (4 + y) * QR_PX;
        for (int x = 0; x < QR_SIDE; x++) {
            if (!(xhs_rows[y] & (1u << x)))
                continue;
            int start = x;
            while (x + 1 < QR_SIDE && (xhs_rows[y] & (1u << (x + 1))))
                x++;
            lv_area_t run = { area.x1 + (4 + start) * QR_PX, top, area.x1 + (5 + x) * QR_PX - 1, top + QR_PX - 1 };
            lv_draw_rect(lv_event_get_layer(e), &ink, &run);
        }
    }
}

static int notice_number;
static lv_obj_t *notice;

static void draw_notice(void)
{
    char a[256];
    if (notice)
        lv_obj_delete(notice);
    notice = NULL;
    if (!notice_number)
        return;
    snprintf(a, sizeof a, T(S_NO_TOUCH), notice_number);
    notice = text(root, a, F44, C_AMBER, 0);
    lv_obj_align(notice, LV_ALIGN_TOP_RIGHT, -M, 38);
}

void ui_touch_notice(int number)
{
    notice_number = number;
    draw_notice();
}

/* ---- the line that says what is running ---- */

static cJSON *cur;
static char cur_screen[32];
static lv_obj_t *version_line;

static unsigned char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    size_t n = 0, room = 0;   // a file of /proc or /sys does not say how long it is
    unsigned char *d = NULL;
    for (;;) {
        if (n + 1 >= room) {
            unsigned char *more = realloc(d, room = room ? 2 * room : 1 << 16);
            if (!more)
                break;
            d = more;
        }
        size_t got = fread(d + n, 1, room - n - 1, f);
        if (!got)
            break;
        n += got;
    }
    fclose(f);
    if (d)
        d[n] = 0;
    *size = n;
    return d;
}

/* The text of a file of the image or of the kernel; PIANO_UI_ROOT is where a test keeps them. To be freed. */
static char *system_file(const char *name)
{
    char path[512];
    size_t size;
    const char *at = getenv("PIANO_UI_ROOT");
    snprintf(path, sizeof path, "%s%s", at ? at : "", name);
    return (char *)read_file(path, &size);
}

static void add(char *out, size_t size, const char *before, const char *s)
{
    size_t n = strlen(out);
    if (s && *s)
        snprintf(out + n, size - n, "%s%s", n ? before : "", s);
}

static void add_version(char *out, size_t size, const char *before, const char *s)
{
    char v[40];
    if (!s || !*s)
        return;
    snprintf(v, sizeof v, "%s%s", *s >= '0' && *s <= '9' ? "v" : "", s);
    add(out, size, before, v);
}

static void add_model(char *out, size_t size)
{
    char a[64], path[300], *s = system_file("/proc/meminfo");
    unsigned long long n = 0;
    char *at = s ? strstr(s, "MemTotal:") : NULL;
    if (at && sscanf(at, "MemTotal: %llu", &n) == 1) {   // what the kernel has of 8, 12, 16 or 24 GB
        snprintf(a, sizeof a, "%d GB", (int)((double)n * 1024 / 4e9 + 0.5) * 4);
        add(out, size, " · ", a);
    }
    free(s);
    const char *root_at = getenv("PIANO_UI_ROOT");
    snprintf(path, sizeof path, "%s/dev/disk/internal", root_at ? root_at : "");
    ssize_t len = readlink(path, a, sizeof a - 1);
    if (len <= 0)
        return;
    a[len] = 0;
    char *disk = strrchr(a, '/');
    snprintf(path, sizeof path, "/sys/class/block/%s/size", disk ? disk + 1 : a);
    s = system_file(path);
    if (s && sscanf(s, "%llu", &n) == 1 && n) {
        int gb = 128;
        while (gb < 4096 && (double)n * 512 / 1e9 > gb * 1.1)
            gb *= 2;
        snprintf(a, sizeof a, gb < 1024 ? "%d GB" : "%d TB", gb < 1024 ? gb : gb / 1024);
        add(out, size, " / ", a);
    }
    free(s);
}

/* BOE or CSOT, from the touch driver. */
static void add_panel(char *out, size_t size)
{
    char path[400];
    const char *at = getenv("PIANO_UI_ROOT");
    snprintf(path, sizeof path, "%s/sys/class/misc", at ? at : "");
    DIR *misc = opendir(path);
    for (struct dirent *e; misc && (e = readdir(misc));) {
        if (strncmp(e->d_name, "nvt-thp-", 8))
            continue;
        snprintf(path, sizeof path, "/sys/class/misc/%s/device/panel_vendor", e->d_name);
        char *s = system_file(path);
        for (char *c = s; c && *c; c++)
            *c = *c >= 'a' && *c <= 'z' ? *c - 32 : (*c >= 'A' && *c <= 'Z') ? *c : 0;
        if (s && strlen(s) < 8)
            add(out, size, " · ", s);
        free(s);
        break;
    }
    if (misc)
        closedir(misc);
}

/* Where the installer is, by the names its log has: "download 3/5", "error download", "wifi"; "start" before the server's first page. */
static void add_state(char *out, size_t size)
{
    char a[80];
    snprintf(a, sizeof a, "%s", *cur_screen ? cur_screen : "start");
    if (!strcmp(a, "error") && jstr(cur, "step"))
        snprintf(a, sizeof a, "error %s", jstr(cur, "step"));
    if (!strcmp(a, "progress")) {
        const cJSON *step, *steps = cJSON_GetObjectItemCaseSensitive(cur, "steps");
        int n = 0;
        cJSON_ArrayForEach(step, steps) {
            n++;
            if (jstr(step, "state") && !strcmp(jstr(step, "state"), "active") && jstr(step, "id"))
                snprintf(a, sizeof a, "%s %d/%d", jstr(step, "id"), n, cJSON_GetArraySize(steps));
        }
    }
    add(out, size, " · ", a);
}

/* For the photo of a screen: the version, which build of it (as its folder on the ESP has it), the tablet's model and the page. Made here
 * from files of the image, so that it is there without the server too. Nothing in it belongs to one tablet or one user. */
void ui_version(char *out, size_t size)
{
    char *s = system_file("/etc/piano-installer.json"), build[8] = "";
    cJSON *own = s ? cJSON_Parse(s) : NULL;
    const char *from = jstr(cur, "version_from"), *to = jstr(cur, "version_to");
    *out = 0;
    add_version(out, size, "", from);
    add_version(out, size, " → ", jstr(own, "version"));
    cJSON_Delete(own);
    free(s);
    s = system_file("/proc/cmdline");
    char *at = s ? strstr(s, "piano.initrd_sha256=") : NULL;
    if (at)
        snprintf(build, sizeof build, "%s", at + strlen("piano.initrd_sha256="));
    free(s);
    add(out, size, " · ", build);
    add_version(out, size, " → ", to);
    add_model(out, size);
    add_panel(out, size);
    add_state(out, size);
}

static void draw_version(void)
{
    char a[256];
    ui_version(a, sizeof a);
    lv_label_set_text(version_line, a);
}

static void frame(int follow)
{
    lv_obj_t *l = text(root, T(S_HEADER), F44, C_MUTED, 0);
    lv_obj_set_pos(l, M, 38);
    draw_notice();
    box(root, 0, 138, W, 2, C_BDR, -1, 0, 0);
    l = text(root, T(S_FOOTER), follow ? F44 : F36, C_MUTED, 0);
    lv_obj_align(l, LV_ALIGN_BOTTOM_LEFT, M, follow ? -48 : -46);
    version_line = text(root, "", F44, C_MUTED, 0);
    lv_label_set_long_mode(version_line, LV_LABEL_LONG_MODE_DOTS);   // one line, never into the picture on the right
    lv_obj_set_height(version_line, lv_font_get_line_height(font[F44]));
    lv_obj_set_style_max_width(version_line, PX(follow ? 1620 : W - 2 * M), 0);
    lv_obj_align(version_line, LV_ALIGN_BOTTOM_LEFT, M, -116);
    draw_version();
    if (follow) {
        lv_obj_t *row = stack(root, LV_FLEX_FLOW_ROW, 32);
        lv_obj_align(row, LV_ALIGN_BOTTOM_RIGHT, -M, -48);
        lv_image_set_src(lv_image_create(row), &xhs_avatar);
        lv_obj_t *badge = box(row, 0, 0, 184, 84, 0xFF2442, -1, 0, 42);
        lv_obj_center(text(badge, "小红书", F52, 0xFFFFFF, 0));
        text(row, T(S_RED), F44, C_FG, 0);
        lv_obj_t *qr = box(row, 0, 0, UNITS(QR_SIZE) + 1, UNITS(QR_SIZE) + 1, 0xFFFFFF, -1, 0, 0);
        lv_obj_add_event_cb(qr, draw_qr, LV_EVENT_DRAW_MAIN, NULL);
    } else {
        lv_obj_t *row = stack(root, LV_FLEX_FLOW_ROW, 16);
        lv_obj_align(row, LV_ALIGN_BOTTOM_RIGHT, -M, -32);
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, &xhs_avatar);
        lv_obj_set_size(img, 72, 72);
        lv_image_set_scale(img, 128);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
        lv_obj_t *badge = box(row, 0, 0, 148, 64, 0xFF2442, -1, 0, 32);
        lv_obj_center(text(badge, "小红书", F36, 0xFFFFFF, 0));
        text(row, T(S_RED), F36, C_FG, 0);
    }
}

/* ---- state ---- */

static char sel_layout[64], sel_region[16];
/* The systems of the selected layout, in the order of their partitions: what each gets, and the least it can. macOS is the last. */
static struct { const char *id; int gb, least; } share[5];
static int shares, resizable, resizing;
/* The system whose number the keys enter, the number, and whether the next key starts it anew. */
static int entered, entry, entry_whole, syncing_size_ta, drawing;
static size_t size_ta_prev_len;
#define FIELD_MAX 128
static int connecting;   /* the Wi-Fi screen waits for the answer to Connect */
static char sel_ssid[128], tried_ssid[128], psk[FIELD_MAX], proxy[FIELD_MAX];
static int psk_shown, kb_mode, typing_proxy;
static lv_obj_t *ta, *proxy_ta, *kb, *focused_field, *size_ta;
static lv_obj_t *username, *password, *repeat_password;
static int countdown, err_log_shown;
static lv_timer_t *done_timer, *progress_timer;
/* The hold of a key or the mouse. Fingers are main.c's: of those on the glass, only one that came down on this button, and after HOLD_AFTER
 * others (before this page, or with another text on it), counts, and it counts until it lifts. */
static uint32_t hold_start, hold_after;
static int hold_fired;
static lv_indev_t *hold_indev;
static lv_obj_t *hold_fill, *hold_label;
#define HOLD_MS 2000
#define HOLD_MARGIN 24

static void redraw(void);

static void on_action(lv_event_t *e)
{
    send_action(lv_event_get_user_data(e), NULL, NULL, NULL, NULL);
}

static void on_lang(lv_event_t *e)
{
    (void)e;
    lang ^= 1;
    send_action("lang", "value", lang ? "en" : "zh", NULL, NULL);
    redraw();
}

static void on_mode(lv_event_t *e)
{
    send_action("mode", "value", lv_event_get_user_data(e), NULL, NULL);
}

/* ---- welcome ---- */

static const char *systems_text(const cJSON *arr, char *buf, size_t n)
{
    buf[0] = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsString(it))
            continue;
        size_t len = strlen(buf);
        snprintf(buf + len, n - len, "%s%s", len ? " · " : "", name_of(SYSTEM_NAMES, it->valuestring));
    }
    return buf[0] ? buf : T(S_NONE);
}

/* "android-linux-macos" -> "Android + Ubuntu + macOS" */
static const char *layout_text(const char *id, char *buf, size_t n)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s", id ? id : "");
    buf[0] = 0;
    for (char *save = NULL, *p = strtok_r(tmp, "-", &save); p; p = strtok_r(NULL, "-", &save)) {
        size_t len = strlen(buf);
        snprintf(buf + len, n - len, "%s%s", len ? " + " : "", name_of(SYSTEM_NAMES, p));
    }
    return buf;
}

static void device_row(lv_obj_t *card, const char *label, const char *value, uint32_t color)
{
    lv_obj_t *row = box(card, 0, 0, 1112, 128, -1, -1, 0, 0);
    lv_obj_t *l = text(row, label, F44, C_MUTED, 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    l = text(row, value, F52, color, 0);
    lv_obj_align(l, LV_ALIGN_RIGHT_MID, 0, 0);
}

/* What an update to another macOS says of it; NULL when it keeps the installed one. */
static const char *change_text(const cJSON *m, char *out, size_t size)
{
    const cJSON *change = cJSON_GetObjectItemCaseSensitive(m, "change");
    const char *from = jstr(change, "from"), *to = jstr(change, "to");
    char versions[96];
    if (!to)
        return NULL;
    snprintf(versions, sizeof versions, "%s%s%s", from ? from : "", from ? " → " : "", to);
    snprintf(out, size, T(S_CHANGE), versions, (int)jnum(change, "gib", 0));
    return out;
}

static void on_reboot(lv_event_t *e)
{
    (void)e;
    countdown = 0;
    send_action("reboot", NULL, NULL, NULL, NULL);
}

static void battery_text(const cJSON *m, char *out, size_t size)
{
    char value[16] = "—";
    double battery = jnum(m, "battery", -1);
    if (battery >= 0 && battery <= 100)
        snprintf(value, sizeof value, "%d%%", (int)battery);
    int plugged = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "charging"));
    snprintf(out, size, "%s%s%s", value, plugged ? " · " : "", plugged ? T(S_PLUGGED) : "");
}

static const char *usb_welcome_text(const cJSON *dev, int cached, uint32_t *color)
{
    double battery = jnum(dev, "battery", -1);
    int plugged = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dev, "charging"));
    if (battery < 0 || battery >= MIN_BATTERY) {
        *color = 0x82DAA4;
        return T(cached ? S_USB_CACHED_OK : S_USB_UNPLUG_OK);
    }
    *color = C_AMBER;
    return T(plugged ? S_USB_LOW_CHARGING : S_USB_LOW_NEED_PWR);
}

static int has_system(const cJSON *dev, const char *name)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(dev, "systems"))
        if (cJSON_IsString(it) && !strcmp(it->valuestring, name))
            return 1;
    return 0;
}

static int low_battery_android(const cJSON *dev)
{
    double battery = jnum(dev, "battery", -1);
    return has_system(dev, "android") && battery >= 0 && battery < MIN_BATTERY;
}

static void on_default_system(lv_event_t *e)
{
    send_action("default_system", "value", lv_event_get_user_data(e), NULL, NULL);
}

static void build_welcome(const cJSON *m)
{
    char a[256], b[256];
    const cJSON *dev = cJSON_GetObjectItemCaseSensitive(m, "device");
    const cJSON *installed = cJSON_GetObjectItemCaseSensitive(m, "installed");
    const cJSON *boot = cJSON_GetObjectItemCaseSensitive(installed, "boot");
    int saved = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(boot, "saved"));
    const cJSON *modes = cJSON_GetObjectItemCaseSensitive(m, "modes");
    const char *version = jstr(m, "version") ? jstr(m, "version") : "";
    const char *macos = jstr(m, "macos") ? jstr(m, "macos") : "";

    lv_obj_t *left = stack(root, LV_FLEX_FLOW_COLUMN, 28);
    lv_obj_align(left, LV_ALIGN_LEFT_MID, M, 0);
    if (!cJSON_IsObject(installed)) {
        text(left, T(S_HERO), F128, C_FG, 1560);
        box(left, 0, 0, 1, 12, -1, -1, 0, 0);
        snprintf(a, sizeof a, "macOS %s", macos);
        text(left, a, F64, C_FG, 0);
        snprintf(a, sizeof a, T(S_PROJECT_VERSION), version);
        text(left, a, F44, C_MUTED, 0);
        box(left, 0, 0, 1, 100, -1, -1, 0, 0);
        lv_obj_t *row = stack(left, LV_FLEX_FLOW_ROW, 40);
        const cJSON *first = cJSON_GetArrayItem(modes, 0);
        button(row, 520, 150, T(S_START), 1, on_mode, (void *)(cJSON_IsString(first) ? first->valuestring : "install"));
        button(row, 360, 150, T(S_OTHER_LANG), 0, on_lang, NULL);
        button(row, 360, 150, T(S_REBOOT_MENU), 0, on_reboot, NULL);
        if (low_battery_android(dev)) {
            lv_obj_t *charge_row = stack(left, LV_FLEX_FLOW_ROW, 32);
            amber_button(charge_row, 680, 140, T(S_REBOOT_CHARGE_ANDROID), on_action, "reboot_android");
        }
    } else {
        text(left, T(S_MAINTAIN), F128, C_FG, 1560);
        layout_text(jstr(installed, "layout"), b, sizeof b);
        int finished = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(installed, "finished"));
        if (finished)
            snprintf(a, sizeof a, T(S_INSTALLED), jstr(installed, "version") ? jstr(installed, "version") : "", b);
        else
            snprintf(a, sizeof a, T(S_UNFINISHED), b);
        text(left, a, F44, C_MUTED, 0);
        snprintf(a, sizeof a, T(S_THIS_RELEASE), version, macos);
        text(left, a, F44, C_MUTED, 0);
        box(left, 0, 0, 1, 40, -1, -1, 0, 0);
        const cJSON *it;
        cJSON_ArrayForEach(it, modes) {
            if (!cJSON_IsString(it))
                continue;
            lv_obj_t *card = box(left, 0, 0, 1500, 190, C_IDLE, C_BDR, 2, 24);
            lv_obj_set_clickable(card, true);
            lv_obj_set_style_bg_color(card, lv_color_hex(C_SEL), LV_STATE_PRESSED);
            lv_obj_set_style_border_color(card, lv_color_hex(C_BDR_SEL), LV_STATE_PRESSED);
            lv_obj_add_event_cb(card, on_mode, LV_EVENT_CLICKED, it->valuestring);
            focusable(card);
            int update = !strcmp(it->valuestring, "update");
            const char *change = update ? change_text(m, b, sizeof b) : NULL;
            const char *now = jstr(installed, "version");
            int repair = update && !change && finished && now && !strcmp(now, version);   /* the same version again */
            snprintf(a, sizeof a, repair ? T(S_REPAIR) : name_of(MODE_NAMES, it->valuestring), version);
            lv_obj_t *l = text(card, a, F64, C_FG, 0);
            lv_obj_set_pos(l, 56, 22);
            l = text(card, change ? change : name_of(MODE_NOTES, it->valuestring), F44, C_MUTED, 0);
            lv_obj_set_pos(l, 56, 112);
        }
        box(left, 0, 0, 1, 12, -1, -1, 0, 0);
        lv_obj_t *row = stack(left, LV_FLEX_FLOW_ROW, 32);
        button(row, 360, 130, T(S_OTHER_LANG), 0, on_lang, NULL);
        if (finished)   /* an installation that stopped is carried on first */
            button(row, 480, 130, T(S_CHECK_UPDATE), 0, on_action, "check_update");
        int menu = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(installed, "start_menu"));   /* a restart shows it */
        button(row, menu && !saved ? 560 : 360, 130, T(saved ? S_RESTART_NOW : menu ? S_START_MENU : S_REBOOT_MENU), 0, on_reboot, NULL);
        int hyperos = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "can_reboot_android"));
        if (finished || hyperos || low_battery_android(dev)) {   /* the row above is full: another network, and the way to HyperOS */
            lv_obj_t *extra = stack(left, LV_FLEX_FLOW_ROW, 32);
            if (finished)
                button(extra, low_battery_android(dev) ? 620 : 700, 130, T(S_CHANGE_NETWORK), 0, on_action, "change_network");
            if (low_battery_android(dev))
                amber_button(extra, 680, 130, T(S_REBOOT_CHARGE_ANDROID), on_action, "reboot_android");
            else if (hyperos)
                button(extra, 560, 130, T(S_REBOOT_HYPEROS), 0, on_action, "reboot_android");
        }
        const cJSON *uc = cJSON_GetObjectItemCaseSensitive(m, "update_check");
        const char *st = jstr(uc, "state");
        if (st && !strcmp(st, "checking")) {
            text(left, T(S_CHECKING), F44, C_MUTED, 1500);
        } else if (st && !strcmp(st, "up_to_date")) {
            snprintf(a, sizeof a, T(S_UP_TO_DATE), jstr(uc, "version") ? jstr(uc, "version") : version);
            text(left, a, F44, C_MUTED, 1500);
        } else if (st && !strcmp(st, "error")) {
            snprintf(a, sizeof a, T(S_CHECK_ERR), jstr(uc, "detail") ? jstr(uc, "detail") : "");
            text(left, a, F44, C_AMBER, 1500);
        }
    }

    lv_obj_t *card = box(root, 0, 0, 1192, LV_SIZE_CONTENT, C_IDLE, C_BDR, 2, 32);
    lv_obj_set_style_pad_all(card, 40, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 0, 0);
    lv_obj_align(card, LV_ALIGN_RIGHT_MID, -M, 0);
    lv_obj_t *t = text(card, T(S_THIS_TABLET), F44, C_MUTED, 0);
    lv_obj_set_style_pad_bottom(t, 24, 0);
    snprintf(a, sizeof a, "%s · %s", T(S_PRODUCT), jstr(dev, "model") ? jstr(dev, "model") : "");
    device_row(card, T(S_MODEL), a, C_FG);
    hline(card, 1112);
    snprintf(a, sizeof a, "%d GB · %d GB", (int)jnum(dev, "ram_gb", 0), (int)jnum(dev, "disk_gb", 0));
    device_row(card, T(S_MEMORY), a, C_FG);
    hline(card, 1112);
    device_row(card, T(S_SYSTEMS), systems_text(cJSON_GetObjectItemCaseSensitive(dev, "systems"), b, sizeof b), C_FG);
    hline(card, 1112);
    battery_text(dev, a, sizeof a);
    device_row(card, T(S_BATTERY), a, C_FG);
    hline(card, 1112);
    uint32_t usb_color = C_FG;
    int host_cached = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "host_cached"));
    const char *usb = usb_welcome_text(dev, host_cached, &usb_color);
    device_row(card, T(S_USB), usb, usb_color);

    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(boot, "systems");
    const char *current = jstr(boot, "default");
    int count = cJSON_GetArraySize(choices);
    if (current && count > 1) {
        hline(card, 1112);
        lv_obj_t *group = stack(card, LV_FLEX_FLOW_COLUMN, 24);
        lv_obj_set_style_pad_top(group, PX(32), 0);
        lv_obj_t *heading = box(group, 0, 0, 1112, 68, -1, -1, 0, 0);
        lv_obj_align(text(heading, T(S_DEFAULT_SYSTEM), F44, C_FG, 0), LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_align(text(heading, T(saved ? S_SAVED : S_AUTO_SAVE), F44, saved ? 0x82DAA4 : 0xACB5C2, 0),
                     LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_t *row = stack(group, LV_FLEX_FLOW_ROW, 24);
        int width = (1112 - (count - 1) * 24) / count;
        const cJSON *it;
        cJSON_ArrayForEach(it, choices) {
            if (!cJSON_IsString(it))
                continue;
            int selected = !strcmp(current, it->valuestring);
            lv_obj_t *choice = button(row, width, 130, name_of(SYSTEM_NAMES, it->valuestring),
                                      0, selected ? NULL : on_default_system, it->valuestring);
            if (selected) {
                lv_obj_set_style_bg_color(choice, lv_color_hex(0x1B283D), 0);
                lv_obj_set_style_border_color(choice, lv_color_hex(0x9CBEFF), 0);
                lv_obj_t *label = lv_obj_get_child(choice, 0);
                lv_obj_align(label, LV_ALIGN_CENTER, (48 + 18) / 2, 0);
                lv_obj_t *mark = box(choice, 0, 0, 48, 48, 0x9CBEFF, -1, 0, 24);
                lv_obj_align_to(mark, label, LV_ALIGN_OUT_LEFT_MID, PX(-18), 0);
                check(mark, 48);
            }
        }
    }
}

/* ---- layouts ---- */

static uint32_t part_color(const char *id)
{
    if (id && !strcmp(id, "macos"))
        return C_BDR_SEL;
    if (id && !strcmp(id, "android"))
        return 0x34A86B;
    if (id && !strcmp(id, "windows"))
        return 0x2F8AE8;
    if (id && !strcmp(id, "linux"))
        return 0xE07A3D;
    return 0x6E7482;
}

static int layout_has(const char *id, const char *sys)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s", id ? id : "");
    for (char *save = NULL, *p = strtok_r(tmp, "-", &save); p; p = strtok_r(NULL, "-", &save))
        if (!strcmp(p, sys))
            return 1;
    return 0;
}

static const cJSON *find_layout(const cJSON *m, const char *id)
{
    const cJSON *opt;
    cJSON_ArrayForEach(opt, cJSON_GetObjectItemCaseSensitive(m, "options"))
        if (jstr(opt, "id") && !strcmp(jstr(opt, "id"), id))
            return opt;
    return NULL;
}

static void compose_layout(int android, int windows, int linux_os, char *out, size_t n)
{
    snprintf(out, n, "%s%s%smacos", android ? "android-" : "", windows ? "windows-" : "", linux_os ? "linux-" : "");
}

static int share_gb_of(const char *id)
{
    for (int i = 0; i < shares; i++)
        if (share[i].id && !strcmp(share[i].id, id))
            return share[i].gb;
    return 0;
}

static void select_layout(const cJSON *m, const char *id)
{
    const cJSON *opt, *p;
    snprintf(sel_layout, sizeof sel_layout, "%s", id);
    shares = resizing = 0;
    cJSON_ArrayForEach(opt, cJSON_GetObjectItemCaseSensitive(m, "options")) {
        if (!jstr(opt, "id") || strcmp(jstr(opt, "id"), sel_layout))
            continue;
        cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(opt, "parts")) {
            const cJSON *system = cJSON_GetArrayItem(p, 0), *gb = cJSON_GetArrayItem(p, 1), *least = cJSON_GetArrayItem(p, 2);
            if (shares == 5 || !cJSON_IsString(system) || !cJSON_IsNumber(gb))
                break;
            share[shares].id = system->valuestring;
            share[shares].gb = gb->valueint;
            share[shares++].least = cJSON_IsNumber(least) ? least->valueint : gb->valueint;
        }
    }
    resizable = 0;
    for (int i = 0; shares > 1 && i < shares; i++)
        resizable |= share[i].gb > share[i].least;
}

static void on_layout_toggle(lv_event_t *e)
{
    const char *sys = lv_event_get_user_data(e);
    int a = layout_has(sel_layout, "android");
    int w = layout_has(sel_layout, "windows");
    int l = layout_has(sel_layout, "linux");
    if (!strcmp(sys, "android"))
        a = !a;
    else if (!strcmp(sys, "windows"))
        w = !w;
    else if (!strcmp(sys, "linux"))
        l = !l;
    char next[64];
    compose_layout(a, w, l, next, sizeof next);
    if (find_layout(cur, next)) {
        select_layout(cur, next);
        redraw();
    }
}

static void on_region(lv_event_t *e)
{
    snprintf(sel_region, sizeof sel_region, "%s", (const char *)lv_event_get_user_data(e));
    redraw();
}

static int entry_fits(void);

static void on_layout_go(lv_event_t *e)
{
    (void)e;
    if (resizing && !entry_fits())
        return;
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "action", "layout");
    cJSON_AddStringToObject(m, "id", sel_layout);
    cJSON_AddStringToObject(m, "region", sel_region);
    if (resizable) {
        cJSON *sizes = cJSON_AddObjectToObject(m, "sizes");
        for (int i = 0; i < shares - 1; i++)
            cJSON_AddNumberToObject(sizes, share[i].id, share[i].gb);
    }
    ui_send(m);
}

/* ---- sizes ---- */

#define BAR_Y 520
#define BAR_W (W - 2 * M)
#define SNAP_GB 8

static lv_obj_t *part_bar[5], *divider[4], *part_number[5], *part_range[5], *size_go;
static int dragged;

static int total_gb(void)
{
    int all = 0;
    for (int i = 0; i < shares; i++)
        all += share[i].gb;
    return all;
}

/* The most a system can be given: all that macOS can spare. */
static int most_gb(int i)
{
    return share[i].gb + share[shares - 1].gb - share[shares - 1].least;
}

static int entry_fits(void)
{
    return entry >= share[entered].least && entry <= most_gb(entered);
}

static void sync_size_input(void)
{
    if (!size_ta)
        return;
    char a[16];
    snprintf(a, sizeof a, "%d", entry);
    if (!strcmp(lv_textarea_get_text(size_ta), a))
        return;
    syncing_size_ta = 1;
    lv_textarea_set_text(size_ta, a);
    syncing_size_ta = 0;
    size_ta_prev_len = strlen(a);
}

static void show_sizes(void)
{
    char a[64];
    int x = 0, before = 0, all = total_gb();
    for (int i = 0; i < shares; i++) {
        int bad = i == entered && !entry_fits();
        before += share[i].gb;
        int end = all > 0 ? (int)((int64_t)BAR_W * before / all) : 0;
        lv_obj_set_x(part_bar[i], x);
        lv_obj_set_width(part_bar[i], end - x);
        if (i < shares - 1)
            lv_obj_set_x(divider[i], M + end - 20);
        x = end;
        snprintf(a, sizeof a, "%d GB", i == entered ? entry : share[i].gb);
        lv_label_set_text(part_number[i], a);
        lv_obj_set_style_text_color(part_number[i], lv_color_hex(bad ? C_AMBER : C_FG), 0);
        if (i < shares - 1)
            snprintf(a, sizeof a, T(S_RANGE), share[i].least, most_gb(i));
        lv_label_set_text(part_range[i], i < shares - 1 ? a : T(S_REST));
        lv_obj_set_style_text_color(part_range[i], lv_color_hex(bad ? C_AMBER : C_MUTED), 0);
    }
    sync_size_input();
    lv_obj_set_style_bg_opa(size_go, entry_fits() ? LV_OPA_COVER : LV_OPA_40, 0);
}

static void enter_size(int i)
{
    entered = i;
    entry = share[i].gb;
    entry_whole = 1;
}

static void on_resize(lv_event_t *e)
{
    (void)e;
    resizing = 1;
    enter_size(0);
    redraw();
}

static void on_resized(lv_event_t *e)
{
    (void)e;
    resizing = 0;
    redraw();
}

static void on_size_card(lv_event_t *e)
{
    enter_size((int)(intptr_t)lv_event_get_user_data(e));
    redraw();
}

/* The divider nearest to the finger follows it, between the least of the systems on its two sides. */
static void on_bar(lv_event_t *e)
{
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    int all = total_gb(), at = (int)((int64_t)(UNITS(p.x) - M) * all / BAR_W), before = 0;
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        dragged = 0;
        for (int i = 0, end = 0, nearest = all; i < shares - 1; i++) {
            end += share[i].gb;
            if (abs(at - end) < nearest) {
                nearest = abs(at - end);
                dragged = i;
            }
        }
    }
    for (int i = 0; i < dragged; i++)
        before += share[i].gb;
    int pair = share[dragged].gb + share[dragged + 1].gb, gb = (at - before + SNAP_GB / 2) / SNAP_GB * SNAP_GB;
    if (gb > pair - share[dragged + 1].least)
        gb = pair - share[dragged + 1].least;
    if (gb < share[dragged].least)
        gb = share[dragged].least;
    share[dragged].gb = gb;
    share[dragged + 1].gb = pair - gb;
    enter_size(entered);
    show_sizes();
}

static void on_digit(lv_event_t *e)
{
    lv_obj_t *bm = lv_event_get_target(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(bm);
    const char *k = id == LV_BUTTONMATRIX_BUTTON_NONE ? NULL : lv_buttonmatrix_get_button_text(bm, id);
    if (!k)
        return;
    if (!strcmp(k, "←"))
        entry /= 10;
    else if (entry_whole || entry < 1000)
        entry = (entry_whole ? 0 : entry * 10) + atoi(k);
    entry_whole = 0;
    if (entry_fits()) {
        share[shares - 1].gb += share[entered].gb - entry;
        share[entered].gb = entry;
    }
    show_sizes();
}

static void on_size_card_focused(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (drawing || idx == entered)
        return;
    enter_size(idx);
    redraw();
}

static void on_size_ta_changed(lv_event_t *e)
{
    (void)e;
    if (syncing_size_ta || !size_ta)
        return;
    const char *s = lv_textarea_get_text(size_ta);
    size_t len = s ? strlen(s) : 0;
    if (entry_whole) {
        entry_whole = 0;
        if (len > size_ta_prev_len && s) {
            uint32_t pos = lv_textarea_get_cursor_pos(size_ta);
            char ch = s[pos > 0 && pos <= len ? pos - 1 : len - 1];
            char one[2] = { ch, 0 };
            syncing_size_ta = 1;
            lv_textarea_set_text(size_ta, one);
            syncing_size_ta = 0;
            size_ta_prev_len = 1;
            entry = atoi(one);
        } else {
            size_ta_prev_len = len;
            entry = len ? atoi(s) : 0;
        }
    } else {
        size_ta_prev_len = len;
        entry = len ? atoi(s) : 0;
    }
    if (entry_fits()) {
        share[shares - 1].gb += share[entered].gb - entry;
        share[entered].gb = entry;
    }
    show_sizes();
}

static void on_size_ta_ready(lv_event_t *e)
{
    (void)e;
    if (entry_fits())
        on_layout_go(NULL);
}

static lv_obj_t *keys(const char *const *map, const lv_buttonmatrix_ctrl_t *ctrl, int x, int y, int w, int h, lv_event_cb_t cb);

static void build_sizes(void)
{
    static const char *const DIGITS[] = { "1", "2", "3", "\n", "4", "5", "6", "\n", "7", "8", "9", "\n", "←", "0", "" };
    int compact = shares >= 5;
    int gap = compact ? 32 : 48;
    int pad_x = compact ? 36 : 56;
    lv_obj_set_pos(text(root, T(S_RESIZE_TITLE), F96, C_FG, 0), M, 200);
    lv_obj_set_pos(text(root, T(S_RESIZE_NOTE), F44, C_MUTED, 0), M, 345);

    lv_obj_t *bar = box(root, M, BAR_Y, BAR_W, 200, C_WELL, -1, 0, 32);
    lv_obj_set_style_clip_corner(bar, true, 0);
    lv_obj_set_clickable(bar, true);
    lv_obj_set_ext_click_area(bar, 60);
    lv_obj_add_event_cb(bar, on_bar, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(bar, on_bar, LV_EVENT_PRESSING, NULL);
    int cw = (BAR_W - (shares - 1) * gap) / shares;
    for (int i = 0; i < shares; i++) {
        int sel = i == entered;
        part_bar[i] = box(bar, 0, 0, 0, 200, (int32_t)part_color(share[i].id), -1, 0, 0);
        lv_obj_set_clickable(part_bar[i], false);
        if (i < shares - 1) {
            divider[i] = box(root, 0, BAR_Y - 30, 40, 260, C_FG, C_BG, 8, 20);
            lv_obj_set_clickable(divider[i], false);
        }
        lv_obj_t *card = box(root, M + i * (cw + gap), 820, cw, 330, sel ? C_SEL : i < shares - 1 ? C_IDLE : -1,
                             sel ? C_BDR_SEL : C_BDR, sel ? 5 : 2, 32);
        if (i < shares - 1) {
            lv_obj_set_clickable(card, true);
            lv_obj_add_event_cb(card, on_size_card, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        }
        box(card, pad_x, 58, 36, 36, (int32_t)part_color(share[i].id), -1, 0, 18);
        lv_obj_set_pos(text(card, name_of(SYSTEM_NAMES, share[i].id), F44, C_FG, 0), pad_x + 52, 44);
        part_number[i] = text(card, "", compact ? F64 : F96, C_FG, 0);
        lv_obj_set_pos(part_number[i], pad_x, compact ? 124 : 110);
        part_range[i] = text(card, "", compact ? F36 : F44, C_MUTED, 0);
        lv_obj_set_pos(part_range[i], pad_x, 238);
        if (sel && i < shares - 1) {
            char init[16];
            snprintf(init, sizeof init, "%d", entry);
            size_ta = lv_textarea_create(card);
            lv_obj_set_pos(size_ta, cw - pad_x - 160, 214);
            lv_obj_set_size(size_ta, 160, 76);
            lv_textarea_set_one_line(size_ta, true);
            lv_textarea_set_accepted_chars(size_ta, "0123456789");
            lv_textarea_set_max_length(size_ta, 4);
            lv_obj_set_click_focusable(size_ta, false);
            lv_obj_set_style_text_font(size_ta, font[F36], 0);
            lv_obj_set_style_text_color(size_ta, lv_color_hex(C_FG), 0);
            lv_obj_set_style_text_align(size_ta, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_bg_color(size_ta, lv_color_hex(C_WELL), 0);
            lv_obj_set_style_bg_opa(size_ta, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(size_ta, lv_color_hex(C_BDR_SEL), 0);
            lv_obj_set_style_border_width(size_ta, 2, 0);
            lv_obj_set_style_radius(size_ta, 16, 0);
            lv_obj_set_style_pad_hor(size_ta, 12, 0);
            lv_obj_set_style_pad_ver(size_ta, 14, 0);
            lv_obj_set_style_border_color(size_ta, lv_color_hex(C_FG), LV_PART_CURSOR | LV_STATE_FOCUSED);
            lv_obj_set_style_border_width(size_ta, 3, LV_PART_CURSOR | LV_STATE_FOCUSED);
            lv_obj_set_style_border_side(size_ta, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR | LV_STATE_FOCUSED);
            syncing_size_ta = 1;
            lv_textarea_set_text(size_ta, init);
            syncing_size_ta = 0;
            size_ta_prev_len = strlen(init);
            lv_obj_add_event_cb(size_ta, on_size_ta_changed, LV_EVENT_VALUE_CHANGED, NULL);
            lv_obj_add_event_cb(size_ta, on_size_ta_ready, LV_EVENT_READY, NULL);
            if (input_group)
                lv_group_add_obj(input_group, size_ta);
            lv_obj_add_state(size_ta, LV_STATE_FOCUSED);
        } else if (i < shares - 1 && input_group) {
            focusable(card);
            lv_obj_add_event_cb(card, on_size_card_focused, LV_EVENT_FOCUSED, (void *)(intptr_t)i);
        }
    }
    if (size_ta && input_group)
        lv_group_focus_obj(size_ta);
    keys(DIGITS, NULL, W / 2 - 650, 1210, 1300, 720, on_digit);
    lv_obj_set_pos(button(root, 360, 150, T(S_BACK), 0, on_resized, NULL), M, 1990);
    size_go = button(root, 560, 150, T(S_CONTINUE), 1, on_layout_go, NULL);
    lv_obj_set_pos(size_go, W - M - 560, 1990);
    show_sizes();
}

static void layout_parts_text(const cJSON *opt, int use_share, char *out, size_t n, double *total_out)
{
    const cJSON *p;
    double total = 0;
    int k = 0;
    out[0] = 0;
    cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(opt, "parts")) {
        const cJSON *pid = cJSON_GetArrayItem(p, 0), *v = cJSON_GetArrayItem(p, 1);
        double gb = use_share && k < shares ? share[k].gb : cJSON_IsNumber(v) ? v->valuedouble : 0;
        k++;
        total += gb;
        size_t len = strlen(out);
        snprintf(out + len, n - len, "%s%s %d GB", len ? "  ·  " : "",
                 name_of(SYSTEM_NAMES, cJSON_IsString(pid) ? pid->valuestring : "?"), (int)gb);
    }
    if (total_out)
        *total_out = total;
}

static void draw_preview_bar(lv_obj_t *parent, int x, int y, int bw, int bh, const cJSON *opt, int use_share, double total)
{
    const cJSON *parts = cJSON_GetObjectItemCaseSensitive(opt, "parts"), *p;
    int n = cJSON_GetArraySize(parts), k = 0, px = 0;
    lv_obj_t *bar = box(parent, x, y, bw, bh, C_WELL, -1, 0, bh / 2);
    lv_obj_set_style_clip_corner(bar, true, 0);
    cJSON_ArrayForEach(p, parts) {
        const cJSON *pid = cJSON_GetArrayItem(p, 0), *v = cJSON_GetArrayItem(p, 1);
        double gb = use_share && k < shares ? share[k].gb : cJSON_IsNumber(v) ? v->valuedouble : 0;
        int w = (++k == n || total <= 0) ? bw - px : (int)(bw * gb / total);
        if (w > 8)
            box(bar, px, 0, w - (k == n ? 0 : 6), bh, part_color(cJSON_IsString(pid) ? pid->valuestring : NULL), -1, 0, 0);
        px += w;
    }
}

static void build_layouts(const cJSON *m)
{
    char a[256], b[128];
    if (resizing) {
        build_sizes();
        return;
    }
    lv_obj_t *l = text(root, T(S_LAYOUT_TITLE), F96, C_FG, 0);
    lv_obj_set_pos(l, M, 190);

    const cJSON *opts = cJSON_GetObjectItemCaseSensitive(m, "options");
    const cJSON *sel_opt = find_layout(m, sel_layout);
    int multi = cJSON_GetArraySize(opts) > 1;
    if (multi) {
        struct { const char *id; int title, note, locked; } cards[4] = {
            { "android", S_OS_KEEP_HYPEROS, S_OS_KEEP_HYPEROS_NOTE, 0 },
            { "windows", S_OS_RESERVE_WINDOWS, S_OS_RESERVE_WINDOWS_NOTE, 0 },
            { "linux", S_OS_RESERVE_UBUNTU, S_OS_RESERVE_UBUNTU_NOTE, 0 },
            { "macos", S_OS_REQUIRED_MACOS, S_OS_REQUIRED_MACOS_NOTE, 1 },
        };
        int gap = 36, cw = (W - 2 * M - 3 * gap) / 4, ch = 420;
        int has_a = layout_has(sel_layout, "android");
        int has_w = layout_has(sel_layout, "windows");
        int has_l = layout_has(sel_layout, "linux");
        for (int i = 0; i < 4; i++) {
            int on = cards[i].locked || layout_has(sel_layout, cards[i].id);
            char target[64];
            compose_layout(!strcmp(cards[i].id, "android") ? !has_a : has_a,
                           !strcmp(cards[i].id, "windows") ? !has_w : has_w,
                           !strcmp(cards[i].id, "linux") ? !has_l : has_l, target, sizeof target);
            int allowed = !cards[i].locked && find_layout(m, target) != NULL;
            lv_obj_t *card = box(root, M + i * (cw + gap), 360, cw, ch,
                                 on ? C_SEL : C_IDLE, on ? (int32_t)part_color(cards[i].id) : C_BDR, on ? 4 : 2, 32);
            if (allowed) {
                lv_obj_set_clickable(card, true);
                lv_obj_add_event_cb(card, on_layout_toggle, LV_EVENT_CLICKED, (void *)cards[i].id);
                focusable(card);
            }
            lv_obj_t *mark = box(card, 44, 48, 56, 56, on ? (int32_t)part_color(cards[i].id) : C_WELL,
                                 on ? -1 : C_BDR, 2, 28);
            if (on)
                check(mark, 56);
            lv_obj_set_pos(text(card, T(cards[i].title), F52, on ? C_FG : C_MUTED, cw - 156), 120, 44);
            if (on)
                snprintf(a, sizeof a, "%d GB", share_gb_of(cards[i].id));
            else
                snprintf(a, sizeof a, "%s", T(S_OS_OFF));
            lv_obj_set_pos(text(card, a, F64, on ? C_FG : C_MUTED, 0), 44, 152);
            lv_obj_set_pos(text(card, T(!allowed && !cards[i].locked ? S_OS_NO_ANDROID_NOTE : cards[i].note),
                                F36, !allowed && !cards[i].locked ? C_AMBER : C_MUTED, cw - 88), 44, 260);
        }
    }

    if (sel_opt) {
        double total = 0;
        int py = multi ? 860 : 400;
        int ph = multi ? 480 : 560;
        lv_obj_t *preview = box(root, M, py, W - 2 * M, ph, C_IDLE, C_BDR, 2, 32);
        l = text(preview, layout_text(sel_layout, b, sizeof b), F64, C_FG, 0);
        lv_obj_set_pos(l, 64, 52);
        layout_parts_text(sel_opt, 1, a, sizeof a, &total);
        snprintf(b, sizeof b, T(S_TOTAL_GB), (int)total);
        lv_obj_align(text(preview, b, F44, C_MUTED, 0), LV_ALIGN_TOP_RIGHT, -64, 62);
        lv_obj_set_pos(text(preview, a, F44, C_MUTED, W - 2 * M - 128), 64, 162);
        draw_preview_bar(preview, 64, 272, W - 2 * M - 128, 92, sel_opt, 1, total);
        lv_obj_t *legend = stack(preview, LV_FLEX_FLOW_ROW, 40);
        lv_obj_set_pos(legend, 64, 402);
        for (int i = 0; i < shares; i++) {
            lv_obj_t *item = stack(legend, LV_FLEX_FLOW_ROW, 14);
            box(item, 0, 0, 26, 26, (int32_t)part_color(share[i].id), -1, 0, 13);
            snprintf(a, sizeof a, "%s %d GB", name_of(SYSTEM_NAMES, share[i].id), share[i].gb);
            text(item, a, F36, C_FG, 0);
        }
    }

    l = text(root, T(S_REGION), F44, C_MUTED, 0);
    lv_obj_set_pos(l, M, 1480);
    lv_obj_t *row = stack(root, LV_FLEX_FLOW_ROW, 28);
    lv_obj_set_pos(row, M, 1568);
    const cJSON *r;
    cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(m, "regions")) {
        if (!cJSON_IsString(r))
            continue;
        int sel = !strcmp(r->valuestring, sel_region);
        lv_obj_t *chip = box(row, 0, 0, LV_SIZE_CONTENT, 128, sel ? C_SEL : C_IDLE, sel ? C_BDR_SEL : C_BDR, sel ? 4 : 2, 64);
        lv_obj_set_style_pad_hor(chip, 52, 0);
        lv_obj_set_clickable(chip, true);
        lv_obj_add_event_cb(chip, on_region, LV_EVENT_CLICKED, r->valuestring);
        focusable(chip);
        lv_obj_center(text(chip, name_of(REGION_NAMES, r->valuestring), F44, sel ? C_FG : C_MUTED, 0));
    }

    lv_obj_t *bk = button(root, 360, 150, T(S_BACK), 0, on_action, "back");
    lv_obj_set_pos(bk, M, 1980);
    if (resizable)
        lv_obj_set_pos(button(root, 480, 150, T(S_RESIZE), 0, on_resize, NULL), W - M - 560 - 40 - 480, 1980);
    lv_obj_t *go = button(root, 560, 150, T(S_CONTINUE), 1, on_layout_go, NULL);
    lv_obj_set_pos(go, W - M - 560, 1980);
}

/* ---- wifi ---- */

#define KB_LOWER 0
#define KB_UPPER 1
#define KB_SYMBOL 2

static const char *const KB_MAP[3][50] = {
    { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
      "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
      "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
      "⇧", "z", "x", "c", "v", "b", "n", "m", "←", "\n",
      "#+=", " ", ".", "-", "_", "" },
    { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
      "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
      "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
      "⇧", "Z", "X", "C", "V", "B", "N", "M", "←", "\n",
      "#+=", " ", ".", "-", "_", "" },
    { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
      "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "\n",
      "-", "_", "=", "+", "[", "]", "{", "}", ";", ":", "\n",
      "'", "\"", ",", ".", "/", "?", "\\", "|", "~", "←", "\n",
      "ABC", " ", "<", ">", "`", "" },
};
#define WD(n) ((lv_buttonmatrix_ctrl_t)(n))
static const lv_buttonmatrix_ctrl_t KB_CTRL[3][45] = {
    { WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(3), WD(2), WD(2), WD(2), WD(2), WD(2), WD(2), WD(2), WD(3),
      WD(2), WD(7), WD(1), WD(1), WD(1) },
    { WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(3) | LV_BUTTONMATRIX_CTRL_CHECKED, WD(2), WD(2), WD(2), WD(2), WD(2), WD(2), WD(2), WD(3),
      WD(2), WD(7), WD(1), WD(1), WD(1) },
    { WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1), WD(1),
      WD(2), WD(7), WD(1), WD(1), WD(1) },
};

static void on_connect(lv_event_t *e);
static void on_account(lv_event_t *e);

static void on_key(lv_event_t *e)
{
    lv_obj_t *bm = lv_event_get_target(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(bm);
    if (id == LV_BUTTONMATRIX_BUTTON_NONE || !focused_field)
        return;
    const char *k = lv_buttonmatrix_get_button_text(bm, id);
    if (!k)
        return;
    if (!strcmp(k, "⇧"))
        kb_mode = kb_mode == KB_UPPER ? KB_LOWER : KB_UPPER;
    else if (!strcmp(k, "#+="))
        kb_mode = KB_SYMBOL;
    else if (!strcmp(k, "ABC"))
        kb_mode = KB_LOWER;
    else if (!strcmp(k, "←"))
        lv_textarea_delete_char(focused_field);
    else
        lv_textarea_add_text(focused_field, k);
    lv_buttonmatrix_set_map(bm, KB_MAP[kb_mode]);
    lv_buttonmatrix_set_ctrl_map(bm, KB_CTRL[kb_mode]);
}

static void on_field_text(lv_event_t *e)
{
    snprintf(lv_event_get_user_data(e), FIELD_MAX, "%s", lv_textarea_get_text(lv_event_get_target(e)));
}

static void on_field_focused(lv_event_t *e)
{
    if (drawing)
        return;
    lv_obj_t *t = lv_event_get_target(e);
    if (focused_field && focused_field != t)
        lv_obj_remove_state(focused_field, LV_STATE_FOCUSED);
    focused_field = t;
    typing_proxy = t == proxy_ta;
}

static void on_field_ready(lv_event_t *e)
{
    lv_obj_t *t = lv_event_get_target(e);
    if (!strcmp(cur_screen, "wifi")) {
        if (sel_ssid[0])
            on_connect(NULL);
    } else if (!strcmp(cur_screen, "account")) {
        if (t == username && password) {
            if (focused_field)
                lv_obj_remove_state(focused_field, LV_STATE_FOCUSED);
            focused_field = password;
            if (input_group)
                lv_group_focus_obj(password);
            lv_obj_add_state(password, LV_STATE_FOCUSED);
        } else if (t == password && repeat_password) {
            if (focused_field)
                lv_obj_remove_state(focused_field, LV_STATE_FOCUSED);
            focused_field = repeat_password;
            if (input_group)
                lv_group_focus_obj(repeat_password);
            lv_obj_add_state(repeat_password, LV_STATE_FOCUSED);
        } else if (t == repeat_password) {
            on_account(NULL);
        }
    }
}

/* The keyboard types into the field tapped last. */
static void on_field_tap(lv_event_t *e)
{
    lv_obj_t *target = lv_event_get_target(e);
    int need_redraw = target == proxy_ta && !kb;
    if (focused_field)
        lv_obj_remove_state(focused_field, LV_STATE_FOCUSED);
    focused_field = target;
    typing_proxy = target == proxy_ta;
    if (need_redraw) {
        redraw();
        return;
    }
    if (input_group)
        lv_group_focus_obj(focused_field);
    lv_obj_add_state(focused_field, LV_STATE_FOCUSED);
}

/* A one-line text field over BUF, with a cursor while focused. Focus is set here, not by LVGL's click focus, which
 * a key tap would take away. */
static lv_obj_t *field_ex(int x, int y, int w, char *buf, int focused, int in_group)
{
    lv_obj_t *t = lv_textarea_create(root);
    lv_obj_set_pos(t, x, y);
    lv_obj_set_size(t, w, 140);
    lv_textarea_set_one_line(t, true);
    lv_obj_set_click_focusable(t, false);
    lv_obj_set_style_text_font(t, font[F52], 0);
    lv_obj_set_style_text_color(t, lv_color_hex(C_FG), 0);
    lv_obj_set_style_text_color(t, lv_color_hex(C_MUTED), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_bg_color(t, lv_color_hex(C_WELL), 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(t, lv_color_hex(C_BDR), 0);
    lv_obj_set_style_border_width(t, 2, 0);
    lv_obj_set_style_radius(t, 24, 0);
    lv_obj_set_style_pad_hor(t, 36, 0);
    lv_obj_set_style_pad_ver(t, 36, 0);
    lv_obj_set_style_border_color(t, lv_color_hex(C_FG), LV_PART_CURSOR | LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(t, 4, LV_PART_CURSOR | LV_STATE_FOCUSED);
    lv_obj_set_style_border_side(t, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR | LV_STATE_FOCUSED);
    lv_obj_set_style_anim_duration(t, 500, LV_PART_CURSOR);
    if (buf) {
        lv_textarea_set_text(t, buf);
        lv_obj_add_event_cb(t, on_field_text, LV_EVENT_VALUE_CHANGED, buf);
    }
    if (in_group && input_group)
        lv_group_add_obj(input_group, t);
    else
        lv_group_remove_obj(t);
    lv_obj_add_event_cb(t, on_field_focused, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(t, on_field_ready, LV_EVENT_READY, NULL);
    if (focused) {
        focused_field = t;
        if (in_group && input_group)
            lv_group_focus_obj(t);
        lv_obj_add_state(t, LV_STATE_FOCUSED);
    } else {
        lv_obj_remove_state(t, LV_STATE_FOCUSED);
    }
    lv_obj_add_event_cb(t, on_field_tap, LV_EVENT_CLICKED, NULL);
    return t;
}

static lv_obj_t *field(int x, int y, int w, char *buf, int focused)
{
    return field_ex(x, y, w, buf, focused, 1);
}

static void on_ssid(lv_event_t *e)
{
    const char *s = lv_event_get_user_data(e);
    if (strcmp(s, sel_ssid)) {
        psk[0] = 0;
        typing_proxy = 0;
    }
    snprintf(sel_ssid, sizeof sel_ssid, "%s", s);
    redraw();
}

static int selected_wifi_is_open(const cJSON *m)
{
    if (!sel_ssid[0])
        return 0;
    const cJSON *n;
    cJSON_ArrayForEach(n, cJSON_GetObjectItemCaseSensitive(m, "networks")) {
        const char *ssid = jstr(n, "ssid");
        if (ssid && !strcmp(ssid, sel_ssid))
            return !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(n, "secure"));
    }
    return 0;
}

static void on_show(lv_event_t *e)
{
    (void)e;
    psk_shown ^= 1;
    redraw();
}

static void on_connect(lv_event_t *e)
{
    (void)e;
    if (!sel_ssid[0] || connecting)
        return;
    snprintf(tried_ssid, sizeof tried_ssid, "%s", sel_ssid);
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "action", "wifi_connect");
    cJSON_AddStringToObject(m, "ssid", sel_ssid);
    cJSON_AddStringToObject(m, "psk", psk);
    cJSON_AddStringToObject(m, "proxy", proxy);
    ui_send(m);
}

static void signal_bars(lv_obj_t *p, int level)
{
    for (int i = 0; i < 4; i++)
        box(p, 48 + i * 18, 82 - (i + 1) * 14, 12, (i + 1) * 14, i < level ? C_FG : C_BDR, -1, 0, 3);
}

static void keyboard(void);

static void build_wifi(const cJSON *m)
{
    char a[256], size[32];
    const char *joining = jstr(m, "connecting");
    const char *error = jstr(m, "error");
    connecting = joining != NULL;
    if (connecting)
        snprintf(sel_ssid, sizeof sel_ssid, "%s", joining);

    lv_obj_t *l = text(root, T(S_WIFI_TITLE), F96, C_FG, 0);
    lv_obj_set_pos(l, M, 190);
    double mib = jnum(m, "download_mib", 0);
    snprintf(size, sizeof size, mib < 1024 ? "%.0f MiB" : "%.1f GiB", mib < 1024 ? mib : mib / 1024);
    snprintf(a, sizeof a, T(S_WIFI_NEED), size);
    l = text(root, a, F44, C_MUTED, 0);
    lv_obj_set_pos(l, M, 330);
    lv_obj_t *scan = button(root, 300, 120, T(S_SCAN), 0, on_action, "wifi_scan");
    lv_obj_set_pos(scan, M + 1500 - 300, 200);
    /* The backend answers one action at a time: a tap during the attempt would act on the screen after it. */
    if (connecting)
        disable(scan);
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "can_back"))) {
        lv_obj_t *bk = button(root, 300, 120, T(S_BACK), 0, on_action, "back");
        lv_obj_set_pos(bk, M + 1500 - 300 - 28 - 300, 200);
        if (connecting)
            disable(bk);
    }

    lv_obj_t *list = box(root, M, 450, 1500, 760, C_IDLE, C_BDR, 2, 28);
    lv_obj_set_scrollable(list, true);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_style_pad_all(list, 16, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 8, 0);
    const cJSON *nets = cJSON_GetObjectItemCaseSensitive(m, "networks"), *n;
    if (cJSON_GetArraySize(nets) == 0)
        lv_obj_center(text(list, T(S_NO_NETWORKS), F44, C_MUTED, 0));
    cJSON_ArrayForEach(n, nets) {
        const char *ssid = jstr(n, "ssid");
        if (!ssid)
            continue;
        int sel = !strcmp(ssid, sel_ssid);
        lv_obj_t *row = box(list, 0, 0, 1464, 128, sel ? C_SEL : -1, sel ? C_BDR_SEL : -1, 3, 20);
        lv_obj_set_clickable(row, !connecting);
        lv_obj_set_style_bg_color(row, lv_color_hex(C_SEL), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, on_ssid, LV_EVENT_CLICKED, (void *)ssid);
        if (!connecting)
            focusable(row);
        signal_bars(row, (int)jnum(n, "signal", 0));
        l = text(row, ssid, F52, C_FG, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(l, 1080);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 160, 0);
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(n, "secure")))
            lv_obj_align(text(row, T(S_OPEN), F44, C_MUTED, 0), LV_ALIGN_RIGHT_MID, -40, 0);
    }

    int rx = 1820, rw = W - M - rx;
    int is_open = selected_wifi_is_open(m);
    l = text(root, T(S_NETWORK), F44, C_MUTED, 0);
    lv_obj_set_pos(l, rx, 200);
    l = text(root, sel_ssid[0] ? sel_ssid : T(S_PICK_NETWORK), F64, sel_ssid[0] ? C_FG : C_MUTED, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(l, rw);
    lv_obj_set_pos(l, rx, 260);
    int go_y = 910, status_y = 1100;
    if (is_open) {
        lv_obj_t *note = box(root, rx, 410, rw, 120, 0x14241C, 0x2B6B49, 2, 24);
        lv_obj_align(text(note, T(S_OPEN_WIFI_NOTE), F44, 0x86EFAC, 0), LV_ALIGN_LEFT_MID, 36, 0);
        go_y = 570;
        status_y = 1040;
        l = text(root, T(S_PROXY), F44, C_MUTED, 0);
        lv_obj_set_pos(l, rx, 780);
        proxy_ta = field_ex(rx, 850, rw, proxy, typing_proxy, typing_proxy);
        lv_textarea_set_placeholder_text(proxy_ta, T(S_PROXY_HINT));
    } else {
        l = text(root, T(S_PASSWORD), F44, C_MUTED, 0);
        lv_obj_set_pos(l, rx, 400);
        ta = field(rx, 470, rw - 300, psk, !typing_proxy);
        lv_textarea_set_password_bullet(ta, "•");
        lv_textarea_set_password_mode(ta, !psk_shown);
        lv_obj_t *show = button(root, 276, 140, T(psk_shown ? S_HIDE : S_SHOW), 0, on_show, NULL);
        lv_obj_set_pos(show, W - M - 276, 470);
        l = text(root, T(S_PROXY), F44, C_MUTED, 0);
        lv_obj_set_pos(l, rx, 650);
        proxy_ta = field(rx, 720, rw, proxy, typing_proxy);
        lv_textarea_set_placeholder_text(proxy_ta, T(S_PROXY_HINT));
    }

    lv_obj_t *go = button(root, rw, 150, T(S_CONNECT), 1, on_connect, NULL);
    lv_obj_set_pos(go, rx, go_y);
    if (!sel_ssid[0] || connecting)
        disable(go);
    if (connecting)
        snprintf(a, sizeof a, T(S_CONNECTING), joining);
    else if (error && !strcmp(sel_ssid, tried_ssid))
        snprintf(a, sizeof a, "%s", !strcmp(error, "auth") ? T(S_ERR_AUTH) : !strcmp(error, "dhcp") ? T(S_ERR_DHCP) :
                                     !strcmp(error, "dns") ? T(S_ERR_DNS) : !strcmp(error, "proxy") ? T(S_ERR_PROXY) :
                                     !strcmp(error, "timeout") ? T(S_ERR_TIMEOUT) : error);
    else
        a[0] = 0;
    l = text(root, a, F44, connecting ? C_FG : C_AMBER, rw);
    lv_obj_set_pos(l, rx, status_y);

    if (!is_open || typing_proxy)
        keyboard();
    if (input_group && focused_field && lv_obj_get_group(focused_field) == input_group)
        lv_group_focus_obj(focused_field);
    else if (input_group && is_open && sel_ssid[0] && !connecting)
        lv_group_focus_obj(go);
}

static lv_obj_t *keys(const char *const *map, const lv_buttonmatrix_ctrl_t *ctrl, int x, int y, int w, int h, lv_event_cb_t cb)
{
    lv_obj_t *k = lv_buttonmatrix_create(root);
    lv_obj_set_click_focusable(k, false);
    lv_group_remove_obj(k);
    lv_obj_set_pos(k, x, y);
    lv_obj_set_size(k, w, h);
    lv_obj_set_style_pad_all(k, 0, 0);
    lv_obj_set_style_pad_row(k, 20, 0);
    lv_obj_set_style_pad_column(k, 20, 0);
    lv_obj_set_style_bg_opa(k, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(k, 0, 0);
    lv_obj_set_style_bg_color(k, lv_color_hex(C_IDLE), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(k, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_border_color(k, lv_color_hex(C_BDR), LV_PART_ITEMS);
    lv_obj_set_style_border_width(k, 2, LV_PART_ITEMS);
    lv_obj_set_style_radius(k, 20, LV_PART_ITEMS);
    lv_obj_set_style_text_font(k, font[F64], LV_PART_ITEMS);
    lv_obj_set_style_text_color(k, lv_color_hex(C_FG), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(k, lv_color_hex(C_SEL), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(k, lv_color_hex(C_FG), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(k, lv_color_hex(C_BG), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_buttonmatrix_set_map(k, map);
    if (ctrl)
        lv_buttonmatrix_set_ctrl_map(k, ctrl);
    lv_obj_add_event_cb(k, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return k;
}

static void keyboard(void)
{
    kb = keys(KB_MAP[kb_mode], KB_CTRL[kb_mode], M, 1250, W - 2 * M, 960, on_key);
}

static void on_account(lv_event_t *e)
{
    cJSON *m = cJSON_CreateObject();

    (void)e;
    cJSON_AddStringToObject(m, "action", "account");
    cJSON_AddStringToObject(m, "user", lv_textarea_get_text(username));
    cJSON_AddStringToObject(m, "password", lv_textarea_get_text(password));
    cJSON_AddStringToObject(m, "confirm", lv_textarea_get_text(repeat_password));
    ui_send(m);
}

static void build_account(const cJSON *m)
{
    const char *error = jstr(m, "error");
    int right = 1820, width = W - M - right;

    lv_obj_set_pos(text(root, T(S_ACCOUNT), F96, C_FG, 0), M, 200);
    lv_obj_set_pos(text(root, "piano / piano", F64, C_FG, 0), M, 480);
    lv_obj_set_pos(text(root, T(S_PUBLIC), F44, C_AMBER, 1400), M, 590);
    lv_obj_set_pos(button(root, 800, 140, T(S_DEFAULT), 0, on_action, "default_account"), M, 760);
    lv_obj_set_pos(button(root, 360, 140, T(S_BACK), 0, on_action, "back"), M, 990);
    username = field(right, 200, width, NULL, 1);
    password = field(right, 400, width, NULL, 0);
    repeat_password = field(right, 600, width, NULL, 0);
    lv_textarea_set_placeholder_text(username, T(S_USER));
    lv_textarea_set_placeholder_text(password, T(S_PASSWORD));
    lv_textarea_set_placeholder_text(repeat_password, T(S_REPEAT));
    lv_textarea_set_password_mode(password, true);
    lv_textarea_set_password_mode(repeat_password, true);
    if (error)
        lv_obj_set_pos(text(root, T(!strcmp(error, "user") ? S_BAD_USER :
                                    !strcmp(error, "reserved") ? S_RESERVED : S_BAD_PASSWORD),
                            F44, C_AMBER, width), right, 780);
    lv_obj_set_pos(button(root, width, 140, T(S_CONTINUE), 1, on_account, NULL), right, 990);
    keyboard();
}

/* ---- confirm ---- */

static int indev_alive(lv_indev_t *target)
{
    for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in))
        if (in == target)
            return 1;
    return 0;
}

static void hold_reset(void)
{
    hold_start = 0;
    hold_indev = NULL;
    hold_after = ui_touch_contacts();
}

static void hold_tick(lv_timer_t *t)
{
    (void)t;
    if (!hold_fill || hold_fired)
        return;
    lv_obj_t *hold = lv_obj_get_parent(hold_fill);
    lv_area_t a;
    int down;
    lv_obj_get_coords(hold, &a);
    lv_area_increase(&a, PX(HOLD_MARGIN), PX(HOLD_MARGIN));
    uint32_t e = ui_touch_held(&a, hold_after, &down);
    if (hold_start && (!hold_indev || !indev_alive(hold_indev) || lv_indev_get_state(hold_indev) != LV_INDEV_STATE_PRESSED))
        hold_start = 0;
    if (hold_start) {
        e = lv_tick_elaps(hold_start);
        down = 1;
    }
    int32_t full = UNITS(lv_obj_get_width(hold));
    lv_obj_set_width(hold_fill, (int32_t)((int64_t)full * (e > HOLD_MS ? HOLD_MS : e) / HOLD_MS));
    if (e >= HOLD_MS && down) {
        hold_fired = 1;
        lv_label_set_text(hold_label, T(S_STARTING));
        send_action("confirm", NULL, NULL, NULL, NULL);
    }
}

static void on_hold(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (hold_fired || ui_touch_is(lv_indev_active()))
        return;
    if (c == LV_EVENT_PRESSED) {
        hold_indev = lv_indev_active();
        hold_start = lv_tick_get();
        if (!hold_start)
            hold_start = 1;
    } else {
        hold_start = 0;
    }
}

/* The systems whose partitions this installation creates and leaves empty for their own projects. */
static int reserves(const cJSON *m, const char *system)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(m, "reserved"))
        if (cJSON_IsString(it) && !strcmp(it->valuestring, system))
            return 1;
    return 0;
}

static void list_items(lv_obj_t *p, const cJSON *arr, uint32_t color)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, arr) if (cJSON_IsString(it)) {
        char a[160];
        snprintf(a, sizeof a, "•  %s", name_of(DATA_NAMES, it->valuestring));
        text(p, a, F52, color, 0);
    }
}

static int mode_is(const cJSON *m, const char *mode)
{
    const char *s = jstr(m, "mode");
    return s && !strcmp(s, mode);
}

static void build_confirm(const cJSON *m)
{
    char a[256];
    lv_obj_t *card = box(root, 0, 0, 1900, LV_SIZE_CONTENT, C_IDLE, C_BDR, 2, 40);
    lv_obj_set_style_pad_all(card, 76, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 18, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    if (mode_is(m, "update-installer")) {
        snprintf(a, sizeof a, T(S_CONFIRM_INSTALLER), jstr(m, "target_version") ? jstr(m, "target_version") : "");
        text(card, a, F96, C_FG, 0);
    } else {
        text(card, T(mode_is(m, "restore-android") ? S_CONFIRM_RESTORE :
                     mode_is(m, "reinstall-macos") ? S_CONFIRM_REINSTALL : S_CONFIRM_TITLE), F96, C_FG, 0);
    }
    box(card, 0, 0, 1, 20, -1, -1, 0, 0);
    const cJSON *erase = cJSON_GetObjectItemCaseSensitive(m, "erase");
    if (cJSON_GetArraySize(erase)) {
        text(card, T(S_ERASE), F44, C_AMBER, 0);
        list_items(card, erase, C_AMBER);
        box(card, 0, 0, 1, 12, -1, -1, 0, 0);
    }
    const cJSON *keep = cJSON_GetObjectItemCaseSensitive(m, "keep");
    if (cJSON_GetArraySize(keep)) {
        text(card, T(S_KEEP), F44, C_MUTED, 0);
        list_items(card, keep, C_FG);
        box(card, 0, 0, 1, 12, -1, -1, 0, 0);
    }
    char sizes[256] = "";
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(m, "sizes")) {
        const cJSON *id = cJSON_GetArrayItem(p, 0), *gb = cJSON_GetArrayItem(p, 1);
        size_t len = strlen(sizes);
        snprintf(sizes + len, sizeof sizes - len, "%s%s %d GB", len ? "  ·  " : "",
                 name_of(SYSTEM_NAMES, cJSON_IsString(id) ? id->valuestring : "?"), cJSON_IsNumber(gb) ? gb->valueint : 0);
    }
    if (*sizes) {
        snprintf(a, sizeof a, T(S_SIZES), sizes);
        text(card, a, F44, C_MUTED, 1748);
    }
    if (change_text(m, a, sizeof a))
        text(card, a, F44, C_MUTED, 1748);
    if (reserves(m, "windows"))
        text(card, T(S_WINDOWS_LATER), F44, C_MUTED, 1748);
    if (reserves(m, "linux"))
        text(card, T(S_LINUX_LATER), F44, C_MUTED, 1748);
    snprintf(a, sizeof a, T(S_MINUTES), (int)jnum(m, "minutes", 0));
    text(card, a, F44, C_MUTED, 0);
    const cJSON *sc = cJSON_GetObjectItemCaseSensitive(m, "shared_choice");
    if (cJSON_IsObject(sc) && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sc, "can_merge"))) {
        int keep_sh = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sc, "keep"));
        int sh_gb = (int)jnum(sc, "gib", 0);
        snprintf(a, sizeof a, T(keep_sh ? S_SHARED_KEEP_BTN : S_SHARED_MERGE_BTN), sh_gb);
        box(card, 0, 0, 1, 8, -1, -1, 0, 0);
        button(card, 1748, 120, a, 0, on_action, "toggle_shared");
    }
    box(card, 0, 0, 1, 40, -1, -1, 0, 0);

    lv_obj_t *row = box(card, 0, 0, 1748, 150, -1, -1, 0, 0);
    lv_obj_t *bk = button(row, 400, 150, T(S_BACK), 0, on_action, "back");
    lv_obj_align(bk, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *hold = box(row, 0, 0, 820, 150, C_FG, -1, 0, 24);
    lv_obj_align(hold, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_clip_corner(hold, true, 0);
    lv_obj_set_clickable(hold, true);
    hold_fill = box(hold, 0, 0, 0, 150, C_AMBER, -1, 0, 0);
    lv_obj_set_clickable(hold_fill, false);
    hold_label = text(hold, T(hold_fired ? S_STARTING : S_HOLD), F52, C_BG, 0);
    lv_obj_center(hold_label);
    lv_obj_add_event_cb(hold, on_hold, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(hold, on_hold, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(hold, on_hold, LV_EVENT_PRESS_LOST, NULL);
    focusable(hold);
    if (input_group)
        lv_group_focus_obj(hold);
}

/* ---- progress ---- */

static lv_obj_t *pg_pct, *pg_eta, *pg_bar, *pg_steps, *pg_battery, *pg_network;
static lv_obj_t *pg_stage, *pg_detail, *pg_hint_box, *pg_hint_label, *pg_active_sub;
static double pg_fraction;
static int pg_live_eta_s = -1, pg_live_step_elapsed_s = -1, pg_live_step_eta_s = -1, pg_live_step_est_s = -1;
static char pg_active_id[32], pg_dl_prefix[128];

static const char *fmt_clock(int sec, char *buf, size_t n)
{
    if (sec < 0)
        sec = 0;
    if (sec >= 3600)
        snprintf(buf, n, "%d:%02d:%02d", sec / 3600, (sec % 3600) / 60, sec % 60);
    else
        snprintf(buf, n, "%02d:%02d", sec / 60, sec % 60);
    return buf;
}

static const char *fmt_step_est(int est_s, char *buf, size_t n)
{
    if (est_s < 60)
        snprintf(buf, n, "%s", T(S_STEP_EST_LESS));
    else
        snprintf(buf, n, T(S_STEP_EST_MIN), (est_s + 30) / 60);
    return buf;
}

static void refresh_progress_timers(void)
{
    char t1[32], t2[32], a[192];
    if (pg_eta) {
        if (pg_live_eta_s >= 0 && pg_live_step_elapsed_s >= 0)
            snprintf(a, sizeof a, T(S_ETA_TOTAL_STAGE),
                     fmt_clock(pg_live_eta_s, t1, sizeof t1),
                     fmt_clock(pg_live_step_elapsed_s, t2, sizeof t2));
        else if (pg_live_eta_s >= 0)
            snprintf(a, sizeof a, T(S_ETA_TOTAL_ONLY), fmt_clock(pg_live_eta_s, t1, sizeof t1));
        else if (pg_live_step_elapsed_s >= 0)
            snprintf(a, sizeof a, T(S_ETA_ESTIMATING_STAGE), fmt_clock(pg_live_step_elapsed_s, t2, sizeof t2));
        else
            a[0] = 0;
        lv_label_set_text(pg_eta, a);
    }
    if (pg_active_sub) {
        if (pg_dl_prefix[0]) {
            if (pg_live_step_eta_s >= 0) {
                char left_buf[64];
                snprintf(left_buf, sizeof left_buf, T(S_STEP_LEFT), fmt_clock(pg_live_step_eta_s, t1, sizeof t1));
                snprintf(a, sizeof a, "%s  ·  %s", pg_dl_prefix, left_buf);
            } else if (pg_live_step_elapsed_s >= 0) {
                char el_buf[64];
                snprintf(el_buf, sizeof el_buf, T(S_STEP_ELAPSED), fmt_clock(pg_live_step_elapsed_s, t1, sizeof t1));
                snprintf(a, sizeof a, "%s  ·  %s", pg_dl_prefix, el_buf);
            } else {
                snprintf(a, sizeof a, "%s", pg_dl_prefix);
            }
        } else {
            char est_buf[64] = "", el_buf[64] = "", left_buf[64] = "";
            if (pg_live_step_est_s > 0)
                fmt_step_est(pg_live_step_est_s, est_buf, sizeof est_buf);
            if (pg_live_step_elapsed_s >= 0)
                snprintf(el_buf, sizeof el_buf, T(S_STEP_ELAPSED), fmt_clock(pg_live_step_elapsed_s, t1, sizeof t1));
            if (pg_live_step_eta_s >= 0)
                snprintf(left_buf, sizeof left_buf, T(S_STEP_LEFT), fmt_clock(pg_live_step_eta_s, t2, sizeof t2));
            a[0] = 0;
            const char *parts[3] = { est_buf, el_buf, left_buf };
            for (int i = 0; i < 3; i++) {
                if (!parts[i][0])
                    continue;
                size_t len = strlen(a);
                snprintf(a + len, sizeof a - len, "%s%s", len ? "  ·  " : "", parts[i]);
            }
        }
        lv_label_set_text(pg_active_sub, a);
    }
}

static void progress_tick(lv_timer_t *t)
{
    (void)t;
    if (strcmp(cur_screen, "progress") || !pg_eta)
        return;
    if (pg_live_eta_s > 1)
        pg_live_eta_s--;
    if (pg_live_step_elapsed_s >= 0)
        pg_live_step_elapsed_s++;
    if (pg_live_step_eta_s > 1)
        pg_live_step_eta_s--;
    refresh_progress_timers();
}

/* Older senders may omit either line or send a single string. */
static const char *progress_text(const cJSON *m, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(m, key);
    if (cJSON_IsString(value))
        return value->valuestring;
    const char *s = jstr(value, lang ? "en" : "zh");
    if (!s)
        s = jstr(value, lang ? "zh" : "en");
    return s ? s : "";
}

static void on_change_network(lv_event_t *e)
{
    (void)e;
    if (!pg_network || !lv_obj_has_flag(pg_network, LV_OBJ_FLAG_CLICKABLE) ||
        lv_obj_has_flag(pg_network, LV_OBJ_FLAG_HIDDEN))
        return;
    lv_obj_set_clickable(pg_network, false);
    if (input_group)
        lv_group_remove_obj(pg_network);
    lv_label_set_text(lv_obj_get_child(pg_network, 0), T(S_STOPPING_DOWNLOAD));
    send_action("change_network", NULL, NULL, NULL, NULL);
}

static void step_icon(lv_obj_t *row, const char *state)
{
    if (!strcmp(state, "done")) {
        lv_obj_t *c = box(row, 0, 0, 72, 72, C_FG, -1, 0, 36);
        lv_obj_align(c, LV_ALIGN_LEFT_MID, 0, 0);
        check(c, 72);
    } else if (!strcmp(state, "active")) {
        lv_obj_t *c = box(row, 0, 0, 72, 72, -1, C_FG, 5, 36);
        lv_obj_align(c, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_t *d = box(c, 0, 0, 28, 28, C_FG, -1, 0, 14);
        lv_obj_center(d);
    } else {
        lv_obj_t *c = box(row, 0, 0, 72, 72, -1, C_BDR, 4, 36);
        lv_obj_align(c, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

static void fill_steps(const cJSON *m)
{
    char sub[128], t1[32];
    int show_net = 0, saw_active = 0;
    pg_active_sub = NULL;
    pg_dl_prefix[0] = 0;
    lv_obj_clean(pg_steps);
    lv_obj_set_hidden(pg_network, true);
    const cJSON *s;
    cJSON_ArrayForEach(s, cJSON_GetObjectItemCaseSensitive(m, "steps")) {
        const char *id = jstr(s, "id");
        const char *state = jstr(s, "state") ? jstr(s, "state") : "pending";
        lv_obj_t *row = box(pg_steps, 0, 0, 1132, 156, -1, -1, 0, 0);
        if (!strcmp(state, "active") && id && !strcmp(id, "download"))
            show_net = 1;
        step_icon(row, state);
        int pending = strcmp(state, "done") && strcmp(state, "active");
        lv_obj_t *l = text(row, name_of(STEP_NAMES, id), F52, pending ? C_MUTED : C_FG, 0);
        if (!strcmp(state, "active")) {
            saw_active = 1;
            const char *want_id = id ? id : "?";
            int step_changed = strcmp(pg_active_id, want_id) != 0;
            snprintf(pg_active_id, sizeof pg_active_id, "%s", want_id);
            const cJSON *el_item = cJSON_GetObjectItemCaseSensitive(s, "elapsed_s");
            if (cJSON_IsNumber(el_item) && el_item->valuedouble >= 0)
                pg_live_step_elapsed_s = (int)el_item->valuedouble;
            else if (step_changed || pg_live_step_elapsed_s < 0)
                pg_live_step_elapsed_s = 0;
            const cJSON *se_item = cJSON_GetObjectItemCaseSensitive(s, "step_eta_s");
            pg_live_step_eta_s = (cJSON_IsNumber(se_item) && se_item->valuedouble >= 0) ? (int)se_item->valuedouble : -1;
            pg_live_step_est_s = (int)jnum(s, "est_s", -1);
            double total = jnum(s, "total_bytes", -1);
            if (total > 0) {
                char r[48] = "";
                double gib = 1024.0 * 1024 * 1024, rate = jnum(s, "rate_bps", -1);
                if (rate >= 1e6)
                    snprintf(r, sizeof r, "  ·  %.0f MB/s", rate / 1e6);
                else if (rate >= 0)
                    snprintf(r, sizeof r, "  ·  %.0f KB/s", rate / 1e3);
                double unit = total < gib ? gib / 1024 : gib;
                snprintf(pg_dl_prefix, sizeof pg_dl_prefix, "%.1f / %.1f %s%s",
                         jnum(s, "done_bytes", 0) / unit, total / unit, total < gib ? "MiB" : "GiB", r);
            }
            lv_obj_align(l, LV_ALIGN_LEFT_MID, 120, -28);
            pg_active_sub = text(row, "", F36, C_MUTED, 0);
            lv_obj_set_width(pg_active_sub, 1000);
            lv_label_set_long_mode(pg_active_sub, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_align(pg_active_sub, LV_ALIGN_LEFT_MID, 120, 36);
        } else if (!strcmp(state, "done")) {
            const cJSON *el_item = cJSON_GetObjectItemCaseSensitive(s, "elapsed_s");
            if (cJSON_IsNumber(el_item) && el_item->valuedouble >= 0) {
                snprintf(sub, sizeof sub, T(S_STEP_DONE_TOOK), fmt_clock((int)el_item->valuedouble, t1, sizeof t1));
                lv_obj_align(l, LV_ALIGN_LEFT_MID, 120, -28);
                lv_obj_align(text(row, sub, F36, C_MUTED, 0), LV_ALIGN_LEFT_MID, 120, 36);
            } else {
                lv_obj_align(l, LV_ALIGN_LEFT_MID, 120, 0);
            }
        } else {
            int est = (int)jnum(s, "est_s", -1);
            if (est > 0) {
                fmt_step_est(est, sub, sizeof sub);
                lv_obj_align(l, LV_ALIGN_LEFT_MID, 120, -28);
                lv_obj_align(text(row, sub, F36, C_MUTED, 0), LV_ALIGN_LEFT_MID, 120, 36);
            } else {
                lv_obj_align(l, LV_ALIGN_LEFT_MID, 120, 0);
            }
        }
    }
    if (!saw_active) {
        pg_active_id[0] = 0;
        pg_live_step_elapsed_s = pg_live_step_eta_s = pg_live_step_est_s = -1;
    }
    lv_obj_set_hidden(pg_network, !show_net);
    if (input_group) {
        if (show_net && lv_obj_has_flag(pg_network, LV_OBJ_FLAG_CLICKABLE))
            lv_group_add_obj(input_group, pg_network);
        else
            lv_group_remove_obj(pg_network);
    }
}

static void update_progress(const cJSON *m)
{
    char a[128];
    double fraction = jnum(m, "fraction", -1);
    if (fraction < 0 || fraction > 1)
        fraction = jnum(m, "percent", 0) / 100;
    if (fraction > pg_fraction)
        pg_fraction = fraction < 1 ? fraction : 1;
    snprintf(a, sizeof a, "%d%%", (int)(pg_fraction * 100 + 1e-9));
    lv_label_set_text(pg_pct, a);
    lv_bar_set_value(pg_bar, (int)(pg_fraction * 10000), LV_ANIM_ON);
    lv_label_set_text(pg_stage, progress_text(m, "stage"));
    lv_label_set_text(pg_detail, progress_text(m, "detail"));
    const cJSON *eta_item = cJSON_GetObjectItemCaseSensitive(m, "eta_s");
    if (cJSON_IsNumber(eta_item) && eta_item->valuedouble >= 0)
        pg_live_eta_s = (int)eta_item->valuedouble;
    else
        pg_live_eta_s = -1;
    battery_text(m, a, sizeof a);
    lv_label_set_text_fmt(pg_battery, "%s %s", T(S_BATTERY), a);
    double bat = jnum(m, "battery", -1);
    int low = (bat >= 0 && bat < MIN_BATTERY);
    lv_obj_set_style_bg_color(pg_hint_box, lv_color_hex(low ? 0x261B12 : 0x14241C), 0);
    lv_obj_set_style_border_color(pg_hint_box, lv_color_hex(low ? C_AMBER : 0x2B6B49), 0);
    lv_obj_set_style_text_color(pg_hint_label, lv_color_hex(low ? C_AMBER : 0x86EFAC), 0);
    lv_label_set_text(pg_hint_label, T(low ? S_PROGRESS_USB_LOW : S_PROGRESS_USB_OK));
    fill_steps(m);
    refresh_progress_timers();
    if (progress_timer)
        lv_timer_reset(progress_timer);
}

static void build_progress(const cJSON *m)
{
    int title = mode_is(m, "restore-android") ? S_RESTORING :
                (mode_is(m, "update") || mode_is(m, "update-installer")) ? S_UPDATING : S_INSTALLING;
    lv_obj_t *left = stack(root, LV_FLEX_FLOW_COLUMN, 24);
    lv_obj_align(left, LV_ALIGN_LEFT_MID, M, 0);
    text(left, T(title), F52, C_MUTED, 0);
    pg_pct = text(left, "", F300, C_FG, 0);
    pg_eta = text(left, "", F52, C_MUTED, 0);
    box(left, 0, 0, 1, 40, -1, -1, 0, 0);
    pg_bar = lv_bar_create(left);
    lv_obj_set_size(pg_bar, 1400, 24);
    pg_fraction = 0;
    lv_bar_set_range(pg_bar, 0, 10000);
    lv_obj_set_style_anim_duration(pg_bar, 180, 0);
    lv_obj_set_style_radius(pg_bar, 12, 0);
    lv_obj_set_style_radius(pg_bar, 12, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(pg_bar, lv_color_hex(C_WELL), 0);
    lv_obj_set_style_bg_opa(pg_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(pg_bar, lv_color_hex(C_FG), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(pg_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    /* Reserve both lines so a missing field never shifts the bar or controls. */
    lv_obj_t *status = box(left, 0, 0, 1600, 210, -1, -1, 0, 0);
    pg_stage = text(status, "", F52, C_FG, 1600);
    lv_obj_set_pos(pg_stage, 0, 10);
    lv_obj_set_size(pg_stage, 1600, 76);
    lv_label_set_long_mode(pg_stage, LV_LABEL_LONG_MODE_DOTS);
    pg_detail = text(status, "", F44, C_MUTED, 1600);
    lv_obj_set_pos(pg_detail, 0, 84);
    lv_obj_set_size(pg_detail, 1600, 126);
    lv_label_set_long_mode(pg_detail, LV_LABEL_LONG_MODE_DOTS);
    pg_hint_box = box(left, 0, 0, 1400, LV_SIZE_CONTENT, 0x14241C, 0x2B6B49, 2, 24);
    lv_obj_set_style_pad_all(pg_hint_box, 40, 0);
    pg_hint_label = text(pg_hint_box, "", F44, 0x86EFAC, 1316);
    pg_battery = text(left, "", F44, C_FG, 0);

    pg_network = button(root, 1000, 140, T(S_CHANGE_NETWORK), 0, on_change_network, NULL);
    lv_obj_align(pg_network, LV_ALIGN_BOTTOM_LEFT, M, -M - 20);
    pg_steps = box(root, 0, 0, 1232, LV_SIZE_CONTENT, C_IDLE, C_BDR, 2, 32);
    lv_obj_set_style_pad_all(pg_steps, 50, 0);
    lv_obj_set_flex_flow(pg_steps, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(pg_steps, 8, 0);
    lv_obj_align(pg_steps, LV_ALIGN_RIGHT_MID, -M, 0);
    update_progress(m);
}

/* ---- done ---- */

static void done_tick(lv_timer_t *t)
{
    (void)t;
    if (strcmp(cur_screen, "done") || countdown <= 0)
        return;
    if (--countdown == 0)
        send_action("reboot", NULL, NULL, NULL, NULL);
    redraw();
}

static void build_done(const cJSON *m)
{
    char a[128];
    int restored = mode_is(m, "restore-android");
    int installer = mode_is(m, "update-installer");
    lv_obj_t *col = stack(root, LV_FLEX_FLOW_COLUMN, 40);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_center(col);
    lv_obj_t *c = box(col, 0, 0, 200, 200, C_FG, -1, 0, 100);
    check(c, 200);
    box(col, 0, 0, 1, 20, -1, -1, 0, 0);
    text(col, T(restored ? S_RESTORED : installer ? S_DONE_INSTALLER : S_DONE), F128, C_FG, 0);
    if (installer) {
        lv_obj_t *l = text(col, T(S_INSTALLER_REBOOT_NOTE), F52, C_MUTED, 2400);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    if (countdown > 0) {
        snprintf(a, sizeof a, T(S_REBOOT_IN), countdown);
        text(col, a, F52, C_MUTED, 0);
    }
    if (reserves(m, "windows")) {
        lv_obj_t *l = text(col, T(S_WINDOWS_LATER), F44, C_MUTED, 2400);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    if (reserves(m, "linux")) {
        lv_obj_t *l = text(col, T(S_LINUX_LATER), F44, C_MUTED, 2400);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    const char *note = jstr(m, "note");
    if (!note && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "unmarked")))
        note = "unmarked";
    int slot_b = note && !strcmp(note, "slot-b"), inactive = note && !strcmp(note, "inactive"), memory = note && !strcmp(note, "memory");
    if (note) {
        lv_obj_t *l = text(col, T(slot_b ? S_SLOT_B : inactive ? S_INACTIVE : memory ? S_REPAIRED : S_UNMARKED), F44, C_AMBER, 2400);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    box(col, 0, 0, 1, 60, -1, -1, 0, 0);
    button(col, 720, 150, T(slot_b || inactive || installer ? S_REBOOT_MENU : restored ? S_REBOOT_ANDROID : S_REBOOT), 1, on_reboot, NULL);
}

/* ---- error ---- */

static void on_toggle_err_log(lv_event_t *e)
{
    (void)e;
    err_log_shown ^= 1;
    redraw();
}

static void build_error(const cJSON *m)
{
    char a[512];
    const char *log_tail = jstr(m, "log_tail");
    int has_tail = log_tail && *log_tail;
    int show_tail = has_tail && err_log_shown;
    lv_obj_t *card = box(root, 0, 0, 2200, LV_SIZE_CONTENT, C_IDLE, C_BDR, 2, 40);
    lv_obj_set_style_pad_all(card, show_tail ? 64 : 96, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, show_tail ? 20 : 28, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 10);
    int inner_w = show_tail ? 2072 : 2008;
    int stopped = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "stopped"));   // the last run died; nothing failed in this one
    text(card, T(stopped ? S_STOPPED_TITLE : S_ERR_TITLE), F96, C_FG, 0);
    snprintf(a, sizeof a, T(S_ERR_STEP), name_of(STEP_NAMES, jstr(m, "step")));
    text(card, a, F52, C_AMBER, 0);
    const char *detail = jstr(m, "detail");
    if (detail && *detail) {
        lv_obj_t *d = box(card, 0, 0, inner_w, LV_SIZE_CONTENT, C_WELL, -1, 0, 24);
        lv_obj_set_style_pad_all(d, 36, 0);
        text(d, detail, F44, C_FG, inner_w - 72);
    }
    if (jstr(m, "reason"))   // step, check or error, place in the source, time since the start: what the log has
        text(card, jstr(m, "reason"), F44, C_MUTED, inner_w);
    const char *fb = jstr(m, "feedback");   // absent: no inbox, or no network
    if (!fb) {
        text(card, T(has_tail ? S_ERR_HELP_LOG : S_ERR_HELP), F44, C_MUTED, inner_w);
    } else if (!strcmp(fb, "sending") || !strcmp(fb, "sent")) {
        text(card, T(!strcmp(fb, "sent") ? S_FEEDBACK_SENT : S_FEEDBACK_SENDING), F44, C_FG, inner_w);
    } else {
        lv_obj_t *ask = stack(card, LV_FLEX_FLOW_ROW, 40);
        lv_obj_add_flag(ask, LV_OBJ_FLAG_OVERFLOW_VISIBLE);   // the focus outline
        text(ask, T(!strcmp(fb, "failed") ? S_FEEDBACK_FAILED : S_FEEDBACK_HELP), F44, C_MUTED, inner_w - 520);
        button(ask, 480, 150, T(!strcmp(fb, "offline") ? S_FEEDBACK_WIFI : S_FEEDBACK), 0, on_action, "feedback");
    }
    if (show_tail) {
        lv_obj_t *log_box = box(card, 0, 0, inner_w, 560, C_WELL, C_BDR, 2, 24);
        lv_obj_set_scrollable(log_box, true);
        lv_obj_set_scroll_dir(log_box, LV_DIR_VER);
        lv_obj_set_style_pad_all(log_box, 32, 0);
        text(log_box, log_tail, F36, C_FG, inner_w - 64);
        lv_obj_update_layout(log_box);
        lv_obj_scroll_to_y(log_box, LV_COORD_MAX, LV_ANIM_OFF);
    }
    box(card, 0, 0, 1, show_tail ? 12 : 40, -1, -1, 0, 0);
    lv_obj_t *row = stack(card, LV_FLEX_FLOW_ROW, 32);
    lv_obj_t *again = button(row, 420, 150, T(stopped ? S_CONTINUE : S_RETRY), 1, on_action, "back");
    if (input_group)
        lv_group_focus_obj(again);   // Enter tries again: only a press on 提交反馈 itself sends
    if (has_tail)
        button(row, 420, 150, T(show_tail ? S_HIDE_LOG : S_VIEW_LOG), 0, on_toggle_err_log, NULL);
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "can_reboot_android")))
        amber_button(row, 640, 150, T(S_REBOOT_HYPEROS), on_action, "reboot_android");
    button(row, 380, 150, T(S_POWEROFF), 0, on_action, "poweroff");
}

/* ---- host busy ---- */

static void build_host_busy(void)
{
    lv_obj_t *card = box(root, 0, 0, 2200, LV_SIZE_CONTENT, C_IDLE, C_BDR, 2, 40);
    lv_obj_set_style_pad_all(card, 96, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 28, 0);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 10);
    text(card, T(S_HOST_BUSY_TITLE), F96, C_FG, 2008);
    lv_obj_t *warn = box(card, 0, 0, 2008, LV_SIZE_CONTENT, 0x261B12, C_AMBER, 2, 24);
    lv_obj_set_style_pad_all(warn, 36, 0);
    text(warn, T(S_HOST_BUSY_USB), F52, C_AMBER, 1936);
    text(card, T(S_HOST_BUSY_NOTE), F44, C_MUTED, 2008);
}

/* ---- dispatch ---- */

static void draw(const cJSON *m, int entering)
{
    const char *s = jstr(m, "screen");
    if (!s)
        return;
    if (!entering && !strcmp(s, "progress") && pg_steps) {
        update_progress(m);
        draw_version();
        return;
    }
    drawing = 1;
    if (entering) {
        hold_reset();
        for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in))
            if (lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED)
                lv_indev_wait_release(in);
    }
    if (input_group)
        lv_group_remove_all_objs(input_group);
    pg_steps = pg_eta = pg_active_sub = NULL;
    pg_hint_box = pg_hint_label = NULL;
    pg_live_eta_s = pg_live_step_elapsed_s = pg_live_step_eta_s = pg_live_step_est_s = -1;
    pg_active_id[0] = pg_dl_prefix[0] = 0;
    lv_obj_clean(root);
    hold_fill = notice = NULL;
    ta = proxy_ta = kb = focused_field = size_ta = NULL;
    username = password = repeat_password = NULL;
    frame(!strcmp(s, "welcome") || !strcmp(s, "progress") || !strcmp(s, "done"));
    if (!strcmp(s, "welcome"))
        build_welcome(m);
    else if (!strcmp(s, "layouts"))
        build_layouts(m);
    else if (!strcmp(s, "account"))
        build_account(m);
    else if (!strcmp(s, "wifi"))
        build_wifi(m);
    else if (!strcmp(s, "confirm"))
        build_confirm(m);
    else if (!strcmp(s, "progress"))
        build_progress(m);
    else if (!strcmp(s, "done"))
        build_done(m);
    else if (!strcmp(s, "error"))
        build_error(m);
    else if (!strcmp(s, "host_busy"))
        build_host_busy();
    drawing = 0;
}

static void redraw_now(void *unused)
{
    (void)unused;
    if (cur)
        draw(cur, 1);
}

/* Rebuilding deletes the object whose event is running; do it after the event. */
static void redraw(void)
{
    lv_async_call_cancel(redraw_now, NULL);
    lv_async_call(redraw_now, NULL);
}

void ui_show(cJSON *m)
{
    const char *s = jstr(m, "screen");
    if (!s) {
        cJSON_Delete(m);
        return;
    }
    int entering = strcmp(s, cur_screen) != 0;
    if (!strcmp(s, "layouts")) {
        select_layout(m, jstr(m, "selected") ? jstr(m, "selected") : "");
        snprintf(sel_region, sizeof sel_region, "%s", jstr(m, "region") ? jstr(m, "region") : "");
    }
    if (entering) {
        if (!strcmp(s, "wifi") || !strcmp(s, "account")) {
            kb_mode = KB_LOWER;
            psk_shown = 0;
            typing_proxy = 0;
        } else if (!strcmp(s, "confirm")) {
            hold_fired = 0;
        }
    } else if (!cJSON_Compare(m, cur, 1)) {
        hold_reset(); /* the page says something else now: a hold that began before it does not confirm it */
    }
    if (!strcmp(s, "error"))
        err_log_shown = 0;
    if (!strcmp(s, "done")) {
        countdown = (int)jnum(m, "reboot_in", 0);
        lv_timer_reset(done_timer);
    }
    /* The old message stays alive until the new screen is built: callbacks hold pointers into it. */
    cJSON *old = cur;
    cur = m;
    snprintf(cur_screen, sizeof cur_screen, "%s", s);
    draw(m, entering);
    cJSON_Delete(old);
}

int ui_asks(void)
{
    return *cur_screen && strcmp(cur_screen, "progress") && strcmp(cur_screen, "done") && strcmp(cur_screen, "host_busy");
}

static int locate(lv_obj_t *o, const char *s, lv_point_t *pt)
{
    if (lv_obj_check_type(o, &lv_label_class) && !strcmp(lv_label_get_text(o), s)) {
        lv_area_t a;
        lv_obj_get_coords(o, &a);
        pt->x = (a.x1 + a.x2) / 2;
        pt->y = (a.y1 + a.y2) / 2;
        return 1;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++)
        if (locate(lv_obj_get_child(o, (int32_t)i), s, pt))
            return 1;
    return 0;
}

int ui_locate(const char *s, lv_point_t *pt)
{
    lv_obj_update_layout(root);
    return locate(root, s, pt);
}

int ui_init(lv_display_t *disp, const char *font_path, int english)
{
    char path[4096];
    lang = english ? 1 : 0;
    if (!font_path)
        font_path = getenv("PIANO_UI_FONT");
    if (!font_path) {
        ssize_t n = readlink("/proc/self/exe", path, sizeof path - 64);
        if (n > 0) {
            path[n] = 0;
            char *slash = strrchr(path, '/');
            strcpy(slash ? slash + 1 : path, "NotoSansCJKsc-Regular.otf");
            font_path = path;
        }
    }
    size_t size = 0;
    unsigned char *data = font_path ? read_file(font_path, &size) : NULL;
    if (!data) {
        fprintf(stderr, "cannot read font %s\n", font_path ? font_path : "(none)");
        return -1;
    }
    for (int i = 0; i < F_COUNT; i++)
        font[i] = lv_tiny_ttf_create_data_ex(data, size, PX(FONT_PX[i]), LV_FONT_KERNING_NORMAL, 256);

    root = lv_display_get_screen_active(disp);
    lv_obj_set_scrollable(root, false);
    lv_obj_set_style_bg_color(root, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(root, font[F52], 0);
    lv_obj_set_style_text_color(root, lv_color_hex(C_FG), 0);
    lv_timer_create(hold_tick, 30, NULL);
    done_timer = lv_timer_create(done_tick, 1000, NULL);
    progress_timer = lv_timer_create(progress_tick, 1000, NULL);
    input_group = lv_group_create();
    lv_group_set_default(input_group);
    frame(0);
    return 0;
}
