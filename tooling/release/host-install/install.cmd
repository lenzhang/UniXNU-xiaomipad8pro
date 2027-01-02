@echo off
rem SPDX-License-Identifier: BSD-2-Clause-Patent
rem Host preflight launcher, dependency pre-downloader, and USB cache importer
rem for Xiaomi Pad 8 Pro (piano) macOS Maintenance Linux.
chcp 65001 >nul
setlocal EnableExtensions DisableDelayedExpansion

rem cmd finds the next line of a batch file with the code page it was started in. That is 936 on a Chinese Windows, and after a line with Chinese
rem text it went on in the middle of another one. So everything runs in a cmd that starts in UTF-8, and up to there this file has ASCII only.
rem A double click in Explorer runs "cmd /c" and closes the window with the last line, so an error was never seen: then a key is waited for.
if defined PIANO_INSTALL_UTF8 goto :utf8
set "PIANO_INSTALL_UTF8=1"
set "PIANO_INSTALL_PAUSE="
if not "%~1"=="" goto :start_utf8
set "STARTED_BY=%CMDCMDLINE:"=%"
if /i not "%STARTED_BY:/c=%"=="%STARTED_BY%" set "PIANO_INSTALL_PAUSE=1"
:start_utf8
cmd.exe /d /c ""%~f0" %*"
endlocal & exit /b %ERRORLEVEL%

:utf8
rem With a window to keep open the work has a cmd of its own, and this one waits for a key, whatever ended it.
if not defined PIANO_INSTALL_PAUSE goto :main
set "PIANO_INSTALL_PAUSE="
cmd.exe /d /c ""%~f0""
set "EXIT_CODE=%ERRORLEVEL%"
echo.
if not "%EXIT_CODE%"=="0" echo [未完成] 请看上面的提示；需要帮助时，把这个窗口拍照发来。
if not "%EXIT_CODE%"=="0" echo          Not finished: see the message above. If you need help, send a photo of this window.
echo 按任意键关闭窗口... Press any key to close this window.
pause >nul
endlocal & exit /b %EXIT_CODE%

:main

set "SCRIPT_DIR=%~dp0"
set "IMAGE=%SCRIPT_DIR%installer.img"
set "CACHE_DIR="
set "SERIAL=%ANDROID_SERIAL%"
set "USB_PORT=%PIANO_USB_SERIAL_PORT%"
set "FIX_SLOT_A=0"
set "SKIP_SHA256=0"
set "PREFETCH=0"
set "PREFETCH_APPLE=0"
set "PREFETCH_ONLY=0"
set "NO_PREFETCH=0"
set "NO_USB_CACHE=0"
set "LOG_ONLY=0"
set "FASTBOOT="
set "PY_CMD="
set "PY_ARG="
set "TMP_OUT=%TEMP%\piano-install-%RANDOM%-%RANDOM%.tmp"
set "EXIT_CODE=0"
set "RELEASE="

:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="-h" goto :show_help
if /i "%~1"=="--help" goto :show_help
if /i "%~1"=="-s" goto :arg_serial
if /i "%~1"=="--serial" goto :arg_serial
if /i "%~1"=="--image" goto :arg_image
if /i "%~1"=="--cache-dir" goto :arg_cache_dir
if /i "%~1"=="--usb-port" goto :arg_usb_port
if /i "%~1"=="--prefetch" goto :arg_prefetch
if /i "%~1"=="--prefetch-apple" goto :arg_prefetch_apple
if /i "%~1"=="--prefetch-only" goto :arg_prefetch_only
if /i "%~1"=="--no-prefetch" goto :arg_no_prefetch
if /i "%~1"=="--no-usb-cache" goto :arg_no_usb_cache
if /i "%~1"=="--log" goto :arg_log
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

:arg_cache_dir
if "%~2"=="" (
    echo [错误] 选项 --cache-dir 需要一个目录路径参数。
    set "EXIT_CODE=1"
    goto :cleanup
)
set "CACHE_DIR=%~2"
shift
shift
goto :parse_args

:arg_usb_port
if "%~2"=="" (
    echo [错误] 选项 --usb-port 需要一个串口名称参数（如 COM5）。
    set "EXIT_CODE=1"
    goto :cleanup
)
set "USB_PORT=%~2"
shift
shift
goto :parse_args

:arg_prefetch
set "PREFETCH=1"
shift
goto :parse_args

:arg_prefetch_apple
set "PREFETCH=1"
set "PREFETCH_APPLE=1"
shift
goto :parse_args

:arg_prefetch_only
set "PREFETCH=1"
set "PREFETCH_ONLY=1"
shift
goto :parse_args

:arg_no_prefetch
set "NO_PREFETCH=1"
shift
goto :parse_args

:arg_no_usb_cache
set "NO_USB_CACHE=1"
shift
goto :parse_args

:arg_log
set "LOG_ONLY=1"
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
echo       --cache-dir DIR   指定本地安装依赖缓存目录（默认：installer.img 同目录下的 cache\）
echo       --prefetch        启动前在电脑上预下载并 SHA-256 校验全部 GitHub 依赖包、UEFI 模块及内核缓存到 cache\
echo       --prefetch-apple  在电脑上预下载全部安装文件（含约 13.5 GB Apple macOS 系统镜像与解密密钥到 cache\apple\）
echo       --prefetch-only   仅在电脑上完成预下载与 SHA-256 校验（无需连接平板），可用于提前准备离线包或 U 盘；没有 Python 时只预取 UEFI 模块和 Apple 的内核文件
echo       --no-prefetch     不在电脑上预取 UEFI 模块（175 个小文件，共约 7.6 MB）和 Apple 的内核文件（约 31 MiB），改由平板自己下载
echo       --no-usb-cache    跳过 fastboot boot 后通过 USB 自动向平板导入 cache\ 缓存
echo       --usb-port COMx   指定维护环境 USB 串口号（如 COM5，默认按设备序列号自动识别）
echo       --log             只取日志：安装程序正在平板上运行时，通过 USB 把它的日志存到本脚本旁边（不含序列号、网络名称和密码）
echo       --fix-slot-a      当活动槽位为 B 时强制执行 fastboot --set-active=a（仅限独立单系统 macOS，或确认 HyperOS 已移至 A 槽）
echo       --skip-sha256     跳过 PREBUILT-SHA256SUMS 中的 installer.img SHA-256 校验
echo   -h, --help            显示此帮助信息并退出
echo.
echo 说明:
echo   本脚本仅在本地调用 fastboot 执行启动前检查，并以 fastboot boot 方式从内存启动
echo   installer.img（不会直接刷写任何分区）。若同目录存在预下载的 cache\ 目录（如整包 zip），
echo   会先在电脑上把安装还需要的 UEFI 模块从 GitHub（连不上时换用镜像）取到 cache\uefi\，
echo   再从 Apple 的服务器取好更新要用的内核文件（约 31 MiB）到 cache\apple\，
echo   启动后再自动通过 Windows 内置 USB 串口驱动将安装依赖包导入平板内存并校验 SHA-256，
echo   平板端不必再连 GitHub，免配代理即可安装。电脑上没取到的，平板会自己下载。不打印、不上传、不保存任何凭据或私钥。
goto :cleanup

:args_done
call :print_banner

if "%LOG_ONLY%"=="1" goto :log_only
if not "%PREFETCH_ONLY%"=="1" goto :step1
echo.
echo [1/2] 检查 installer.img 与 SHA-256 校验...
call :check_installer_image
if not "%EXIT_CODE%"=="0" goto :cleanup
echo.
echo [2/2] 预下载并校验安装依赖包...
call :run_uefi_prefetch
if not "%EXIT_CODE%"=="0" goto :cleanup
call :run_apple_prefetch
call :find_python3
if not defined PY_CMD if defined UEFI_STATE goto :prefetch_only_uefi
call :run_host_prefetch
if not "%EXIT_CODE%"=="0" goto :cleanup
echo.
echo [完成] 安装依赖包已准备就绪: %CACHE_DIR%
goto :cleanup

:log_only
echo.
echo [日志] 正在通过 USB 读取平板上安装程序的日志...
call :run_usb_session log 15
if "%USB_RC%"=="0" goto :cleanup
echo [错误] 没有取到日志：没有找到正在运行安装程序的平板，或它没有应答。
echo        No log: no tablet with the installer on its screen was found, or it did not answer. Nothing was written to the tablet: leave the installer on the screen, connect the tablet with a USB data cable and run install.cmd --log again.
echo        请让平板停在安装程序的页面，用 USB 数据线直连电脑，再运行 install.cmd --log
set "EXIT_CODE=1"
goto :cleanup

:prefetch_only_uefi
echo.
echo [提示] 这台电脑没有 Python 3.8+，只预取了 UEFI 模块和 Apple 的内核文件；其余安装依赖的预下载需要 Python。
echo        Only the UEFI modules and Apple's kernel files were fetched: the other files need Python 3.8 or later on this computer.
echo        UniXNU-piano-*-windows.zip 整包的 cache\ 已带有安装依赖包，用整包时不需要 Python。
if not "%UEFI_STATE%"=="all" set "EXIT_CODE=1"
goto :cleanup

:step1
rem [1/5] fastboot check
echo.
echo [1/5] 检查 fastboot 工具...
if not exist "%IMAGE%" call :say_no_image
if not exist "%IMAGE%" goto :cleanup
for /f "delims=" %%F in ('where fastboot.exe 2^>nul') do if not defined FASTBOOT set "FASTBOOT=%%F"
if not defined FASTBOOT if exist "%SCRIPT_DIR%platform-tools\fastboot.exe" set "FASTBOOT=%SCRIPT_DIR%platform-tools\fastboot.exe"
if not defined FASTBOOT call :fetch_fastboot
if not defined FASTBOOT (
    echo [错误] 未找到 fastboot.exe 工具。
    echo        fastboot was not found. Nothing was written to the tablet: install Android platform-tools, or unpack them next to this script, and run this again.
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
call :check_installer_image
if not "%EXIT_CODE%"=="0" goto :cleanup
call :run_uefi_prefetch
if not "%EXIT_CODE%"=="0" goto :cleanup
call :run_apple_prefetch

if "%PREFETCH%"=="1" (
    call :run_host_prefetch
    if not "%EXIT_CODE%"=="0" goto :cleanup
)

:step3
rem [3/5] Connected Fastboot device check
echo.
echo [3/5] 检查已连接的 Fastboot 设备...
"%FASTBOOT%" devices >"%TMP_OUT%" 2>&1
if errorlevel 1 (
    echo [错误] 执行 fastboot devices 失败：
    echo        fastboot devices failed. Nothing was written to the tablet: check the USB driver or permissions and the cable, then run this again.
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
rem A tablet that is not in fastboot mode may be at the installer already: then somebody is back for its log.
set "USB_RC=1"
if "%DEV_COUNT%"=="0" call :run_usb_session log 3
if "%USB_RC%"=="0" goto :log_instead
if defined SERIAL (
    if "%SERIAL_MATCH%"=="1" (
        set "SELECTED_SERIAL=%SERIAL%"
        goto :device_ok
    )
    if "%DEV_COUNT%"=="0" (
        echo [错误] 未检测到任何 Fastboot 设备（指定序列号不可用）。
        echo        No tablet in fastboot mode. Nothing was written to the tablet: turn it off, hold power and volume down, and connect it with a USB data cable.
        call :print_usb_hint
        set "EXIT_CODE=1"
        goto :cleanup
    )
    echo [错误] 未在已连接的 Fastboot 设备中找到指定序列号。
    echo        No connected tablet has the serial number you gave. Nothing was written to the tablet: check the -s option.
    echo        当前检测到 %DEV_COUNT% 台设备: %DEV_LIST%
    echo        请检查 -s / --serial 或环境变量 ANDROID_SERIAL。
    set "EXIT_CODE=1"
    goto :cleanup
)
if "%DEV_COUNT%"=="0" (
    echo [错误] 未检测到已连接的 Fastboot 设备。
    echo        No tablet in fastboot mode. Nothing was written to the tablet: turn it off, hold power and volume down, and connect it with a USB data cable.
    call :print_usb_hint
    set "EXIT_CODE=1"
    goto :cleanup
)
if %DEV_COUNT% GTR 1 (
    echo [错误] 检测到 %DEV_COUNT% 台 Fastboot 设备，请使用 -s ^<serial^> 指定目标设备：
    echo        More than one tablet is connected. Nothing was written to the tablet: disconnect the others, or name one with the -s option.
    echo        %DEV_LIST%
    echo        示例: install.cmd -s ^<serial^>
    set "EXIT_CODE=1"
    goto :cleanup
)
set "SELECTED_SERIAL=%FIRST_SERIAL%"
goto :device_ok

:log_instead
echo.
echo        平板上的安装程序正在运行，没有重新启动它。要从头再来，请关机后按住电源键 + 音量下进入 Fastboot，再运行本脚本。
echo        The installer is running on the tablet and was left alone. To start it anew, bring the tablet to fastboot mode and run this again.
goto :cleanup

:device_ok
echo       已选定 1 台 Fastboot 设备。

rem [4/5] Board and Bootloader Unlock check
echo.
echo [4/5] 检查机型与 Bootloader 解锁状态...
call :getvar product PRODUCT_RAW
if not defined PRODUCT_RAW (
    echo [警告] fastboot 没有返回机型（product 为空）：继续启动，平板上的安装程序会再次核对机型。
    goto :product_ok
)
rem The whole answer is looked at: a byte that the lines above leave at the end of the name makes it no other tablet (GitHub #62).
findstr /i /r /c:"product:.*piano" "%TMP_OUT%" >nul
if errorlevel 1 (
    echo [错误] 目标设备不是 Xiaomi Pad 8 Pro ^(piano^)！（读取到的 product: %PRODUCT_RAW%）
    echo        This is not a Xiaomi Pad 8 Pro, piano. Nothing was written to the tablet: connect the right tablet.
    echo        为避免误操作其他设备，已中止启动。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       机型检查通过: product = piano

:product_ok
call :getvar unlocked UNLOCKED_RAW
if not defined UNLOCKED_RAW (
    echo [警告] fastboot 没有返回解锁状态（unlocked 为空）：继续启动；若未解锁，平板会拒绝启动镜像，不会写入任何数据。
    goto :unlocked_ok
)
findstr /i /r /c:"unlocked:.*yes" "%TMP_OUT%" >nul
if errorlevel 1 (
    echo [错误] Bootloader 尚未解锁！（读取到的 unlocked: %UNLOCKED_RAW%）
    echo        The bootloader is locked. Nothing was written to the tablet: unlock it with the official Xiaomi tool, then run this again.
    echo        请先完成小米官方 Bootloader 解锁：
    echo        1^) 在小米社区申请解锁资格并等待审核通过；
    echo        2^) 在平板“开发者选项 -^> 设备解锁状态”中绑定账号与设备；
    echo        3^) 使用小米官方解锁工具解锁后再运行本脚本。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       解锁检查通过: unlocked = yes

:unlocked_ok
rem [5/5] Active Slot A check
echo.
echo [5/5] 检查活动槽位 ^(Slot A^)...
call :getvar current-slot SLOT_RAW
set "SLOT=%SLOT_RAW%"
if not defined SLOT goto :slot_unknown
if "%SLOT:~0,1%"=="_" set "SLOT=%SLOT:~1%"
if not defined SLOT goto :slot_unknown
if /i "%SLOT:~0,1%"=="a" goto :slot_ok
if /i not "%SLOT:~0,1%"=="b" goto :slot_unknown

echo [警告] 当前活动槽位为 B（读取到的 current-slot: %SLOT_RAW%），说明 HyperOS OTA 系统当前安装在 B 槽。
echo        注意：仅用 fastboot 切换活动槽位并不会把 HyperOS 移到 A 槽，直接装双系统会导致 HyperOS 无法启动！
if "%FIX_SLOT_A%"=="1" goto :do_set_slot_a
echo [错误] 当前活动槽位为 B，为保护 HyperOS 可正常启动，已中止启动。
echo        Slot B is active: HyperOS is in slot B after a system update. Nothing was written to the tablet. To keep HyperOS, run fastboot reboot and install one official update in System update: any update moves it to slot A, the full package is needed only when no update is offered. Wait 5 minutes on the desktop, then run this again. Only for macOS alone, run this again with --fix-slot-a: HyperOS will not start afterwards.
echo        请根据你的安装需求选择以下方式之一：
echo        ① 保留 HyperOS 双系统：运行 fastboot reboot 回到 HyperOS，在“系统更新”里装一次官方更新，任何一次更新都会把 HyperOS 换到 A 槽；没有新版本时才本地刷入完整包。更新后在桌面等 5 分钟，再运行本脚本；
echo        ② 仅安装独立单系统 macOS（不保留 HyperOS，之后它无法启动），或确认 HyperOS 已移至 A 槽：运行 install.cmd --fix-slot-a （自动执行 fastboot --set-active=a 切换到槽位 A）；
echo        ③ 若此前误切过槽位想直接回到 Android / HyperOS：运行 fastboot --set-active=b ^&^& fastboot reboot
set "EXIT_CODE=1"
goto :cleanup

:do_set_slot_a
rem Android marks the slot an update goes to before it writes there: until that update ends, slot A may hold half of its boot firmware.
call :getvar slot-unbootable:a A_UNBOOTABLE
if /i "%A_UNBOOTABLE%"=="yes" (
    echo [错误] A 槽里是没有完成的系统更新（slot-unbootable:a = yes），没有切换槽位。
    echo        Slot A holds an unfinished system update. Nothing was written to the tablet: run fastboot reboot to start HyperOS, let the update in System update end, or install the full package there if none is offered, wait 5 minutes on the desktop, then run this again.
    echo        现在切到 A 槽，平板可能无法启动。请运行 fastboot reboot 回到 HyperOS，在“系统更新”里把更新装完并重启；没有新版本时才本地刷入完整包。
    echo        更新后在桌面等 5 分钟，再重新运行本脚本。
    set "EXIT_CODE=1"
    goto :cleanup
)
echo       已指定 --fix-slot-a，正在切换到槽位 A ^(fastboot --set-active=a^)...
if defined SELECTED_SERIAL (
    "%FASTBOOT%" -s "%SELECTED_SERIAL%" --set-active=a >"%TMP_OUT%" 2>&1
) else (
    "%FASTBOOT%" --set-active=a >"%TMP_OUT%" 2>&1
)
if errorlevel 1 (
    echo [错误] 切换槽位失败：
    echo        The active slot could not be changed. No system partition was written: restart the tablet into fastboot mode and run this again.
    type "%TMP_OUT%"
    echo        请重新进入 fastboot 后再运行本脚本；要回到 HyperOS，运行 fastboot --set-active=b ^&^& fastboot reboot。
    set "EXIT_CODE=1"
    goto :cleanup
)
call :getvar current-slot SLOT_AFTER_RAW
set "SLOT=%SLOT_AFTER_RAW%"
if not defined SLOT goto :slot_switch_failed
if "%SLOT:~0,1%"=="_" set "SLOT=%SLOT:~1%"
if not defined SLOT goto :slot_switch_failed
if /i "%SLOT:~0,1%"=="a" goto :slot_ok

:slot_switch_failed
echo [错误] 切换后复查活动槽位仍不是 A！（读取到的 current-slot: %SLOT_AFTER_RAW%）
echo        The active slot is still not A. No system partition was written: restart the tablet into fastboot mode and run this again.
echo        已中止启动，请重新进入 fastboot 后再运行本脚本。
set "EXIT_CODE=1"
goto :cleanup

:slot_unknown
echo [警告] 没有读到可识别的活动槽位（current-slot: %SLOT_RAW%）：继续启动，平板上的安装程序会再次核对槽位。
goto :slot_done

:slot_ok
echo       槽位检查通过: current-slot = %SLOT%

:slot_done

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
    echo        The start failed. Nothing was written to the tablet: check the cable and the screen, bring the tablet back to fastboot mode and run this again.
    set "EXIT_CODE=1"
    goto :cleanup
)

echo.
echo [完成] installer.img 已发送至平板。
if "%NO_USB_CACHE%"=="1" goto :started
set "USB_JOB=log"
if exist "%CACHE_DIR%\*" set "USB_JOB=push"
call :run_usb_session %USB_JOB% 35
echo.
echo        以后触摸没有反应或安装出错时：让平板停在那一页、连着 USB 线，再双击 install.cmd，它会把日志存到旁边。
echo        If the touch screen does nothing or the installation stops: leave that page on, keep the cable in, and start install.cmd again. It saves the log.
:started
echo        维护环境仅在内存中启动，不改写分区；平板亮屏进入触屏向导后即可
echo        在平板上完成后续安装或更新（可保留数据线充电或拔线）。
goto :cleanup

rem Started inside the zip, Explorer gives this script a folder of its own without the other files. Said first, before anything is fetched.
:say_no_image
for %%P in ("%IMAGE%") do echo [错误] 未找到启动镜像: %%~P
echo        installer.img was not found. Nothing was written to the tablet: unpack the whole download and start this script from its folder.
echo        请先把下载的压缩包完整解压（右键，全部解压缩），再运行解压后文件夹里的 install.cmd，不要在压缩包里直接双击。
echo        镜像在别处时，用 --image PATH 指定。
set "EXIT_CODE=1"
goto :eof

rem Google's own package, next to this script. Not fetched or not complete: the message with the two ways by hand follows.
:fetch_fastboot
where powershell.exe >nul 2>nul
if errorlevel 1 goto :eof
echo       这台电脑没有 fastboot，正在从 Google 官方下载（约 8 MB）...
echo       No fastboot on this computer: fetching Google's platform-tools, about 8 MB.
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'; [Net.ServicePointManager]::SecurityProtocol = 'Tls12'; $d = $env:SCRIPT_DIR; $z = Join-Path $d 'platform-tools.part.zip'; try { Invoke-WebRequest -UseBasicParsing -TimeoutSec 120 -Uri 'https://dl.google.com/android/repository/platform-tools-latest-windows.zip' -OutFile $z; Expand-Archive -LiteralPath $z -DestinationPath $d -Force; exit 0 } catch { Write-Host ('      ' + $_.Exception.Message); exit 1 } finally { Remove-Item -LiteralPath $z -ErrorAction SilentlyContinue }"
if errorlevel 1 goto :eof
if exist "%SCRIPT_DIR%platform-tools\fastboot.exe" set "FASTBOOT=%SCRIPT_DIR%platform-tools\fastboot.exe"
goto :eof

:check_installer_image
if not exist "%IMAGE%" call :say_no_image
if not exist "%IMAGE%" goto :eof
for %%I in ("%IMAGE%") do set "IMG_DIR=%%~dpI"
for %%I in ("%IMAGE%") do set "IMAGE=%%~fI"
if not defined CACHE_DIR set "CACHE_DIR=%IMG_DIR%cache"
for %%C in ("%CACHE_DIR%") do set "CACHE_DIR=%%~fC"
set "SUMS_FILE=%IMG_DIR%PREBUILT-SHA256SUMS"
if not exist "%SUMS_FILE%" if exist "%CACHE_DIR%\PREBUILT-SHA256SUMS" set "SUMS_FILE=%CACHE_DIR%\PREBUILT-SHA256SUMS"

if "%SKIP_SHA256%"=="1" (
    echo       已按 --skip-sha256 跳过 SHA-256 校验。
    goto :eof
)
if not exist "%SUMS_FILE%" (
    echo       提示: 未在镜像旁找到 PREBUILT-SHA256SUMS，跳过 SHA-256 校验。
    goto :eof
)

set "EXPECTED_HASH="
for /f "usebackq tokens=1,*" %%A in ("%SUMS_FILE%") do call :parse_sum_line "%%~A" "%%~B"
if not defined EXPECTED_HASH (
    for %%P in ("%SUMS_FILE%") do echo [错误] 在 %%~P 中未找到 installer.img 的校验记录。
    echo        The checksum list has no line for installer.img. Nothing was written to the tablet: download the complete release again.
    echo        请重新下载完整的发布包，或仅在确认镜像可信时使用 --skip-sha256。
    set "EXIT_CODE=1"
    goto :eof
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
    echo        The SHA-256 of installer.img could not be computed. Nothing was written to the tablet: unpack the download again and run this again.
    echo        请确认 PowerShell 或 certutil 可用，或仅在确认镜像可信时使用 --skip-sha256。
    set "EXIT_CODE=1"
    goto :eof
)
if /i not "%ACTUAL_HASH%"=="%EXPECTED_HASH%" (
    echo [错误] installer.img SHA-256 校验失败！
    echo        installer.img does not match its SHA-256. Nothing was written to the tablet: the download is incomplete or damaged, download it again.
    echo        期望值: %EXPECTED_HASH%
    echo        实际值: %ACTUAL_HASH%
    echo        镜像可能下载不完整或已损坏，请重新下载发布包中的 installer.img 后重试。
    set "EXIT_CODE=1"
    goto :eof
)
echo       SHA-256 校验通过: %ACTUAL_HASH%
goto :eof

:find_python3
set "PY_CMD="
set "PY_ARG="
python.exe -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>nul
if not errorlevel 1 (
    set "PY_CMD=python.exe"
    goto :eof
)
py.exe -3 -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>nul
if not errorlevel 1 (
    set "PY_CMD=py.exe"
    set "PY_ARG=-3"
    goto :eof
)
python3.exe -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>nul
if not errorlevel 1 (
    set "PY_CMD=python3.exe"
)
goto :eof

:run_uefi_prefetch
rem UEFI_STATE: empty = nothing to do or not done here, all = every module is in the cache, part = some are missing.
set "UEFI_STATE="
if "%NO_PREFETCH%"=="1" goto :eof
if not exist "%CACHE_DIR%\prebuilt-manifest.json" goto :eof
where powershell.exe >nul 2>nul
if errorlevel 1 (
    echo       [提示] 未检测到 PowerShell，跳过在电脑上预取 UEFI 模块（平板会自己下载）。
    goto :eof
)
set "PIANO_CMD_SELF=%~f0"
set "PIANO_HOST_CACHE=%CACHE_DIR%"
:uefi_prefetch_try
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$s = (Get-Content -LiteralPath $env:PIANO_CMD_SELF -Encoding UTF8 | Where-Object { $_ -match '^::P[FX]: ' } | ForEach-Object { $_.Substring(6) }) -join [char]10; Invoke-Expression $s"
set "UEFI_RC=%ERRORLEVEL%"
rem A new PowerShell for every try: it sees a proxy or a network that was switched on meanwhile.
if "%UEFI_RC%"=="12" goto :uefi_prefetch_try
set "PIANO_CMD_SELF="
set "PIANO_HOST_CACHE="
if "%UEFI_RC%"=="13" goto :eof
if "%UEFI_RC%"=="0" (
    set "UEFI_STATE=all"
    goto :eof
)
set "UEFI_STATE=part"
if "%UEFI_RC%"=="10" goto :eof
if "%UEFI_RC%"=="11" (
    echo       已退出，没有向平板写入任何内容。 / Quit. Nothing was written to the tablet.
    set "EXIT_CODE=1"
    goto :eof
)
echo       [提示] 在电脑上预取 UEFI 模块中断，继续；缺的由平板自己下载。
echo              Fetching the UEFI modules on the computer stopped early. Going on: the tablet downloads the rest itself.
goto :eof

:run_apple_prefetch
rem The four files an update takes from Apple's IPSW: with them here, the tablet needs no network. Never a reason to stop or to ask.
if "%NO_PREFETCH%"=="1" goto :eof
if not exist "%CACHE_DIR%\prebuilt-manifest.json" goto :eof
rem --prefetch brings the same files whole, with Python.
if "%PREFETCH%"=="1" call :find_python3
if "%PREFETCH%"=="1" if defined PY_CMD goto :eof
where powershell.exe >nul 2>nul
if errorlevel 1 goto :eof
set "PIANO_CMD_SELF=%~f0"
set "PIANO_HOST_CACHE=%CACHE_DIR%"
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$s = (Get-Content -LiteralPath $env:PIANO_CMD_SELF -Encoding UTF8 | Where-Object { $_ -match '^::P[AX]: ' } | ForEach-Object { $_.Substring(6) }) -join [char]10; Invoke-Expression $s"
set "APPLE_RC=%ERRORLEVEL%"
set "PIANO_CMD_SELF="
set "PIANO_HOST_CACHE="
if "%APPLE_RC%"=="0" goto :eof
echo       [提示] 没有预取到 Apple 的内核文件，由平板自己连 Wi-Fi 获取（约 31 MiB），继续。 / The tablet fetches these 31 MiB from Apple itself over Wi-Fi.
goto :eof

:run_host_prefetch
call :find_python3
if not defined PY_CMD (
    echo [错误] 在 Windows 上执行 --prefetch 需要 Python 3.8+。
    echo        方式 1: 直接下载包含完整 cache\ 依赖目录的 UniXNU-piano-*-windows.zip 整包（无需安装 Python）；
    echo        方式 2: 执行 winget install Python.Python.3.12 安装 Python 3 后重试。
    set "EXIT_CODE=1"
    goto :eof
)
echo.
echo [预下载] 正在电脑上预下载并校验安装依赖至: %CACHE_DIR%
set "PIANO_CMD_SELF=%~f0"
set "PIANO_HOST_IMAGE=%IMAGE%"
set "PIANO_HOST_CACHE=%CACHE_DIR%"
set "PIANO_HOST_APPLE_FULL=%PREFETCH_APPLE%"
if defined PY_ARG (
    "%PY_CMD%" %PY_ARG% -c "import os,pathlib;p=pathlib.Path(os.environ['PIANO_CMD_SELF']).read_text('utf-8');exec('\n'.join(l[6:] for l in p.splitlines() if l.startswith('::PY: ')))"
) else (
    "%PY_CMD%" -c "import os,pathlib;p=pathlib.Path(os.environ['PIANO_CMD_SELF']).read_text('utf-8');exec('\n'.join(l[6:] for l in p.splitlines() if l.startswith('::PY: ')))"
)
if errorlevel 1 (
    echo [错误] 预下载安装依赖未完成，请检查电脑网络或代理设置后重试（支持断点续传）。
    set "EXIT_CODE=1"
)
set "PIANO_CMD_SELF="
set "PIANO_HOST_IMAGE="
set "PIANO_HOST_CACHE="
set "PIANO_HOST_APPLE_FULL="
goto :eof

:run_usb_session
rem With the installer on the tablet, over its USB serial port. push: give it cache\, then fetch its log. log: only the log, saved beside this
rem script. %2: how many seconds to wait for the port. USB_RC: 0 when that has worked, for log only with a log.
set "USB_RC=1"
where powershell.exe >nul 2>nul
if errorlevel 1 (
    echo [提示] 未检测到 PowerShell，不能通过 USB 与平板通信：不导入本地 cache\（平板仍可连接 Wi-Fi 在线下载），也不取安装日志。
    goto :eof
)
if "%~1"=="push" (
    echo.
    echo [USB 缓存导入] 正在等待平板维护环境就绪并导入本地安装依赖包（请暂勿拔线）...
)
set "PIANO_CMD_SELF=%~f0"
set "PIANO_HOST_JOB=%~1"
set "PIANO_HOST_WAIT=%~2"
set "PIANO_HOST_LOG_DIR=%SCRIPT_DIR%"
set "PIANO_HOST_IMAGE=%IMAGE%"
set "PIANO_HOST_CACHE=%CACHE_DIR%"
set "PIANO_HOST_SERIAL=%SELECTED_SERIAL%"
if not defined SELECTED_SERIAL set "PIANO_HOST_SERIAL=%SERIAL%"
set "PIANO_HOST_PORT=%USB_PORT%"
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$s = (Get-Content -LiteralPath $env:PIANO_CMD_SELF -Encoding UTF8 | Where-Object { $_.StartsWith('::PS: ') } | ForEach-Object { $_.Substring(6) }) -join [char]10; Invoke-Expression $s"
set "USB_RC=%ERRORLEVEL%"
if not "%USB_RC%"=="0" if "%~1"=="push" echo       [提示] USB 缓存导入中断，平板仍可通过 Wi-Fi 在线完成下载。
set "PIANO_CMD_SELF="
set "PIANO_HOST_JOB="
set "PIANO_HOST_WAIT="
set "PIANO_HOST_LOG_DIR="
set "PIANO_HOST_IMAGE="
set "PIANO_HOST_CACHE="
set "PIANO_HOST_SERIAL="
set "PIANO_HOST_PORT="
goto :eof

rem Which release this folder has, for the photo of this window: "v1.3.12 build a1b2c3d", the build as on the tablet's screen.
:find_release
if defined RELEASE goto :eof
for /f "usebackq delims=" %%V in (`powershell.exe -NoProfile -Command "$e = @(); try { $c = $env:CACHE_DIR; if (-not $c) { $c = [IO.Path]::Combine([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($env:IMAGE)), 'cache') }; $v = (ConvertFrom-Json ([IO.File]::ReadAllText([IO.Path]::Combine($c, 'prebuilt-manifest.json')))).version; if ($v -match '\A[0-9A-Za-z.-]+\z') { $e += 'v' + $v } } catch {}; try { $f = [IO.File]::OpenRead($env:IMAGE); $b = New-Object byte[] 4096; [void]$f.Read($b, 0, 4096); $f.Close(); if ([Text.Encoding]::ASCII.GetString($b) -match 'piano\.initrd_sha256=([0-9a-f]{7})') { $e += 'build ' + $matches[1] } } catch {}; $e -join ' '" 2^>nul`) do set "RELEASE=%%V"
goto :eof

:print_release
call :find_release
if defined RELEASE echo        版本 Version: %RELEASE%
goto :eof

:print_banner
call :find_release
echo ================================================================
echo   Xiaomi Pad 8 Pro ^(piano^) · macOS Installer Launcher
if defined RELEASE echo   版本 Version: %RELEASE%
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
call :trim GVL_V
rem A line without a value, as "< waiting for any device >": cmd cannot take the first letter of nothing, and the script would end here.
if not defined GVL_V goto :eof
rem The name slot-unbootable:a has a colon of its own: its last letter is at the start of the value.
if /i "%GVL_K%:%GVL_V:~0,1%"=="%GV_KEY%" goto :gv_slot_value
if /i "%GVL_K%"=="%GV_KEY%" set "GV_VAL=%GVL_V%"
goto :eof

:gv_slot_value
set "GVL_V=%GVL_V:~2%"
call :trim GVL_V
set "GV_VAL=%GVL_V%"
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
if not "%EXIT_CODE%"=="0" call :print_release
if exist "%TMP_OUT%" del /f /q "%TMP_OUT%" >nul 2>&1
endlocal & exit /b %EXIT_CODE%

::PF: $ErrorActionPreference = 'Stop'
::PF: $CacheDir = $env:PIANO_HOST_CACHE
::PF: $UefiDir = [IO.Path]::Combine($CacheDir, 'uefi')
::PF: $Workers = 8
::PF: $ExitGoOn, $ExitQuit, $ExitAgain, $ExitNoList = 10, 11, 12, 13
::PF:
::PF: $rows = @{}
::PF: try {
::PF:     $manifest = [IO.File]::ReadAllText([IO.Path]::Combine($CacheDir, 'prebuilt-manifest.json')) | ConvertFrom-Json
::PF:     foreach ($r in @($manifest.remote_uefi | Where-Object { $_ })) {
::PF:         $name = ([string]$r.sha256).ToLowerInvariant()
::PF:         if ($name -notmatch '^[0-9a-f]{64}$' -or [string]$r.url -notmatch '^https://[^\s]+$') { throw 'row' }
::PF:         if (-not $rows.ContainsKey($name)) { $rows[$name] = [pscustomobject]@{ Url = [string]$r.url; Sha = $name; Bytes = [int64]$r.bytes } }
::PF:     }
::PF: } catch {
::PF:     Write-Host '      [警告] cache\prebuilt-manifest.json 读不出 UEFI 模块列表，跳过在电脑上预取（平板会自己下载）。'
::PF:     Write-Host '             The list of UEFI modules could not be read. The computer skips this step; the tablet downloads them itself.'
::PF:     exit $ExitNoList
::PF: }
::PF: $total = $rows.Count
::PF: if ($total -eq 0) { exit $ExitNoList }
::PF:
::PF: $hasher = New-Object Security.Cryptography.SHA256CryptoServiceProvider
::PF: $missing = New-Object Collections.Generic.List[object]
::PF: foreach ($r in $rows.Values) {
::PF:     $ok = $false
::PF:     try {
::PF:         $info = New-Object IO.FileInfo ([IO.Path]::Combine($UefiDir, $r.Sha))
::PF:         if ($info.Exists -and $info.Length -eq $r.Bytes) {
::PF:             $ok = [BitConverter]::ToString($hasher.ComputeHash([IO.File]::ReadAllBytes($info.FullName))).Replace('-', '') -eq $r.Sha
::PF:         }
::PF:     } catch {}
::PF:     if (-not $ok) { $missing.Add($r) }
::PF: }
::PF: if ($missing.Count -eq 0) {
::PF:     Write-Host "      $total 个 UEFI 模块已在电脑上（cache\uefi\），不用下载。"
::PF:     exit 0
::PF: }
::PF:
::PF: Write-Host "      正在电脑上预取 UEFI 模块（共 $total 个，缺 $($missing.Count) 个），平板启动后就不用再连 GitHub..."
::PX: [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
::PX: [Net.ServicePointManager]::DefaultConnectionLimit = 32
::PX: $proxy = [Net.WebRequest]::GetSystemWebProxy()
::PX: foreach ($px in @($env:HTTPS_PROXY, $env:HTTP_PROXY)) {
::PX:     if (-not $px) { continue }
::PX:     try {
::PX:         $pu = [Uri]$(if ($px -match '://') { $px.Trim() } else { 'http://' + $px.Trim() })
::PX:         if ($pu.Scheme -ne 'http') { continue }
::PX:         $wp = New-Object Net.WebProxy ('http://{0}:{1}' -f $pu.Host, $pu.Port)
::PX:         if ($pu.UserInfo) {
::PX:             $user, $pass = $pu.UserInfo.Split([char[]]':', 2) | ForEach-Object { [Uri]::UnescapeDataString($_) }
::PX:             $wp.Credentials = New-Object Net.NetworkCredential ($user, [string]$pass)
::PX:         }
::PX:         $proxy = $wp
::PX:         break
::PX:     } catch {}
::PX: }
::PF:
::PF: $worker = {
::PF:     param($Queue, $Arrived, $State, $UefiDir, $Proxy, $Index)
::PF:     $ErrorActionPreference = 'Stop'
::PF:     $FirstByteMs = 8000
::PF:     $FailsUntilDown = 3
::PF:     $hasher = New-Object Security.Cryptography.SHA256CryptoServiceProvider
::PF:
::PF:     function Get-Routes([string]$Url) {
::PF:         $Url
::PF:         if ($Url -notmatch '^https://(raw\.githubusercontent|github)\.com/') { return }
::PF:         foreach ($m in 'https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net') { "$m/$Url" }
::PF:         if ($Url -cmatch '^https://raw\.githubusercontent\.com/([^/]+/[^/]+)/([0-9a-f]{40})/([^?]+)$') {
::PF:             foreach ($m in 'https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net') { "$m/gh/$($Matches[1])@$($Matches[2])/$($Matches[3])" }
::PF:         }
::PF:     }
::PF:
::PF:     function Get-Bytes([string]$Url, [int]$Size) {
::PF:         $req = [Net.WebRequest]::Create($Url)
::PF:         $req.Proxy = $Proxy
::PF:         $req.UserAgent = 'piano-host-prefetch/1.2'
::PF:         $req.Timeout = $FirstByteMs
::PF:         $req.ReadWriteTimeout = $FirstByteMs
::PF:         $clock = [Diagnostics.Stopwatch]::StartNew()
::PF:         $limitMs = 30000 + $Size / 16
::PF:         $done = $false
::PF:         try {
::PF:             $in = $req.GetResponse().GetResponseStream()
::PF:             $buf = New-Object byte[] ($Size + 1)
::PF:             $at = 0
::PF:             while ($at -le $Size -and ($n = $in.Read($buf, $at, $buf.Length - $at)) -gt 0) {
::PF:                 $at += $n
::PF:                 if ($clock.ElapsedMilliseconds -gt $limitMs) { throw 'slow' }
::PF:             }
::PF:             if ($at -ne $Size) { throw 'size' }
::PF:             $in.Close()
::PF:             $done = $true
::PF:             [Array]::Resize([ref]$buf, $Size)
::PF:             return , $buf
::PF:         } finally {
::PF:             if (-not $done) { $req.Abort() }
::PF:         }
::PF:     }
::PF:
::PF:     $row = $null
::PF:     while (-not $State.WriteFailed -and $Queue.TryDequeue([ref]$row)) {
::PF:         $routes = @(Get-Routes $row.Url | ForEach-Object { [pscustomobject]@{ Url = $_; Site = ([Uri]$_).Host } })
::PF:         # The route that just worked, else the file's own address, else (it is down) every worker tries another one:
::PF:         # routes that only hang then cost their 8 seconds side by side.
::PF:         while ($true) {
::PF:             $open = @($routes | Where-Object { [int]$State.Fails[$_.Site] -lt $FailsUntilDown })
::PF:             if ($open.Count -eq 0) { break }
::PF:             $route = @($open | Where-Object { $_.Site -eq $State.Good })[0]
::PF:             if (-not $route) { $route = if (-not $State.Spread -and $open[0].Url -eq $row.Url) { $open[0] } else { $open[$Index % $open.Count] } }
::PF:             $routes = @($routes | Where-Object { $_.Site -ne $route.Site })
::PF:             $State.Now = $route.Site
::PF:             $data = $null
::PF:             try {
::PF:                 $data = Get-Bytes $route.Url $row.Bytes
::PF:                 if ([BitConverter]::ToString($hasher.ComputeHash($data)).Replace('-', '') -ne $row.Sha) { $data = $null }
::PF:             } catch { $data = $null }
::PF:             if ($null -eq $data) {
::PF:                 $State.Fails[$route.Site] = 1 + [int]$State.Fails[$route.Site]
::PF:                 continue
::PF:             }
::PF:             $State.Fails[$route.Site] = 0
::PF:             $State.Good = $route.Site
::PF:             $final = [IO.Path]::Combine($UefiDir, $row.Sha)
::PF:             try {
::PF:                 [IO.File]::WriteAllBytes("$final.part", $data)
::PF:                 if ([IO.File]::Exists($final)) { [IO.File]::Delete($final) }
::PF:                 [IO.File]::Move("$final.part", $final)
::PF:                 $Arrived.Enqueue($row.Sha)
::PF:             } catch { $State.WriteFailed = $true }
::PF:             break
::PF:         }
::PF:     }
::PF: }
::PF:
::PF: $live = -not [Console]::IsOutputRedirected
::PF: $have = $total - $missing.Count
::PF: $shown = $have
::PF: $state = [hashtable]::Synchronized(@{ Good = ''; Now = ''; WriteFailed = $false; Spread = $false; Fails = $null })
::PF: try { [void][IO.Directory]::CreateDirectory($UefiDir) } catch { $state.WriteFailed = $true }
::PF:
::PF: foreach ($round in 1, 2) {
::PF:     if ($missing.Count -eq 0 -or $state.WriteFailed) { break }
::PF:     # Nothing at all came in the first round: a proxy that is set but not running stops every route, so go without it.
::PF:     if ($round -eq 2 -and -not $state.Good) { $proxy = New-Object Net.WebProxy; $state.Spread = $true }
::PF:     $state.Fails = [hashtable]::Synchronized(@{})
::PF:     $queue = New-Object Collections.Concurrent.ConcurrentQueue[object]
::PF:     foreach ($r in $missing) { $queue.Enqueue($r) }
::PF:     $arrived = New-Object Collections.Concurrent.ConcurrentQueue[string]
::PF:     $got = @{}
::PF:     $jobs = foreach ($i in 0..([Math]::Min($Workers, $missing.Count) - 1)) {
::PF:         $ps = [PowerShell]::Create().AddScript($worker.ToString()).AddArgument($queue).AddArgument($arrived).AddArgument($state).AddArgument($UefiDir).AddArgument($proxy).AddArgument($i)
::PF:         [pscustomobject]@{ Shell = $ps; Run = $ps.BeginInvoke() }
::PF:     }
::PF:     do {
::PF:         $busy = @($jobs | Where-Object { -not $_.Run.IsCompleted }).Count -gt 0
::PF:         $sha = $null
::PF:         while ($arrived.TryDequeue([ref]$sha)) { $got[$sha] = $true; $have++ }
::PF:         if ($live) {
::PF:             Write-Host -NoNewline ("`r      已取 {0}/{1}  {2}" -f $have, $total, ([string]$state.Now).PadRight(28))
::PF:         } elseif ($have -ge $shown + 25) {
::PF:             $shown = $have
::PF:             Write-Host "      已取 $have/$total"
::PF:         }
::PF:         if ($busy) { Start-Sleep -Milliseconds 200 }
::PF:     } while ($busy)
::PF:     foreach ($j in $jobs) { $j.Shell.Dispose() }
::PF:     $left = New-Object Collections.Generic.List[object]
::PF:     foreach ($r in $missing) { if (-not $got.ContainsKey($r.Sha)) { $left.Add($r) } }
::PF:     $missing = $left
::PF: }
::PF: if ($live) { Write-Host '' }
::PF:
::PF: if ($missing.Count -eq 0) {
::PF:     Write-Host "      [完成] 已取 $total/$total，全部通过 SHA-256 校验，保存在 cache\uefi\。"
::PF:     exit 0
::PF: }
::PF:
::PF: $n = $missing.Count
::PF: Write-Host ''
::PF: if ($state.WriteFailed) {
::PF:     Write-Host "[提示] 还缺 $n/$total 个 UEFI 模块：cache\uefi\ 写不进去（磁盘已满、文件夹只读，或路径太长）。"
::PF:     Write-Host "       $n of $total UEFI modules are missing: cache\uefi cannot be written (disk full, read-only folder, or path too long)."
::PF: } else {
::PF:     Write-Host "[提示] 还缺 $n/$total 个 UEFI 模块：现在从 GitHub 和各个镜像都取不到。"
::PF:     Write-Host "       $n of $total UEFI modules are missing: neither GitHub nor its mirrors deliver them now."
::PF: }
::PF: Write-Host '       没有向平板写入任何内容；已取到的会保留，下次只取缺的。'
::PF: Write-Host '       Nothing was written to the tablet. What arrived stays; the next try fetches only the rest.'
::PF: if ([Console]::IsInputRedirected) {
::PF:     Write-Host '       没有可以回答的控制台，继续；缺的由平板自己下载。 / No console to answer: going on, the tablet downloads the rest itself.'
::PF:     exit $ExitGoOn
::PF: }
::PF: Write-Host '       回车 = 重试（先打开代理，或换一个网络） / Enter = try again, after switching on a proxy or changing to another network'
::PF: Write-Host '       C    = 继续，缺的由平板自己下载         / C = go on, the tablet downloads the rest itself'
::PF: Write-Host '       Q    = 退出                             / Q = quit'
::PF: while ($true) {
::PF:     Write-Host -NoNewline '       请选择 / Your choice [Enter/C/Q]: '
::PF:     $answer = [Console]::ReadLine()
::PF:     if ($null -eq $answer) { exit $ExitGoOn }
::PF:     switch ($answer.Trim()) {
::PF:         '' { exit $ExitAgain }
::PF:         'c' { exit $ExitGoOn }
::PF:         'q' { exit $ExitQuit }
::PF:     }
::PF: }

::PA: $ErrorActionPreference = 'Stop'
::PA: $CacheDir = $env:PIANO_HOST_CACHE
::PA: $WaitMs = 8000
::PA: $TriesInVain = 2
::PA: $hasher = New-Object Security.Cryptography.SHA256CryptoServiceProvider
::PA: $buf = New-Object byte[] 262144
::PA: $live = -not [Console]::IsOutputRedirected
::PA: # Slower than 100 KB/s, or cut off again and again: the tablet's own Wi-Fi does no worse.
::PA: $until = [DateTime]::UtcNow.AddMinutes(5)
::PA:
::PA: function Test-Piece([string]$Path, [long]$Size, [string]$Sha) {
::PA:     $info = New-Object IO.FileInfo $Path
::PA:     if (-not $info.Exists -or $info.Length -ne $Size) { return $false }
::PA:     $in = $info.OpenRead()
::PA:     try { return [BitConverter]::ToString($hasher.ComputeHash($in)).Replace('-', '') -eq $Sha } finally { $in.Close() }
::PA: }
::PA:
::PA: # The piece into Final.part, which an interrupted run goes on with, then Final. False: Apple's server does not deliver it.
::PA: function Get-Piece($Row, [string]$Final) {
::PA:     $part = "$Final.part"
::PA:     $size = [long]$Row.bytes
::PA:     $failed = 0
::PA:     $wrong = 0
::PA:     [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Final))
::PA:     while ($failed -lt $TriesInVain * $routes.Count -and $wrong -lt 2 -and [DateTime]::UtcNow -lt $until) {
::PA:         $at = [long]0
::PA:         if ([IO.File]::Exists($part)) { $at = (New-Object IO.FileInfo $part).Length }
::PA:         if ($at -ge $size) {
::PA:             if (Test-Piece $part $size $Row.sha256) {
::PA:                 if ([IO.File]::Exists($Final)) { [IO.File]::Delete($Final) }
::PA:                 [IO.File]::Move($part, $Final)
::PA:                 return $true
::PA:             }
::PA:             [IO.File]::Delete($part)
::PA:             $wrong++
::PA:             continue
::PA:         }
::PA:         $start = $at
::PA:         $first = [long]$Row.offset + $at
::PA:         $last = [long]$Row.offset + $size - 1
::PA:         $req = [Net.WebRequest]::Create([string]$Row.url)
::PA:         $req.Proxy = $routes[0]
::PA:         $req.AllowAutoRedirect = $false
::PA:         $req.UserAgent = 'piano-host-prefetch/1.3'
::PA:         $req.Timeout = $WaitMs
::PA:         $req.ReadWriteTimeout = $WaitMs
::PA:         $req.AddRange($first, $last)
::PA:         $out = $null
::PA:         try {
::PA:             $answer = $req.GetResponse()
::PA:             if ([int]$answer.StatusCode -ne 206 -or -not ([string]$answer.Headers['Content-Range']).StartsWith("bytes $first-$last/")) { throw 'range' }
::PA:             $in = $answer.GetResponseStream()
::PA:             $out = New-Object IO.FileStream ($part, [IO.FileMode]::Append)
::PA:             while ($at -lt $size -and [DateTime]::UtcNow -lt $until -and ($n = $in.Read($buf, 0, [int][Math]::Min($buf.Length, $size - $at))) -gt 0) {
::PA:                 $out.Write($buf, 0, $n)
::PA:                 $at += $n
::PA:                 if ($clock.ElapsedMilliseconds -ge $(if ($live) { 300 } else { 5000 })) {
::PA:                     $clock.Restart()
::PA:                     $text = '      已取 {0}/{1} MiB' -f (($before + $at) -shr 20), ($total -shr 20)
::PA:                     if ($live) { Write-Host -NoNewline "`r$text" } else { Write-Host $text }
::PA:                 }
::PA:             }
::PA:         } catch {} finally {
::PA:             if ($out) { $out.Close() }
::PA:             $req.Abort()
::PA:         }
::PA:         if ($at -gt $start) { $failed = 0 } else { $failed++; [Array]::Reverse($routes) }
::PA:     }
::PA:     return $false
::PA: }
::PA:
::PA: try {
::PA:     $manifest = [IO.File]::ReadAllText([IO.Path]::Combine($CacheDir, 'prebuilt-manifest.json')) | ConvertFrom-Json
::PA:     $rows = @($manifest.remote_apple | Where-Object { $_ })
::PA:     if ($rows.Count -eq 0) { exit 0 }
::PA:     $missing = @(foreach ($r in $rows) {
::PA:         # Only Apple's own server, and only below cache\apple.
::PA:         if ([string]$r.url -cnotmatch '^https://([a-z0-9-]+\.)+(cdn-)?apple\.com/[^\s]+$' -or [string]$r.path -cnotmatch '^apple/\w+/[\w-][\w.-]*\.deflate$') { throw 'row' }
::PA:         $final = [IO.Path]::Combine($CacheDir, ([string]$r.path).Replace('/', '\'))
::PA:         if ((Test-Piece $final $r.bytes $r.sha256) -or (Test-Piece $final.Substring(0, $final.Length - 8) $r.file_bytes $r.file_sha256)) { continue }
::PA:         [pscustomobject]@{ Row = $r; Final = $final }
::PA:     })
::PA:     if ($missing.Count -gt 0) {
::PA:         $total = [long]0
::PA:         foreach ($m in $missing) { $total += [long]$m.Row.bytes }
::PA:         $before = [long]0
::PA:         # Apple's server is reached best without the proxy, which is asked second.
::PA:         $routes = @(New-Object Net.WebProxy)
::PA:         $direct = $false
::PA:         try { $direct = $proxy.IsBypassed([Uri][string]$missing[0].Row.url) } catch {}
::PA:         if (-not $direct) { $routes += $proxy }
::PA:         Write-Host ('      正在电脑上从 Apple 的服务器预取内核文件（约 {0} MiB），更新时平板就不用联网...' -f ($total -shr 20))
::PA:         $clock = [Diagnostics.Stopwatch]::StartNew()
::PA:         foreach ($m in $missing) {
::PA:             $ok = Get-Piece $m.Row $m.Final
::PA:             if (-not $ok) { if ($live) { Write-Host '' }; exit 3 }
::PA:             $before += [long]$m.Row.bytes
::PA:         }
::PA:         if ($live) { Write-Host '' }
::PA:     }
::PA:     Write-Host "      Apple 的内核文件齐全（$($rows.Count) 个，SHA-256 校验通过）。"
::PA:     exit 0
::PA: } catch { exit 3 }

::PS: $ErrorActionPreference = 'Stop'
::PS: $Job = $env:PIANO_HOST_JOB
::PS: $ImagePath = $env:PIANO_HOST_IMAGE
::PS: $CacheDir = $env:PIANO_HOST_CACHE
::PS: $TargetSerial = if ($env:PIANO_HOST_SERIAL) { $env:PIANO_HOST_SERIAL.Trim() } else { '' }
::PS: $ExplicitPort = if ($env:PIANO_HOST_PORT) { $env:PIANO_HOST_PORT.Trim() } else { '' }
::PS: $WaitSec = if ($env:PIANO_USB_WAIT_SECONDS) { [double]$env:PIANO_USB_WAIT_SECONDS } else { [double]$env:PIANO_HOST_WAIT }
::PS: $MaxFileBytes = 128MB
::PS: $HeadroomBytes = 1536MB
::PS: $ChunkBytes = 1MB
::PS: # What the installer says about itself, without serial numbers, network names, addresses and passwords. One from before installer-log has the
::PS: # parts of it, and the filter. The same line is in install.sh.
::PS: $LogCommand = @'
::PS: if [ -x /bin/installer-log ]; then installer-log; else cd /run/piano && { for f in touch.log firmware.log setup.log; do echo "==== $f"; tail -n 80 $f; done; echo "==== kernel"; dmesg | grep -iE "nt36532|THP|panel_follower|input: " | tail -n 80; grep N: /proc/bus/input/devices; grep "spi[0-9.]*$" /proc/interrupts; } 2>&1 | python3 -c 'import re,sys; sys.path.insert(0, "/opt/piano/src/tooling/installer"); import feedback; known = re.findall(r"serialno=(\S+)", open("/run/piano/abl-cmdline").read()); print(feedback.sanitize(sys.stdin.read(), [(s, "<SERIAL>") for s in known]))'; fi
::PS: '@
::PS:
::PS: function Get-Sha256Hex([string]$Path) {
::PS:     return (Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash.ToLowerInvariant()
::PS: }
::PS:
::PS: function Read-SumsFile([string]$Path, [hashtable]$Map) {
::PS:     if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return }
::PS:     foreach ($line in (Get-Content -LiteralPath $Path -Encoding UTF8)) {
::PS:         $t = $line.Trim()
::PS:         if ($t -match '^([0-9a-fA-F]{64}) [ \*](\S+)$') {
::PS:             $Map[$Matches[2]] = $Matches[1].ToLowerInvariant()
::PS:         }
::PS:     }
::PS: }
::PS:
::PS: function Find-PianoComPort([string]$Serial, [string]$Explicit) {
::PS:     if ($Explicit) {
::PS:         $names = [System.IO.Ports.SerialPort]::GetPortNames()
::PS:         foreach ($n in $names) {
::PS:             if ($n.Equals($Explicit, [System.StringComparison]::OrdinalIgnoreCase)) { return $n }
::PS:         }
::PS:         return $null
::PS:     }
::PS:     $entities = @()
::PS:     try {
::PS:         $entities = @(Get-CimInstance -ClassName Win32_PnPEntity -Filter "Name LIKE '%(COM%)'" -ErrorAction Stop)
::PS:     } catch {
::PS:         try { $entities = @(Get-WmiObject -Class Win32_PnPEntity -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '\(COM\d+\)' }) } catch {}
::PS:     }
::PS:     $cands = @()
::PS:     $parentPrefix = ''
::PS:     if ($Serial) {
::PS:         $regPath = "HKLM:\SYSTEM\CurrentControlSet\Enum\USB\VID_1D6B&PID_0104\$Serial"
::PS:         if (Test-Path -LiteralPath $regPath) {
::PS:             try { $parentPrefix = [string](Get-ItemProperty -LiteralPath $regPath -ErrorAction SilentlyContinue).ParentIdPrefix } catch {}
::PS:         }
::PS:     }
::PS:     foreach ($e in $entities) {
::PS:         $pnp = [string]$e.PNPDeviceID
::PS:         $nm = [string]$e.Name
::PS:         if ($pnp -notmatch 'VID_1D6B&PID_0104') { continue }
::PS:         if ($nm -notmatch '\((COM\d+)\)') { continue }
::PS:         $com = $Matches[1]
::PS:         if ($Serial) {
::PS:             if ($pnp -match [regex]::Escape($Serial)) { return $com }
::PS:             if ($parentPrefix -and $pnp -match [regex]::Escape($parentPrefix)) { return $com }
::PS:         }
::PS:         $cands += $com
::PS:     }
::PS:     if ($cands.Count -eq 1) { return $cands[0] }
::PS:     return $null
::PS: }
::PS:
::PS: function Write-PortBytes([System.IO.Ports.SerialPort]$Port, [byte[]]$Bytes) {
::PS:     $off = 0
::PS:     $step = 65536
::PS:     while ($off -lt $Bytes.Length) {
::PS:         $len = [Math]::Min($step, $Bytes.Length - $off)
::PS:         $Port.BaseStream.Write($Bytes, $off, $len)
::PS:         $off += $len
::PS:     }
::PS:     $Port.BaseStream.Flush()
::PS: }
::PS:
::PS: # Until installer-server answers this session. It may only just be starting: asked again every second. $false: not within $Seconds.
::PS: function Wait-PianoServer([System.IO.Ports.SerialPort]$Port, [uint32]$Sess, [string]$Kind, [double]$Seconds) {
::PS:     $probeTok = "$Kind$Sess-0"
::PS:     $probeBytes = [System.Text.Encoding]::ASCII.GetBytes("`n$probeTok :`n")
::PS:     $deadline = [DateTime]::UtcNow.AddSeconds($Seconds)
::PS:     $before = $Port.ReadTimeout
::PS:     $Port.ReadTimeout = 1000
::PS:     try {
::PS:         while ([DateTime]::UtcNow -lt $deadline) {
::PS:             Write-PortBytes $Port $probeBytes
::PS:             try {
::PS:                 do { $ln = $Port.ReadLine().TrimEnd("`r") } until ($ln.StartsWith('END '))
::PS:                 if ($ln -eq "END $probeTok 0") { return $true }
::PS:             } catch [System.TimeoutException] { }
::PS:         }
::PS:         return $false
::PS:     } finally { $Port.ReadTimeout = $before }
::PS: }
::PS:
::PS: # $Kind I: the tablet shows that a computer is working on it. L: it goes on with what it does.
::PS: function Invoke-PianoCmd([System.IO.Ports.SerialPort]$Port, [uint32]$Sess, [ref]$Seq, [string]$Cmd, [byte[]]$Payload = $null, [string]$Kind = 'I') {
::PS:     $Seq.Value++
::PS:     $tok = "$Kind$Sess-$($Seq.Value)"
::PS:     $cmdBytes = [System.Text.Encoding]::ASCII.GetBytes("$tok $Cmd`n")
::PS:     Write-PortBytes $Port $cmdBytes
::PS:     $started = $false
::PS:     $sb = [System.Text.StringBuilder]::new()
::PS:     $deadline = [DateTime]::UtcNow.AddSeconds(120)
::PS:     while ($true) {
::PS:         if ([DateTime]::UtcNow -gt $deadline) { throw "USB 命令响应超时: $tok" }
::PS:         try { $ln = $Port.ReadLine().TrimEnd("`r") } catch [System.TimeoutException] { continue }
::PS:         if ($ln -eq "BEGIN $tok") { $started = $true; continue }
::PS:         if (-not $started) { continue }
::PS:         if ($null -ne $Payload -and $ln -eq 'READY') {
::PS:             Write-PortBytes $Port $Payload
::PS:             $Payload = $null
::PS:             continue
::PS:         }
::PS:         if ($ln.StartsWith("END $tok ")) {
::PS:             $parts = $ln.Split(' ')
::PS:             $rc = [int]$parts[$parts.Length - 1]
::PS:             if ($rc -ne 0) {
::PS:                 $msg = $sb.ToString().Trim()
::PS:                 if (-not $msg) { $msg = "exit $rc" }
::PS:                 throw $msg
::PS:             }
::PS:             return $sb.ToString().Trim()
::PS:         }
::PS:         [void]$sb.AppendLine($ln)
::PS:     }
::PS: }
::PS:
::PS: function Quote-Sh([string]$Value) {
::PS:     return "'" + $Value.Replace("'", "'`"'`"'") + "'"
::PS: }
::PS:
::PS: # The installer's log into a file beside this script.
::PS: function Save-PianoLog([System.IO.Ports.SerialPort]$Port, [uint32]$Sess, [ref]$Seq) {
::PS:     $kind = 'L'
::PS:     if (-not (Wait-PianoServer $Port $Sess 'L' 5)) {
::PS:         $kind = 'I'
::PS:         if (-not (Wait-PianoServer $Port $Sess 'I' 30)) { throw 'USB 握手超时' }
::PS:     }
::PS:     $ascii = $Port.Encoding
::PS:     $Port.Encoding = [System.Text.UTF8Encoding]::new($false)
::PS:     try {
::PS:         $text = Invoke-PianoCmd $Port $Sess $Seq $LogCommand.Trim() $null $kind
::PS:     } finally {
::PS:         $Port.Encoding = $ascii
::PS:         if ($kind -eq 'I') { [void](Invoke-PianoCmd $Port $Sess $Seq '(sleep 0.2; rm -f /run/installer-host; : >/run/piano/host-cache-done) >/dev/null 2>&1 &') }
::PS:     }
::PS:     if ($TargetSerial.Length -ge 4) { $text = $text -replace [regex]::Escape($TargetSerial), '<SERIAL>' }
::PS:     $name = 'installer-log-' + [DateTime]::Now.ToString('yyyyMMdd-HHmmss') + '.txt'
::PS:     foreach ($dir in @($env:PIANO_HOST_LOG_DIR, [System.IO.Path]::GetTempPath())) {
::PS:         $file = [System.IO.Path]::Combine($dir, $name)
::PS:         try { [System.IO.File]::WriteAllText($file, $text + "`r`n", [System.Text.UTF8Encoding]::new($true)) } catch { continue }
::PS:         Write-Host ''
::PS:         Write-Host '[日志] 已保存平板上安装程序的日志（不含序列号、网络名称、地址和密码），反馈问题时请附上它：'
::PS:         Write-Host "       $file"
::PS:         Write-Host "       The installer's log was saved there. Please attach it when you report a problem."
::PS:         return
::PS:     }
::PS:     throw '日志无法写入磁盘'
::PS: }
::PS:
::PS: if ($Job -eq 'push' -and -not (Test-Path -LiteralPath $CacheDir -PathType Container)) { $Job = 'log' }
::PS: $items = [System.Collections.Generic.List[object]]::new()
::PS: $largeSkipped = 0
::PS: if ($Job -eq 'push') {
::PS: $known = @{}
::PS: $imgParent = Split-Path -Parent $ImagePath
::PS: Read-SumsFile (Join-Path $imgParent 'PREBUILT-SHA256SUMS') $known
::PS: Read-SumsFile (Join-Path $CacheDir 'PREBUILT-SHA256SUMS') $known
::PS: Read-SumsFile (Join-Path $CacheDir 'CACHE-SHA256SUMS') $known
::PS:
::PS: if (Test-Path -LiteralPath $ImagePath -PathType Leaf) {
::PS:     $imgInfo = Get-Item -LiteralPath $ImagePath
::PS:     if ($imgInfo.Length -le $MaxFileBytes) {
::PS:         $imgSha = Get-Sha256Hex $ImagePath
::PS:         if (-not $known.ContainsKey('installer.img') -or $known['installer.img'] -eq $imgSha) {
::PS:             $items.Add([pscustomobject]@{ Path = $ImagePath; Rel = 'installer.img'; Sha = $imgSha; Size = [int64]$imgInfo.Length })
::PS:         }
::PS:     }
::PS: }
::PS:
::PS: $cacheRoot = (Resolve-Path -LiteralPath $CacheDir).Path.TrimEnd('\', '/')
::PS: $files = Get-ChildItem -LiteralPath $cacheRoot -Recurse -File | Sort-Object FullName
::PS: foreach ($f in $files) {
::PS:     if ($f.Attributes -band [System.IO.FileAttributes]::ReparsePoint) { continue }
::PS:     if ($f.Name.EndsWith('.part') -or $f.Name.EndsWith('.part.json') -or $f.Name.EndsWith('.NEW') -or $f.Name.EndsWith('.tmp')) { continue }
::PS:     $rel = $f.FullName.Substring($cacheRoot.Length).TrimStart('\', '/').Replace('\', '/')
::PS:     if ($rel -eq 'installer.img' -and ($items | Where-Object { $_.Rel -eq 'installer.img' })) { continue }
::PS:     if ($f.Length -gt $MaxFileBytes) { $largeSkipped++; continue }
::PS:     $actual = Get-Sha256Hex $f.FullName
::PS:     $expected = if ($known.ContainsKey($rel)) { $known[$rel] } elseif ($known.ContainsKey($f.Name)) { $known[$f.Name] } else { $null }
::PS:     if ($rel.StartsWith('uefi/') -and $f.Name -match '^[0-9a-f]{64}$') { $expected = $f.Name }
::PS:     if ($expected -and $actual -ne $expected) {
::PS:         Write-Host "      [警告] 跳过本地校验不匹配的文件: cache/$rel"
::PS:         continue
::PS:     }
::PS:     $items.Add([pscustomobject]@{ Path = $f.FullName; Rel = $rel; Sha = $actual; Size = [int64]$f.Length })
::PS: }
::PS:
::PS: }
::PS: $comPort = $null
::PS: $waitUntil = [DateTime]::UtcNow.AddSeconds($WaitSec)
::PS: while ([DateTime]::UtcNow -lt $waitUntil) {
::PS:     $comPort = Find-PianoComPort $TargetSerial $ExplicitPort
::PS:     if ($comPort) { break }
::PS:     Start-Sleep -Milliseconds 1000
::PS: }
::PS: if (-not $comPort) {
::PS:     if ($Job -eq 'log') { exit 3 }
::PS:     Write-Host '      [提示] 未在超时时间内检测到维护环境 USB 通道，已跳过电脑缓存导入；平板可连接 Wi-Fi 继续安装。'
::PS:     exit 0
::PS: }
::PS:
::PS: $rngBytes = New-Object byte[] 4
::PS: [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($rngBytes)
::PS: $sess = [BitConverter]::ToUInt32($rngBytes, 0)
::PS: $seq = 0
::PS: $port = [System.IO.Ports.SerialPort]::new($comPort, 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
::PS: $port.DtrEnable = $true
::PS: $port.RtsEnable = $true
::PS: $port.NewLine = "`n"
::PS: $port.Encoding = [System.Text.Encoding]::ASCII
::PS: $port.ReadTimeout = 3000
::PS: $port.WriteTimeout = 30000
::PS: $port.Open()
::PS: try {
::PS:     if ($items.Count -eq 0) {
::PS:         try { Save-PianoLog $port $sess ([ref]$seq) } catch { Write-Host "      [提示] 没有取到安装日志：$_"; exit 1 }
::PS:         exit 0
::PS:     }
::PS:     if (-not (Wait-PianoServer $port $sess 'I' 30)) { throw 'USB 握手超时' }
::PS:     $freeRaw = Invoke-PianoCmd $port $sess ([ref]$seq) "mkdir -p /run/piano/cache && df -Pk /run | awk 'NR==2 {print `$4}'"
::PS:     $freeBytes = 4GB
::PS:     $lastLine = ($freeRaw -split "`n")[-1].Trim()
::PS:     if ($lastLine -match '^\d+$') { $freeBytes = [int64]$lastLine * 1024L }
::PS:     $budget = [Math]::Max([int64]256MB, $freeBytes - [int64]$HeadroomBytes)
::PS:     $selected = [System.Collections.Generic.List[object]]::new()
::PS:     $totalBytes = [int64]0
::PS:     foreach ($it in $items) {
::PS:         if (($totalBytes + $it.Size) -le $budget) {
::PS:             $selected.Add($it)
::PS:             $totalBytes += $it.Size
::PS:         }
::PS:     }
::PS:     $buf = New-Object byte[] $ChunkBytes
::PS:     $sentBytes = [int64]0
::PS:     foreach ($it in $selected) {
::PS:         $rFinal = "/run/piano/cache/$($it.Rel)"
::PS:         $rPart = "$rFinal.part"
::PS:         $lastSlash = $rFinal.LastIndexOf('/')
::PS:         $rParent = $rFinal.Substring(0, $lastSlash)
::PS:         $qFinal = Quote-Sh $rFinal
::PS:         $qPart = Quote-Sh $rPart
::PS:         $qParent = Quote-Sh $rParent
::PS:         $have = (Invoke-PianoCmd $port $sess ([ref]$seq) "mkdir -p $qParent; if [ -f $qFinal ]; then sha256sum $qFinal | cut -d' ' -f1; fi").Trim()
::PS:         if ($have -eq $it.Sha) {
::PS:             $sentBytes += $it.Size
::PS:             continue
::PS:         }
::PS:         [void](Invoke-PianoCmd $port $sess ([ref]$seq) ": > $qPart")
::PS:         $fs = [System.IO.File]::OpenRead($it.Path)
::PS:         try {
::PS:             while (($n = $fs.Read($buf, 0, $buf.Length)) -gt 0) {
::PS:                 $b64 = [Convert]::ToBase64String($buf, 0, $n) + "`n"
::PS:                 $payload = [System.Text.Encoding]::ASCII.GetBytes($b64)
::PS:                 [void](Invoke-PianoCmd $port $sess ([ref]$seq) "printf 'READY\n'; head -n 1 | base64 -d >> $qPart" $payload)
::PS:                 $sentBytes += $n
::PS:             }
::PS:         } finally {
::PS:             $fs.Dispose()
::PS:         }
::PS:         $got = (Invoke-PianoCmd $port $sess ([ref]$seq) "sha256sum $qPart | cut -d' ' -f1").Trim()
::PS:         if ($got -ne $it.Sha) {
::PS:             [void](Invoke-PianoCmd $port $sess ([ref]$seq) "rm -f $qPart")
::PS:             throw "$($it.Rel): 平板端 SHA-256 校验失败 ($got != $($it.Sha))"
::PS:         }
::PS:         [void](Invoke-PianoCmd $port $sess ([ref]$seq) "mv -f $qPart $qFinal")
::PS:         $pct = [int](($sentBytes * 100L) / [Math]::Max([int64]1, $totalBytes))
::PS:         $kib = [int64]($it.Size -shr 10)
::PS:         Write-Host ("      已导入 [{0,3}%] {1} ({2} KiB)" -f $pct, $it.Rel, $kib)
::PS:     }
::PS:     [void](Invoke-PianoCmd $port $sess ([ref]$seq) "printf 'ok\n' >/run/piano/cache/CACHE-READY; (sleep 0.2; rm -f /run/installer-host; : >/run/piano/host-cache-done) >/dev/null 2>&1 &")
::PS:     $mib = [int64]($totalBytes -shr 20)
::PS:     Write-Host "      [完成] 已通过 USB 导入 $($selected.Count) 个安装依赖文件（$mib MiB，100% SHA-256 校验通过）！"
::PS:     if ($largeSkipped -gt 0) {
::PS:         Write-Host '      [提示] cache\apple\ 中的超大系统镜像（>128 MiB）未写入平板内存；如需全离线全新安装，可将整个目录拷入 USB-C 闪存盘插到平板上自动读取。'
::PS:     }
::PS:     Start-Sleep -Milliseconds 500
::PS:     try { Save-PianoLog $port $sess ([ref]$seq) } catch { Write-Host "      [提示] 没有取到安装日志：$_" }
::PS: } finally {
::PS:     if ($port.IsOpen) { $port.Close() }
::PS:     $port.Dispose()
::PS: }

::PY: from concurrent.futures import ThreadPoolExecutor
::PY: import hashlib
::PY: import http.client
::PY: import json
::PY: import lzma
::PY: import os
::PY: from pathlib import Path
::PY: import re
::PY: import shutil
::PY: import struct
::PY: import subprocess
::PY: import tarfile
::PY: import threading
::PY: import time
::PY: import urllib.error
::PY: import urllib.parse
::PY: import urllib.request
::PY: import zlib
::PY:
::PY: IMAGE = Path(os.environ['PIANO_HOST_IMAGE'])
::PY: CACHE = Path(os.environ['PIANO_HOST_CACHE'])
::PY: APPLE_FULL = os.environ.get('PIANO_HOST_APPLE_FULL') == '1'
::PY: RELEASE_BASE_OVERRIDE = os.environ.get('PIANO_HOST_RELEASE_BASE', '').strip()
::PY: APPLE_MIRROR = os.environ.get('PIANO_HOST_APPLE_MIRROR', '').strip()
::PY: PAGE, READ_CHUNK, RANGE_CHUNK = 4096, 256 << 10, 32 << 20
::PY: GITHUB_PREFIXES = ('https://github.com/', 'https://raw.githubusercontent.com/')
::PY: GITHUB_MIRRORS = ('https://ghfast.top', 'https://gh-proxy.com', 'https://ghproxy.net')
::PY: COMMIT_MIRRORS = ('https://fastly.jsdelivr.net', 'https://gcore.jsdelivr.net', 'https://cdn.jsdelivr.net')
::PY: ARCHIVE_NAMES = ('piano-prebuilt-kernel.tar.zst', 'piano-prebuilt-kexts.tar.zst', 'piano-prebuilt-setup.tar.zst', 'piano-prebuilt-userland.tar.zst')
::PY: UPDATE_APPLE = ('KernelCache', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache')
::PY: FULL_APPLE = ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache', 'KernelCache')
::PY:
::PY: def sha256_file(path):
::PY:     h = hashlib.sha256()
::PY:     with open(path, 'rb') as f:
::PY:         while b := f.read(1 << 20):
::PY:             h.update(b)
::PY:     return h.hexdigest()
::PY:
::PY: def parse_sums(text):
::PY:     return {m.group(2): m.group(1).lower() for ln in text.splitlines() if (m := re.fullmatch(r'([0-9a-fA-F]{64}) [ *](\S+)', ln.strip()))}
::PY:
::PY: def cpio_files(data):
::PY:     files, at = {}, 0
::PY:     while at + 110 <= len(data) and data[at:at + 6] == b'070701':
::PY:         fields = [int(data[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
::PY:         mode, fsize, nsize = fields[1], fields[6], fields[11]
::PY:         name = data[at + 110:at + 110 + nsize - 1].decode('utf-8', 'replace')
::PY:         start = (at + 110 + nsize + 3) & ~3
::PY:         if name == 'TRAILER!!!':
::PY:             break
::PY:         if (mode & 0o170000) == 0o100000:
::PY:             files[name] = data[start:start + fsize]
::PY:         at = (start + fsize + 3) & ~3
::PY:     return files
::PY:
::PY: def read_embedded(image_path):
::PY:     raw = image_path.read_bytes()
::PY:     if len(raw) < PAGE or raw[:8] != b'ANDROID!' or struct.unpack_from('<I', raw, 40)[0] != 2:
::PY:         raise RuntimeError('installer.img 不是有效的 Android v2 启动镜像')
::PY:     ksize, rsize = struct.unpack_from('<I', raw, 8)[0], struct.unpack_from('<I', raw, 16)[0]
::PY:     roff = PAGE + (-(-ksize // PAGE) * PAGE)
::PY:     emb = cpio_files(lzma.decompress(raw[roff:roff + rsize]))
::PY:     rel = json.loads(emb['opt/piano/release.json'].decode('utf-8'))
::PY:     sums = parse_sums(emb['opt/piano/prebuilt.sha256'].decode('utf-8'))
::PY:     pins = json.loads(emb['opt/piano/src/tooling/repro/pins.json'].decode('utf-8')) if 'opt/piano/src/tooling/repro/pins.json' in emb else None
::PY:     feeds = emb['opt/piano/src/feeds.toml'].decode('utf-8') if 'opt/piano/src/feeds.toml' in emb else ''
::PY:     return rel, sums, pins, feeds
::PY:
::PY: def download_checked(url, dest, expected_sha, expected_size=None):
::PY:     dest = Path(dest)
::PY:     dest.parent.mkdir(parents=True, exist_ok=True)
::PY:     if dest.is_file() and (expected_size is None or dest.stat().st_size == expected_size) and sha256_file(dest) == expected_sha:
::PY:         return dest
::PY:     dest.unlink(missing_ok=True)
::PY:     part = dest.with_name(dest.name + '.part')
::PY:     if not re.match(r'^https?://', str(url)):
::PY:         shutil.copyfile(Path(url), part)
::PY:         if sha256_file(part) != expected_sha:
::PY:             part.unlink(missing_ok=True)
::PY:             raise RuntimeError(f'{dest.name}: SHA-256 校验失败')
::PY:         os.replace(part, dest)
::PY:         return dest
::PY:     cands = [str(url), *(f'{p.rstrip("/")}/{url}' for p in GITHUB_MIRRORS)] if str(url).startswith(GITHUB_PREFIXES) else [str(url)]
::PY:     pinned = re.fullmatch(r'https://raw[.]githubusercontent[.]com/([^/]+/[^/]+)/([0-9a-f]{40})/([^?]+)', str(url))
::PY:     cands += [f'{p}/gh/{pinned[1]}@{pinned[2]}/{pinned[3]}' for p in COMMIT_MIRRORS] if pinned else []
::PY:     has_px = any(os.environ.get(k, '').strip() for k in ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY'))
::PY:     last_err = None
::PY:     for idx, cand in enumerate(cands):
::PY:         opener = urllib.request.build_opener(urllib.request.ProxyHandler({})) if (idx > 0 and has_px) else urllib.request.build_opener()
::PY:         for attempt in range(1, 4):
::PY:             try:
::PY:                 at = part.stat().st_size if part.is_file() else 0
::PY:                 hdrs = {'User-Agent': 'piano-host-prefetch/1.2', **({'Range': f'bytes={at}-'} if at > 0 else {})}
::PY:                 with opener.open(urllib.request.Request(cand, headers=hdrs), timeout=45) as resp:
::PY:                     with open(part, 'ab' if (at > 0 and getattr(resp, 'status', 200) == 206) else 'wb') as out:
::PY:                         while blk := resp.read(READ_CHUNK):
::PY:                             out.write(blk)
::PY:                 if (expected_size is not None and part.stat().st_size != expected_size) or sha256_file(part) != expected_sha:
::PY:                     part.unlink(missing_ok=True)
::PY:                     raise ValueError(f'{dest.name}: SHA-256 不匹配')
::PY:                 os.replace(part, dest)
::PY:                 return dest
::PY:             except (OSError, http.client.HTTPException, ValueError) as err:
::PY:                 last_err = err
::PY:                 if isinstance(err, urllib.error.HTTPError) and err.code == 416:
::PY:                     part.unlink(missing_ok=True)
::PY:                     continue
::PY:                 if isinstance(err, urllib.error.HTTPError) and err.code == 404 and idx == 0:
::PY:                     raise
::PY:                 if isinstance(err, ValueError):
::PY:                     break
::PY:                 time.sleep(attempt)
::PY:     raise RuntimeError(f'{dest.name}: 下载失败 ({last_err})')
::PY:
::PY: def read_uefi_rows(setup_zst, manifest_path=None):
::PY:     if manifest_path is not None and Path(manifest_path).is_file():
::PY:         mf = json.loads(Path(manifest_path).read_text('utf-8'))
::PY:         if isinstance(mf.get('remote_uefi'), list):
::PY:             return [(r['url'], r['sha256'], int(r['bytes'])) for r in mf['remote_uefi']]
::PY:     try:
::PY:         import io as _io
::PY:         from compression import zstd as _py_zstd
::PY:         with tarfile.open(fileobj=_io.BytesIO(_py_zstd.decompress(Path(setup_zst).read_bytes())), mode='r:') as tar:
::PY:             names = set(tar.getnames())
::PY:             if 'setup/uefi.img' in names or 'setup/uefi.recipe.json' not in names:
::PY:                 return []
::PY:             recipe = json.loads(tar.extractfile('setup/uefi.recipe.json').read().decode('utf-8'))
::PY:     except ImportError:
::PY:         tar_bin = shutil.which('tar') or 'tar'
::PY:         names = {ln.strip() for ln in subprocess.check_output([tar_bin, '-tf', str(setup_zst)], text=True).splitlines()}
::PY:         if 'setup/uefi.img' in names or 'setup/uefi.recipe.json' not in names:
::PY:             return []
::PY:         recipe = json.loads(subprocess.check_output([tar_bin, '-xOf', str(setup_zst), 'setup/uefi.recipe.json']).decode('utf-8'))
::PY:     return [(f"{recipe['sources'][r['source']]}/{r['path']}", r['sha256'], int(r['bytes'])) for r in recipe.get('files', ()) if not recipe['sources'][r['source']].startswith('tablet://stock')]
::PY:
::PY: def official_apple(url):
::PY:     p = urllib.parse.urlsplit(url)
::PY:     h = p.hostname or ''
::PY:     if p.scheme != 'https' or not (h in ('apple.com', 'cdn-apple.com') or h.endswith(('.apple.com', '.cdn-apple.com'))):
::PY:         raise RuntimeError(f'非 Apple 官方地址: {url}')
::PY:     return url
::PY:
::PY: def apple_range(url, start, end):
::PY:     hdrs = {'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1', 'Range': f'bytes={start}-{end}'}
::PY:     for attempt in range(1, 6):
::PY:         try:
::PY:             with urllib.request.urlopen(urllib.request.Request(official_apple(url), headers=hdrs), timeout=60) as r:
::PY:                 official_apple(r.geturl())
::PY:                 data = r.read()
::PY:                 if r.status != 206 or len(data) != end - start + 1:
::PY:                     raise OSError('short range')
::PY:                 return data
::PY:         except (OSError, http.client.HTTPException) as err:
::PY:             last = err
::PY:             time.sleep(min(10, attempt * 2))
::PY:     raise RuntimeError(f'Apple CDN 下载失败: {last}')
::PY:
::PY: release, sums, pins, feeds_text = read_embedded(IMAGE)
::PY: CACHE.mkdir(parents=True, exist_ok=True)
::PY: base = RELEASE_BASE_OVERRIDE or release['assets']
::PY: is_local = not re.match(r'^https?://', str(base))
::PY: for name in ('prebuilt-manifest.json', *ARCHIVE_NAMES):
::PY:     src = (Path(base) / name) if is_local else f'{base.rstrip("/")}/{name}'
::PY:     download_checked(src, CACHE / name, sums[name])
::PY: (CACHE / 'PREBUILT-SHA256SUMS').write_text(''.join([f'{sums[n]}  {n}\n' for n in sorted(sums)] + [f'{sha256_file(IMAGE)}  installer.img\n']), encoding='utf-8')
::PY: uefi = {}
::PY: for r in read_uefi_rows(CACHE / 'piano-prebuilt-setup.tar.zst', CACHE / 'prebuilt-manifest.json'):
::PY:     uefi.setdefault(r[1], r)
::PY: if uefi:
::PY:     (CACHE / 'uefi').mkdir(exist_ok=True)
::PY:     with ThreadPoolExecutor(max_workers=8) as pool:
::PY:         list(pool.map(lambda r: download_checked((Path(base) / 'uefi' / r[1]) if (is_local and (Path(base) / 'uefi' / r[1]).is_file()) else r[0], CACHE / 'uefi' / r[1], r[1], r[2]), uefi.values()))
::PY: if feeds_text and not is_local:
::PY:     for blk in re.split(r'^\s*\[\[pack\]\]\s*$', feeds_text, flags=re.M)[1:]:
::PY:         kv = dict(re.findall(r'^\s*([a-z_]+)\s*=\s*"([^"]+)"', blk, flags=re.M))
::PY:         if {'name', 'archive_url', 'manifest_url', 'pack_sha256', 'manifest_sha256'} <= set(kv):
::PY:             download_checked(kv['manifest_url'], CACHE / f"{kv['name']}.manifest.json", kv['manifest_sha256'])
::PY:             download_checked(kv['archive_url'], CACHE / Path(urllib.parse.urlsplit(kv['archive_url']).path).name, kv['pack_sha256'])
::PY: if pins:
::PY:     ipsw, by_comp = pins['ipsw'], {m['component']: m for m in pins['members']}
::PY:     out_dir = CACHE / 'apple' / ipsw['build']
::PY:     out_dir.mkdir(parents=True, exist_ok=True)
::PY:     entries = None
::PY:     for comp in (FULL_APPLE if APPLE_FULL else UPDATE_APPLE):
::PY:         pin = by_comp[comp]
::PY:         final = out_dir / pin['file']
::PY:         if not (final.is_file() and final.stat().st_size == pin['size'] and sha256_file(final) == pin['sha256']):
::PY:             if APPLE_MIRROR:
::PY:                 cand = Path(APPLE_MIRROR) / ipsw['build'] / pin['file']
::PY:                 download_checked(cand if cand.is_file() else (Path(APPLE_MIRROR) / pin['file']), final, pin['sha256'], pin['size'])
::PY:             else:
::PY:                 if entries is None:
::PY:                     with urllib.request.urlopen(urllib.request.Request(official_apple(ipsw['url']), headers={'Accept-Encoding': 'identity', 'User-Agent': 'fetch-inputs/1'}, method='HEAD'), timeout=60) as r:
::PY:                         size, ssha = int(r.headers['Content-Length']), r.headers.get('x-amz-meta-digest-sha256')
::PY:                     if (size, ssha) != (ipsw['size'], ipsw['server_sha256']):
::PY:                         raise RuntimeError('Apple CDN IPSW 校验不一致')
::PY:                     tail = apple_range(ipsw['url'], max(0, size - (1 << 16) - 22), size - 1)
::PY:                     at = tail.rfind(b'PK\x05\x06')
::PY:                     cnt, cdsz, cdoff = struct.unpack_from('<HII', tail, at + 10)
::PY:                     if cnt == 0xffff or cdsz == 0xffffffff or cdoff == 0xffffffff:
::PY:                         rec_at, = struct.unpack_from('<Q', tail, tail.rfind(b'PK\x06\x07', 0, at) + 8)
::PY:                         cnt, cdsz, cdoff = struct.unpack_from('<QQQ', apple_range(ipsw['url'], rec_at, rec_at + 55), 32)
::PY:                     cd = apple_range(ipsw['url'], cdoff, cdoff + cdsz - 1)
::PY:                     entries, pos = {}, 0
::PY:                     while pos < len(cd):
::PY:                         mth, crc, csz, usz = struct.unpack_from('<H4xIII', cd, pos + 10)
::PY:                         nl, el, cl = struct.unpack_from('<HHH', cd, pos + 28)
::PY:                         off, = struct.unpack_from('<I', cd, pos + 42)
::PY:                         nm, ex, e = cd[pos + 46:pos + 46 + nl].decode('utf-8'), cd[pos + 46 + nl:pos + 46 + nl + el], 0
::PY:                         while e + 4 <= len(ex):
::PY:                             tg, ln = struct.unpack_from('<HH', ex, e)
::PY:                             if tg == 1:
::PY:                                 vs = list(struct.unpack_from('<' + 'Q' * (ln // 8), ex, e + 4))
::PY:                                 usz = vs.pop(0) if usz == 0xffffffff else usz
::PY:                                 csz = vs.pop(0) if csz == 0xffffffff else csz
::PY:                                 off = vs.pop(0) if off == 0xffffffff else off
::PY:                             e += 4 + ln
::PY:                         entries[nm] = {'header': off, 'method': mth, 'compressed': csz}
::PY:                         pos += 46 + nl + el + cl
::PY:                 ent = entries[pin['path']]
::PY:                 lh = apple_range(ipsw['url'], ent['header'], ent['header'] + 29)
::PY:                 nl, el = struct.unpack_from('<HH', lh, 26)
::PY:                 dstart, total = ent['header'] + 30 + nl + el, ent['compressed']
::PY:                 part = out_dir / (pin['file'] + '.part')
::PY:                 chunks = (total + RANGE_CHUNK - 1) // RANGE_CHUNK
::PY:                 fd = os.open(part, os.O_RDWR | os.O_CREAT, 0o644)
::PY:                 try:
::PY:                     os.ftruncate(fd, total)
::PY:                     for idx in range(chunks):
::PY:                         first = idx * RANGE_CHUNK
::PY:                         ln = min(RANGE_CHUNK, total - first)
::PY:                         os.pwrite(fd, apple_range(ipsw['url'], dstart + first, dstart + first + ln - 1), first)
::PY:                     os.fsync(fd)
::PY:                 finally:
::PY:                     os.close(fd)
::PY:                 cpath = part
::PY:                 if ent['method'] == 8:
::PY:                     cpath = final.with_name(final.name + '.inflate')
::PY:                     eng = zlib.decompressobj(-15)
::PY:                     with open(part, 'rb') as s, open(cpath, 'wb') as d:
::PY:                         while blk := s.read(16 << 20):
::PY:                             d.write(eng.decompress(blk))
::PY:                         d.write(eng.flush())
::PY:                 if cpath.stat().st_size != pin['size'] or sha256_file(cpath) != pin['sha256']:
::PY:                     cpath.unlink(missing_ok=True)
::PY:                     part.unlink(missing_ok=True)
::PY:                     raise RuntimeError(f"{pin['file']} SHA-256 校验失败")
::PY:                 os.replace(cpath, final)
::PY:                 part.unlink(missing_ok=True)
::PY:         final.with_name(final.name + '.deflate').unlink(missing_ok=True)
::PY:         if pin['file'].endswith('.aea'):
::PY:             kpem = out_dir / 'keys' / (pin['file'] + '.fcs.pem')
::PY:             kpem.parent.mkdir(exist_ok=True)
::PY:             if not kpem.is_file():
::PY:                 if APPLE_MIRROR and (Path(APPLE_MIRROR) / ipsw['build'] / 'keys' / kpem.name).is_file():
::PY:                     shutil.copyfile(Path(APPLE_MIRROR) / ipsw['build'] / 'keys' / kpem.name, kpem)
::PY:                 else:
::PY:                     with open(final, 'rb') as f:
::PY:                         _, _, msz = struct.unpack('<4sII', f.read(12))
::PY:                         auth = f.read(msz)
::PY:                     at, vals = 0, {}
::PY:                     while at < len(auth):
::PY:                         ln, = struct.unpack_from('<I', auth, at)
::PY:                         k, _, v = auth[at + 4:at + ln].partition(b'\0')
::PY:                         vals[k.decode('utf-8', 'replace')] = v
::PY:                         at += ln
::PY:                     with urllib.request.urlopen(official_apple(vals['com.apple.wkms.fcs-key-url'].decode('utf-8')), timeout=60) as r:
::PY:                         kpem.write_bytes(r.read(1 << 16))
::PY: recs = [f'{sha256_file(p)}  {p.relative_to(CACHE).as_posix()}\n' for p in sorted(CACHE.rglob('*')) if p.is_file() and p.name != 'CACHE-SHA256SUMS' and not p.name.endswith(('.part', '.part.json', '.sha256'))]
::PY: (CACHE / 'CACHE-SHA256SUMS').write_text(''.join(recs), encoding='utf-8')
