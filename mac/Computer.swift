// One server: the connection to it, and what is open and installed there.
import AppKit

struct RemoteApp { let id, name, words: String, icon: NSImage? }
struct RemoteInfo { var app: String, title: String, away: Bool }        // away: on another device now

final class Computer {
    let index: UInt32                       // window ids here are index << 24 | the server's id
    let spec: String                        // a host from ~/.ssh/config, or a pairing code
    let link = Link(), sound = Sound(silent: App.background)
    var name: String, mac = false
    var connected = false, takenOver = false
    /// Every window on that computer, shown here or not. Dialogs are left out.
    var known: [UInt32: RemoteInfo] = [:]
    var hidden: [UInt32: String] = [:]      // running there, not shown here
    var seen = Set<UInt32>()                // listed since the last connection
    var wanted: [(Character, String)] = []
    var pasteCount = -1
    private(set) var apps: [RemoteApp] = []
    private let dir: URL
    private var sum: UInt32 = 0

    init(index: UInt32, spec: String) {
        self.index = index
        self.spec = spec
        name = Computer.parse(spec)?.addr ?? spec
        // the key stays out of names of folders
        let safe = String((Computer.parse(spec).map { "\($0.addr)-\($0.port)" } ?? spec).map { $0.isLetter || $0.isNumber || "._-".contains($0) ? $0 : "_" })
        dir = App.support.appendingPathComponent("computers").appendingPathComponent(safe)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        if let s = try? String(contentsOf: dir.appendingPathComponent("name"), encoding: .utf8).split(separator: "\n"), s.count == 2 { mac = s[0] == "mac"; name = String(s[1]) }
        sum = (try? String(contentsOf: dir.appendingPathComponent("sum"), encoding: .utf8)).flatMap { UInt32($0) } ?? 0
        apps = readApps(dir.appendingPathComponent("apps"))
        if apps.isEmpty { sum = 0 }
        link.findServer = { [weak self] fresh in self?.find(fresh) }
    }
    func wide(_ id: UInt32) -> UInt32 { id == 0 ? 0 : index << 24 | id & 0xffffff }
    func isNamed(_ os: String, _ n: String) {
        mac = os == "mac"
        if !n.isEmpty { name = n.hasSuffix(".local") ? String(n.dropLast(6)) : n }
        try? "\(os)\n\(name)".write(to: dir.appendingPathComponent("name"), atomically: true, encoding: .utf8)
    }
    func windows(of app: String) -> [UInt32] { known.filter { $0.value.app.lowercased() == app.lowercased() }.keys.sorted() }

    // MARK: address and key

    static func parse(_ code: String) -> (addr: String, port: UInt16, token: UInt64)? {
        guard code.hasPrefix("anywin://pair/") else { return nil }
        let f = code.dropFirst(14).split(separator: "/")
        guard f.count >= 3, let p = UInt16(f[1]), let t = UInt64(f[2], radix: 16) else { return nil }
        return (String(f[0]), p, t)
    }
    /// Kept from last time, so that opening again is instant.
    func find(_ fresh: Bool) -> (addr: String, port: UInt16, token: UInt64)? {
        if let p = Computer.parse(spec) { return p }
        let file = dir.appendingPathComponent("server")
        func parse(_ s: String) -> (addr: String, port: UInt16, token: UInt64)? {
            let f = s.split(whereSeparator: \.isWhitespace)
            guard f.count >= 3, let p = UInt16(f[1]), let t = UInt64(f[2], radix: 16) else { return nil }
            return (String(f[0]), p, t)
        }
        if !fresh, let s = try? String(contentsOf: file, encoding: .utf8), let r = parse(s) { return r }
        let p = Process(), pipe = Pipe()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/ssh")
        p.arguments = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=8", "--", spec, """
            sh -c 'if [ "$(uname)" = Darwin ]; then f=~/.cache/anywin/info; pgrep -x anywin >/dev/null || { rm -f $f; open -g ~/Applications/AnyWin.app || open -g -a AnyWin; }; \
            else f=$XDG_RUNTIME_DIR/anywin/info; systemctl --user start anywin; fi; \
            for i in $(seq 100); do [ -s $f ] && break; sleep 0.05; done; cat $f'
            """]
        p.standardOutput = pipe
        p.standardError = FileHandle.nullDevice
        p.standardInput = FileHandle.nullDevice
        do { try p.run() } catch { log("can't run ssh: \(error)"); return nil }
        let s = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        p.waitUntilExit()
        guard let r = parse(s) else { log("can't reach \(spec) over SSH"); return nil }
        FileManager.default.createFile(atPath: file.path, contents: Data(s.utf8), attributes: [.posixPermissions: 0o600])
        return r
    }

    // MARK: apps

    /// Asks what is installed. The answer is just a number if nothing changed.
    func askApps() { var w = Writer(); w.u32(sum); link.send("a", w) }
    func gotApps(_ r: inout Reader, _ done: @escaping () -> Void) {
        let n = r.u32(), d = r.rest()
        guard !d.isEmpty else { return done() }
        DispatchQueue.global(qos: .userInitiated).async { [self] in
            let fm = FileManager.default, new = dir.appendingPathComponent("new-\(UUID().uuidString)"), tar = new.appendingPathExtension("tgz")
            defer { try? fm.removeItem(at: new); try? fm.removeItem(at: tar) }
            try? fm.createDirectory(at: new, withIntermediateDirectories: true)
            guard (try? d.write(to: tar)) != nil else { return }
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
            p.arguments = ["-xzf", tar.path, "-C", new.path]
            p.standardError = FileHandle.nullDevice
            guard (try? p.run()) != nil else { return }
            p.waitUntilExit()
            let list = readApps(new)
            guard !list.isEmpty else { return }
            let old = dir.appendingPathComponent("apps")
            try? fm.removeItem(at: old)
            try? fm.moveItem(at: new, to: old)
            try? "\(n)".write(to: dir.appendingPathComponent("sum"), atomically: true, encoding: .utf8)
            DispatchQueue.main.async { [self] in apps = list; sum = n; done() }
        }
    }
    private func readApps(_ at: URL) -> [RemoteApp] {
        let t = (try? String(contentsOf: at.appendingPathComponent("apps.tsv"), encoding: .utf8)) ?? ""
        return t.split(separator: "\n").compactMap { l in
            let f = l.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            guard f.count >= 2, !f[0].isEmpty, !f[0].contains("/") else { return nil }
            let icon = (try? Data(contentsOf: at.appendingPathComponent("icons/\(f[0]).png"))).flatMap { NSImage(data: $0) }
            return RemoteApp(id: f[0], name: f[1], words: f.count > 2 ? f[2] : "", icon: icon)
        }
    }
}
