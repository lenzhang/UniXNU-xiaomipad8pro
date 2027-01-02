// SPDX-License-Identifier: GPL-2.0-or-later
// piano-cwscan: what CoreWLAN (through airportd) sees of the Wi-Fi interface, for the apple80211 milestones
// (docs/drivers/wifi-menu.md sections 5.8 and 6): the interface names, the power, the mode, and one scan's count and error. Never a
// network's name or address: counts by band and security only, so its output can go into a log or a report.
//   swiftc -O -target arm64-apple-macos14 tooling/native/piano-cwscan/piano-cwscan.swift -o out/piano-cwscan/piano-cwscan
//   piano-cwscan [scan|leave|first] [SECONDS]   (without either: no scan is asked, only the state)
// "leave" does what a click on the joined network in the menu does (W-645; piano-wifi-rejoin.sh joins it again): a scan, the leave
// 0.5 s into it, and 1.4 s later the scan a click on a saved network begins with. Two counts and two times.
// "first" is the menu's first opening (W-645): one scan, and how many networks in airportd's own cache were heard since it began, a
// line each time there are more, for 10 s. airportd fills that cache part by part; the menu reads it about a second later.
// It ends itself after SECONDS (default 40; exit status 3 and a "gave up" line): on the M1 boot a CoreWLAN call without a usable
// interface never returned and held the session's ssh.
import CoreWLAN
import Foundation

let args = Array(CommandLine.arguments.dropFirst())
let limit = args.compactMap { Double($0) }.first ?? 40
let started = Date()
let watchdog = Thread {
  Thread.sleep(forTimeInterval: limit)
  print("piano-cwscan: gave up after \(Int(limit)) s (a CoreWLAN call did not return)")
  fflush(stdout)
  exit(3)
}
watchdog.start()

let client = CWWiFiClient.shared()
let names = client.interfaceNames() ?? []
print("piano-cwscan: interfaces \(names.count): \(names.joined(separator: " "))")
fflush(stdout)
guard let wifi = client.interface() else {
  print("piano-cwscan: no default Wi-Fi interface")
  exit(1)
}
print("piano-cwscan: \(wifi.interfaceName ?? "?"): power \(wifi.powerOn() ? "on" : "off"), mode \(wifi.interfaceMode().rawValue), "
  + "service active \(wifi.serviceActive()), country \(wifi.countryCode() ?? "-"), channels \(wifi.supportedWLANChannels()?.count ?? 0)")
fflush(stdout)
if args.contains("leave") {
  func count(_ on: CWInterface?) -> String {
    let from = Date()
    let found: String
    do { found = "\(try on?.scanForNetworks(withSSID: nil).count ?? 0) network(s)" } catch {
      found = "failed (code \((error as NSError).code))"
    }
    return "\(found) in \(Int(Date().timeIntervalSince(from) * 1000)) ms"
  }
  let menu = DispatchGroup()
  DispatchQueue.global().async(group: menu) {
    let found = count(CWWiFiClient().interface())
    print("piano-cwscan: the scan the leave cut off: \(found)")
  }
  Thread.sleep(forTimeInterval: 0.5)
  wifi.disassociate()
  Thread.sleep(forTimeInterval: 1.4)
  let after = count(wifi)
  menu.wait()
  print("piano-cwscan: the scan after the leave: \(after)")
  exit(0)
}
if args.contains("first") {
  let cache = CWWiFiClient().interface()
  // How long ago each network of airportd's cache was heard, in ms. CoreWLAN has it, but not in its public header; the cache alone
  // says nothing, since it holds old networks too. No value: that entry is not counted.
  func ages() -> [Int] {
    (cache?.cachedScanResults() ?? []).compactMap { network in
      guard network.responds(to: NSSelectorFromString("coreWiFiScanResult")),
        let result = network.value(forKey: "coreWiFiScanResult") as? NSObject,
        result.responds(to: NSSelectorFromString("age"))
      else { return nil }
      return (result.value(forKey: "age") as? NSNumber)?.intValue
    }
  }
  print("piano-cwscan: before the scan: \(ages().count) network(s) in the cache")
  let from = Date()
  func since() -> Int { Int(Date().timeIntervalSince(from) * 1000) }
  let asked = DispatchGroup()
  DispatchQueue.global().async(group: asked) {
    let found = (try? wifi.scanForNetworks(withSSID: nil))?.count
    print("piano-cwscan: the scan ended after \(since()) ms: " + (found.map { "\($0) network(s)" } ?? "failed"))
    fflush(stdout)
  }
  var most = 0
  while since() < 10000 {
    let began = since()
    let heard = ages().filter { $0 < began }.count
    if heard > most {
      print("piano-cwscan: \(heard) network(s) heard after \(since()) ms")
      fflush(stdout)
      most = heard
    }
    Thread.sleep(forTimeInterval: 0.05)
  }
  asked.wait()
  print("piano-cwscan: the most: \(most) network(s)")
  exit(0)
}
if args.contains("scan") {
  do {
    let found = try wifi.scanForNetworks(withSSID: nil)
    var bands: [String: Int] = [:]
    var secured = 0
    for n in found {
      let band = n.wlanChannel?.channelBand == .band5GHz ? "5GHz" : n.wlanChannel?.channelBand == .band2GHz ? "2.4GHz" : "other"
      bands[band, default: 0] += 1
      if !n.supportsSecurity(.none) { secured += 1 }
    }
    let ms = Int(Date().timeIntervalSince(started) * 1000)
    print("piano-cwscan: scan: \(found.count) network(s) in \(ms) ms, by band \(bands.sorted { $0.key < $1.key }), \(secured) secured")
  } catch {
    let e = error as NSError
    print("piano-cwscan: scan failed: domain \(e.domain) code \(e.code)")
    exit(2)
  }
}
exit(0)
