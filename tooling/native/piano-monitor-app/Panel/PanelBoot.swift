// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

// The probe and daemon are the same ones used by Startup Disk and Piano Monitor.
// Never infer installed systems from the persisted default or a pending byte.
struct PanelBoot {
  static let minUpgradeBatteryPercent = 30
  static let maintConfigPaths = [
    "/Volumes/ESP/EFI/UniXNU/unixnu.toml",
    "/Volumes/EFI/EFI/UniXNU/unixnu.toml",
  ]

  let probe: any BootTargetProbing
  let request: (String, String?) -> BootFlagReply
  let maintEntryPresent: () -> Bool?
  let restartAE: () -> OSStatus

  init(probe: any BootTargetProbing,
       request: @escaping (String, String?) -> BootFlagReply,
       maintEntryPresent: @escaping () -> Bool? = PanelBoot.detectMaintEntry,
       restartAE: @escaping () -> OSStatus = { PianoRequestAERestart() }) {
    self.probe = probe
    self.request = request
    self.maintEntryPresent = maintEntryPresent
    self.restartAE = restartAE
  }

  // Returns nil when the ESP is unmounted (normal macOS state), true/false when mounted and readable.
  static func detectMaintEntry() -> Bool? {
    for path in maintConfigPaths {
      guard FileManager.default.isReadableFile(atPath: path),
            let text = try? String(contentsOfFile: path, encoding: .utf8) else { continue }
      return text.contains("maint-linux")
    }
    return nil
  }

  func snapshot() -> PianoBootState {
    let state = PianoBootState()
    state.installed = []
    let reply = request("bootflag", nil)
    state.daemon = reply.ok
    state.rawBootflag = Int32(reply.bootflag)
    guard reply.ok else { state.status = reply.error; return state }
    let flag = BootFlag.decode(reply.bootflag)
    state.pending = flag.once
    guard flag.ours else {
      state.status = BootFlag.errorText(reply.bootflag < 0 ? 6 : 4)
      return state
    }
    do {
      state.installed = Set(try probe.availableSystems().map(\.rawValue))
      state.status = "默认 · " + flag.def
    } catch {
      state.status = "启动磁盘不可用"
    }
    return state
  }

  // Friendly pre-check before showing the zero-data-loss confirmation dialog for bootflag=11.
  func checkMaintUpgradeReady(batteryPercent: Int?, hasBattery: Bool, onAC: Bool) -> String? {
    if hasBattery && !onAC, let pct = batteryPercent, pct < Self.minUpgradeBatteryPercent {
      return "当前电量仅 \(pct)% 且未连接充电器。为防止升级过程中断电，请先接上电源或充至 30% 以上再试。"
    }
    let reply = request("bootflag", nil)
    if !reply.ok {
      if reply.bfstatus == Int(PS_BF_READ_FAILED.rawValue) {
        return "读不到启动标志（PS_BF_READ_FAILED）。请在电脑上运行一次 ./install.sh 完成在线升级组件安装。"
      }
      if reply.bfstatus == Int(PS_BF_WRITE_REFUSED.rawValue) {
        return "启动标志写入被内核拒绝（PS_BF_WRITE_REFUSED）。请确认启动参数包含 piano-bootflag-write=1，或在电脑上运行一次 ./install.sh。"
      }
      return "无法连接电源与启动服务（piano-power-settings 未运行）。请在电脑上运行一次 ./install.sh 完成配置。"
    }
    if reply.bootflag < 0 {
      return "无法读取启动标志（PS_BF_READ_FAILED）。可能尚未安装支持在线升级的驱动或引导，请在电脑上运行一次 ./install.sh。"
    }
    if !BootFlag.decode(reply.bootflag).ours {
      return "启动标志当前由其他程序占用，无法自动切换至升级向导。请在电脑上运行一次 ./install.sh 修复。"
    }
    if maintEntryPresent() == false {
      return "未在 ESP 中检测到触屏升级向导（maint-linux）。请在电脑上运行一次 ./install.sh 补齐在线升级环境。"
    }
    return nil
  }

  // Writes bootflag-set = 11 via piano-power-settings, verifies 0xB0 family, and triggers CoreServices kAERestart.
  func performMaintUpgrade() -> String? {
    let reply = request("bootflag-set", String(BootFlag.reqOnceMaint))
    if reply.bfstatus != 0 {
      switch reply.bfstatus {
      case Int(PS_BF_BAD_REQUEST.rawValue):
        return "当前系统后台服务尚未支持「安装与更新」请求（bootflag=11），请在电脑上运行一次 ./install.sh 更新组件。"
      case Int(PS_BF_WRITE_REFUSED.rawValue):
        return "内核拒绝写入启动标志（PS_BF_WRITE_REFUSED）：请在启动参数加入 piano-bootflag-write=1，或在电脑上运行一次 ./install.sh。"
      case Int(PS_BF_FOREIGN.rawValue):
        return "启动标志当前由其他程序占用，无法切换至「安装与更新」。请在电脑上运行一次 ./install.sh。"
      case Int(PS_BF_READ_FAILED.rawValue):
        return "读不到启动标志（PS_BF_READ_FAILED），请在电脑上运行一次 ./install.sh。"
      default:
        return BootFlag.errorText(reply.bfstatus)
      }
    }
    guard reply.ok else {
      let detail = reply.error.isEmpty ? "无法写入启动标志（bootflag=11）" : reply.error
      return "\(detail)\n请在电脑上运行一次 ./install.sh 完成在线升级初始化。"
    }
    let flag = BootFlag.decode(reply.bootflag)
    guard flag.ours, flag.once == BootFlag.maint else {
      return "启动标志写入后校验未通过，未触发重启。请在电脑上运行一次 ./install.sh 检查。"
    }
    let status = restartAE()
    guard status == noErr else {
      return "已写入下次启动进入「安装与更新」（bootflag=11），但系统未能自动重启（OSStatus \(status)）。请手动点击重新启动。"
    }
    return nil
  }

  // Return an error to the confirm dialog's caller. A cancel never restarts.
  func perform(_ id: String, persistent: Bool) -> String? {
    if id == "maint" { return performMaintUpgrade() }
    let target: StartupSystem
    let code: ps_bootflag_req
    let expected: String
    switch id {
    case "fastboot":
      // ABL's restart reason is independent of the three OS slots in bootflag.h.
      return failure(request("restart-fastboot", nil))
    case "none":
      let clear = request("bootflag-set", String(PS_BF_REQ_ONCE_CLEAR.rawValue))
      if let error = failure(clear) { return error }
      let flag = BootFlag.decode(clear.bootflag)
      return flag.ours && flag.once == nil ? nil : "取消失败 / Pending request was not cleared"
    case "android":
      target = .android
      code = persistent ? PS_BF_REQ_DEFAULT_ANDROID : PS_BF_REQ_ONCE_ANDROID
      expected = BootFlag.android
    case "macos":
      target = .macOS
      code = persistent ? PS_BF_REQ_DEFAULT_MACOS : PS_BF_REQ_ONCE_MACOS
      expected = BootFlag.macos
    case "ubuntu":
      target = .ubuntu
      code = persistent ? PS_BF_REQ_DEFAULT_UBUNTU : PS_BF_REQ_ONCE_UBUNTU
      expected = BootFlag.ubuntu
    default: return BootFlag.errorText(2)
    }
    // The confirmation may have stayed open across an ESP change.
    guard let systems = try? probe.availableSystems(), systems.contains(target) else {
      return "未检测到系统 / No longer installed · " + expected
    }
    let reply = request("bootflag-set", String(code.rawValue))
    if let error = failure(reply) { return error }
    let flag = BootFlag.decode(reply.bootflag)
    guard flag.ours, (persistent ? flag.def : flag.once) == expected else {
      return "启动请求未确认 / Boot request was not verified"
    }
    if persistent, let once = flag.once, once != expected {
      return "默认系统已保存，下次仍为 / Default saved. Still pending · " + once
    }
    if let error = failure(request("restart", nil)) {
      return "启动磁盘已保存 / Startup disk saved. " + error
    }
    return nil
  }

  private func failure(_ reply: BootFlagReply) -> String? {
    if reply.bfstatus != 0 { return BootFlag.errorText(reply.bfstatus) }
    if reply.ok { return nil }
    return reply.error.isEmpty ? "请求失败 / Request failed" : reply.error
  }
}
