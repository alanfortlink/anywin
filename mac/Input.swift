// A viewer's mouse, keyboard and clipboard, put to work on this Mac. Used on the server's queue only.
// Keys arrive as Linux key codes: Alt is Command and Super is Option, as in macwin.
import AppKit
import zlib

final class Input {
    private let source = CGEventSource(stateID: .hidSystemState)
    private static let mac: [UInt32: UInt16] = Dictionary(Keys.linux.map { ($1, $0) }, uniquingKeysWith: { a, b in min(a, b) })
    private static let modifiers: [UInt32: (code: UInt16, flag: CGEventFlags)] = [
        Keys.ctrlL: (59, .maskControl), Keys.ctrlR: (62, .maskControl), Keys.altL: (55, .maskCommand), Keys.altR: (54, .maskCommand),
        Keys.shiftL: (56, .maskShift), Keys.shiftR: (60, .maskShift), Keys.superL: (58, .maskAlternate), Keys.superR: (61, .maskAlternate),
    ]
    private var held = Set<UInt32>(), down: [UInt32: UInt16] = [:]
    private var buttons = Set<Int>(), at = CGPoint.zero
    private var click = (n: 0, button: -1, at: 0.0, p: CGPoint.zero)
    private var repeating: DispatchSourceTimer?
    private var rest = CGPoint.zero                 // scrolling of less than a point
    var pressed: Bool { !buttons.isEmpty }
    private var ok: Bool { AXIsProcessTrusted() }
    private var flags: CGEventFlags { held.reduce(into: CGEventFlags()) { $0.formUnion(Input.modifiers[$1]!.flag) } }

    private let lock = NSLock()
    private var numbers = [Int: UInt32]()
    /// The viewer's number for its latest click or key that has been done. From any thread.
    func number(_ who: Int) -> UInt32 { lock.withLock { numbers[who] ?? 0 } }
    private func done() { let s = Server.shared; if s.active >= 0 { let n = s.viewers[s.active].input, w = s.active; lock.withLock { numbers[w] = n } } }

    private func wait(_ s: Share, _ ready: () -> Bool) -> Bool {
        if ready() { return true }
        s.raise()
        let end = nowMs() + 600
        while nowMs() < end { usleep(20_000); if ready() { return true } }
        return false
    }

    // MARK: mouse

    private func mouse(_ type: CGEventType, _ p: CGPoint, _ b: Int, _ clicks: Int = 0) {
        let e = CGEvent(mouseEventSource: source, mouseType: type, mouseCursorPosition: p, mouseButton: CGMouseButton(rawValue: UInt32(max(b, 0))) ?? .left)
        if clicks > 0 { e?.setIntegerValueField(.mouseEventClickState, value: Int64(clicks)) }
        e?.flags = flags
        e?.post(tap: .cghidEventTap)
        at = p
    }
    func move(_ s: Share, _ p: CGPoint) {
        let p = s.point(p)
        guard ok, s.rect.width > 2 else { return }
        if let b = buttons.min() { mouse(b == 0 ? .leftMouseDragged : b == 1 ? .rightMouseDragged : .otherMouseDragged, p, b) }
        else if s.onTop(p) { mouse(.mouseMoved, p, 0) }
    }
    func button(_ s: Share, _ p: CGPoint, _ b: Int, _ isDown: Bool) {
        let p = s.point(p)
        guard ok, b >= 0, b < 8, s.rect.width > 2 else { return }
        defer { done() }
        if isDown {
            guard wait(s, { s.onTop(p) }) else { return }          // never click into another app
            let again = click.button == b && nowMs() - click.at < NSEvent.doubleClickInterval * 1000 && hypot(p.x - click.p.x, p.y - click.p.y) < 6
            click = (again ? click.n + 1 : 1, b, nowMs(), p)
            buttons.insert(b)
            mouse(b == 0 ? .leftMouseDown : b == 1 ? .rightMouseDown : .otherMouseDown, p, b, click.n)
        } else if buttons.remove(b) != nil { mouse(b == 0 ? .leftMouseUp : b == 1 ? .rightMouseUp : .otherMouseUp, p, b, max(click.n, 1)) }
    }
    func scroll(_ s: Share, _ p: CGPoint, _ d: CGPoint, _ ax: Int, _ ay: Int, _ smooth: Bool) {
        let p = s.point(p)
        guard ok, s.onTop(p) else { return }
        defer { done() }
        if hypot(p.x - at.x, p.y - at.y) > 1 { mouse(.mouseMoved, p, 0) }
        rest.x += smooth ? d.x : CGFloat(ax) / 120 * 40
        rest.y += smooth ? d.y : CGFloat(ay) / 120 * 40
        let x = rest.x.rounded(.towardZero), y = rest.y.rounded(.towardZero)
        rest.x -= x; rest.y -= y
        guard x != 0 || y != 0 else { return }
        let e = CGEvent(scrollWheelEvent2Source: source, units: .pixel, wheelCount: 2, wheel1: Int32(-y), wheel2: Int32(-x), wheel3: 0)
        e?.location = p
        e?.flags = flags
        e?.post(tap: .cghidEventTap)
    }

    // MARK: keyboard

    private func post(_ code: UInt16, _ isDown: Bool, _ f: CGEventFlags, repeated: Bool = false) {
        let e = CGEvent(keyboardEventSource: source, virtualKey: code, keyDown: isDown)
        if repeated { e?.setIntegerValueField(.keyboardEventAutorepeat, value: 1) }
        // Arrows and function keys say so in their flags; keep what the event began with.
        e?.flags = f.union(e?.flags.intersection([.maskNumericPad, .maskSecondaryFn]) ?? [])
        e?.post(tap: .cghidEventTap)
    }
    func key(_ code: UInt32, _ isDown: Bool, _ s: Share?) {
        guard ok else { return }
        defer { done() }
        if let m = Input.modifiers[code] {
            if isDown == held.contains(code) { return }
            if isDown { guard let s, wait(s, { s.isFront }) else { return }; held.insert(code) } else { held.remove(code) }
            post(m.code, isDown, flags)
            return
        }
        if !isDown {
            repeating?.cancel(); repeating = nil
            if let c = down.removeValue(forKey: code) { post(c, false, flags) }
            return
        }
        guard down[code] == nil, let s, wait(s, { s.isFront }) else { return }          // never type into another app
        if code == Keys.insert, !held.isDisjoint(with: [Keys.shiftL, Keys.shiftR]) {    // Shift+Insert is how a viewer pastes
            for k in held { post(Input.modifiers[k]!.code, false, []) }
            shortcut(9)
            held.removeAll()
            return
        }
        guard let c = Input.mac[code] else { return }
        down[code] = c
        post(c, true, flags)
        if held.contains(where: { $0 == Keys.altL || $0 == Keys.altR }), c == 12 || c == 13 { return }      // one window or app at a time
        let t = DispatchSource.makeTimerSource(queue: Server.shared.q)
        t.schedule(deadline: .now() + NSEvent.keyRepeatDelay, repeating: max(NSEvent.keyRepeatInterval, 0.015))
        t.setEventHandler { [weak self] in if let self, down[code] != nil { post(c, true, flags, repeated: true) } }
        t.resume()
        repeating?.cancel()
        repeating = t
    }
    /// Command and a key, for whatever is in front.
    func shortcut(_ code: UInt16) { post(55, true, .maskCommand); post(code, true, .maskCommand); post(code, false, .maskCommand); post(55, false, []) }

    func releaseAll() {
        repeating?.cancel(); repeating = nil
        for c in down.values { post(c, false, []) }
        down.removeAll()
        for k in held { post(Input.modifiers[k]!.code, false, []) }
        held.removeAll()
        for b in buttons { mouse(b == 0 ? .leftMouseUp : b == 1 ? .rightMouseUp : .otherMouseUp, at, b, 1) }
        buttons.removeAll()
    }

    // MARK: cursor

    private var shown = 0
    func forgetCursor() { shown = 0 }
    func tick() {
        let s = Server.shared
        guard s.active >= 0, !s.shares.isEmpty else { return }
        DispatchQueue.main.async { [self] in
            guard let c = NSCursor.currentSystem, let i = c.image.cgImage(forProposedRect: nil, context: nil, hints: [.ctm: AffineTransform(scale: 2)]) else { return }
            let w = i.width, h = i.height, size = c.image.size, hot = c.hotSpot
            guard w > 0, h > 0, w <= 512, h <= 512, size.width > 0 else { return }
            var px = [UInt8](repeating: 0, count: w * h * 4)
            let info = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
            CGContext(data: &px, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: info)?.draw(i, in: CGRect(x: 0, y: 0, width: w, height: h))
            var hash = Hasher()
            hash.combine(px); hash.combine(hot.x); hash.combine(hot.y)
            let n = hash.finalize()
            s.q.async { [self] in
                guard n != shown, let z = deflated(px) else { return }
                shown = n
                var m = Writer()
                m.u8(2)
                for v in [CGFloat(w), CGFloat(h), hot.x, hot.y, CGFloat(w) / size.width * 120] { m.u16(UInt16(clamping: Int(v))) }
                m.d.append(z)
                s.send(s.active, "C", m)
            }
        }
    }

    // MARK: clipboard

    private var seen = NSPasteboard.general.changeCount
    func pasteboard(_ s: String) {
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(s, forType: .string)
        seen = pb.changeCount
    }
    func copied() -> String? {
        let pb = NSPasteboard.general
        guard pb.changeCount != seen else { return nil }
        seen = pb.changeCount
        if pb.types?.contains(NSPasteboard.PasteboardType("org.nspasteboard.ConcealedType")) == true { return nil }
        guard let s = pb.string(forType: .string), !s.isEmpty, s.utf8.count < 4 << 20 else { return nil }
        return s
    }
}

func deflated(_ d: [UInt8]) -> Data? {
    var n = compressBound(uLong(d.count)), out = Data(count: Int(n))
    guard out.withUnsafeMutableBytes({ compress2($0.bindMemory(to: Bytef.self).baseAddress!, &n, d, uLong(d.count), 1) }) == Z_OK else { return nil }
    return out.prefix(Int(n))
}
