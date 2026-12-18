import Foundation

guard CommandLine.arguments.count == 3 else {
    fputs("Usage: package-icon.swift <iconset-directory> <output.icns>\n", stderr)
    exit(2)
}

let iconset = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
let output = URL(fileURLWithPath: CommandLine.arguments[2])
let entries: [(String, String)] = [
    ("icp4", "icon_16x16.png"),
    ("icp5", "icon_32x32.png"),
    ("ic12", "icon_32x32@2x.png"),
    ("ic07", "icon_128x128.png"),
    ("ic08", "icon_256x256.png"),
    ("ic09", "icon_512x512.png"),
    ("ic10", "icon_512x512@2x.png"),
]

func appendUInt32BE(_ value: UInt32, to data: inout Data) {
    data.append(UInt8((value >> 24) & 0xff))
    data.append(UInt8((value >> 16) & 0xff))
    data.append(UInt8((value >> 8) & 0xff))
    data.append(UInt8(value & 0xff))
}

var chunks = Data()
for (type, filename) in entries {
    let image = try Data(contentsOf: iconset.appendingPathComponent(filename))
    guard image.starts(with: [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]) else {
        fputs("Not a PNG: \(filename)\n", stderr)
        exit(1)
    }
    chunks.append(contentsOf: type.utf8)
    appendUInt32BE(UInt32(image.count + 8), to: &chunks)
    chunks.append(image)
}

var icns = Data("icns".utf8)
appendUInt32BE(UInt32(chunks.count + 8), to: &icns)
icns.append(chunks)
try icns.write(to: output, options: .atomic)
print("Wrote \(entries.count) PNG icon representations to \(output.path)")
