// SPDX-License-Identifier: GPL-2.0-only
// Renders the two app icons as .icns files.
//
//   swift Icons/make_icons.swift <output-dir>
//
// HD60Player.icns: a retro screen with a pixel-art play button.
// HD60Probe.icns:  a capture card (circuit board, chip, gold edge connector) for the driver installer.

import AppKit
import Foundation

let out = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "."
let S: CGFloat = 1024

func color(_ hex: UInt32, _ a: CGFloat = 1) -> NSColor {
    NSColor(srgbRed: CGFloat((hex >> 16) & 0xff) / 255, green: CGFloat((hex >> 8) & 0xff) / 255,
            blue: CGFloat(hex & 0xff) / 255, alpha: a)
}

/// macOS-style icon body: rounded square inset from the canvas, with a soft drop shadow.
func body(_ draw: (NSRect) -> Void) -> NSImage {
    let img = NSImage(size: NSSize(width: S, height: S))
    img.lockFocus()
    let rect = NSRect(x: 100, y: 100, width: 824, height: 824)
    let path = NSBezierPath(roundedRect: rect, xRadius: 185, yRadius: 185)
    NSGraphicsContext.saveGraphicsState()
    let shadow = NSShadow()
    shadow.shadowColor = NSColor.black.withAlphaComponent(0.35)
    shadow.shadowBlurRadius = 28
    shadow.shadowOffset = NSSize(width: 0, height: -12)
    shadow.set()
    NSColor.black.setFill(); path.fill()
    NSGraphicsContext.restoreGraphicsState()
    NSGraphicsContext.saveGraphicsState()
    path.addClip()
    draw(rect)
    NSGraphicsContext.restoreGraphicsState()
    img.unlockFocus()
    return img
}

func gradient(_ rect: NSRect, _ top: UInt32, _ bottom: UInt32) {
    NSGradient(starting: color(bottom), ending: color(top))!.draw(in: rect, angle: 90)
}

// MARK: Player: retro screen + pixel-art play button

let player = body { r in
    gradient(r, 0x2b2d6e, 0x0d0e24)
    // Screen bezel and glass
    let screen = NSRect(x: r.minX + 120, y: r.minY + 200, width: r.width - 240, height: r.height - 370)
    color(0x05060f).setFill()
    NSBezierPath(roundedRect: screen.insetBy(dx: -22, dy: -22), xRadius: 70, yRadius: 70).fill()
    let glass = NSBezierPath(roundedRect: screen, xRadius: 52, yRadius: 52)
    NSGraphicsContext.saveGraphicsState()
    glass.addClip()
    NSGradient(colors: [color(0x1b6fa8), color(0x0e2f5c), color(0x14123a)])!.draw(in: screen, angle: -60)
    // Pixel-art play triangle (each pixel is a square)
    let px: CGFloat = 34
    let cx = screen.midX - px * 0.3, cy = screen.midY          // optical centre of a triangle sits right of its box
    for col in 0..<7 {
        let half = 6 - col                      // rows above/below centre for this column
        for row in -half...half {
            let rect = NSRect(x: cx + CGFloat(col - 3) * px, y: cy + CGFloat(row) * px - px / 2, width: px - 3, height: px - 3)
            color(col.isMultiple(of: 2) ? 0xff4fd8 : 0xffffff).setFill()
            rect.fill()
        }
    }
    // Scanlines and a glass highlight
    color(0x000000, 0.18).setFill()
    var y = screen.minY
    while y < screen.maxY { NSRect(x: screen.minX, y: y, width: screen.width, height: 4).fill(); y += 10 }
    NSGradient(starting: NSColor.white.withAlphaComponent(0), ending: NSColor.white.withAlphaComponent(0.20))!
        .draw(in: NSRect(x: screen.minX, y: screen.midY, width: screen.width, height: screen.height / 2), angle: 90)
    NSGraphicsContext.restoreGraphicsState()
    // Stand
    color(0x05060f).setFill()
    NSBezierPath(roundedRect: NSRect(x: r.midX - 70, y: r.minY + 110, width: 140, height: 80), xRadius: 14, yRadius: 14).fill()
    NSBezierPath(roundedRect: NSRect(x: r.midX - 190, y: r.minY + 92, width: 380, height: 36), xRadius: 18, yRadius: 18).fill()
    // "HD60" label under the screen
    let label = NSAttributedString(string: "HD60", attributes: [
        .font: NSFont.systemFont(ofSize: 50, weight: .heavy),
        .foregroundColor: color(0x9fb4ff, 0.9), .kern: 6])
    let ls = label.size()
    label.draw(at: NSPoint(x: r.midX - ls.width / 2, y: r.maxY - 128))
}

// MARK: Probe: capture card

let probe = body { r in
    gradient(r, 0x2f3a46, 0x11161c)
    // Board
    let board = NSRect(x: r.minX + 90, y: r.minY + 210, width: r.width - 180, height: r.height - 360)
    let boardPath = NSBezierPath(roundedRect: board, xRadius: 26, yRadius: 26)
    NSGraphicsContext.saveGraphicsState()
    let sh = NSShadow(); sh.shadowColor = NSColor.black.withAlphaComponent(0.5); sh.shadowBlurRadius = 20; sh.shadowOffset = NSSize(width: 0, height: -8); sh.set()
    color(0x0f6b45).setFill(); boardPath.fill()
    NSGraphicsContext.restoreGraphicsState()
    NSGraphicsContext.saveGraphicsState()
    boardPath.addClip()
    NSGradient(starting: color(0x0b5235), ending: color(0x16905d))!.draw(in: board, angle: 90)
    // Circuit traces
    color(0x7fe0a8, 0.55).setStroke()
    let traces: [[NSPoint]] = [
        [NSPoint(x: 0.05, y: 0.75), NSPoint(x: 0.25, y: 0.75), NSPoint(x: 0.32, y: 0.62)],
        [NSPoint(x: 0.05, y: 0.30), NSPoint(x: 0.22, y: 0.30), NSPoint(x: 0.32, y: 0.42)],
        [NSPoint(x: 0.95, y: 0.80), NSPoint(x: 0.78, y: 0.80), NSPoint(x: 0.68, y: 0.64)],
        [NSPoint(x: 0.95, y: 0.25), NSPoint(x: 0.80, y: 0.25), NSPoint(x: 0.68, y: 0.40)],
        [NSPoint(x: 0.50, y: 0.95), NSPoint(x: 0.50, y: 0.72)],
        [NSPoint(x: 0.42, y: 0.05), NSPoint(x: 0.42, y: 0.30)],
        [NSPoint(x: 0.58, y: 0.05), NSPoint(x: 0.58, y: 0.30)],
    ]
    for t in traces {
        let p = NSBezierPath(); p.lineWidth = 9; p.lineCapStyle = .round; p.lineJoinStyle = .round
        for (i, pt) in t.enumerated() {
            let q = NSPoint(x: board.minX + pt.x * board.width, y: board.minY + pt.y * board.height)
            if i == 0 { p.move(to: q) } else { p.line(to: q) }
        }
        p.stroke()
        if let last = t.last {
            color(0xd8f7e4).setFill()
            NSBezierPath(ovalIn: NSRect(x: board.minX + last.x * board.width - 11, y: board.minY + last.y * board.height - 11, width: 22, height: 22)).fill()
        }
    }
    // HDMI-style port block on the left edge
    color(0x9aa4ae).setFill()
    NSBezierPath(roundedRect: NSRect(x: board.minX - 10, y: board.midY - 60, width: 70, height: 120), xRadius: 8, yRadius: 8).fill()
    color(0x1d2228).setFill()
    NSRect(x: board.minX + 6, y: board.midY - 34, width: 36, height: 68).fill()
    NSGraphicsContext.restoreGraphicsState()
    // Chip with pins
    let chip = NSRect(x: board.midX - 135, y: board.midY - 110, width: 270, height: 240)
    color(0xc9ced4).setFill()
    for i in 0..<7 {
        let off = CGFloat(i) * 36 + 20
        NSRect(x: chip.minX + off, y: chip.maxY - 4, width: 18, height: 30).fill()
        NSRect(x: chip.minX + off, y: chip.minY - 26, width: 18, height: 30).fill()
    }
    for i in 0..<6 {
        let off = CGFloat(i) * 36 + 22
        NSRect(x: chip.minX - 26, y: chip.minY + off, width: 30, height: 18).fill()
        NSRect(x: chip.maxX - 4, y: chip.minY + off, width: 30, height: 18).fill()
    }
    let chipPath = NSBezierPath(roundedRect: chip, xRadius: 18, yRadius: 18)
    NSGradient(starting: color(0x15181c), ending: color(0x2e333a))!.draw(in: chipPath, angle: 90)
    color(0x3a4048).setStroke(); chipPath.lineWidth = 4; chipPath.stroke()
    let text = NSAttributedString(string: "HD60", attributes: [
        .font: NSFont.monospacedSystemFont(ofSize: 66, weight: .bold), .foregroundColor: color(0xdfe6ee)])
    let ts = text.size()
    text.draw(at: NSPoint(x: chip.midX - ts.width / 2, y: chip.midY - ts.height / 2))
    color(0xdfe6ee, 0.6).setFill()
    NSBezierPath(ovalIn: NSRect(x: chip.minX + 22, y: chip.maxY - 46, width: 22, height: 22)).fill()
    // Gold edge connector along the bottom
    let edge = NSRect(x: board.minX + 180, y: board.minY - 70, width: board.width - 300, height: 84)
    color(0x0b5235).setFill()
    NSRect(x: edge.minX - 10, y: edge.minY, width: edge.width + 20, height: edge.height).fill()
    var x = edge.minX + 6
    while x + 22 < edge.maxX {
        NSGradient(starting: color(0xb8860b), ending: color(0xffd76a))!
            .draw(in: NSRect(x: x, y: edge.minY + 8, width: 22, height: edge.height - 14), angle: 90)
        x += 34
    }
}

// MARK: Write iconsets and convert with iconutil

func png(_ img: NSImage, size: Int) -> Data {
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: size, pixelsHigh: size, bitsPerSample: 8,
                               samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                               bytesPerRow: 0, bitsPerPixel: 0)!
    rep.size = NSSize(width: size, height: size)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    NSGraphicsContext.current?.imageInterpolation = .high
    img.draw(in: NSRect(x: 0, y: 0, width: size, height: size))
    NSGraphicsContext.restoreGraphicsState()
    return rep.representation(using: .png, properties: [:])!
}

for (name, img) in [("HD60Player", player), ("HD60Probe", probe)] {
    let set = "\(out)/\(name).iconset"
    try? FileManager.default.removeItem(atPath: set)
    try! FileManager.default.createDirectory(atPath: set, withIntermediateDirectories: true)
    for base in [16, 32, 128, 256, 512] {
        try! png(img, size: base).write(to: URL(fileURLWithPath: "\(set)/icon_\(base)x\(base).png"))
        try! png(img, size: base * 2).write(to: URL(fileURLWithPath: "\(set)/icon_\(base)x\(base)@2x.png"))
    }
    try! png(img, size: 1024).write(to: URL(fileURLWithPath: "\(out)/\(name)-preview.png"))
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
    p.arguments = ["-c", "icns", set, "-o", "\(out)/\(name).icns"]
    try! p.run(); p.waitUntilExit()
    try? FileManager.default.removeItem(atPath: set)
    print("\(name).icns", p.terminationStatus == 0 ? "ok" : "FAILED")
}
