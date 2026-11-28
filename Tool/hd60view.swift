// SPDX-License-Identifier: GPL-2.0-only
//
// hd60view: diagnostics for the HD60Probe driver (receiver registers, EDID, shared memory dumps).

import Foundation
import IOKit

func fail(_ msg: String) -> Never {
    FileHandle.standardError.write(Data((msg + "\n").utf8))
    exit(1)
}


let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("HD60Probe"))
guard service != 0 else { fail("HD60Probe driver not found (is the card connected and the driver active?)") }
var conn: io_connect_t = 0
var kr = IOServiceOpen(service, mach_task_self_, 0, &conn)
guard kr == KERN_SUCCESS else { fail(String(format: "IOServiceOpen failed: 0x%x", kr)) }

// --edid: read the EDID the card presents to HDMI sources (no capture, no stream) and save it.
if CommandLine.arguments.count > 1 && CommandLine.arguments[1] == "--edid" {
    var e = [UInt8](repeating: 0, count: 256)
    var esz = 256
    let k = IOConnectCallMethod(conn, 6, nil, 0, nil, 0, nil, nil, &e, &esz)
    if k == kIOReturnUnsupported { fail("This board revision has a fixed EDID with no microcontroller; it cannot be read or changed from the host.") }
    guard k == KERN_SUCCESS else { fail(String(format: "EDID read failed: 0x%x (see the driver log)", k)) }
    for row in 0..<16 { print(String(format: "  %02x: ", row * 16) + e[row * 16..<row * 16 + 16].map { String(format: "%02x", $0) }.joined(separator: " ")) }
    let valid = e[0] == 0 && e[1...6].allSatisfy { $0 == 0xff } && e[7] == 0
    let sum = e[0..<128].reduce(0) { ($0 + Int($1)) & 0xff }
    let mfg = String([Character(UnicodeScalar(64 + Int((e[8] >> 2) & 0x1f))!), Character(UnicodeScalar(64 + Int(((e[8] & 3) << 3) | (e[9] >> 5)))!), Character(UnicodeScalar(64 + Int(e[9] & 0x1f))!)])
    print("header \(valid ? "valid" : "INVALID"), block-0 checksum \(sum == 0 ? "valid" : "INVALID"), manufacturer \(mfg), extensions \(e[126])")
    for d in Swift.stride(from: 54, to: 126, by: 18) where e[d] == 0 && e[d + 1] == 0 && e[d + 3] == 0xfc {
        print("monitor name: " + String(decoding: e[(d + 5)..<(d + 18)].prefix { $0 != 0x0a }, as: UTF8.self))
    }
    if e[54] != 0 || e[55] != 0 {
        let clk = Double(Int(e[54]) | Int(e[55]) << 8) / 100
        let ha = Int(e[56]) | Int(e[58] >> 4) << 8, va = Int(e[59]) | Int(e[61] >> 4) << 8
        print(String(format: "preferred timing: %dx%d, pixel clock %.2f MHz", ha, va, clk))
    }
    try? Data(e).write(to: URL(fileURLWithPath: "edid.bin"))
    print("saved edid.bin")
    exit(0)
}

// --diag: print the HDMI receiver's BANK1/BANK2 registers (no capture, no stream).
if CommandLine.arguments.count > 1 && CommandLine.arguments[1] == "--diag" {
    var o = [UInt64](repeating: 0, count: 16)
    var oc: UInt32 = 16
    let k = IOConnectCallScalarMethod(conn, 4, nil, 0, &o, &oc)
    guard k == KERN_SUCCESS else { fail(String(format: "diag failed: 0x%x", k)) }
    var bytes = [UInt8](repeating: 0, count: 128)
    for i in 0..<16 { for b in 0..<8 { bytes[i * 8 + b] = UInt8((o[i] >> (8 * UInt64(b))) & 0xff) } }
    for (bank, name) in [(0, "BANK1"), (1, "BANK2")] {
        print(name)
        for row in 0..<4 {
            let off = bank * 64 + row * 16
            print(String(format: "  %02x: ", row * 16) + bytes[off..<off + 16].map { String(format: "%02x", $0) }.joined(separator: " "))
        }
    }
    let b101 = bytes[0x01]
    print("B1[01]=\(String(format: "%02x", b101)): input is \(b101 & 0x04 != 0 ? "HDMI" : "DVI (no HDMI audio)"), HDCP \(b101 & 1 != 0 ? "present" : "absent")")
    print(String(format: "B2[0b]=%02x [0c]=%02x [0e]=%02x", bytes[64 + 0x0b], bytes[64 + 0x0c], bytes[64 + 0x0e]))
    exit(0)
}

// --raw <poolOffset> <length> <file>: write an arbitrary pool region (works while another client streams).
if CommandLine.arguments.count > 4 && CommandLine.arguments[1] == "--raw" {
    var a: mach_vm_address_t = 0, sz: mach_vm_size_t = 0
    let k = IOConnectMapMemory64(conn, 0, mach_task_self_, &a, &sz, UInt32(kIOMapAnywhere))
    guard k == KERN_SUCCESS else { fail(String(format: "mapping failed: 0x%x", k)) }
    func number(_ s: String) -> Int? {
        let lower = s.lowercased()
        return lower.hasPrefix("0x") ? Int(lower.dropFirst(2), radix: 16) : Int(lower)
    }
    guard let off = number(CommandLine.arguments[2]), let len = number(CommandLine.arguments[3]) else {
        fail("offset and length must be decimal or 0x-prefixed hex numbers")
    }
    guard off >= 0, len > 0, off <= Int(sz), len <= Int(sz) - off else {
        fail(String(format: "offset 0x%lx + length 0x%lx is outside the 0x%llx-byte pool", off, len, sz))
    }
    try! Data(bytes: UnsafeRawPointer(bitPattern: UInt(a))! + off, count: len).write(to: URL(fileURLWithPath: CommandLine.arguments[4]))
    print("wrote \(len) bytes from pool+0x\(String(off, radix: 16))")
    exit(0)
}

print("""
usage: hd60view --diag                      HDMI receiver register dump
       hd60view --edid                      read the EDID (boards with the EDID controller only)
       hd60view --raw <offset> <len> <file>  dump shared pool memory (while the player streams)
""")
exit(2)
