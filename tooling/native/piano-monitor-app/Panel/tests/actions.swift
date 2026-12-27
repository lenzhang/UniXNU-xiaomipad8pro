// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

@main
struct Actions {
  @MainActor
  static func main() async {
    var d = ErhaiPanelDetails()
    var power = ErhaiPowerSample()
    var s = Sample()
    s.skinMC = 39700
    s.clusters = [Cluster(id: 0, nowMhz: 1800, ceilMhz: 2500, limitMhz: 2100)]
    s.gpu = GpuState(have: true, mhz: 222, capMhz: 607, rawDC: 455)
    s.battery = BatteryState(netMw: -2300, inputMw: 400, ibusMa: 100, vbusMv: 4000)
    PianoServices.merge(s, into: &d, power: &power)
    precondition(d.clusterCount == 1 && d.clusters.0.mhz == 1800 && d.clusters.0.limitMhz == 2100)
    precondition(d.skinTempC == 39.7 && d.gpuTempC == 45.5 && d.gpuMaxMhz == 607)
    precondition(power.inputMv == 4000 && power.inputMa == 100 && power.batteryW == -2.3)
    precondition(abs(power.loadW - 2.7) < 0.000001)
    let workspace = NotificationCenter()
    let locks = NotificationCenter()
    var reads = 0
    let model = MonitorModel(readSample: { reads += 1; return s }, session: MonitorSession(),
                             workspace: workspace, lockNotifications: locks)
    var deliveries = 0
    model.onSample = { deliveries += 1 }
    model.setClosedInterval(10)
    precondition(model.samplingInterval == 10 && reads == 1)
    model.setPopoverOpen(true)
    precondition(model.samplingInterval == 1 && reads == 2 && deliveries == 1)
    locks.post(name: MonitorModel.screenLocked, object: nil)
    precondition(model.samplingInterval == nil && reads == 2 && deliveries == 2)
    model.setPopoverOpen(false)
    precondition(deliveries == 2) // closing during lock must not request a second close
    locks.post(name: MonitorModel.screenUnlocked, object: nil)
    precondition(model.samplingInterval == 10 && reads == 3)
    print("PASS Piano units, sampler open, lock, close, unlock")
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
    // Restart and Update: offered from piano-update's answer, sent once the panel confirmed it, a refusal comes back.
    let offered = UpdateState(check: "available: 6ff31f3f6-a7bc97 a subject", status: "last update: no Wi-Fi")
    let update = TabletUpdate(read: { offered }, send: { BootFlagReply(ok: true) })
    var changes = 0
    update.onChange = { changes += 1 }
    precondition(update.state == UpdateState())
    await update.refresh()
    precondition(update.state == offered && changes == 1 && !update.busy)
    let accepted = await update.install()
    precondition(accepted == nil && !update.busy)
    let refused = await TabletUpdate(read: { offered }, send: { BootFlagReply(ok: false, error: "no home server") }).install()
    precondition(refused == "no home server")
    print("PASS update offered, accepted, refused")
  }
}
