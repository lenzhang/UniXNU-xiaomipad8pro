// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

private struct Inventory: BootTargetProbing {
  let mask: UInt32
  func availableSystems() -> Set<StartupSystem> { InstalledBootTargetProbe.systems(in: mask) }
}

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
    // The firmware's inventory bits, the target filter and the monitor's action path.
    let probe = Inventory(mask: 14)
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
    let absent = Inventory(mask: 0)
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

    // One-click bootflag=11 online upgrade pre-checks, verification, and CoreServices restart path.
    var restarts = 0
    var maintSeen: [String] = []
    var maintByte = 0
    var maintBfStatus = 0
    var maintOk = true
    var maintEntry: Bool? = nil
    let maintSend: (String, String?) -> BootFlagReply = { op, value in
      maintSeen.append(value ?? op)
      return BootFlagReply(ok: maintOk, error: maintOk ? "" : "daemon offline", bootflag: maintByte, bfstatus: maintBfStatus)
    }
    let maintBoot = PanelBoot(probe: probe, request: maintSend, maintEntryPresent: { maintEntry },
                              restartAE: { restarts += 1; return noErr })
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 25, hasBattery: true, onAC: false)?.contains("30%") == true)
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 20, hasBattery: true, onAC: true) == nil)
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 30, hasBattery: true, onAC: false) == nil)
    maintOk = false
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 80, hasBattery: true, onAC: false)?.contains("install.sh") == true)
    maintOk = true; maintByte = -1
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 80, hasBattery: true, onAC: false)?.contains("PS_BF_READ_FAILED") == true)
    maintByte = 0; maintEntry = false
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 80, hasBattery: true, onAC: false)?.contains("maint-linux") == true)
    maintEntry = true
    precondition(maintBoot.checkMaintUpgradeReady(batteryPercent: 80, hasBattery: true, onAC: false) == nil)

    // Refused bootflag=11 never triggers restart.
    for code in [2, 3, 4, 6] {
      maintSeen = []; maintBfStatus = code; maintByte = 0; restarts = 0
      precondition(maintBoot.performMaintUpgrade()?.contains("install.sh") == true)
      precondition(maintSeen == ["11"] && restarts == 0)
    }
    // Successful bootflag=11 verifies 0xB0 and invokes kAERestart closure exactly once.
    maintSeen = []; maintBfStatus = 0; maintByte = 0xB0; restarts = 0
    precondition(maintBoot.performMaintUpgrade() == nil)
    precondition(maintSeen == ["11"] && restarts == 1)

    // Pre-reboot stage-update XPC path: staged ok, legacy daemon fallback (.unsupported), and hard failure (.failed).
    var stageReply = BootFlagReply(ok: true)
    var stageCalls: [(String, String?)] = []
    let stageBoot = PanelBoot(probe: probe, request: { op, val in
      stageCalls.append((op, val))
      return stageReply
    })
    precondition(stageBoot.stageMaintUpgrade(version: "1.2.0") == (true, false, ""))
    precondition(stageCalls.count == 1 && stageCalls[0].0 == "stage-update" && stageCalls[0].1 == "1.2.0")
    stageReply = BootFlagReply(ok: false, error: "op must be get, set, bootflag, bootflag-set, restart, restart-fastboot or update")
    let legacy1 = stageBoot.stageMaintUpgrade(version: "1.2.0")
    precondition(!legacy1.ok && legacy1.unsupported)
    stageReply = BootFlagReply(ok: false, error: "unknown operation")
    let legacy2 = stageBoot.stageMaintUpgrade(version: nil)
    precondition(!legacy2.ok && legacy2.unsupported)
    stageReply = BootFlagReply(ok: false, error: "GitHub download timed out")
    precondition(stageBoot.stageMaintUpgrade(version: "1.2.0") == (false, false, "GitHub download timed out"))

    // Shared volume policy inspection: <= 8 GiB empty defaults to merge (false); > 8 GiB or user files defaults to keep (true).
    let shTmp = FileManager.default.temporaryDirectory.appendingPathComponent("piano-shared-\(UUID().uuidString)")
    try! FileManager.default.createDirectory(at: shTmp.appendingPathComponent("piano-update"), withIntermediateDirectories: true)
    let smallEmpty = PanelBoot.inspectSharedVolume(at: shTmp.path, overrideSizeBytes: 4 * (1 << 30))
    precondition(smallEmpty.present && smallEmpty.gib == 4 && !smallEmpty.defaultKeep)
    let largeCustom = PanelBoot.inspectSharedVolume(at: shTmp.path, overrideSizeBytes: 165 * (1 << 30))
    precondition(largeCustom.present && largeCustom.gib == 165 && largeCustom.defaultKeep)
    try! Data("keep".utf8).write(to: shTmp.appendingPathComponent("notes.txt"))
    let smallWithUserFile = PanelBoot.inspectSharedVolume(at: shTmp.path, overrideSizeBytes: 4 * (1 << 30))
    precondition(smallWithUserFile.present && smallWithUserFile.defaultKeep)
    try? FileManager.default.removeItem(at: shTmp)
    print("PASS bootflag=11 online upgrade precheck, stage-update, Shared policy, refusal, verify, restart")

    // Integrated Cover & Power Button + Auto-Brightness policy round-trip through MonitorModel.
    var stored = PowerSettingsSnapshot(ok: true, kernelOk: true, lidSleepOnBattery: true,
                                       powerKeyDisplayOff: true, autoBrightness: true, chargeLimit: false)
    var writes: [(String, String)] = []
    var failWrite = false
    let policyModel = MonitorModel(
      readSample: { s },
      readSettings: { stored },
      writeSetting: { key, value in
        writes.append((key, value))
        if failWrite { return PowerSettingsSnapshot(ok: false, error: "not allowed") }
        switch key {
        case "LidCloseOnBattery": stored.lidSleepOnBattery = (value != "displayOff")
        case "PowerKeyShortPress": stored.powerKeyDisplayOff = (value != "sleep")
        case "AutomaticBrightness": stored.autoBrightness = (value != "off")
        case "ChargeLimit": stored.chargeLimit = (value == "on")
        case "AutoDeepSleepOnDisplayOff": stored.autoDeepSleep = (value != "off")
        default: break
        }
        return stored
      },
      session: MonitorSession(), workspace: NotificationCenter(), lockNotifications: NotificationCenter()
    )
    policyModel.refreshPowerSettings()
    precondition(policyModel.powerSettings.ok && policyModel.powerSettings.lidSleepOnBattery)
    policyModel.setLidSleepOnBattery(false)
    precondition(!policyModel.powerSettings.lidSleepOnBattery && writes.last! == ("LidCloseOnBattery", "displayOff"))
    policyModel.setPowerKeyDisplayOff(false)
    precondition(!policyModel.powerSettings.powerKeyDisplayOff && writes.last! == ("PowerKeyShortPress", "sleep"))
    policyModel.setAutoBrightness(false)
    precondition(!policyModel.powerSettings.autoBrightness && writes.last! == ("AutomaticBrightness", "off"))
    policyModel.setChargeLimit(true)
    precondition(policyModel.chargeLimit && writes.last! == ("ChargeLimit", "on"))
    precondition(policyModel.powerSettings.autoDeepSleep)
    policyModel.setAutoDeepSleep(false)
    precondition(!policyModel.powerSettings.autoDeepSleep && writes.last! == ("AutoDeepSleepOnDisplayOff", "off"))
    policyModel.setAutoDeepSleep(true)
    precondition(policyModel.powerSettings.autoDeepSleep && writes.last! == ("AutoDeepSleepOnDisplayOff", "on"))
    // Smoothness First: the tile follows macOS, and a macOS without the setter gets System Settings, not a tile that says on
    let cc = PianoControlCenterStore(registerNotifications: false)
    var reduced = false, taken = true, opened = 0, dismissed = 0
    cc.readSmoothFirst = { reduced }
    cc.writeSmoothFirst = { on in if taken { reduced = on }; return taken }
    cc.openSmoothFirstSettings = { opened += 1 }
    cc.onDismissPopover = { dismissed += 1 }
    cc.syncSmoothFirst()
    precondition(!cc.smoothFirstOn)
    cc.toggleSmoothFirst()
    precondition(cc.smoothFirstOn && reduced && opened == 0)
    reduced = false   // changed in System Settings
    cc.syncSmoothFirst()
    precondition(!cc.smoothFirstOn)
    taken = false
    cc.toggleSmoothFirst()
    precondition(!cc.smoothFirstOn && opened == 1 && dismissed == 1)
    print("PASS Smoothness First on, changed elsewhere, refused")
    // Touch Lock: the tile and the guide open the app's own window, the guide at the method it shows
    var opens: [String?] = []
    cc.onOpenTouchLock = { opens.append($0) }
    cc.openTouchUnlockSettings()
    cc.openTouchUnlockSettings(preferredMode: "pattern")
    precondition(opens == [nil, "pattern"] && dismissed == 3)
    precondition(PianoTouchLockModel.Method(rawValue: "pin") == .pin && PianoTouchLockModel.Method(rawValue: "pattern") == .pattern)
    print("PASS Touch Lock opens the app's own window")
    // Check for updates: the button shows where the check is, and only a check the user asked for is said aloud
    var said: [String] = [], asked = 0
    cc.say = { said.append($0.title) }
    cc.onCheckWirelessOTA = { asked += 1 }
    for chinese in [true, false] {
      PianoL10n.overrideIsChinese = chinese
      said = []
      cc.showUpdateAnswer(.checking)
      cc.showUpdateAnswer(.upToDate("1.3.3"))   // the daily check
      precondition(said.isEmpty && cc.updateAnswer.buttonTitle == (chinese ? "已是最新 v1.3.3" : "Up to Date: v1.3.3"))
      cc.triggerWirelessOTA()
      cc.showUpdateAnswer(.checking)
      precondition(said.isEmpty && cc.updateAnswer.buttonTitle == (chinese ? "正在检查…" : "Checking…"))
      cc.showUpdateAnswer(.failed)
      precondition(said == [chinese ? "没有检查成功" : "The check did not finish"])
      cc.showUpdateAnswer(.failed)
      precondition(said.count == 1)
      cc.triggerWirelessOTA()
      cc.showUpdateAnswer(.checking)
      cc.showUpdateAnswer(.available("1.3.4"))
      precondition(said.count == 2 && cc.updateAnswer.buttonTitle == (chinese ? "升级到 v1.3.4" : "Upgrade to v1.3.4"))
      cc.triggerWirelessOTA()                    // this one opens the upgrade question: nothing more to say
      cc.showUpdateAnswer(.available("1.3.4"))
      precondition(said.count == 2)
    }
    PianoL10n.overrideIsChinese = nil
    precondition(asked == 6)
    print("PASS update check: checking, up to date, new version, no answer; the daily check stays silent")
    // On-screen keyboard: a chosen layout is shown and lowered again; choosing another one starts the time again
    var wrote: [PianoOskLayoutMode] = [], lowered = 0
    cc.writeOskMode = { wrote.append($0) }
    cc.lowerOsk = { lowered += 1 }
    cc.oskPreviewTime = .milliseconds(200)
    cc.selectOskMode(.split)
    try? await Task.sleep(for: .milliseconds(100))
    cc.selectOskMode(.docked)
    try? await Task.sleep(for: .milliseconds(120))
    precondition(wrote == [.split, .docked] && lowered == 0)
    try? await Task.sleep(for: .milliseconds(400))
    precondition(lowered == 1 && cc.oskMode == .docked)
    // The command is the state's low four bits, whatever the time is; the lowering word is no layout to the panel itself
    for ms in UInt64(1000)..<1016 {
      for mode in PianoOskLayoutMode.allCases {
        let state = PianoOskModeBridge.modeState(mode, milliseconds: ms)
        precondition(Int(state & 0xf) == mode.rawValue && PianoOskLayoutMode.fromNotifyState(state) == mode)
      }
    }
    precondition(PianoOskLayoutMode.fromUserInfo(PianoOskModeBridge.lowerUserInfo) == nil)
    print("PASS on-screen keyboard: shown, then lowered once; layout kept; command bits exact")
    // The panel's rate comes from the driver's selected_hz, not from the 30 Hz of a still picture
    precondition(PianoServices.selectedHz("state=still bits=3 hz=30 target=120 selected_hz=120 still=1") == 120)
    precondition(PianoServices.selectedHz("state=off why=no worker") == nil && PianoServices.selectedHz("selected_hz=0") == nil)
    print("PASS panel rate from the display driver")
    failWrite = true
    policyModel.setLidSleepOnBattery(true)
    precondition(!policyModel.powerSettings.lidSleepOnBattery && policyModel.powerSettings.error == "not allowed")
    print("PASS integrated Cover & Power Button settings round-trip and refusal")
  }
}
