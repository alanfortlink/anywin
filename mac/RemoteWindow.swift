// One remote window as a normal Mac window, and its menus as small borderless ones.
import AppKit

/// Shows pictures and sends the mouse.
final class RemoteView: NSView {
    let id: UInt32
    unowned let app: App
    private let clip = CALayer(), pic = CALayer()
    private var shown: [CVPixelBuffer] = []         // keeps the surface on screen from being reused
    private(set) var size = (w: 0, h: 0, pw: 0, ph: 0)
    private(set) var latest: CGImage?
    var scale: CGFloat { window?.backingScaleFactor ?? 1 }

    init(id: UInt32, app: App) {
        self.id = id
        self.app = app
        super.init(frame: .zero)
        wantsLayer = true
        layer = CALayer()
        clip.masksToBounds = true
        for l in [clip, pic] { l.actions = ["contents": NSNull(), "bounds": NSNull(), "position": NSNull(), "opacity": NSNull()] }
        pic.contentsGravity = .resize
        layer!.addSublayer(clip)
        clip.addSublayer(pic)
        addTrackingArea(NSTrackingArea(rect: .zero, options: [.activeAlways, .inVisibleRect, .mouseMoved, .mouseEnteredAndExited, .cursorUpdate], owner: self))
    }
    required init?(coder: NSCoder) { fatalError() }
    override var isFlipped: Bool { true }
    override var acceptsFirstResponder: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }

    func show(_ p: CVPixelBuffer, _ info: Picture) {
        guard let s = CVPixelBufferGetIOSurface(p)?.takeUnretainedValue() else { return }
        if let cs = CGColorSpace(name: CGColorSpace.sRGB)?.copyPropertyList() { IOSurfaceSetValue(s, "IOSurfaceColorSpace" as CFString, cs) }
        shown.append(p)
        if shown.count > 3 { shown.removeFirst() }
        put(s, info)
    }
    func show(_ image: CGImage, _ info: Picture) { latest = image; put(image, info) }
    private func put(_ contents: Any, _ p: Picture) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        pic.contents = contents
        size = (p.w, p.h, p.pw, p.ph)
        place()
        CATransaction.commit()
    }
    private func place() {
        guard size.w > 0 else { return }
        let s = scale, w = CGFloat(size.w) / s, h = CGFloat(size.h) / s, pw = CGFloat(size.pw) / s, ph = CGFloat(size.ph) / s
        // A layer of a flipped view counts from the top; its sublayers too.
        clip.frame = CGRect(x: 0, y: 0, width: w, height: h)
        pic.frame = CGRect(x: 0, y: 0, width: pw, height: ph)
    }
    override func layout() { super.layout(); CATransaction.begin(); CATransaction.setDisableActions(true); place(); CATransaction.commit() }
    var dimmed = false { didSet { clip.opacity = dimmed ? 0.45 : 1 } }

    /// What is on screen, for --debug.
    func snapshot() -> CGImage? {
        if let latest { return latest }
        guard let p = shown.last else { return nil }
        let ci = CIImage(cvPixelBuffer: p), h = CGFloat(size.ph)
        return CIContext().createCGImage(ci, from: CGRect(x: 0, y: h - CGFloat(size.h), width: CGFloat(size.w), height: CGFloat(size.h)))
    }

    // MARK: mouse

    private func at(_ e: NSEvent) -> CGPoint { convert(e.locationInWindow, from: nil) }
    private func button(_ e: NSEvent, _ down: Bool) {
        let b = [0x110, 0x111, 0x112, 0x113, 0x114, 0x115][min(e.buttonNumber, 5)]
        app.click(self, at(e), UInt16(b), down, e)
    }
    override func mouseDown(with e: NSEvent) { button(e, true) }
    override func mouseUp(with e: NSEvent) { button(e, false) }
    override func rightMouseDown(with e: NSEvent) { button(e, true) }
    override func rightMouseUp(with e: NSEvent) { button(e, false) }
    override func otherMouseDown(with e: NSEvent) { button(e, true) }
    override func otherMouseUp(with e: NSEvent) { button(e, false) }
    override func mouseMoved(with e: NSEvent) { app.move(self, at(e)); app.cursor.set() }
    override func mouseDragged(with e: NSEvent) { app.move(self, at(e)) }
    override func rightMouseDragged(with e: NSEvent) { app.move(self, at(e)) }
    override func otherMouseDragged(with e: NSEvent) { app.move(self, at(e)) }
    override func mouseEntered(with e: NSEvent) { app.move(self, at(e)); app.cursor.set() }
    override func mouseExited(with e: NSEvent) { if NSEvent.pressedMouseButtons == 0 { app.leave(); NSCursor.arrow.set() } }
    override func cursorUpdate(with e: NSEvent) { app.cursor.set() }
    override func scrollWheel(with e: NSEvent) { app.scroll(self, at(e), e) }
    // Keys never reach the window: App takes them first.
    override func keyDown(with e: NSEvent) {}
}

final class RemoteWindow: NSWindow, NSWindowDelegate {
    let id: UInt32
    unowned let app: App
    let view: RemoteView
    var appID = ""
    var browser = false, tabs = false   // see Keys.isBrowser
    private let badge = NSTextField(labelWithString: "")
    private var resizeAt: DispatchWorkItem?
    private var lastResize = 0.0, lastSent = Data()
    private var wasVisible = true

    let dialog: Bool
    init(id: UInt32, dialog: Bool, size: NSSize, app: App) {
        self.dialog = dialog
        self.id = id
        self.app = app
        view = RemoteView(id: id, app: app)
        let screen = NSScreen.main?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1280, height: 800)
        let s = NSSize(width: min(max(size.width, 120), screen.width), height: min(max(size.height, 60), screen.height - 28))
        super.init(contentRect: NSRect(x: screen.midX - s.width / 2, y: screen.midY - s.height / 2, width: s.width, height: s.height),
                   styleMask: [.titled, .closable, .miniaturizable, .resizable], backing: .buffered, defer: false)
        // AeroSpace floats windows that can't go full screen, as it should for dialogs.
        collectionBehavior = dialog ? [.fullScreenNone] : [.fullScreenPrimary]
        isReleasedWhenClosed = false
        backgroundColor = NSColor(white: 0.07, alpha: 1)
        tabbingMode = .disallowed
        acceptsMouseMovedEvents = true
        contentView = view
        delegate = self
        badge.font = .monospacedSystemFont(ofSize: 11, weight: .medium)
        badge.textColor = .white
        badge.backgroundColor = NSColor(white: 0, alpha: 0.7)
        badge.drawsBackground = true
        badge.isHidden = true
        badge.maximumNumberOfLines = 0
        badge.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(badge)
        NSLayoutConstraint.activate([badge.trailingAnchor.constraint(equalTo: view.trailingAnchor, constant: -8), badge.topAnchor.constraint(equalTo: view.topAnchor, constant: 8)])
    }

    func note(_ s: String) { badge.stringValue = s; badge.isHidden = s.isEmpty }

    /// Tells the server our size, scale, and where the screen's edges are (for menus).
    func report(force: Bool = false) {
        let c = contentRect(forFrameRect: frame), scr = (screen ?? NSScreen.main)?.visibleFrame ?? c
        var w = Writer()
        w.u16(UInt16(clamping: Int(c.width))); w.u16(UInt16(clamping: Int(c.height)))
        w.u16(UInt16(backingScaleFactor * 120))
        w.i32(Int(scr.minX - c.minX)); w.i32(Int(c.maxY - scr.maxY)); w.i32(Int(scr.width)); w.i32(Int(scr.height))
        if !force, w.d == lastSent { return }
        lastSent = w.d
        app.send("R", id) { $0.d.append(w.d) }
    }
    private func reportSoon() {
        guard resizeAt == nil else { return }
        let wait = max(0, 50 - (nowMs() - lastResize))
        let i = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.resizeAt = nil
            self.lastResize = nowMs()
            self.report()
            self.checkVisible()
        }
        resizeAt = i
        DispatchQueue.main.asyncAfter(deadline: .now() + wait / 1000, execute: i)
    }

    /// AeroSpace hides workspaces by pushing windows into a corner, which still counts as visible to macOS.
    func checkVisible(force: Bool = false) {
        var seen = occlusionState.contains(.visible) && !isMiniaturized
        if seen { seen = NSScreen.screens.contains { let r = $0.frame.intersection(frame); return r.width > 24 && r.height > 24 } }
        if App.background { seen = true }
        guard force || seen != wasVisible else { return }
        wasVisible = seen
        app.send("v", id) { $0.u8(seen ? 1 : 0) }
    }

    func windowDidResize(_ n: Notification) { reportSoon() }
    func windowDidMove(_ n: Notification) { reportSoon() }
    func windowDidChangeBackingProperties(_ n: Notification) { view.needsLayout = true; reportSoon() }
    func windowDidChangeOcclusionState(_ n: Notification) { checkVisible() }
    func windowDidBecomeKey(_ n: Notification) { app.focus(self) }
    func windowDidResignKey(_ n: Notification) { app.unfocus(self) }
    func windowShouldClose(_ w: NSWindow) -> Bool { app.detach(self); return false }
    override func performKeyEquivalent(with e: NSEvent) -> Bool { true }
}

final class RemotePopup: NSPanel {
    let id: UInt32
    let view: RemoteView
    init(id: UInt32, app: App) {
        self.id = id
        view = RemoteView(id: id, app: app)
        super.init(contentRect: .zero, styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
        isReleasedWhenClosed = false
        isOpaque = false
        backgroundColor = .clear
        hasShadow = true
        animationBehavior = .none
        acceptsMouseMovedEvents = true
        contentView = view
    }
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
    override func isAccessibilityElement() -> Bool { false }
}
