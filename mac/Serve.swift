// This Mac as a server: shows its windows to viewers elsewhere, the way anywin-server does on Linux. Viewers can't tell
// the difference. The windows are the Mac's own, so one that is in use elsewhere takes the viewer's size here, and gets
// its own back afterwards. Capture and input come from macwin.
import AppKit
import CoreAudio
import ScreenCaptureKit
import VideoToolbox
import zlib

typealias Device = UInt64
let screenID: CGWindowID = 1, screenApp = "anywin-screen"        // "Entire Screen", as on Linux

final class Server {
    static let shared = Server()
    static let port: Int32 = Int32(ProcessInfo.processInfo.environment["ANYWIN_PORT"] ?? "") ?? 47810
    let net = DispatchQueue(label: "serve.net", qos: .userInteractive)      // everything in net.c but frames and sound
    let q = DispatchQueue(label: "serve", qos: .userInteractive)            // everything below
    private var reading: DispatchSourceRead?, ticking: DispatchSourceTimer?, looking: DispatchSourceTimer?

    struct Viewer { var up = false, device: Device = 0, input: UInt32 = 0, focus: CGWindowID = 0, at = 0.0 }
    var viewers = [Viewer](repeating: Viewer(), count: Int(VIEWERS))
    var active = -1
    struct Info: Equatable { var pid: pid_t, app: String, cls: String, title: String, w: Int, h: Int, dialog: Bool }
    var known: [CGWindowID: Info] = [:]
    var shares: [CGWindowID: Share] = [:]
    var owners: [CGWindowID: Device] = [:]      // who has each window that is open elsewhere, also while they are away
    private var pending: [(who: Int, device: Device, app: String, at: Double)] = []
    private var pidApps: [pid_t: String] = [:]  // for copies of an app that something else started
    let input = Input()
    private let sound = SharedSound()
    let apps = AppList()

    // MARK: network

    func start() {
        net.async { [self] in
            var addr = [CChar](repeating: 0, count: 64), key: UInt64 = 0
            if let forced = ProcessInfo.processInfo.environment["ANYWIN_ADDRESS"] { strlcpy(&addr, forced, 64) }
            else if !net_tailscale_address(&addr, 64) { net.asyncAfter(deadline: .now() + 10) { [self] in start() }; return }
            guard net_key(&key) else { log("can't keep a key"); return }
            let fd = withUnsafePointer(to: &Server.handler) { net_start(addr, Server.port, key, $0) }
            guard fd >= 0 else { net.asyncAfter(deadline: .now() + 10) { [self] in start() }; return }
            let r = DispatchSource.makeReadSource(fileDescriptor: fd, queue: net)
            r.setEventHandler { net_readable() }
            r.resume()
            reading = r
            // A viewer reads this over SSH: that login is what lets it in.
            let dir = App.cache, tmp = dir.appendingPathComponent("info.new")
            try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
            let text = "\(String(cString: addr)) \(Server.port) \(String(format: "%016llx", key))\n"
            if FileManager.default.createFile(atPath: tmp.path, contents: Data(text.utf8), attributes: [.posixPermissions: 0o600]) { rename(tmp.path, dir.appendingPathComponent("info").path) }
            log("serving on \(String(cString: addr)):\(Server.port)")
        }
    }
    private static var handler = net_handler(
        connected: { who in let d = net_device(who); let s = Server.shared; s.keepTime(); s.q.async { s.connected(Int(who), d) } },
        disconnected: { who in let s = Server.shared; s.keepTime(); s.q.async { s.gone(Int(who)) } },
        message: { who, type, p, n in
            let b = n > 0 ? Array(UnsafeBufferPointer(start: p, count: n)) : [], s = Server.shared
            s.q.async { s.message(Int(who), Character(UnicodeScalar(type)), b) }
        })
    /// Nothing runs here while nobody is connected.
    private func keepTime() {
        let busy = (0..<VIEWERS).contains { net_up(Int32($0)) }
        if busy, ticking == nil {
            let t = DispatchSource.makeTimerSource(flags: .strict, queue: net)
            t.schedule(deadline: .now(), repeating: .milliseconds(5), leeway: .milliseconds(1))
            t.setEventHandler { net_tick() }
            t.resume()
            ticking = t
        } else if !busy { ticking?.cancel(); ticking = nil }
    }

    func send(_ who: Int, _ type: Character, _ w: Writer) {
        guard who >= 0, viewers[who].up else { return }
        net.async {
            var b = Buf()
            w.d.withUnsafeBytes { if let p = $0.baseAddress { buf_add(&b, p, $0.count) } }
            net_send(Int32(who), type.asciiValue!, &b)
            free(b.p)
        }
    }
    private func sendID(_ who: Int, _ type: Character, _ id: CGWindowID) { var w = Writer(); w.u32(id); send(who, type, w) }
    private func say(_ who: Int, _ text: String) { var w = Writer(); w.d = Data(text.utf8); send(who, "E", w); log(text) }

    // MARK: viewers

    private func viewer(of id: CGWindowID) -> Int { owners[id].flatMap { d in viewers.firstIndex { $0.up && $0.device == d } } ?? -1 }

    private func connected(_ who: Int, _ device: Device) {
        log("viewer connected (\(who))")
        viewers[who] = Viewer(up: true, device: device)
        var w = Writer()
        w.str("mac"); w.str(Host.current().localizedName ?? "Mac")
        send(who, "I", w)
        if active < 0 { setActive(who) }
        look()
        for id in known.keys.sorted() { tell(id) }
        for s in shares.values where viewer(of: s.id) == who { s.covered = false; s.start(who) }
        send(who, "S", Writer())
        input.forgetCursor()
        if looking == nil {
            var n = 0
            let t = DispatchSource.makeTimerSource(queue: q)
            t.schedule(deadline: .now(), repeating: .milliseconds(60))
            t.setEventHandler { [self] in
                n += 1
                for s in shares.values { s.tick() }
                input.tick()
                let busy = !pending.isEmpty || viewers.contains { nowMs() - $0.at < 6000 }
                if n % (busy ? 3 : 16) == 0 { look() }
                if n % 6 == 0 { copied() }
            }
            t.resume()
            looking = t
        }
    }
    private func gone(_ who: Int) {
        log("viewer gone (\(who))")
        let device = viewers[who].device
        viewers[who] = Viewer()
        for s in shares.values where owners[s.id] == device { s.pause() }
        if who == active {
            let next = shares.keys.map { viewer(of: $0) }.first { $0 >= 0 } ?? viewers.firstIndex { $0.up } ?? -1
            setActive(next)
        }
        for id in known.keys { tell(id) }
        // Perhaps only a moment without network. If not, the Mac gets its windows back as they were.
        q.asyncAfter(deadline: .now() + 30) { [self] in
            guard !viewers.contains(where: { $0.up && $0.device == device }) else { return }
            for s in shares.values where owners[s.id] == device { s.restore() }
        }
        if !viewers.contains(where: { $0.up }) { looking?.cancel(); looking = nil }
        hearSound()
    }
    func setActive(_ who: Int) {
        guard active != who else { return }
        input.releaseAll()
        active = who
        input.forgetCursor()
        hearSound()
    }
    /// The Mac plays its own sound, but for that of windows that are open elsewhere.
    private func hearSound() {
        let mine = shares.values.filter { $0.running && viewer(of: $0.id) == active }
        let all = mine.contains { $0.id == screenID }
        sound.play(active >= 0 && !mine.isEmpty ? (all ? [0] : Set(mine.map(\.pid))) : [], to: Int32(active))
    }

    // MARK: windows

    private func tell(_ id: CGWindowID) {
        guard let i = known[id] else { return }
        for who in viewers.indices where viewers[who].up {
            let on = viewer(of: id), here = on == who
            var w = Writer()
            w.u32(id); w.u32(0)
            w.u8((i.dialog ? 1 : 0) | (here ? 0 : 2) | (!here && on >= 0 ? 4 : 0))
            w.u16(UInt16(clamping: i.w)); w.u16(UInt16(clamping: i.h)); w.u16(0); w.u16(0)
            w.str(i.cls); w.str(i.title); w.str(i.app)
            send(who, "W", w)
        }
    }

    private var first = true
    private var mainCache: [CGWindowID: (ok: Bool, dialog: Bool)] = [:], tries: [CGWindowID: Int] = [:]
    /// An app's ordinary window or dialog, as opposed to a menu or tooltip. nil if that can't be told yet.
    private func kind(_ w: MacWindow) -> (ok: Bool, dialog: Bool)? {
        if let c = mainCache[w.id] { return c }
        guard AXIsProcessTrusted() else { return (true, false) }
        guard let e = axWindow(pid: w.pid, id: w.id) else {
            tries[w.id, default: 0] += 1
            if tries[w.id]! > 12 { mainCache[w.id] = (false, false) }
            return nil
        }
        let role = axValue(e, kAXSubroleAttribute) as? String
        let c = (ok: role == kAXStandardWindowSubrole || role == kAXDialogSubrole, dialog: role == kAXDialogSubrole || axValue(e, kAXModalAttribute) as? Bool == true)
        mainCache[w.id] = c
        return c
    }

    private func look() {
        let all = macWindows(), regular = Dictionary(NSWorkspace.shared.runningApplications.filter { $0.activationPolicy != .prohibited }.map { ($0.processIdentifier, $0) }, uniquingKeysWith: { a, _ in a })
        var now: [CGWindowID: Info] = [:]
        for w in all where w.layer == 0 && w.frame.width > 100 && w.frame.height > 80 && w.pid != getpid() {
            guard let a = regular[w.pid], let k = kind(w), k.ok else { continue }
            let bundle = a.bundleIdentifier ?? w.owner
            now[w.id] = Info(pid: w.pid, app: pidApps[w.pid] ?? bundle, cls: bundle, title: w.title.isEmpty ? w.owner : w.title, w: Int(w.frame.width), h: Int(w.frame.height), dialog: k.dialog)
        }
        if CGPreflightScreenCaptureAccess() {
            let b = CGDisplayBounds(CGMainDisplayID())
            now[screenID] = Info(pid: 0, app: screenApp, cls: screenApp, title: "Entire Screen", w: Int(b.width), h: Int(b.height), dialog: false)
        }
        let before = known
        known = now
        for (id, i) in before where now[id] == nil {
            // Hidden apps and minimized windows are off the screen, but not gone.
            if shares[id] != nil, kill(i.pid, 0) == 0, exists(id) { known[id] = i; continue }
            shares.removeValue(forKey: id)?.stop(restore: false)
            owners[id] = nil; mainCache[id] = nil
            for k in viewers.indices where viewers[k].focus == id { viewers[k].focus = 0 }
            for k in viewers.indices { sendID(k, "D", id) }
        }
        let new = first ? [] : now.keys.filter { before[$0] == nil && $0 != screenID }.sorted()
        for (id, i) in now where before[id] != i && !new.contains(id) { tell(id) }
        for id in new { arrived(id, now[id]!, all) }
        first = false
        // Something that was running already may only have come forward.
        let front = NSWorkspace.shared.frontmostApplication?.processIdentifier
        for (n, p) in pending.enumerated().reversed() {
            if nowMs() - p.at > 20000 { pending.remove(at: n); continue }
            guard nowMs() - p.at > 1500, let front, let id = all.first(where: { $0.pid == front && now[$0.id] != nil })?.id, viewer(of: id) < 0 else { continue }
            let known = regular[front]?.bundleIdentifier == p.app || !apps.isPlain(p.app)       // or it is a launcher, which opens something else
            if known { pidApps[front] = p.app; self.known[id]!.app = p.app; pending.remove(at: n); attach(id, p.who) }
        }
    }
    /// Does a new window belong to what somebody elsewhere just did?
    private func arrived(_ id: CGWindowID, _ i: Info, _ all: [MacWindow]) {
        let now = nowMs()
        if let n = pending.firstIndex(where: { $0.app == i.app || (!apps.isPlain($0.app) && now - $0.at > 300) }) {
            let p = pending.remove(at: n)
            if i.app != p.app, before(i.pid, p.at) { pidApps[i.pid] = p.app; known[id]!.app = p.app }
            if viewers[p.who].up, viewers[p.who].device == p.device { attach(id, p.who); return }
        }
        let recent = active >= 0 && now - viewers[active].at < 5000
        if recent, let s = shares.values.first(where: { $0.pid == i.pid && viewer(of: $0.id) == active }) {
            // A dialog on top of a window is already part of its picture.
            let f = all.first { $0.id == id }?.frame ?? .zero, over = f.intersection(s.rect)
            if !(i.dialog && !over.isNull && over.width * over.height > 0.7 * f.width * f.height) { attach(id, active); return }
        } else if recent, now - viewers[active].at < 3000, NSWorkspace.shared.frontmostApplication?.processIdentifier == i.pid, shares.values.contains(where: { viewer(of: $0.id) == active }) {
            attach(id, active)          // a link clicked there opened another app
            return
        }
        tell(id)
    }
    private func before(_ pid: pid_t, _ at: Double) -> Bool { (NSRunningApplication(processIdentifier: pid)?.launchDate?.timeIntervalSinceNow ?? -1e6) * -1000 < nowMs() - at + 500 }
    private func exists(_ id: CGWindowID) -> Bool {
        (CGWindowListCopyWindowInfo([.optionIncludingWindow], id) as? [[String: Any]])?.isEmpty == false
    }

    private func attach(_ id: CGWindowID, _ who: Int) {
        guard let i = known[id] else { return }
        if screenIsLocked() { say(who, "The Mac is locked. Unlock it and try again."); return }
        guard CGPreflightScreenCaptureAccess() else {
            CGRequestScreenCaptureAccess()
            say(who, "On the Mac, allow AnyWin under Privacy & Security > Screen & System Audio Recording, then open it again.")
            return
        }
        if !AXIsProcessTrusted() {
            _ = AXIsProcessTrustedWithOptions([kAXTrustedCheckOptionPrompt.takeUnretainedValue(): true] as CFDictionary)
            say(who, "You can look but not touch: on the Mac, allow AnyWin under Privacy & Security > Accessibility.")
        }
        if owners[id] != viewers[who].device { for k in viewers.indices where viewers[k].focus == id { viewers[k].focus = 0 } }
        owners[id] = viewers[who].device
        let s = shares[id] ?? Share(id: id, pid: i.pid, server: self)
        shares[id] = s
        s.start(who)
        tell(id)
        sendID(who, "F", id)
        hearSound()
    }
    private func detach(_ id: CGWindowID) {
        owners[id] = nil
        for k in viewers.indices where viewers[k].focus == id { viewers[k].focus = 0 }
        shares.removeValue(forKey: id)?.stop(restore: true)
        tell(id)
        hearSound()
    }
    func failed(_ id: CGWindowID, _ why: String) { say(viewer(of: id), why); detach(id) }

    /// Windows in use on another device stay there, unless there are no others.
    private func open(_ app: String, _ who: Int) {
        let all = known.filter { $0.value.app == app && !$0.value.dialog }.keys.sorted()
        let away = all.filter { let v = viewer(of: $0); return v >= 0 && v != who }, free = all.filter { !away.contains($0) }
        let these = free.isEmpty ? away : free
        if these.isEmpty { launch(app, who); return }
        for id in these { if viewer(of: id) == who { sendID(who, "F", id) } else { attach(id, who) } }
    }
    private func launch(_ app: String, _ who: Int) {
        guard let url = apps.url(app) else { say(who, "The Mac has no app called \(app)."); return }
        pending.append((who, viewers[who].device, app, nowMs()))
        let c = NSWorkspace.OpenConfiguration()
        c.activates = true
        NSWorkspace.shared.openApplication(at: url, configuration: c) { [self] _, e in if let e { q.async { [self] in say(who, "The Mac couldn't open it: \(e.localizedDescription)") } } }
    }
    private func another(_ app: String, _ who: Int) {
        guard let pid = known.first(where: { $0.value.app == app })?.value.pid, let a = NSRunningApplication(processIdentifier: pid) else { launch(app, who); return }
        pending.append((who, viewers[who].device, app, nowMs()))
        a.activate()
        q.asyncAfter(deadline: .now() + 0.4) { [input] in if NSWorkspace.shared.frontmostApplication?.processIdentifier == pid { input.shortcut(45) } }      // Cmd+N
    }

    // MARK: messages

    private func message(_ who: Int, _ type: Character, _ b: [UInt8]) {
        guard viewers[who].up else { return }
        var r = Reader(b)
        func text() -> String { String(decoding: b, as: UTF8.self) }
        func used() { viewers[who].at = nowMs(); setActive(who) }
        switch type {
        case "O": used(); open(text(), who); return
        case "N": used(); another(text(), who); return
        case "t": input.pasteboard(text()); return
        case "a":
            let have = r.u32(), device = viewers[who].device
            apps.pack { [self] d, sum in q.async { [self] in
                guard viewers[who].up, viewers[who].device == device else { return }
                var w = Writer()
                w.u32(sum)
                if sum != have { w.d.append(d) }
                send(who, "A", w)
            } }
            return
        case "k":
            viewers[who].input = r.u32()
            let code = r.u32(), down = r.u8() == 1
            if down { used() } else if who != active { return }
            input.key(code, down, shares[viewers[who].focus])
            return
        case "u": if who == active { input.releaseAll() }; return
        case "V", "L", "l": return                  // these pictures suit every viewer; Caps Lock goes by key
        default: break
        }
        let id = r.u32()
        if type == "f", id == 0 { viewers[who].focus = 0; if who == active { input.releaseAll() }; return }
        if type == "A" { used(); attach(id, who); return }
        if type == "X" { used(); close(id, r.u8() == 1); return }
        guard let s = shares[id], viewer(of: id) == who else { return }
        switch type {
        case "f": used(); viewers[who].focus = id; input.releaseAll(); s.raise()
        case "H": detach(id)
        case "K": s.refresh()
        case "v": s.covered = r.u8() == 0; if !s.covered { s.refresh() }
        case "R":
            let w = r.u16(), h = r.u16(), k = CGFloat(r.u16()) / 120
            if w > 0, h > 0, w <= 8192, h <= 8192, k >= 0.5, k <= 4 { s.resize(CGSize(width: w, height: h), k) }
        case "p": let p = r.point(); if who == active || !input.pressed { input.move(s, p) }
        case "b":
            let p = r.point(), n = r.u16(), down = r.u8() == 1
            viewers[who].input = r.u32()
            if down { used() }
            if who == active { input.button(s, p, n - 0x110, down) }
        case "s":
            let p = r.point(), d = r.point(), ax = Int16(truncatingIfNeeded: r.u16()), ay = Int16(truncatingIfNeeded: r.u16()), flags = r.u8()
            viewers[who].input = r.u32()
            used()
            input.scroll(s, p, d, Int(ax), Int(ay), flags & 1 == 1)
        default: break
        }
    }
    private func close(_ id: CGWindowID, _ whole: Bool) {
        guard let i = known[id] else { return }
        if id == screenID { detach(id); return }
        if whole { NSRunningApplication(processIdentifier: i.pid)?.terminate(); return }        // it may ask about unsaved work
        guard let w = axWindow(pid: i.pid, id: id), let b = axValue(w, kAXCloseButtonAttribute) else { return }
        AXUIElementPerformAction(b as! AXUIElement, kAXPressAction as CFString)
    }

    /// What is copied here while a window is in use elsewhere goes there.
    private func copied() {
        guard active >= 0, viewers[active].focus != 0, let s = input.copied() else { return }
        var w = Writer()
        w.d = Data(s.utf8)
        send(active, "T", w)
    }

    /// Before quitting: windows get their own size back.
    func stop() { q.sync { for s in shares.values { s.stop(restore: true) }; sound.play([], to: -1); input.releaseAll() } }
    /// Titles of what is open elsewhere, for the menu.
    var open: [String] { q.sync { shares.keys.filter { viewer(of: $0) >= 0 }.compactMap { known[$0]?.title }.sorted() } }
}

extension Reader {
    mutating func point() -> CGPoint {
        func f() -> CGFloat { let v = Float(bitPattern: u32()); return v.isFinite ? CGFloat(v) : 0 }
        let x = f()
        return CGPoint(x: x, y: f())
    }
}
