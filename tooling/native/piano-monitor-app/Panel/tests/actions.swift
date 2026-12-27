// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

@main
struct Actions {
  static func main() {
    // Exercise the real config parser, ESP probe, target filter and monitor action path.
    let menu = """
    version = 1
    [[entry]]
    id = "android"
    type = "action"
    action = "android"
    [[entry]]
    id = "macos"
    type = "xnu"
    path = "kernel"
    [[entry]]
    id = "ubuntu"
    type = "linux"
    path = "Image"
    """
    let probe = InstalledBootTargetProbe(run: { _ in fatalError("unexpected process") },
      nativeESP: { path in
        guard let path else { return Data(menu.utf8) }
        return Data([path.hasPrefix("EFI/UniXNU/") ? 1 : 0])
      })
    var seen: [String] = []
    var byte = 0
    var fail = ""
    let send: (String, String?) -> BootFlagReply = { op, value in
      seen.append(value ?? op)
      if fail == op { return BootFlagReply(ok: false, error: "refused") }
      return BootFlagReply(ok: true, bootflag: byte)
    }
    let boot = PanelBoot(probe: probe, request: send)
    let profile = ErhaiProfile.load()
    let rotation = profile.controls.first!
    precondition(rotation.domain == "com.unixnu.piano-rotated" && rotation.key == "Locked")
    precondition(rotation.invert && rotation.notify == rotation.domain + ".prefs")
    precondition(profile.platformVersion != nil && profile.bootSwitch != nil)
    let spec = profile.bootSwitch!
    func buttons(_ state: PianoBootState) -> [String] {
      ErhaiBootTargetsPresent(spec, state).filter(\.button).map(\.identifier)
    }
    precondition(buttons(boot.snapshot()) == ["ubuntu", "android", "macos", "fastboot"])
    let absent = InstalledBootTargetProbe(run: { _ in fatalError("unexpected process") },
      nativeESP: { $0 == nil ? Data("version = 1".utf8) : Data([0]) })
    let empty = PanelBoot(probe: absent, request: send)
    precondition(buttons(empty.snapshot()) == ["fastboot"])
    fail = "bootflag"
    precondition(buttons(boot.snapshot()).isEmpty)
    fail = ""
    seen = []
    precondition(empty.perform("ubuntu", persistent: false) != nil && seen.isEmpty)
    precondition(empty.perform("fastboot", persistent: false) == nil && seen == ["restart-fastboot"])
    for (id, once, persistent, oneByte, defByte) in [
        ("android", "1", "4", 0xe1, 0xe4), ("macos", "2", "5", 0xe2, 0),
        ("ubuntu", "7", "8", 0xe3, 0xe8)] {
      for useDefault in [false, true] {
        seen = []
        byte = useDefault ? defByte : oneByte
        precondition(boot.perform(id, persistent: useDefault) == nil)
        precondition(seen == [useDefault ? persistent : once, "restart"])
      }
    }
    byte = 0xe3
    precondition(boot.snapshot().pending == "Ubuntu")
    seen = []
    byte = 0
    precondition(boot.perform(spec.cancelValue, persistent: false) == nil && seen == ["3"])
    seen = []
    precondition(boot.perform("ubuntu", persistent: false) != nil && seen == ["7"])
    seen = []
    fail = "bootflag-set"
    precondition(boot.perform("android", persistent: false) == "refused" && seen == ["1"])
    fail = "restart"
    byte = 0xe1
    precondition(boot.perform("android", persistent: false)?.contains("refused") == true)
    fail = "restart-fastboot"
    precondition(boot.perform("fastboot", persistent: false) == "refused")
    print("PASS profile, rotation, installed/empty/offline, six OS requests, Fastboot, cancel, refusals")
  }
}
