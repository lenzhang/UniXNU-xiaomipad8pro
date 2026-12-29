@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Host preflight launcher for Xiaomi Pad 8 Pro (piano) macOS Maintenance Linux.
chcp 65001 >nul
setlocal EnableExtensions DisableDelayedExpansion

set "SCRIPT_DIR=%~dp0"
set "IMAGE=%SCRIPT_DIR%installer.img"
set "SERIAL=%ANDROID_SERIAL%"
set "FIX_SLOT_A=0"
set "SKIP_SHA256=0"
set "FASTBOOT="
set "TMP_OUT=%TEMP%\piano-install-%RANDOM%-%RANDOM%.tmp"
set "EXIT_CODE=0"

:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="-h" goto :show_help
if /i "%~1"=="--help" goto :show_help
if /i "%~1"=="-s" goto :arg_serial
if /i "%~1"=="--serial" goto :arg_serial
if /i "%~1"=="--image" goto :arg_image
if /i "%~1"=="--fix-slot-a" goto :arg_fix_slot
if /i "%~1"=="--skip-sha256" goto :arg_skip_sha
echo [错误] 未知参数: %~1
echo 使用 --help 查看用法。
set "EXIT_CODE=2"
goto :cleanup

:arg_serial
if "%~2"=="" (
    echo [错误] 选项 %~1 需要一个序列号参数。
    set "EXIT_CODE=1"
    goto :cleanup
)
set "SERIAL=%~2"
shift
shift
goto :parse_args

:arg_image
if "%~2"=="" (
    echo [错误] 选项 --image 需要一个文件路径参数。
    set "EXIT_CODE=1"
    goto :cleanup
)
set "IMAGE=%~2"
shift
shift
goto :parse_args

:arg_fix_slot
set "FIX_SLOT_A=1"
shift
goto :parse_args

:arg_skip_sha
set "SKIP_SHA256=1"
shift
goto :parse_args

:show_help
call :print_banner
echo 用法: install.cmd [选项]
echo.
echo 选项:
echo   -s, --serial SERIAL   指定目标 Fastboot 设备序列号（也支持环境变量 ANDROID_SERIAL）
echo       --image PATH      指定 installer.img 路径（默认：脚本同目录下的 installer.img）
echo       --fix-slot-a      当活动槽位为 B 时强制执行 fastboot --set-active=a（仅限独立单系统 macOS，或确认 HyperOS 已移至 A 槽）
echo       --skip-sha256     跳过 PREBUILT-SHA256SUMS 中的 installer.img SHA-256 校验
echo   -h, --help            显示此帮助信息并退出
echo.
echo 说明:
echo   本脚本仅在本地调用 fastboot 执行启动前检查，并以 fastboot boot 方式从内存启动
echo   installer.img，不会直接刷写任何分区。不打印、不上传、不保存任何凭据或私钥。
goto :cleanup

:args_done
call :print_banner

rem [1/5] fastboot check
echo.
echo [1/5] 检查 fastboot 工具...
for /f "delims=" %%F in ('where fastboot.exe 2^>nul') do if not defined FASTBOOT set "FASTBOOT=%%F"
if not defined FASTBOOT if exist "%SCRIPT_DIR%platform-tools\fastboot.exe" set "FASTBOOT=%SCRIPT_DIR%platform-tools\fastboot.exe"
if not defined FASTBOOT (
    echo [错误] 未找到 fastboot.exe 工具。
    echo        方式 1: winget install Google.PlatformTools
    echo        方式 2: 下载官方压缩包 https://developer.android.com/tools/releases/platform-tools
    echo                并解压到此脚本旁的 platform-tools\ 目录即可自动识别。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       已找到: %FASTBOOT%

rem [2/5] installer.img and SHA-256 check
echo.
echo [2/5] 检查 installer.img 与 SHA-256 校验...
if not exist "%IMAGE%" (
    echo [错误] 未找到启动镜像: %IMAGE%
    echo        请确认 installer.img 与本脚本在同一目录，或通过 --image PATH 指定。
    set "EXIT_CODE=1"
    goto :cleanup
)
for %%I in ("%IMAGE%") do set "IMG_DIR=%%~dpI"
for %%I in ("%IMAGE%") do set "IMAGE=%%~fI"
set "SUMS_FILE=%IMG_DIR%PREBUILT-SHA256SUMS"

if "%SKIP_SHA256%"=="1" (
    echo       已按 --skip-sha256 跳过 SHA-256 校验。
    goto :step3
)
if not exist "%SUMS_FILE%" (
    echo       提示: 未在镜像旁找到 PREBUILT-SHA256SUMS，跳过 SHA-256 校验。
    goto :step3
)

set "EXPECTED_HASH="
for /f "usebackq tokens=1,*" %%A in ("%SUMS_FILE%") do call :parse_sum_line "%%~A" "%%~B"
if not defined EXPECTED_HASH (
    echo [错误] 在 %SUMS_FILE% 中未找到 installer.img 的校验记录。
    echo        请重新下载完整的发布包，或仅在确认镜像可信时使用 --skip-sha256。
    set "EXIT_CODE=1"
    goto :cleanup
)

set "ACTUAL_HASH="
where powershell.exe >nul 2>nul
if not errorlevel 1 (
    set "PIANO_IMAGE_PATH=%IMAGE%"
    for /f "usebackq delims=" %%H in (`powershell.exe -NoProfile -Command "(Get-FileHash -Algorithm SHA256 -LiteralPath $env:PIANO_IMAGE_PATH).Hash.ToLower()" 2^>nul`) do if not defined ACTUAL_HASH set "ACTUAL_HASH=%%H"
    set "PIANO_IMAGE_PATH="
)
if not defined ACTUAL_HASH (
    certutil -hashfile "%IMAGE%" SHA256 >"%TMP_OUT%" 2>&1
    for /f "usebackq delims=" %%L in ("%TMP_OUT%") do call :parse_certutil_line "%%L"
)
if not defined ACTUAL_HASH (
    echo [错误] 无法计算 installer.img 的 SHA-256 值。
    echo        请确认 PowerShell 或 certutil 可用，或仅在确认镜像可信时使用 --skip-sha256。
    set "EXIT_CODE=1"
    goto :cleanup
)
if /i not "%ACTUAL_HASH%"=="%EXPECTED_HASH%" (
    echo [错误] installer.img SHA-256 校验失败！
    echo        期望值: %EXPECTED_HASH%
    echo        实际值: %ACTUAL_HASH%
    echo        镜像可能下载不完整或已损坏，请重新下载发布包中的 installer.img 后重试。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       SHA-256 校验通过: %ACTUAL_HASH%

:step3
rem [3/5] Connected Fastboot device check
echo.
echo [3/5] 检查已连接的 Fastboot 设备...
"%FASTBOOT%" devices >"%TMP_OUT%" 2>&1
if errorlevel 1 (
    echo [错误] 执行 fastboot devices 失败：
    type "%TMP_OUT%"
    set "EXIT_CODE=1"
    goto :cleanup
)
set "DEV_COUNT=0"
set "FIRST_SERIAL="
set "SERIAL_MATCH=0"
set "DEV_LIST="
for /f "usebackq tokens=1,2" %%A in ("%TMP_OUT%") do (
    if /i "%%B"=="fastboot" call :record_device "%%~A"
)

set "SELECTED_SERIAL="
if defined SERIAL (
    if "%SERIAL_MATCH%"=="1" (
        set "SELECTED_SERIAL=%SERIAL%"
        goto :device_ok
    )
    if "%DEV_COUNT%"=="0" (
        echo [错误] 未检测到任何 Fastboot 设备（指定序列号不可用）。
        call :print_usb_hint
        set "EXIT_CODE=1"
        goto :cleanup
    )
    echo [错误] 未在已连接的 Fastboot 设备中找到指定序列号。
    echo        当前检测到 %DEV_COUNT% 台设备: %DEV_LIST%
    echo        请检查 -s / --serial 或环境变量 ANDROID_SERIAL。
    set "EXIT_CODE=1"
    goto :cleanup
)
if "%DEV_COUNT%"=="0" (
    echo [错误] 未检测到已连接的 Fastboot 设备。
    call :print_usb_hint
    set "EXIT_CODE=1"
    goto :cleanup
)
if %DEV_COUNT% GTR 1 (
    echo [错误] 检测到 %DEV_COUNT% 台 Fastboot 设备，请使用 -s ^<serial^> 指定目标设备：
    echo        %DEV_LIST%
    echo        示例: install.cmd -s ^<serial^>
    set "EXIT_CODE=1"
    goto :cleanup
)
set "SELECTED_SERIAL=%FIRST_SERIAL%"

:device_ok
echo       已选定 1 台 Fastboot 设备。

rem [4/5] Board and Bootloader Unlock check
echo.
echo [4/5] 检查机型与 Bootloader 解锁状态...
call :getvar product PRODUCT_RAW
if /i not "%PRODUCT_RAW%"=="piano" (
    echo [错误] 目标设备不是 Xiaomi Pad 8 Pro ^(piano^)！（读取到的 product: %PRODUCT_RAW%）
    echo        为避免误操作其他设备，已中止启动。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       机型检查通过: product = piano

call :getvar unlocked UNLOCKED_RAW
if /i not "%UNLOCKED_RAW%"=="yes" (
    echo [错误] Bootloader 尚未解锁！（读取到的 unlocked: %UNLOCKED_RAW%）
    echo        请先完成小米官方 Bootloader 解锁：
    echo        1^) 在小米社区申请解锁资格并等待审核通过；
    echo        2^) 在平板“开发者选项 -^> 设备解锁状态”中绑定账号与设备；
    echo        3^) 使用小米官方解锁工具解锁后再运行本脚本。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       解锁检查通过: unlocked = yes

rem [5/5] Active Slot A check
echo.
echo [5/5] 检查活动槽位 ^(Slot A^)...
call :getvar current-slot SLOT_RAW
set "SLOT=%SLOT_RAW%"
if not defined SLOT goto :slot_invalid
if "%SLOT:~0,1%"=="_" set "SLOT=%SLOT:~1%"
if /i "%SLOT%"=="a" goto :slot_ok
if /i not "%SLOT%"=="b" goto :slot_invalid

echo [警告] 当前活动槽位为 B（读取到的 current-slot: %SLOT_RAW%），说明 HyperOS OTA 系统当前安装在 B 槽。
echo        注意：仅用 fastboot 切换活动槽位并不会把 HyperOS 移到 A 槽，直接装双系统会导致 HyperOS 无法启动！
if "%FIX_SLOT_A%"=="1" goto :do_set_slot_a
echo [错误] 当前活动槽位为 B，为保护 HyperOS 可正常启动，已中止启动。
echo        请根据你的安装需求选择以下方式之一：
echo        ① 保留 HyperOS 双系统：运行 fastboot reboot 回到 HyperOS，在“系统更新”中手动选择并本地刷入一次最新完整 ROM 包，使 HyperOS 落到 A 槽后再运行本脚本；
echo        ② 仅安装独立单系统 macOS（不保留 HyperOS），或确认 HyperOS 已移至 A 槽：运行 install.cmd --fix-slot-a （自动执行 fastboot --set-active=a 切换到槽位 A）；
echo        ③ 若此前误切过槽位想直接回到 Android / HyperOS：运行 fastboot --set-active=b ^&^& fastboot reboot
set "EXIT_CODE=1"
goto :cleanup

:do_set_slot_a
echo       已指定 --fix-slot-a，正在切换到槽位 A ^(fastboot --set-active=a^)...
if defined SELECTED_SERIAL (
    "%FASTBOOT%" -s "%SELECTED_SERIAL%" --set-active=a >"%TMP_OUT%" 2>&1
) else (
    "%FASTBOOT%" --set-active=a >"%TMP_OUT%" 2>&1
)
if errorlevel 1 (
    echo [错误] 切换槽位失败：
    type "%TMP_OUT%"
    echo        请手动执行 fastboot --set-active=a 并确认在槽位 A 启动一次 HyperOS。
    set "EXIT_CODE=1"
    goto :cleanup
)
call :getvar current-slot SLOT_AFTER_RAW
set "SLOT=%SLOT_AFTER_RAW%"
if not defined SLOT goto :slot_switch_failed
if "%SLOT:~0,1%"=="_" set "SLOT=%SLOT:~1%"
if /i "%SLOT%"=="a" goto :slot_ok

:slot_switch_failed
echo [错误] 切换后复查活动槽位仍不是 A！（读取到的 current-slot: %SLOT_AFTER_RAW%）
echo        已中止启动，请手动排查 fastboot --set-active=a。
set "EXIT_CODE=1"
goto :cleanup

:slot_invalid
echo [错误] 无法识别的活动槽位！（读取到的 current-slot: %SLOT_RAW%）
echo        期望为 a（或 _a）；已中止启动。
set "EXIT_CODE=1"
goto :cleanup

:slot_ok
echo       槽位检查通过: current-slot = %SLOT%

rem Boot
echo.
echo ----------------------------------------------------------------
echo 检查全部通过，即将内存启动维护环境：
echo   镜像: %IMAGE%
echo   机型: piano ^| 解锁: yes ^| 槽位: %SLOT%
echo ----------------------------------------------------------------
if defined SELECTED_SERIAL (
    "%FASTBOOT%" -s "%SELECTED_SERIAL%" boot "%IMAGE%"
) else (
    "%FASTBOOT%" boot "%IMAGE%"
)
if errorlevel 1 (
    echo [错误] fastboot boot 失败，请检查 USB 连接与平板屏幕状态后重试。
    set "EXIT_CODE=1"
    goto :cleanup
)

echo.
echo [完成] installer.img 已发送至平板。
echo        维护环境仅在内存中启动，不改写分区；平板亮屏进入触屏向导后即可
echo        在平板上完成后续安装或更新（可保留数据线充电或拔线）。
goto :cleanup

:print_banner
echo ================================================================
echo   Xiaomi Pad 8 Pro ^(piano^) · macOS Installer Launcher
echo   © lenzhang · © yzddmr6
echo ================================================================
goto :eof

:print_usb_hint
echo        请将平板关机后按住电源键 + 音量下进入 Fastboot。
echo        请检查 USB 数据线连接（避免仅充电线或供电不足的扩展坞）。
echo        Windows 提示: 若设备管理器中出现带感叹号的 Android 设备，请安装
echo        Fastboot USB 驱动（Xiaomi USB 驱动、Google USB Driver 或使用 Zadig）。
goto :eof

:record_device
set /a DEV_COUNT+=1
if not defined FIRST_SERIAL set "FIRST_SERIAL=%~1"
if defined SERIAL if "%~1"=="%SERIAL%" set "SERIAL_MATCH=1"
if defined DEV_LIST (
    set "DEV_LIST=%DEV_LIST%, %~1"
) else (
    set "DEV_LIST=%~1"
)
goto :eof

:parse_sum_line
set "SUM_H=%~1"
set "SUM_F=%~2"
if not defined SUM_F goto :eof
if "%SUM_F:~0,1%"=="*" set "SUM_F=%SUM_F:~1%"
if "%SUM_F%"=="installer.img" set "EXPECTED_HASH=%SUM_H%"
goto :eof

:parse_certutil_line
if defined ACTUAL_HASH goto :eof
set "CL_LINE=%~1"
if not defined CL_LINE goto :eof
echo(%CL_LINE% | findstr /i "CertUtil SHA256 :" >nul
if not errorlevel 1 goto :eof
set "CL_LINE=%CL_LINE: =%"
if "%CL_LINE:~63,1%"=="" goto :eof
if not "%CL_LINE:~64,1%"=="" goto :eof
set "ACTUAL_HASH=%CL_LINE%"
goto :eof

:getvar
set "GV_KEY=%~1"
set "GV_VAL="
if defined SELECTED_SERIAL (
    "%FASTBOOT%" -s "%SELECTED_SERIAL%" getvar %GV_KEY% >"%TMP_OUT%" 2>&1
) else (
    "%FASTBOOT%" getvar %GV_KEY% >"%TMP_OUT%" 2>&1
)
for /f "usebackq tokens=1,* delims=:" %%A in ("%TMP_OUT%") do call :parse_gv_line "%%A" "%%B"
set "%~2=%GV_VAL%"
goto :eof

:parse_gv_line
if defined GV_VAL goto :eof
set "GVL_K=%~1"
set "GVL_V=%~2"
call :trim GVL_K
if /i "%GVL_K:~0,13%"=="(bootloader) " (
    set "GVL_K=%GVL_K:~13%"
    call :trim GVL_K
)
if /i "%GVL_K%"=="%GV_KEY%" (
    call :trim GVL_V
    set "GV_VAL=%GVL_V%"
)
goto :eof

:trim
call set "TRIM_TMP=%%%~1%%"
:trim_l
if not defined TRIM_TMP goto :trim_done
if "%TRIM_TMP:~0,1%"==" " (
    set "TRIM_TMP=%TRIM_TMP:~1%"
    goto :trim_l
)
if "%TRIM_TMP:~0,1%"=="	" (
    set "TRIM_TMP=%TRIM_TMP:~1%"
    goto :trim_l
)
:trim_r
if not defined TRIM_TMP goto :trim_done
if "%TRIM_TMP:~-1%"==" " (
    set "TRIM_TMP=%TRIM_TMP:~0,-1%"
    goto :trim_r
)
if "%TRIM_TMP:~-1%"=="	" (
    set "TRIM_TMP=%TRIM_TMP:~0,-1%"
    goto :trim_r
)
:trim_done
set "%~1=%TRIM_TMP%"
goto :eof

:cleanup
if exist "%TMP_OUT%" del /f /q "%TMP_OUT%" >nul 2>&1
endlocal & exit /b %EXIT_CODE%
