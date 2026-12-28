import AppKit
import zlib

func log(_ s: String) { FileHandle.standardError.write(Data("anywin: \(s)\n".utf8)) }

func inflate(_ d: Data, _ size: Int) -> Data? {
    var out = Data(count: size), n = uLongf(size)
    let r = out.withUnsafeMutableBytes { o in d.withUnsafeBytes { i in
        uncompress(o.bindMemory(to: Bytef.self).baseAddress!, &n, i.bindMemory(to: Bytef.self).baseAddress!, uLong(d.count)) } }
    return r == Z_OK && Int(n) == size ? out : nil
}
func image(_ bgra: Data, _ w: Int, _ h: Int) -> CGImage? {
    guard let p = CGDataProvider(data: bgra as CFData) else { return nil }
    return CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: w * 4, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                   bitmapInfo: [.byteOrder32Little, CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue)],
                   provider: p, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
}

final class App: NSObject, NSApplicationDelegate, NSMenuDelegate {
    let keyboard = Keyboard()
    private(set) var computers: [Computer] = []
    private var nextIndex: UInt32 = 1
    var windows: [UInt32: RemoteWindow] = [:], popups: [UInt32: RemotePopup] = [:]
    private lazy var launcher = Launcher(app: self)
    static let cache = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".cache/anywin")
    static let support = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0].appendingPathComponent("AnyWin")
    var cursor = NSCursor.arrow
    private(set) var focused: RemoteWindow?
    private var expecting = 0.0                 // an app was just opened: its window may take the focus
    private var status: NSStatusItem!
    let menu = NSMenu()                         // behind the menu bar icon and the launcher's gear
    private var tap: CFMachPort?
    private var activity: NSObjectProtocol?
    /// Tests must not disturb whoever is using this Mac: no focus, no tiling, behind everything.
    static let background = CommandLine.arguments.contains("--background")
    private static func argument(_ n: String) -> String? { let a = CommandLine.arguments; return a.firstIndex(of: n).flatMap { $0 + 1 < a.count ? a[$0 + 1] : nil } }
    /// Tells servers that it is the same viewer again.
    static let device: UInt64 = {
        if background { return UInt64.random(in: 1 ... .max) }
        if let s = UserDefaults.standard.string(forKey: "device"), let d = UInt64(s, radix: 16) { return d }
        let d = UInt64.random(in: 1 ... .max)
        UserDefaults.standard.set(String(d, radix: 16), forKey: "device")
        return d
    }()

    // MARK: start

    func applicationWillFinishLaunching(_ n: Notification) {
        NSApp.setActivationPolicy(App.background ? .accessory : .regular)
        // No shortcuts in our menus: they belong to the app on the server.
        let main = NSMenu(), item = NSMenuItem(), sub = NSMenu()
        sub.delegate = self
        item.submenu = sub
        main.addItem(item)
        NSApp.mainMenu = main
        appMenu = sub
    }
    private var appMenu: NSMenu!

    func applicationDidFinishLaunching(_ n: Notification) {
        activity = ProcessInfo.processInfo.beginActivity(options: [.userInitiatedAllowingIdleSystemSleep, .latencyCritical], reason: "streaming windows")
        status = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        status.button?.image = NSImage(systemSymbolName: "macwindow.on.rectangle", accessibilityDescription: "AnyWin")
        menu.delegate = self
        status.menu = menu
        setUpKeyboard()
        for s in savedComputers() { connect(s) }
        if !App.background || CommandLine.arguments.contains("--serve") { Server.shared.start() }
        Timer.scheduledTimer(withTimeInterval: 0.4, repeats: true) { [weak self] _ in self?.everySoOften() }
        NSWorkspace.shared.notificationCenter.addObserver(forName: NSWorkspace.didWakeNotification, object: nil, queue: .main) { [weak self] _ in
            self?.windows.values.forEach { $0.report(force: true) }
        }
        if CommandLine.arguments.contains("--debug") { Debug.start(self) }
        // Not when it was started in the background, such as by another computer that wants this one's windows.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) { [self] in if NSApp.isActive, !App.background { launcher.show() } }
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ a: NSApplication) -> Bool { false }
    func applicationWillTerminate(_ n: Notification) {       // apps on the servers keep running
        for c in computers { c.link.stop() }
        Server.shared.stop()
        usleep(20000)
    }
    /// Opened again, from Raycast, Spotlight or the Dock: that is how you get to the apps.
    func applicationShouldHandleReopen(_ a: NSApplication, hasVisibleWindows v: Bool) -> Bool { launcher.show(); return false }

    /// Opens an app ("O"), or a new window of it ("N").
    func request(_ type: Character, _ id: String, on c: Computer) {
        expecting = nowMs()
        if !c.connected {
            c.wanted.append((type, id))
            if c.takenOver { c.takenOver = false; c.link.start() }
            return
        }
        var w = Writer()
        w.d.append(Data(id.utf8))
        c.link.send(type, w)
    }
    func show(_ id: UInt32) { expecting = nowMs(); sendID("A", id) }

    // MARK: computers

    private func savedComputers() -> [String] {
        if let s = App.argument("--server") { return s.split(separator: " ").map(String.init) }
        let d = UserDefaults.standard
        if d.object(forKey: "servers") == nil, let old = UserDefaults(suiteName: "local.linwin")?.stringArray(forKey: "servers") { d.set(old, forKey: "servers") }       // the app's id before 1.6
        var all = d.stringArray(forKey: "servers") ?? []
        if let h = d.string(forKey: "host") {           // from before there could be several, and from build-mac.sh
            if !all.contains(h) { all.append(h) }
            d.set(all, forKey: "servers")
            d.removeObject(forKey: "host")
        }
        return all
    }
    private func connect(_ spec: String) {
        let c = Computer(index: nextIndex, spec: spec)
        nextIndex += 1
        computers.append(c)
        c.link.device = App.device
        c.link.onSound = { [sound = c.sound] r in sound.got(&r) }
        c.link.onUp = { [weak self, weak c] in c?.sound.reset(); DispatchQueue.main.async { if let c { self?.didConnect(c) } } }
        c.link.onDown = { [weak self, weak c] in DispatchQueue.main.async { if let c { self?.didDisconnect(c) } } }
        c.link.onTakenOver = { [weak self, weak c] in DispatchQueue.main.async { if let c { c.takenOver = true; self?.didDisconnect(c) } } }
        c.link.onMessage = { [weak self, weak c] t, b in DispatchQueue.main.async { if let c { self?.message(c, t, b) } } }
        c.link.onPicture = { [weak self, weak c] p in guard let c else { return }; var p = p; p.win = c.wide(p.win); self?.arrived(p, c) }
        c.link.start()
    }
    private func save() { if App.argument("--server") == nil { UserDefaults.standard.set(computers.map(\.spec), forKey: "servers") } }
    @objc func addComputer() {
        let a = NSAlert(), f = NSTextField(frame: NSRect(x: 0, y: 0, width: 300, height: 24))
        a.messageText = "Add a Computer"
        a.informativeText = "Install AnyWin on it first. Then paste its code here: a Linux computer shows it when you run anywin-pair, and a Mac under Connect a Phone, Copy Code. If you use SSH, its SSH name works too."
        f.placeholderString = "Code or SSH name"
        a.accessoryView = f
        a.addButton(withTitle: "Add")
        a.addButton(withTitle: "Cancel")
        a.window.initialFirstResponder = f
        NSApp.activate(ignoringOtherApps: true)
        guard a.runModal() == .alertFirstButtonReturn else { return }
        let s = f.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        // A code can be for several computers, and one of them can be this one.
        let mine = (try? String(contentsOf: App.cache.appendingPathComponent("info"), encoding: .utf8))?.split(separator: " ").first.map(String.init)
        var all = [s]
        if s.hasPrefix("anywin://pair/") {
            let f = s.dropFirst(14).split(separator: "/").map(String.init)
            all = stride(from: 0, to: f.count - 2, by: 3).map { "anywin://pair/" + f[$0..<$0 + 3].joined(separator: "/") }.filter { Computer.parse($0).map { $0.addr != mine } ?? false }
        }
        for s in all where !s.isEmpty && !s.hasPrefix("-") && !computers.contains(where: { $0.spec == s }) { connect(s) }
        save()
        launcher.show()              // its apps come up there
    }
    private static let phoneApp = "https://github.com/alanfortlink/anywin/releases/latest/download/AnyWin.apk"
    private static func qr(_ text: String, _ title: String, _ about: String) -> NSView {
        let f = CIFilter(name: "CIQRCodeGenerator", parameters: ["inputMessage": Data(text.utf8), "inputCorrectionLevel": "M"])!
        let rep = NSCIImageRep(ciImage: f.outputImage!.transformed(by: CGAffineTransform(scaleX: 8, y: 8)))
        let i = NSImage(size: rep.size), v = NSImageView(image: i), edge = NSView(), t = NSTextField(labelWithString: title), n = NSTextField(wrappingLabelWithString: about)
        i.addRepresentation(rep)
        v.imageScaling = .scaleProportionallyUpOrDown
        edge.wantsLayer = true                  // readers need white around it
        edge.layer?.backgroundColor = .white
        edge.layer?.cornerRadius = 8
        v.translatesAutoresizingMaskIntoConstraints = false
        edge.addSubview(v)
        v.setAccessibilityLabel(title)
        t.font = .boldSystemFont(ofSize: 13)
        n.font = .systemFont(ofSize: 11)
        n.textColor = .secondaryLabelColor
        n.isSelectable = false
        n.preferredMaxLayoutWidth = 230         // or its height is that of one line
        let s = NSStackView(views: [t, edge, n])
        s.orientation = .vertical
        s.alignment = .leading
        NSLayoutConstraint.activate([edge.widthAnchor.constraint(equalToConstant: 230), edge.heightAnchor.constraint(equalToConstant: 230), v.widthAnchor.constraint(equalToConstant: 202), v.heightAnchor.constraint(equalToConstant: 202),
                                     v.centerXAnchor.constraint(equalTo: edge.centerXAnchor), v.centerYAnchor.constraint(equalTo: edge.centerYAnchor), n.widthAnchor.constraint(equalToConstant: 230)])
        return s
    }
    /// What to scan: the app, then the code. Side by side, since a new phone needs both.
    static func phoneSteps(_ code: String, _ names: [String]) -> NSView {
        let s = NSStackView(views: [qr(phoneApp, "1. Get the App", "Scan with the phone's camera to download AnyWin for Android. The phone needs Tailscale too."),
                                    qr(code, "2. Connect", "Scan in AnyWin on the phone. It connects \(ListFormatter.localizedString(byJoining: names)).")])
        s.spacing = 24
        s.alignment = .top
        // An alert places the view by its frame, so the frame has to be the real size.
        let v = NSView()
        s.translatesAutoresizingMaskIntoConstraints = false
        v.addSubview(s)
        NSLayoutConstraint.activate([s.leadingAnchor.constraint(equalTo: v.leadingAnchor), s.topAnchor.constraint(equalTo: v.topAnchor)])
        s.layoutSubtreeIfNeeded()
        v.frame.size = s.fittingSize
        return v
    }
    @objc private func removeComputer(_ i: NSMenuItem) {
        guard let c = i.representedObject as? Computer else { return }
        c.link.stop()
        for id in Set(windows.keys).union(popups.keys) where id >> 24 == c.index { close(id) }
        computers.removeAll { $0 === c }
        save()
        launcher.reload()
    }
    func computer(_ id: UInt32) -> Computer? { computers.first { $0.index == id >> 24 } }

    /// A message about one window, to the computer it is on.
    func send(_ t: Character, _ id: UInt32, _ more: (inout Writer) -> Void = { _ in }) {
        var w = Writer()
        w.u32(id & 0xffffff)
        more(&w)
        computer(id)?.link.send(t, w)
    }
    func sendID(_ t: Character, _ id: UInt32) { send(t, id) }

    // MARK: link

    private func didConnect(_ c: Computer) {
        log("connected to \(c.name)")
        c.connected = true
        c.seen.removeAll(); c.hidden.removeAll(); c.known.removeAll()
        if focused.map({ $0.id >> 24 == c.index }) ?? false { keyboard.forget() }
        for (id, p) in popups where id >> 24 == c.index { p.close(); popups[id] = nil }
        c.pasteCount = -1
        for (t, id) in c.wanted { request(t, id, on: c) }
        c.wanted.removeAll()
        if launcher.isVisible { c.askApps() }
        refreshIcon()
    }
    private func didDisconnect(_ c: Computer) {
        log("lost \(c.name)")
        c.connected = false
        if focused.map({ $0.id >> 24 == c.index }) ?? false { keyboard.forget() }
        for w in windows.values where w.id >> 24 == c.index { w.view.dimmed = true; w.note(c.takenOver ? " In use in another AnyWin " : " Reconnecting… ") }
        refreshIcon()
    }
    private func refreshIcon() { status.button?.appearsDisabled = !computers.contains { $0.connected }; launcher.reload() }

    private func message(_ c: Computer, _ t: UInt8, _ b: [UInt8]) {
        var r = Reader(b)
        switch Character(UnicodeScalar(t)) {
        case "I": let os = r.str(); c.isNamed(os, r.str()); launcher.reload()
        case "A": c.gotApps(&r) { [weak self] in self?.launcher.reload() }
        case "E": launcher.say(String(decoding: r.rest(), as: UTF8.self))
        case "W":
            let id = c.wide(r.u32())
            _ = r.u32()
            let flags = r.u8(), w = r.u16(), h = r.u16()
            _ = r.u16(); _ = r.u16()
            let cls = r.str(), title = r.str(), app = r.str()
            c.seen.insert(id)
            let name = title.isEmpty ? cls : title
            if flags & 1 == 0 { c.known[id] = RemoteInfo(app: app.isEmpty ? cls : app, title: name, away: flags & 4 != 0); launcher.reload() }
            if flags & 2 != 0 { c.hidden[id] = name; close(id); return }
            c.hidden[id] = nil
            // Cmd is Ctrl in a browser on Linux; on a Mac it is Cmd already.
            func dress(_ win: RemoteWindow) { win.title = name; win.appID = app.isEmpty ? cls : app; win.browser = !c.mac && Keys.isBrowser(cls); win.tabs = Keys.hasTabs(cls) }
            if let win = windows[id] {
                dress(win)
                if win.view.dimmed { resume(win) }
                return
            }
            let win = RemoteWindow(id: id, dialog: flags & 1 != 0, size: NSSize(width: w, height: h), app: self)
            dress(win)
            windows[id] = win
            if App.background { win.orderBack(nil); if focused == nil { focus(win) } }
            else if NSApp.isActive || nowMs() - expecting < 20000 { win.makeKeyAndOrderFront(nil); NSApp.activate(ignoringOtherApps: true) } else { win.orderFrontRegardless() }
            resume(win)
        case "P":
            let id = c.wide(r.u32()), parent = c.wide(r.u32()), x = r.i32(), y = r.i32(), w = r.u16(), h = r.u16()
            c.seen.insert(id)
            guard let pw = windows[parent] else { return }
            let p = popups[id] ?? { let p = RemotePopup(id: id, app: self); popups[id] = p; return p }()
            let area = pw.contentRect(forFrameRect: pw.frame)
            p.setFrame(NSRect(x: area.minX + CGFloat(x), y: area.maxY - CGFloat(y) - CGFloat(h), width: CGFloat(max(w, 1)), height: CGFloat(max(h, 1))), display: false)
            if p.view.size.w > 0, p.parent == nil { pw.addChildWindow(p, ordered: .above) }
            else if p.parent == nil { waitingPopups[id] = pw }
        case "D":
            let id = c.wide(r.u32())
            c.hidden[id] = nil
            if c.known.removeValue(forKey: id) != nil { launcher.reload() }
            close(id)
        case "S":
            for id in windows.keys where id >> 24 == c.index && !c.seen.contains(id) { close(id) }
            launcher.reload()
        case "F":
            if let w = windows[c.wide(r.u32())], App.background || NSApp.isActive || nowMs() - expecting < 20000 {
                if App.background { focus(w); return }
                if w.isMiniaturized { w.deminiaturize(nil) }
                w.makeKeyAndOrderFront(nil)
                NSApp.activate(ignoringOtherApps: true)
            }
        case "M": if let w = windows[c.wide(r.u32())], let e = NSApp.currentEvent, e.type == .leftMouseDragged || e.type == .leftMouseDown { w.performDrag(with: e) }
        case "C": setCursor(&r)
        case "T":
            if App.background { log("clipboard from the server: \(String(decoding: r.rest(), as: UTF8.self))"); return }
            let pb = NSPasteboard.general
            pb.clearContents()
            pb.setString(String(decoding: r.rest(), as: UTF8.self), forType: .string)
            c.pasteCount = pb.changeCount
        default: break
        }
    }
    private var waitingPopups: [UInt32: RemoteWindow] = [:]

    private func resume(_ w: RemoteWindow) {
        w.view.dimmed = false
        w.note("")
        w.report(force: true)
        w.checkVisible(force: true)
        if w.isKeyWindow { focus(w) }
    }
    private func close(_ id: UInt32) {
        waitingPopups[id] = nil
        if let p = popups.removeValue(forKey: id) { p.parent?.removeChildWindow(p); p.close() }
        if let w = windows.removeValue(forKey: id) {
            for p in w.childWindows ?? [] { w.removeChildWindow(p); p.close() }
            if focused === w { focused = nil; keyboard.forget() }
            w.close()
        }
        pictures.async { [self] in
            held.removeAll { $0.p.win == id }
            decodeLock.withLock { decoders[id] = nil }
        }
    }

    /// The red button and Cmd+W: the app stays running on the server, and opening it again brings the window back.
    func detach(_ w: RemoteWindow) {
        let c = computer(w.id), up = c?.connected ?? false
        if w.dialog, up { sendID("X", w.id); return }        // the app is waiting for it, so really close it
        if up { sendID("H", w.id); c?.hidden[w.id] = w.title }
        close(w.id)
    }

    // MARK: pictures

    private var decoders: [UInt32: Decoder] = [:]
    private let decodeLock = NSLock()
    private var asked: [UInt32: Double] = [:]
    private(set) var frames = 0, bytes = 0

    // While sound plays, pictures wait for it, so lips match. Not just after a key, click or scroll: then speed matters more.
    private let pictures = DispatchQueue(label: "pictures", qos: .userInteractive)
    /// Apps show a picture later than they play its sound, and a picture takes longer to get here: 0 to 120 ms, by app.
    private static let lead = 80.0
    private var held: [(due: Double, p: Picture)] = []
    private var actedAt = 0.0
    private(set) var hold = 0.0
    private func arrived(_ p: Picture, _ c: Computer) {            // on the link's thread
        pictures.async { [self] in
            let now = nowMs(), d = now - actedAt < 2000 ? 0 : c.sound.delay - App.lead
            hold = d < 25 ? 0 : min(d, 500)
            held.append((now + hold, p))
            if held.count == 1 || hold == 0 { release() }
        }
    }
    private func release() {
        let now = nowMs(), hurry = now - actedAt < 2000
        while let f = held.first, hurry || f.due <= now { held.removeFirst(); picture(f.p) }
        if let f = held.first { pictures.asyncAfter(deadline: .now() + .microseconds(Int((f.due - now) * 1000) + 100)) { [weak self] in self?.release() } }
    }
    private func acted() { let now = nowMs(); pictures.async { [self] in actedAt = now; release() } }

    private func picture(_ p: Picture) {
        if p.type == 1 {
            guard let d = inflate(p.body, p.pw * p.ph * 4), let i = image(d, p.pw, p.ph) else { return }
            DispatchQueue.main.async { [self] in
                guard let w = popups[p.win] else { return }
                w.view.show(i, p)
                w.invalidateShadow()
                if let parent = waitingPopups.removeValue(forKey: p.win) { parent.addChildWindow(w, ordered: .above) }
                presented(p)
            }
            return
        }
        let d = decodeLock.withLock { () -> Decoder in
            if let d = decoders[p.win] { return d }
            let d = Decoder(out: { [weak self] b, p in DispatchQueue.main.async { self?.windows[p.win]?.view.show(b, p); self?.presented(p) } },
                            failed: { [weak self] in self?.askWhole(p.win) })
            decoders[p.win] = d
            return d
        }
        d.decode(p)
    }
    private func askWhole(_ id: UInt32) {
        let now = nowMs()
        let ok = decodeLock.withLock { () -> Bool in if now - (asked[id] ?? 0) < 800 { return false }; asked[id] = now; return true }
        if ok { DispatchQueue.main.async { [self] in sendID("K", id) } }
    }

    // MARK: delay

    private var inputs: [(n: UInt32, at: Double)] = []
    private var inputNo: UInt32 = 0
    private(set) var delays: [Double] = []
    private func nextInput() -> UInt32 {
        acted()
        inputNo &+= 1
        inputs.append((inputNo, nowMs()))
        if inputs.count > 200 { inputs.removeFirst(100) }
        return inputNo
    }
    var onShown: (UInt32) -> Void = { _ in }        // for tests
    private func presented(_ p: Picture) {
        onShown(p.win)
        frames += 1
        if let i = inputs.lastIndex(where: { $0.n <= p.input }) {
            if inputs[i].n == p.input { delays.append(nowMs() - inputs[i].at); if delays.count > 60 { delays.removeFirst() } }
            inputs.removeFirst(i + 1)
        }
    }
    private var showStats = false
    private var last = (at: 0.0, frames: 0, bytes: 0)
    func statsText() -> String {
        let c = focused.flatMap { computer($0.id) }, s = c?.link.stats ?? LinkStats(), now = nowMs(), dt = max(now - last.at, 1) / 1000
        let fps = Double(frames - last.frames) / dt, mbit = Double(s.bytes - last.bytes) * 8e-6 / dt
        last = (now, frames, s.bytes)
        let d = delays.sorted(), mid = d.isEmpty ? "–" : String(format: "%.0f ms", d[d.count / 2])
        let v = focused?.view.size
        return String(format: " %d×%d  %.0f fps  %.1f Mbit/s \n network %.0f ms  queue %.0f ms \n key to picture %@ \n lost %d  repaired %d  resent %d \n %@ ",
                      v?.w ?? 0, v?.h ?? 0, fps, mbit, s.rtt, s.queue, mid, s.lost, s.repaired, s.resent, c?.sound.text ?? "")
    }

    // MARK: focus and keyboard

    func focus(_ w: RemoteWindow) {
        focused = w
        shareClipboard()
        keyboard.forget()
        sendID("f", w.id)
    }
    func unfocus(_ w: RemoteWindow) {
        guard focused === w else { return }
        focused = nil
        keyboard.cancelAlt()
        keyboard.forget()
        computer(w.id).map { c in var m = Writer(); m.u32(0); c.link.send("f", m) }
    }

    /// The computer that has the keyboard.
    private var near: Computer? { focused.flatMap { computer($0.id) } }
    private func setUpKeyboard() {
        keyboard.send = { [weak self] k, down in
            guard let self else { return }
            var w = Writer()
            w.u32(down && !Keys.isModifier(k) ? self.nextInput() : self.inputNo); w.u32(k); w.u8(down ? 1 : 0)
            self.near?.link.send("k", w)
        }
        keyboard.browser = { [weak self] in self?.focused?.browser ?? false }
        keyboard.tabs = { [weak self] in self?.focused?.tabs ?? false }
        keyboard.sendCaps = { [weak self] on in var w = Writer(); w.u8(on ? 1 : 0); self?.near?.link.send("L", w) }
        keyboard.paste = { [weak self] in self?.shareClipboard() }
        keyboard.closeApp = { [weak self] in 
            guard let self, let v = self.focused else { return }
            self.send("X", v.id) { $0.u8(1) }           // the whole app, not just this window
        }
        keyboard.closeWindow = { [weak self] in if let w = self?.focused { self?.detach(w) } }
        keyboard.toggleStats = { [weak self] in guard let self else { return }; self.showStats.toggle(); self.focused?.note(self.showStats ? self.statsText() : "") }
        keyboard.lockChanged = { [weak self] in
            guard let self else { return }
            if self.keyboard.locked { self.makeTap(ask: true) }
            self.windows.values.forEach { $0.note(self.keyboard.locked ? " 🔒 " : "") }
        }
        NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .keyUp, .flagsChanged]) { [weak self] e in
            guard let self, let w = self.focused, w.isKeyWindow else { return e }
            self.key(e)
            return nil
        }
        makeTap(ask: false)
    }
    func key(_ e: NSEvent) {
        if e.type == .flagsChanged { keyboard.flags(e) } else { keyboard.key(e, isDown: e.type == .keyDown, repeated: e.type == .keyDown && e.isARepeat) }
    }

    /// macOS takes some Ctrl shortcuts for itself (Ctrl+arrows), and all of them when locked are the server's.
    /// Getting ahead of that needs the Accessibility permission.
    func makeTap(ask: Bool) {
        guard tap == nil, !App.background else { return }
        guard AXIsProcessTrustedWithOptions([kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: ask] as CFDictionary) else { return }
        let mask: CGEventMask = 1 << CGEventType.keyDown.rawValue | 1 << CGEventType.keyUp.rawValue | 1 << CGEventType.flagsChanged.rawValue
        tap = CGEvent.tapCreate(tap: .cgSessionEventTap, place: .headInsertEventTap, options: .defaultTap, eventsOfInterest: mask, callback: { _, type, event, me in
            let app = Unmanaged<App>.fromOpaque(me!).takeUnretainedValue()
            if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput { if let t = app.tap { CGEvent.tapEnable(tap: t, enable: true) }; return Unmanaged.passUnretained(event) }
            guard NSApp.isActive, let w = app.focused, w.isKeyWindow, let e = NSEvent(cgEvent: event) else { return Unmanaged.passUnretained(event) }
            let f = e.modifierFlags
            let ours = app.keyboard.locked || (type == .keyDown && f.contains(.control) && !f.contains(.option))
            guard ours else { return Unmanaged.passUnretained(event) }
            app.key(e)
            return nil
        }, userInfo: Unmanaged.passUnretained(self).toOpaque())
        if let tap { CFRunLoopAddSource(CFRunLoopGetMain(), CFMachPortCreateRunLoopSource(nil, tap, 0), .commonModes) }
    }
    var hasTap: Bool { tap != nil }

    // MARK: mouse

    private var moving: (RemoteView, CGPoint)?, movedAt = 0.0
    func move(_ v: RemoteView, _ p: CGPoint) {        // at most 125 a second
        let first = moving == nil
        moving = (v, p)
        let wait = movedAt + 8 - nowMs()
        if wait <= 0 { flushMove() } else if first { DispatchQueue.main.asyncAfter(deadline: .now() + wait / 1000) { [weak self] in self?.flushMove() } }
    }
    private func flushMove() {
        guard let (v, p) = moving else { return }
        moving = nil
        movedAt = nowMs()
        over = v.id
        send("p", v.id) { $0.f32(p.x); $0.f32(p.y) }
    }
    private var over: UInt32 = 0
    func leave() { moving = nil; computer(over)?.link.send("l") }
    func click(_ v: RemoteView, _ p: CGPoint, _ b: UInt16, _ down: Bool, _ e: NSEvent) {
        moving = nil
        keyboard.sync(e)
        let n = down ? nextInput() : inputNo
        send("b", v.id) { $0.f32(p.x); $0.f32(p.y); $0.u16(b); $0.u8(down ? 1 : 0); $0.u32(n) }
    }
    private var stopAt: DispatchWorkItem?
    func scroll(_ v: RemoteView, _ p: CGPoint, _ e: NSEvent) {
        moving = nil
        if !e.modifierFlags.isDisjoint(with: [.control, .command]) { keyboard.sync(e) }
        stopAt?.cancel()
        var dx = -e.scrollingDeltaX, dy = -e.scrollingDeltaY, ax = 0, ay = 0
        var flags: UInt8 = e.isDirectionInvertedFromDevice ? 4 : 0
        if e.hasPreciseScrollingDeltas {
            flags |= 1
            // macOS coasts for us. Say "stop" only when that ends, or the app would coast as well.
            if e.momentumPhase == .ended || e.momentumPhase == .cancelled { flags |= 2 }
            if e.phase == .ended || e.phase == .cancelled {
                let i = DispatchWorkItem { [weak self] in self?.sendScroll(v, p, 0, 0, 0, 0, 3) }
                stopAt = i
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.06, execute: i)
            }
        } else {
            func notch(_ d: CGFloat) -> Int { d == 0 ? 0 : Int(d.sign == .minus ? -1 : 1) * max(1, min(4, Int(abs(d).rounded()))) }
            let nx = notch(dx), ny = notch(dy)
            ax = nx * 120; ay = ny * 120
            dx = CGFloat(nx) * 15; dy = CGFloat(ny) * 15
        }
        if dx != 0 || dy != 0 || flags & 2 != 0 { sendScroll(v, p, dx, dy, ax, ay, flags) }
    }
    private func sendScroll(_ v: RemoteView, _ p: CGPoint, _ dx: CGFloat, _ dy: CGFloat, _ ax: Int, _ ay: Int, _ flags: UInt8) {
        let n = nextInput()
        send("s", v.id) {
            $0.f32(p.x); $0.f32(p.y); $0.f32(dx); $0.f32(dy)
            $0.u16(UInt16(bitPattern: Int16(ax))); $0.u16(UInt16(bitPattern: Int16(ay))); $0.u8(flags); $0.u32(n)
        }
    }

    private func setCursor(_ r: inout Reader) {
        let kind = r.u8()
        if kind == 0 { cursor = App.blank }
        else if kind == 1 { cursor = App.named(r.str()) }
        else {
            let w = r.u16(), h = r.u16(), hx = r.u16(), hy = r.u16(), s = CGFloat(r.u16()) / 120
            guard s > 0, w > 0, h > 0, w <= 512, h <= 512, let d = inflate(r.rest(), w * h * 4), let i = image(d, w, h) else { return }
            cursor = NSCursor(image: NSImage(cgImage: i, size: NSSize(width: CGFloat(w) / s, height: CGFloat(h) / s)), hotSpot: NSPoint(x: hx, y: hy))
        }
        let under = NSWindow.windowNumber(at: NSEvent.mouseLocation, belowWindowWithWindowNumber: 0)
        if NSApp.window(withWindowNumber: under)?.contentView is RemoteView { cursor.set() }
    }
    private static let blank = NSCursor(image: NSImage(size: NSSize(width: 1, height: 1), flipped: false) { _ in true }, hotSpot: .zero)
    private static func named(_ n: String) -> NSCursor {
        switch n {
        case "pointer": .pointingHand
        case "text": .iBeam
        case "vertical-text": .iBeamCursorForVerticalLayout
        case "crosshair", "cell": .crosshair
        case "grab", "all-scroll", "move": .openHand
        case "grabbing": .closedHand
        case "not-allowed", "no-drop": .operationNotAllowed
        case "copy": .dragCopy
        case "alias": .dragLink
        case "context-menu": .contextualMenu
        case "e-resize", "w-resize", "ew-resize", "col-resize": .resizeLeftRight
        case "n-resize", "s-resize", "ns-resize", "row-resize": .resizeUpDown
        case "none": blank
        default: .arrow
        }
    }

    // MARK: clipboard

    private func shareClipboard() {
        let pb = NSPasteboard.general
        guard !App.background, let c = near, c.connected, pb.changeCount != c.pasteCount else { return }
        c.pasteCount = pb.changeCount
        // Password managers mark what should not be passed on.
        if pb.types?.contains(NSPasteboard.PasteboardType("org.nspasteboard.ConcealedType")) == true { return }
        guard let s = pb.string(forType: .string), !s.isEmpty, s.utf8.count < 4 << 20 else { return }
        var w = Writer()
        w.d = Data(s.utf8)
        c.link.send("t", w)
    }

    private func everySoOften() {
        if focused != nil { shareClipboard() }
        if showStats { focused?.note(statsText()) }
        if tap == nil, AXIsProcessTrusted() { makeTap(ask: false) }
        windows.values.forEach { $0.checkVisible() }
    }

    // MARK: menus

    func menuNeedsUpdate(_ m: NSMenu) {
        m.removeAllItems()
        func add(_ t: String, _ a: Selector?, _ o: Any? = nil) { let i = NSMenuItem(title: t, action: a, keyEquivalent: ""); i.target = self; i.representedObject = o; m.addItem(i) }
        add("Apps and Windows…", #selector(showLauncher))
        m.addItem(.separator())
        for c in computers {
            add(c.connected ? "\(c.name): connected (\(Int(c.link.stats.rtt)) ms)" : c.takenOver ? "\(c.name): in use in another AnyWin" : "\(c.name): connecting…", nil)
            let sub = NSMenu(), i = m.items.last!
            if c.takenOver { let u = NSMenuItem(title: "Use Here", action: #selector(useHere), keyEquivalent: ""); u.target = self; u.representedObject = c; sub.addItem(u) }
            let x = NSMenuItem(title: "Remove from This Mac", action: #selector(removeComputer), keyEquivalent: "")
            x.target = self; x.representedObject = c
            sub.addItem(x)
            i.submenu = sub
        }
        add(Setup.add.rawValue, #selector(addComputer))
        add(Setup.phone.rawValue, #selector(pairDevice))
        m.addItem(.separator())
        for (id, w) in windows.sorted(by: { $0.key < $1.key }) { add(w.title, #selector(pick), id) }
        if !windows.isEmpty { m.addItem(.separator()) }
        let out = Server.shared.open
        if !out.isEmpty { add("In use on another device: \(out.joined(separator: ", "))", nil) }
        if !App.canShare { add(Setup.share.rawValue, #selector(allowServing)) }
        if tap == nil { add("Let Ctrl+Arrows Reach Other Computers…", #selector(askTap)) }
        add("Quit AnyWin (Apps Keep Running)", #selector(quit))
    }
    func setUp(_ s: Setup) { switch s { case .phone: pairDevice(); case .add: addComputer(); case .share: allowServing() } }
    static var canShare: Bool { CGPreflightScreenCaptureAccess() && AXIsProcessTrusted() }
    @objc func showLauncher() { launcher.show() }
    func launcherShot(_ path: String) -> String { launcher.shot(path) }        // for tests
    @objc private func pick(_ i: NSMenuItem) { if let id = i.representedObject as? UInt32 { show(id) } }
    /// macOS asks for both, one after the other.
    @objc private func allowServing() {
        if !CGPreflightScreenCaptureAccess() { CGRequestScreenCaptureAccess() }
        makeTap(ask: true)
    }
    /// A phone scans this, or another AnyWin gets it pasted. One code is good for all computers, this one included.
    /// Whoever has it can use them, from inside the tailnet.
    static func pairingCode(_ all: [(addr: String, port: UInt16, token: UInt64)]) -> String {
        "anywin://pair/" + all.map { "\($0.addr)/\($0.port)/\(String($0.token, radix: 16))" }.joined(separator: "/")
    }
    @objc private func pairDevice() {
        let list = computers
        DispatchQueue.global().async {
            var all: [(addr: String, port: UInt16, token: UInt64)] = [], names: [String] = []
            for c in list { if let s = c.find(true) { all.append(s); names.append(c.name) } }       // the key may be new
            if let f = try? String(contentsOf: App.cache.appendingPathComponent("info"), encoding: .utf8).split(whereSeparator: \.isWhitespace), f.count == 3,
               let p = UInt16(f[1]), let t = UInt64(f[2], radix: 16) { all.append((String(f[0]), p, t)); names.append("this Mac") }
            DispatchQueue.main.async {
                let a = NSAlert()
                NSApp.activate(ignoringOtherApps: true)
                guard !all.isEmpty else { a.messageText = "Can't Reach Any Computer"; a.informativeText = "Is Tailscale on?"; a.runModal(); return }
                let code = App.pairingCode(all)
                a.messageText = "Connect a Phone"
                a.informativeText = "Anyone with the second code and access to your tailnet can use these computers, so don't share it."
                a.accessoryView = App.phoneSteps(code, names)
                a.addButton(withTitle: "Done")
                a.addButton(withTitle: "Copy Code")
                if a.runModal() == .alertSecondButtonReturn { NSPasteboard.general.clearContents(); NSPasteboard.general.setString(code, forType: .string) }
            }
        }
    }
    @objc private func askTap() { makeTap(ask: true) }
    @objc private func useHere(_ i: NSMenuItem) { if let c = i.representedObject as? Computer { c.takenOver = false; c.link.start() } }
    @objc private func quit() { NSApp.terminate(nil) }
}

extension Keys {
    static func isModifier(_ k: UInt32) -> Bool { [ctrlL, ctrlR, altL, altR, shiftL, shiftR, superL, superR].contains(k) }
}
