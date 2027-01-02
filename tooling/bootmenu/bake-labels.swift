// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import CoreText
import Foundation

// Sizes are expressed in pixels at the native 3200×2136 framebuffer.
// The Chinese label, and below it the English one as NAME_en.
let labels: [(String, String, CGFloat)] = [
    ("macos", "macOS", 56), ("hyperos", "HyperOS", 56), ("ubuntu", "Ubuntu", 56),
    ("windows", "Windows", 56),
    ("options", "选项", 56),
    ("install", "安装与修复", 48), ("fastboot", "Fastboot", 48), ("shutdown", "关机", 48),
    ("restart", "重启", 48), ("return", "返回", 48),
    ("hints", "方向键 / 音量键 选择   ·   回车 / 电源键 确认   ·   L English", 36),
    ("back_hints", "方向键 / 音量键 选择   ·   回车 / 电源键 确认   ·   Esc 返回   ·   L English", 36),
    ("macos_install", "macOS 连续两次没有启动成功，可以用“安装与修复”修好它。", 40),
    ("macos_paused", "macOS 连续两次没有启动成功。选 macOS 可以再试一次。", 40),
    ("macos_previous", "macOS 连续两次没有启动成功，这次启动上一个版本。", 40),
    ("ubuntu_paused", "Ubuntu 连续两次没有启动成功。选 Ubuntu 可以再试一次。", 40),
    ("not_started", "刚才选的系统没有启动成功。", 40),
    ("not_installed", "这次要启动的系统没有安装，请选一个系统。", 40),
    ("request", "这次指定的系统没有启动，请选一个系统。", 40),
    ("no_fastboot", "没能进入 Fastboot，请选一个系统。", 40),
    ("settings", "启动菜单的设置有问题，重新运行安装程序可以修复。", 40),
    ("options_en", "Options", 56),
    ("install_en", "Install or Repair", 48), ("shutdown_en", "Shut Down", 48),
    ("restart_en", "Restart", 48), ("return_en", "Back", 48),
    ("hints_en", "Arrow / Volume Keys: Select   ·   Return / Power Button: Confirm   ·   L 中文", 36),
    ("back_hints_en", "Arrow / Volume Keys: Select   ·   Return / Power Button: Confirm   ·   Esc: Back   ·   L 中文", 36),
    ("macos_install_en", "macOS did not start twice in a row. Use Install or Repair to fix it.", 40),
    ("macos_paused_en", "macOS did not start twice in a row. Choose macOS to try again.", 40),
    ("macos_previous_en", "macOS did not start twice in a row. The previous version starts now.", 40),
    ("ubuntu_paused_en", "Ubuntu did not start twice in a row. Choose Ubuntu to try again.", 40),
    ("not_started_en", "The system you chose did not start.", 40),
    ("not_installed_en", "The system set for this start is not installed. Choose a system.", 40),
    ("request_en", "The system set for this start did not start. Choose a system.", 40),
    ("no_fastboot_en", "Fastboot did not start. Choose a system.", 40),
    ("settings_en", "The settings of this menu have a problem. Run the installer again to repair them.", 40)
] + (1...9).map { ("seconds_\($0)", "\($0)", 32) } + [
    // With the digits above, all that a version is written with (apple_picker.c, version_line).
    ("version_0", "0", 32), ("version_v", "v", 32), ("version_dot", ".", 32), ("version_dash", "-", 32),
    ("version_r", "r", 32), ("version_c", "c", 32), ("version_to", "→", 32)
]

func render(_ name: String, _ text: String, size: CGFloat) {
    let system = CTFontCreateUIFontForLanguage(.system, size, nil)!
    let chinese = CTFontCreateWithName("PingFangSC-Regular" as CFString, size, nil)
    precondition(CTFontCopyPostScriptName(chinese) as String == "PingFangSC-Regular",
                 "Install PingFang SC before baking labels.")
    let attributed = NSMutableAttributedString(string: text)
    let key = NSAttributedString.Key(kCTFontAttributeName as String)
    for (i, unit) in text.utf16.enumerated() {
        attributed.addAttribute(key, value: unit >= 0x3400 ? chinese : system,
                                range: NSRange(location: i, length: 1))
    }

    let line = CTLineCreateWithAttributedString(attributed)
    let width = Int(ceil(CTLineGetTypographicBounds(line, nil, nil, nil))) + 16
    let height = Int(size) + 24
    let baseline = 16
    let context = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8,
                            bytesPerRow: width, space: nil,
                            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.alphaOnly.rawValue))!
    context.clear(CGRect(x: 0, y: 0, width: width, height: height))
    context.setShouldAntialias(true)
    context.setShouldSmoothFonts(false)
    context.setFillColor(gray: 1, alpha: 1)
    context.textPosition = CGPoint(x: 8, y: baseline)
    CTLineDraw(line, context)
    let mask = context.data!.bindMemory(to: UInt8.self, capacity: width * height)

    var left = width, right = 0, top = height, bottom = 0
    for y in 0..<height {
        for x in 0..<width where mask[y * width + x] != 0 {
            left = min(left, x)
            right = max(right, x + 1)
            top = min(top, y)
            bottom = max(bottom, y + 1)
        }
    }
    precondition(left < right && top < bottom, "Empty text mask for \(name)")
    precondition(left > 0 && right < width && top > 0 && bottom < height,
                 "Clipped text mask for \(name)")

    print("static const uint8_t mask_\(name)[] = {")
    for y in top..<bottom {
        var runs: [String] = []
        var x = left
        while x < right {
            let alpha = mask[y * width + x]
            var end = x + 1
            while end < right && end - x < 256 && mask[y * width + end] == alpha {
                end += 1
            }
            runs.append("\(end - x - 1), \(alpha),")
            x = end
        }
        for start in stride(from: 0, to: runs.count, by: 12) {
            print("    " + runs[start..<min(start + 12, runs.count)].joined(separator: " "))
        }
    }
    print("};")
    print("static const struct picker_mask text_\(name) = {\(right - left), \(bottom - top), " +
          "\(top - (height - baseline)), mask_\(name)};\n")
}

print("""
/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Generated by tooling/bootmenu/bake-labels.swift. */
#ifndef PIANO_PICKER_FONT_H
#define PIANO_PICKER_FONT_H

#include <stdint.h>

struct picker_mask {
    int width, height, top;
    const uint8_t *data;
};
""")
for (name, text, size) in labels {
    render(name, text, size: size)
}
print("#endif")
