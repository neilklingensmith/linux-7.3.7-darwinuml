// SPDX-License-Identifier: GPL-2.0
//
// The app's icon: the Salvinio logo (https://salvinio.com/assets/img/salvinio.png,
// five rounded bars), drawn as shapes on a white plate at every size an
// .iconset needs.  swiftc mkicon.swift -o mkicon; ./mkicon DIR.iconset;
// iconutil -c icns DIR.iconset

import AppKit

// the logo's bars, measured from the 69 x 82 original: x, y (from the
// top), width, height, colour
let logoSize = CGSize(width: 69, height: 82)
let bars: [(CGFloat, CGFloat, CGFloat, CGFloat, UInt32)] = [
    (1, 1, 68, 15.5, 0x46bf5c),	// green
    (1, 17, 25, 15.5, 0x2ac2bc),	// teal, on the left
    (1, 33, 68, 15.5, 0x467bbd),	// blue
    (44, 49, 25, 15.5, 0xc64e79),	// pink, on the right
    (1, 65, 68, 15.5, 0xc59f45),	// gold
]
let barRadius: CGFloat = 2.5

func color(_ rgb: UInt32) -> CGColor {
    CGColor(srgbRed: CGFloat(rgb >> 16 & 0xff) / 255, green: CGFloat(rgb >> 8 & 0xff) / 255,
            blue: CGFloat(rgb & 0xff) / 255, alpha: 1)
}

func render(_ px: Int) -> Data {
    let s = CGFloat(px) / 1024	// the drawing is on a 1024 grid
    let ctx = CGContext(data: nil, width: px, height: px, bitsPerComponent: 8, bytesPerRow: 0,
                        space: CGColorSpace(name: CGColorSpace.sRGB)!,
                        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    ctx.scaleBy(x: s, y: s)

    // the plate: Apple's icon grid, 824 square with a 185 radius, a soft shadow
    let plate = CGRect(x: 100, y: 100, width: 824, height: 824)
    let platePath = CGPath(roundedRect: plate, cornerWidth: 185, cornerHeight: 185, transform: nil)
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -10), blur: 28,
                  color: CGColor(gray: 0, alpha: 0.35))
    ctx.addPath(platePath)
    ctx.setFillColor(CGColor(gray: 1, alpha: 1))
    ctx.fillPath()
    ctx.restoreGState()
    ctx.addPath(platePath)
    ctx.setStrokeColor(CGColor(gray: 0, alpha: 0.08))
    ctx.setLineWidth(2)
    ctx.strokePath()

    // the logo, centred, 560 high
    let k: CGFloat = 560 / logoSize.height
    let ox = 512 - logoSize.width * k / 2, oy = 512 - logoSize.height * k / 2
    for (x, y, w, h, rgb) in bars {
        // y from the top in the logo, from the bottom here
        let r = CGRect(x: ox + x * k, y: oy + (logoSize.height - y - h) * k,
                       width: w * k, height: h * k)
        ctx.addPath(CGPath(roundedRect: r, cornerWidth: barRadius * k,
                           cornerHeight: barRadius * k, transform: nil))
        ctx.setFillColor(color(rgb))
        ctx.fillPath()
    }
    let rep = NSBitmapImageRep(cgImage: ctx.makeImage()!)
    return rep.representation(using: .png, properties: [:])!
}

let dir = URL(fileURLWithPath: CommandLine.arguments[1])
try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
for base in [16, 32, 128, 256, 512] {
    for scale in [1, 2] {
        let name = scale == 1 ? "icon_\(base)x\(base).png" : "icon_\(base)x\(base)@2x.png"
        try! render(base * scale).write(to: dir.appendingPathComponent(name))
    }
}
