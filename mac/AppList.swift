// The apps installed on this Mac, in the shape anywin-apps gives them on Linux: apps.tsv and icons/ID.png in a tar.
import AppKit
import zlib

final class AppList {
    private struct One { let id, name, words: String, url: URL, plain: Bool }
    private let q = DispatchQueue(label: "serve.apps", qos: .userInitiated)
    private let lock = NSLock()
    private var all: [String: One] = [:]
    private var packed: (sum: UInt32, d: Data)?
    private let dir = App.cache.appendingPathComponent("mine")

    private func scan() -> [One] {
        let fm = FileManager.default, home = NSHomeDirectory()
        var paths = ["/System/Library/CoreServices/Finder.app"]
        for root in ["/Applications", home + "/Applications", "/System/Applications", "/System/Cryptexes/App/System/Applications"] {
            for n in (try? fm.contentsOfDirectory(atPath: root)) ?? [] where !n.hasPrefix(".") {
                if n.hasSuffix(".app") { paths.append(root + "/" + n) }
                else { for m in (try? fm.contentsOfDirectory(atPath: root + "/" + n)) ?? [] where m.hasSuffix(".app") { paths.append(root + "/" + n + "/" + m) } }
            }
        }
        var names = Set<String>(), ids = Set<String>(), out: [One] = []
        for p in paths {
            let url = URL(fileURLWithPath: p), name = String(url.lastPathComponent.dropLast(4))
            guard !names.contains(name), let b = Bundle(url: url), b.bundleIdentifier != Bundle.main.bundleIdentifier else { continue }
            func info(_ k: String) -> String { (b.object(forInfoDictionaryKey: k)).map { "\($0)" } ?? "" }
            func on(_ k: String) -> Bool { ["1", "true", "yes"].contains(info(k).lowercased()) }
            // Menu bar apps can have windows too. Leave out only those that came with macOS.
            if p.hasPrefix("/Applications/") ? on("LSBackgroundOnly") && !on("LSUIElement") : on("LSBackgroundOnly") || on("LSUIElement") { continue }
            // A script saved as an app starts something else, and has no windows of its own.
            let script = ["applet", "droplet"].contains(info("CFBundleExecutable"))
            var id = script ? name : b.bundleIdentifier ?? name
            id = String(id.map { $0.isASCII && ($0.isLetter || $0.isNumber || "._-".contains($0)) ? $0 : "_" })
            guard ids.insert(id).inserted else { continue }
            names.insert(name)
            let words = Set([info("CFBundleDisplayName"), info("CFBundleName")]).subtracting([name, ""]).sorted().joined(separator: " ")
            out.append(One(id: id, name: name, words: words, url: url, plain: !script))
        }
        out.sort { $0.name.localizedCaseInsensitiveCompare($1.name) == .orderedAscending }
        lock.withLock { all = Dictionary(uniqueKeysWithValues: out.map { ($0.id, $0) }) }
        return out
    }
    private func find(_ id: String) -> One? {
        if let a = lock.withLock({ all[id] }) { return a }
        _ = scan()
        return lock.withLock { all[id] }
    }
    func url(_ id: String) -> URL? { find(id)?.url }
    /// False for one that only starts another app.
    func isPlain(_ id: String) -> Bool { lock.withLock { all[id]?.plain ?? true } }

    private func png(_ i: NSImage) -> Data? {
        guard let r = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: 128, pixelsHigh: 128, bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                       colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0) else { return nil }
        NSGraphicsContext.saveGraphicsState()
        defer { NSGraphicsContext.restoreGraphicsState() }
        NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: r)
        let k = min(128 / i.size.width, 128 / i.size.height), w = i.size.width * k, h = i.size.height * k
        i.draw(in: NSRect(x: (128 - w) / 2, y: (128 - h) / 2, width: w, height: h))
        return r.representation(using: .png, properties: [:])
    }
    /// The archive, and a number that says whether it has changed.
    func pack(_ done: @escaping (Data, UInt32) -> Void) {
        q.async { [self] in
            let fm = FileManager.default, icons = dir.appendingPathComponent("icons")
            try? fm.createDirectory(at: icons, withIntermediateDirectories: true)
            func at(_ u: URL) -> Date { (try? fm.attributesOfItem(atPath: u.path)[.modificationDate] as? Date) ?? .distantPast }
            var rows = [screenApp + "\tEntire Screen\tdesktop full monitor"], sum = crc32(0, nil, 0)
            let screen = icons.appendingPathComponent(screenApp + ".png")
            if !fm.fileExists(atPath: screen.path) { try? png(NSWorkspace.shared.icon(for: .init(filenameExtension: "app")!)).map { try $0.write(to: screen) } }
            for a in scan() {
                rows.append([a.id, a.name, a.words].map { $0.components(separatedBy: .controlCharacters).joined(separator: " ") }.joined(separator: "\t"))
                let f = icons.appendingPathComponent(a.id + ".png"), changed = at(a.url)
                if at(f) < changed { try? png(NSWorkspace.shared.icon(forFile: a.url.path))?.write(to: f) }
                let t = "\(a.id)\(changed.timeIntervalSince1970)"
                sum = crc32(sum, Array(t.utf8), uInt(t.utf8.count))
            }
            let tsv = rows.joined(separator: "\n") + "\n"
            sum = crc32(sum, Array(tsv.utf8), uInt(tsv.utf8.count))
            let n = UInt32(truncatingIfNeeded: sum)
            if let packed, packed.sum == n { return done(packed.d, n) }
            try? tsv.write(to: dir.appendingPathComponent("apps.tsv"), atomically: true, encoding: .utf8)
            let p = Process(), out = Pipe()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
            p.environment = ["COPYFILE_DISABLE": "1"]
            p.arguments = ["--no-mac-metadata", "-czf", "-", "-C", dir.path, "apps.tsv"] + rows.map { "icons/\($0.split(separator: "\t")[0]).png" }.filter { fm.fileExists(atPath: dir.appendingPathComponent($0).path) }
            p.standardOutput = out
            p.standardError = FileHandle.nullDevice
            guard (try? p.run()) != nil else { return }
            let d = out.fileHandleForReading.readDataToEndOfFile()
            p.waitUntilExit()
            packed = (n, d)
            done(d, n)
        }
    }
}
