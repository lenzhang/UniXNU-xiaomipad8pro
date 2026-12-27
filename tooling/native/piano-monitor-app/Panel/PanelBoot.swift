// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

// The probe and daemon are the same ones used by Startup Disk and Piano Monitor.
// Never infer installed systems from the persisted default or a pending byte.
struct PanelBoot {
  let probe: any BootTargetProbing
  let request: (String, String?) -> BootFlagReply

  func snapshot() -> PianoBootState {
    let state = PianoBootState()
    state.installed = []
    let reply = request("bootflag", nil)
    state.daemon = reply.ok
    guard reply.ok else { state.status = reply.error; return state }
    let flag = BootFlag.decode(reply.bootflag)
    state.pending = flag.once
    guard flag.ours else {
      state.status = BootFlag.errorText(reply.bootflag < 0 ? 6 : 4)
      return state
    }
    do {
      state.installed = Set(try probe.availableSystems().map(\.rawValue))
      state.status = "默认 / Default · " + flag.def
    } catch {
      state.status = "启动磁盘不可用 / Cannot read startup disks"
    }
    return state
  }

  // Return an error to the confirm dialog's caller. A cancel never restarts.
  func perform(_ id: String, persistent: Bool) -> String? {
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
