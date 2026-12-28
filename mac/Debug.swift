// Tests from the command line: commands on stdin, with --debug.
import AppKit

enum Debug {
    static func start(_ app: App) {
        var sent: [String] = []
        let real = app.keyboard.send
        app.keyboard.send = { k, d in sent.append("\(k)\(d ? "+" : "-")"); real(k, d) }
        func say(_ s: String) { print(s); fflush(stdout) }
        Thread.detachNewThread {
            while let line = readLine() {
                let a = line.split(separator: " ").map(String.init)
                DispatchQueue.main.async {
                    switch a.first {
                    case "open": app.request("O", a[1], on: app.computers[0])
                    case "new": app.request("N", a[1], on: app.computers[0])
                    case "list":
                        for (id, w) in app.windows.sorted(by: { $0.key < $1.key }) { say("window \(id) \(w.appID) '\(w.title)' frame=\(w.frame) picture=\(w.view.size) key=\(app.focused === w) dimmed=\(w.view.dimmed)") }
                        for (id, p) in app.popups { say("popup \(id) frame=\(p.frame) picture=\(p.view.size) shown=\(p.isVisible)") }
                        for c in app.computers { say("computer \(c.name) mac=\(c.mac) up=\(c.connected) apps=\(c.apps.count) known=\(c.known.count) hidden \(c.hidden)") }; say("tap=\(app.hasTap)")
                    case "apps": app.computers[0].askApps()
                    case "show": app.show(UInt32(a[1])!)
                    case "launcher": app.showLauncher()
                    case "lshot": say(app.launcherShot(a[1]))
                    case "pshot":
                        let v = App.phoneSteps("anywin://pair/100.64.0.1/47810/1234567890abcdef", ["studio", "this Mac"])
                        let w = NSWindow(contentRect: v.frame, styleMask: [], backing: .buffered, defer: true); w.appearance = NSAppearance(named: .darkAqua); w.isReleasedWhenClosed = false; w.contentView = v
                        v.wantsLayer = true; v.layer?.backgroundColor = NSColor.darkGray.cgColor
                        v.layoutSubtreeIfNeeded()
                        if let r = v.bitmapImageRepForCachingDisplay(in: v.bounds) { v.cacheDisplay(in: v.bounds, to: r); try? r.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: a[1])); say("saved") }
                    case "quit": app.windows[UInt32(a[1])!].map { w in app.send("X", w.id) { $0.u8(1) } }
                    case "stats": say(app.statsText())
                    case "shot":
                        let id = UInt32(a[1])!
                        guard let v = app.windows[id]?.view ?? app.popups[id]?.view, let i = v.snapshot() else { say("no picture"); return }
                        try? NSBitmapImageRep(cgImage: i).representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: a[2]))
                        say("saved")
                    // key CODE FLAGS: a real key event through the app's own handling, with raw modifier flags in hex
                    case "key":
                        guard let w = app.focused else { say("no key window"); return }
                        sent.removeAll()
                        let code = UInt16(a[1])!, f = NSEvent.ModifierFlags(rawValue: UInt(a.count > 2 ? a[2] : "0", radix: 16)!)
                        func ev(_ t: NSEvent.EventType, _ f: NSEvent.ModifierFlags, _ c: UInt16) {
                            if let e = NSEvent.keyEvent(with: t, location: .zero, modifierFlags: f, timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: w.windowNumber, context: nil,
                                                        characters: "", charactersIgnoringModifiers: "", isARepeat: false, keyCode: c) { app.key(e) }
                        }
                        if !f.isEmpty { ev(.flagsChanged, f, 59) }
                        ev(.keyDown, f, code); ev(.keyUp, f, code)
                        if !f.isEmpty { ev(.flagsChanged, [], 59) }
                        say("sent \(sent.joined(separator: " "))")
                    case "click":
                        guard let v = app.windows[UInt32(a[1])!]?.view ?? app.popups[UInt32(a[1])!]?.view, let w = v.window else { return }
                        let p = v.convert(NSPoint(x: Double(a[2])!, y: Double(a[3])!), to: nil), right = a.count > 4
                        for t: NSEvent.EventType in right ? [.rightMouseDown, .rightMouseUp] : [.leftMouseDown, .leftMouseUp] {
                            if let e = NSEvent.mouseEvent(with: t, location: p, modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: w.windowNumber, context: nil, eventNumber: 0, clickCount: 1, pressure: 1) {
                                switch t { case .leftMouseDown: v.mouseDown(with: e); case .leftMouseUp: v.mouseUp(with: e)
                                case .rightMouseDown: app.click(v, NSPoint(x: Double(a[2])!, y: Double(a[3])!), 0x111, true, e)
                                default: app.click(v, NSPoint(x: Double(a[2])!, y: Double(a[3])!), 0x111, false, e) }
                            }
                        }
                    case "focus": if let w = app.windows[UInt32(a[1])!] { app.focus(w); say("focused") }
                    case "size": if let w = app.windows[UInt32(a[1])!] { w.setContentSize(NSSize(width: Double(a[2])!, height: Double(a[3])!)); say("sized") }
                    case "clip": var w = Writer(); w.d = Data(a[1].utf8); app.computers[0].link.send("t", w)
                    case "close": app.windows[UInt32(a[1])!]?.performClose(nil)
                    case "sound": say(app.computers[0].sound.text)
                    case "rec": app.computers[0].sound.record(a[1]) { say(String(format: "heard %.1f", $0)) }; app.onShown = { w in say(String(format: "shown %.1f \(w) hold=%.0f", nowMs(), app.hold)) }; say("recording")
                    case "recstop": app.computers[0].sound.stopRecording(); app.onShown = { _ in }; say("recorded")
                    case "crash": fatalError("asked to")
                    default: say("?")
                    }
                }
            }
        }
    }
}
