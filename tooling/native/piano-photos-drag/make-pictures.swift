// SPDX-License-Identifier: GPL-2.0-or-later
// Made-up pictures for a Photos test library: colours, shapes, grain and a number, nobody's photographs. The same number gives the same
// picture every time. Dates are spread over three years, so that Photos fills its months and years.
//   swift make-pictures.swift DIR [COUNT (500)]
import CoreGraphics
import CoreText
import Foundation
import ImageIO

let arguments = CommandLine.arguments
guard arguments.count > 1 else { fatalError("usage: make-pictures.swift DIR [COUNT]") }
let folder = URL(fileURLWithPath: arguments[1], isDirectory: true)
let count = arguments.count > 2 ? Int(arguments[2])! : 500
try! FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)

struct Random {
  var state: UInt64
  mutating func next() -> UInt64 {   // splitmix64
    state &+= 0x9E37_79B9_7F4A_7C15
    var z = state
    z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
    z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
    return z ^ (z >> 31)
  }
  mutating func unit() -> CGFloat { CGFloat(next() >> 40) / CGFloat(1 << 24) }
}

DispatchQueue.concurrentPerform(iterations: count) { index in
  autoreleasepool {
    var random = Random(state: UInt64(index) &* 7919 &+ 547)
    let tall = index % 4 == 3, w = tall ? 3024 : 4032, h = tall ? 4032 : 3024   // a phone camera's 12 megapixels
    let space = CGColorSpace(name: CGColorSpace.displayP3)!
    let context = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4, space: space,
                            bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)!
    func colour(_ alpha: CGFloat) -> CGColor {
      CGColor(colorSpace: space, components: [random.unit(), random.unit(), random.unit(), alpha])!
    }
    let gradient = CGGradient(colorsSpace: space, colors: [colour(1), colour(1)] as CFArray, locations: [0, 1])!
    context.drawLinearGradient(gradient, start: .zero, end: CGPoint(x: w, y: h), options: [])
    for _ in 0..<60 {
      context.setFillColor(colour(0.5))
      let size = 100 + random.unit() * 900
      context.fillEllipse(in: CGRect(x: random.unit() * CGFloat(w) - size / 2, y: random.unit() * CGFloat(h) - size / 2, width: size, height: size))
    }
    let pixels = context.data!.bindMemory(to: UInt64.self, capacity: w * h / 2)
    for i in 0..<(w * h / 2) { pixels[i] ^= random.next() & 0x000F_0F0F_000F_0F0F }   // grain: the file is as large as a photograph's
    let font = CTFontCreateWithName("Helvetica-Bold" as CFString, 700, nil)
    let text = NSAttributedString(string: "\(index + 1)", attributes: [
      NSAttributedString.Key(kCTFontAttributeName as String): font,
      NSAttributedString.Key(kCTForegroundColorAttributeName as String): CGColor(gray: 1, alpha: 1)])
    context.textPosition = CGPoint(x: 200, y: 250)
    CTLineDraw(CTLineCreateWithAttributedString(text), context)
    let day = DateComponents(calendar: Calendar(identifier: .gregorian), year: 2024, month: 1, day: 1 + index * 1095 / count, hour: 9 + index % 9).date!
    let format = DateFormatter()
    format.locale = Locale(identifier: "en_US_POSIX")
    format.dateFormat = "yyyy:MM:dd HH:mm:ss"
    let file = folder.appendingPathComponent(String(format: "made-up-%04d.jpg", index + 1))
    let out = CGImageDestinationCreateWithURL(file as CFURL, "public.jpeg" as CFString, 1, nil)!
    CGImageDestinationAddImage(out, context.makeImage()!, [
      kCGImageDestinationLossyCompressionQuality: 0.85,
      kCGImagePropertyExifDictionary: [kCGImagePropertyExifDateTimeOriginal: format.string(from: day)]] as CFDictionary)
    guard CGImageDestinationFinalize(out) else { fatalError("cannot write \(file.path)") }
  }
}
print("\(count) pictures in \(folder.path)")
