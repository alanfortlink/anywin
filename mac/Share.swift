// One of this Mac's windows, or its whole screen, on its way to a viewer: capture and encoding.
import AppKit
import ScreenCaptureKit
import VideoToolbox

final class Share: NSObject, SCStreamOutput, SCStreamDelegate {
    let id: CGWindowID, pid: pid_t
    private unowned let server: Server
    private var q: DispatchQueue { server.q }

    // On the server's queue.
    private(set) var rect = CGRect.zero             // what is captured, in screen points
    private(set) var running = false
    private var who = -1
    private var display: CGDirectDisplayID = 0
    private var ax: AXUIElement?
    private var original: CGRect?, wasTiled = false, moved = false
    private var size = CGSize.zero, scale: CGFloat = 1      // the window over there
    private var stream: SCStream?, others: [CGWindowID] = [], refreshing = false, stale = false, asked = false
    private var ticks = 0, changedAt = 0.0
    private var otherMain: [CGWindowID: Bool] = [:], unknown: [CGWindowID: Int] = [:]
    private(set) var parked = false
    private var awake: NSObjectProtocol?

    // On the capture queue.
    private let cap = DispatchQueue(label: "serve.capture", qos: .userInteractive)
    private var to: Int32 = -1, out = (w: 0, h: 0, vw: 0, vh: 0)
    private var encoder: VTCompressionSession?, encSize = (0, 0), rate = 0, errors = 0
    private var last: CVPixelBuffer?, lastAt = 0.0, frame: UInt32 = 0
    private var encoding = false, dirty = false, key = false, refine = 0, hidden = false, held = false
    private var refiner: DispatchSourceTimer?

    init(id: CGWindowID, pid: pid_t, server: Server) {
        self.id = id
        self.pid = pid
        self.server = server
        frame = UInt32(truncatingIfNeeded: Int(nowMs()))        // a window that comes back never reuses a number
    }
    var whole: Bool { id == screenID }

    // MARK: life

    func start(_ who: Int) {
        self.who = who
        cap.async { [self] in to = Int32(who); key = true; dirty = true; held = false }
        if running { return }
        running = true
        awake = ProcessInfo.processInfo.beginActivity(options: [.userInitiated, .idleDisplaySleepDisabled], reason: "a window is in use on another device")
        if whole { display = CGMainDisplayID(); rect = CGDisplayBounds(display) }
        else {
            ax = axWindow(pid: pid, id: id)
            if original == nil { original = macWindows().first { $0.id == id }?.frame }
            float()
            aero("focus", "--window-id", "\(id)")
            // One that has just opened may be tiled a moment later.
            for t in [0.5, 1.5, 3] { q.asyncAfter(deadline: .now() + t) { [weak self] in if let self, self.running, self.float(), self.size.width > 0 { self.fit() } } }
            raise()
        }
        let r = DispatchSource.makeTimerSource(queue: cap)
        r.schedule(deadline: .now(), repeating: .milliseconds(20))
        r.setEventHandler { [weak self] in self?.again() }
        r.resume()
        refiner = r
        if size.width > 0, !whole { fit() }
        tick()
    }
    /// The viewer is away. The window keeps its place there, so there is nothing to put back yet.
    func pause() {
        guard running else { return }
        running = false
        stream?.stopCapture { _ in }
        stream = nil
        refreshing = false
        if let awake { ProcessInfo.processInfo.endActivity(awake) }
        awake = nil
        cap.async { [self] in
            refiner?.cancel()
            if let encoder { VTCompressionSessionInvalidate(encoder) }
            encoder = nil; last = nil; to = -1; encoding = false
        }
    }
    func restore() {
        if let ax, let original, moved, !wasTiled { setFrame(ax, original) }
        if wasTiled { aero("layout", "--window-id", "\(id)", "tiling") }
        wasTiled = false; moved = false; original = nil
    }
    func stop(restore put: Bool) { pause(); if put { restore() } }

    var covered = false { didSet { let c = covered; cap.async { self.hidden = c } } }
    func refresh() { cap.async { self.key = true; self.encode() } }

    /// Takes the window out of AeroSpace's tiling while it is elsewhere. True if it was tiled.
    @discardableResult
    private func float() -> Bool {
        guard aeroPath != nil, !whole else { return false }
        let line = aero("list-windows", "--all", "--format", "%{window-id} %{window-layout}").split(separator: "\n").first { $0.hasPrefix("\(id) ") }
        guard let line, !line.hasSuffix(" floating") else { return false }
        wasTiled = true
        aero("layout", "--window-id", "\(id)", "floating")
        return true
    }
    func raise() {
        guard !whole, AXIsProcessTrusted() else { return }
        if parked { aero("focus", "--window-id", "\(id)") }
        if ax == nil { ax = axWindow(pid: pid, id: id) }
        AXUIElementSetAttributeValue(AXUIElementCreateApplication(pid), kAXFrontmostAttribute as CFString, kCFBooleanTrue)
        guard let ax else { return }
        AXUIElementSetAttributeValue(ax, kAXMainAttribute as CFString, kCFBooleanTrue)
        AXUIElementPerformAction(ax, kAXRaiseAction as CFString)
    }

    // MARK: size

    func resize(_ s: CGSize, _ k: CGFloat) {
        guard s != size || k != scale else { return }
        let other = s != size
        size = s; scale = k; stale = true
        if other, !whole { fit() } else { tick() }
    }
    /// Gives the window the viewer's size, or its proportions where this screen is smaller.
    private func fit() {
        guard let ax, running else { return }
        guard let cur = macWindows().first(where: { $0.id == id })?.frame else { return }
        let u = usableArea(displayFor(cur)), w = size.width, h = size.height
        func apply(_ s: CGSize) {
            setFrame(ax, CGRect(origin: CGPoint(x: max(u.minX, min(cur.minX, u.maxX - s.width)), y: max(u.minY, min(cur.minY, u.maxY - s.height))), size: s))
        }
        let k = min(1, u.width / w, u.height / h), want = CGSize(width: (w * k).rounded(), height: (h * k).rounded())
        apply(want)
        moved = true
        // Apps with a least size: grow the other side to keep the proportions.
        var got = want
        if let v = axValue(ax, kAXSizeAttribute) { AXValueGetValue(v as! AXValue, .cgSize, &got) }
        if got.width > want.width + 2 || got.height > want.height + 2 {
            let g = max(got.width / w, got.height / h)
            apply(CGSize(width: min((w * g).rounded(), u.width), height: min((h * g).rounded(), u.height)))
        }
        tick()
    }
    /// Where the captured area goes in the viewer's window, in its points: all of it, with bars at two sides if need be.
    private var place: (k: CGFloat, x: CGFloat, y: CGFloat) {
        guard size.width > 0, rect.width > 0 else { return (1, 0, 0) }
        let k = min(size.width / rect.width, size.height / rect.height)
        return (k, (size.width - rect.width * k) / 2, (size.height - rect.height * k) / 2)
    }
    /// From the viewer's window to this screen.
    func point(_ p: CGPoint) -> CGPoint {
        let f = place
        return CGPoint(x: rect.minX + min(max((p.x - f.x) / f.k, 0), rect.width - 1), y: rect.minY + min(max((p.y - f.y) / f.k, 0), rect.height - 1))
    }

    // MARK: capture

    private func config() -> SCStreamConfiguration {
        let c = SCStreamConfiguration(), b = CGDisplayBounds(display), f = place
        let s = size.width > 0 ? size : rect.size
        let vw = max(2, Int((s.width * scale).rounded(.up))), vh = max(2, Int((s.height * scale).rounded(.up)))
        c.width = (vw + 1) & ~1
        c.height = (vh + 1) & ~1
        c.sourceRect = rect.offsetBy(dx: -b.minX, dy: -b.minY)
        c.destinationRect = CGRect(x: f.x * scale, y: f.y * scale, width: rect.width * f.k * scale, height: rect.height * f.k * scale).integral
        c.scalesToFit = true
        c.preservesAspectRatio = false
        c.backgroundColor = .black
        c.minimumFrameInterval = CMTime(value: 1, timescale: 60)
        c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        c.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2
        c.colorSpaceName = CGColorSpace.sRGB
        c.queueDepth = 5
        c.showsCursor = false
        c.ignoreShadowsDisplay = true
        let o = (c.width, c.height, vw, vh)
        cap.async { self.out = (w: o.0, h: o.1, vw: o.2, vh: o.3) }
        return c
    }

    /// Another ordinary window of the same app, as opposed to a menu, sheet or dialog.
    private func isOtherMain(_ w: MacWindow) -> Bool {
        if w.layer != 0 { return false }
        if let c = otherMain[w.id] { return c }
        guard let e = axWindow(pid: w.pid, id: w.id) else {     // sheet, tooltip, or not ready yet
            unknown[w.id, default: 0] += 1
            if unknown[w.id]! > 30 { otherMain[w.id] = false }
            return false
        }
        let r = axValue(e, kAXSubroleAttribute) as? String == kAXStandardWindowSubrole && axValue(e, kAXModalAttribute) as? Bool != true
        otherMain[w.id] = r
        return r
    }
    /// Would a click here reach this window or its menus, not something in front of it?
    func onTop(_ p: CGPoint) -> Bool {
        guard rect.contains(p) else { return false }
        if whole { return true }
        guard let top = macWindows().first(where: { ($0.layer == 0 || $0.pid == pid) && $0.frame.contains(p) }) else { return false }
        return top.id == id || (top.pid == pid && !isOtherMain(top))
    }
    var isFront: Bool { whole || axValue(AXUIElementCreateApplication(pid), kAXFrontmostAttribute) as? Bool == true }

    /// Follows the window as it moves. Its menus, sheets and dialogs are in the picture.
    func tick() {
        guard running, !refreshing else { return }
        if whole {
            if stream == nil { begin(filter: { c in c.displays.first { $0.displayID == self.display }.map { SCContentFilter(display: $0, excludingWindows: []) } }) }
            else if stale { stale = false; update() }
            return
        }
        ticks += 1
        if !stale, stream != nil, ticks % 4 != 0, nowMs() - changedAt > 3000 { return }
        let all = macWindows()
        guard let me = all.first(where: { $0.id == id }) else { return }
        let d = displayFor(me.frame), area = me.frame.intersection(CGDisplayBounds(d))
        // Pushed off the screen by the window manager: the last picture stays.
        let gone = area.isNull || area.width * area.height < 0.25 * me.frame.width * me.frame.height
        if gone != parked { parked = gone; cap.async { self.held = gone } }
        if gone { return }
        // Capture is by app, so that menus are there the moment they open. Leave out the app's other windows, also those
        // of other copies of it, but only real ones: Chrome keeps remaking a tiny one, and each change costs a restart.
        let bundle = NSRunningApplication(processIdentifier: pid)?.bundleIdentifier
        let twins = bundle.map { Set(NSRunningApplication.runningApplications(withBundleIdentifier: $0).map(\.processIdentifier)).subtracting([pid]) } ?? []
        let out = all.filter { ($0.pid == pid && $0.id != id && $0.frame.intersects(area) && isOtherMain($0)) ||
            (twins.contains($0.pid) && $0.layer == 0 && $0.frame.width > 100 && $0.frame.height > 80 && $0.frame.intersects(area)) }.map(\.id).sorted()
        let refilter = stream == nil || out != others || d != display
        guard refilter || area != rect || stale else { return }
        changedAt = nowMs()
        stale = false
        rect = area
        display = d
        others = out
        guard refilter else { update(); return }
        begin { [pid] c in
            guard let disp = c.displays.first(where: { $0.displayID == d }), let app = c.applications.first(where: { $0.processID == pid }) else { return nil }
            return SCContentFilter(display: disp, including: [app], exceptingWindows: c.windows.filter { out.contains($0.windowID) })
        }
    }
    private func done(_ e: Error?) {
        q.async { [self] in
            refreshing = false
            if let e, running { server.failed(id, "The Mac can't show this window: \(e.localizedDescription)") }
        }
    }
    private func update() { refreshing = true; stream?.updateConfiguration(config()) { self.done($0) } }
    private func begin(filter make: @escaping (SCShareableContent) -> SCContentFilter?) {
        refreshing = true
        SCShareableContent.getExcludingDesktopWindows(false, onScreenWindowsOnly: true) { [self] content, err in
            q.async { [self] in
                guard running else { refreshing = false; return }
                guard let content else { return done(err) }
                guard let f = make(content) else { refreshing = false; stale = true; return }
                if let s = stream {
                    let c = config()
                    s.updateContentFilter(f) { e in if e == nil { s.updateConfiguration(c) { self.done($0) } } else { self.done(e) } }
                } else {
                    let s = SCStream(filter: f, configuration: config(), delegate: self)
                    do { try s.addStreamOutput(self, type: .screen, sampleHandlerQueue: cap) } catch { return done(error) }
                    stream = s
                    s.startCapture { self.done($0) }
                }
            }
        }
    }
    func stream(_ s: SCStream, didStopWithError error: Error) {
        q.async { [self] in if s === stream { stream = nil; refreshing = false; stale = true } }     // tick starts it again
    }

    // MARK: pictures, on the capture queue

    func stream(_ s: SCStream, didOutputSampleBuffer sb: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen, let pb = sb.imageBuffer, !held, to >= 0,
              let a = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
              let raw = a.first?[.status] as? Int, SCFrameStatus(rawValue: raw) == .complete else { return }
        if let last, same(last, pb) { return }          // macOS also delivers pictures that did not change
        last = pb
        lastAt = nowMs()
        refine = 6
        encode()
    }
    private func same(_ a: CVPixelBuffer, _ b: CVPixelBuffer) -> Bool {
        let w = CVPixelBufferGetWidth(a)
        guard w == CVPixelBufferGetWidth(b), CVPixelBufferGetHeight(a) == CVPixelBufferGetHeight(b) else { return false }
        CVPixelBufferLockBaseAddress(a, .readOnly); CVPixelBufferLockBaseAddress(b, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(a, .readOnly); CVPixelBufferUnlockBaseAddress(b, .readOnly) }
        for p in 0..<2 {
            guard let x = CVPixelBufferGetBaseAddressOfPlane(a, p), let y = CVPixelBufferGetBaseAddressOfPlane(b, p) else { return false }
            let sx = CVPixelBufferGetBytesPerRowOfPlane(a, p), sy = CVPixelBufferGetBytesPerRowOfPlane(b, p)
            for r in 0..<CVPixelBufferGetHeightOfPlane(a, p) where memcmp(x + r * sx, y + r * sy, w) != 0 { return false }
        }
        return true
    }
    /// What had to wait; and a still picture goes a few more times, so that it sharpens.
    private func again() {
        if dirty { encode() } else if refine > 0, nowMs() - lastAt > 80 { refine -= 1; lastAt = nowMs(); encode() }
    }
    private func encode() {
        guard let pb = last, to >= 0 else { return }
        if hidden, !key { dirty = true; return }
        if encoding || net_backlog_ms(to) > 40 { dirty = true; return }
        let w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb)
        if encoder == nil || encSize != (w, h) {
            if let encoder { VTCompressionSessionInvalidate(encoder) }
            encoder = makeEncoder(w, h)
            encSize = (w, h)
            rate = 0
            key = true
        }
        guard let encoder else { return }
        let want = min(Int(net_rate(to)) / 100 * 85, 40_000_000)
        if want < rate * 7 / 8 || want > rate * 5 / 4 { rate = want; VTSessionSetProperty(encoder, key: kVTCompressionPropertyKey_AverageBitRate, value: want as CFNumber) }
        let vw = w == out.w ? out.vw : w, vh = h == out.h ? out.vh : h, whole = key, input = server.input.number(Int(to)), at = UInt32(truncatingIfNeeded: Int(nowMs())), to = self.to
        dirty = false; key = false; encoding = true
        let still = refine < 6
        let st = VTCompressionSessionEncodeFrame(encoder, imageBuffer: pb, presentationTimeStamp: CMClockGetTime(CMClockGetHostTimeClock()), duration: .invalid,
                                                 frameProperties: whole ? [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary : nil, infoFlagsOut: nil) { [weak self] status, _, sb in
            guard let self else { return }
            let d = status == noErr ? sb.flatMap(annexB) : nil
            cap.async {
                self.encoding = false
                guard let d else { return self.broken() }
                self.errors = 0
                if still, d.data.count < 1000 { self.refine = 0 }           // as sharp as it gets
                var x = Writer()
                x.u8(2); x.u8(d.key ? 1 : 0)
                for n in [vw, vh, w, h] { x.u16(UInt16(clamping: n)) }
                x.u32(at); x.u32(input)
                x.d.append(d.data)
                x.d.withUnsafeBytes { net_frame(to, self.id, self.frame, $0.bindMemory(to: UInt8.self).baseAddress, $0.count) }
                self.frame &+= 1
                if self.dirty { self.encode() }
            }
        }
        if st != noErr { encoding = false; broken() }
    }
    private func broken() {
        if let encoder { VTCompressionSessionInvalidate(encoder) }
        encoder = nil
        dirty = true
        errors += 1
        if errors == 40 { q.async { [self] in server.failed(id, "The Mac's video encoder keeps failing.") } }
    }
    private func makeEncoder(_ w: Int, _ h: Int) -> VTCompressionSession? {
        func create(_ spec: CFDictionary?) -> VTCompressionSession? {
            var s: VTCompressionSession?
            VTCompressionSessionCreate(allocator: nil, width: Int32(w), height: Int32(h), codecType: kCMVideoCodecType_HEVC, encoderSpecification: spec, imageBufferAttributes: nil,
                                       compressedDataAllocator: nil, outputCallback: nil, refcon: nil, compressionSessionOut: &s)
            return s
        }
        guard let s = create([kVTVideoEncoderSpecification_EnableLowLatencyRateControl: true] as CFDictionary) ?? create(nil) else { errors += 1; return nil }
        let props: [CFString: Any] = [
            kVTCompressionPropertyKey_RealTime: true, kVTCompressionPropertyKey_AllowFrameReordering: false,
            kVTCompressionPropertyKey_ProfileLevel: kVTProfileLevel_HEVC_Main_AutoLevel, kVTCompressionPropertyKey_MaximizePowerEfficiency: false,
            kVTCompressionPropertyKey_ExpectedFrameRate: 60, kVTCompressionPropertyKey_MaxKeyFrameInterval: 100_000,
            kVTCompressionPropertyKey_ColorPrimaries: kCVImageBufferColorPrimaries_ITU_R_709_2,
            kVTCompressionPropertyKey_TransferFunction: kCVImageBufferTransferFunction_ITU_R_709_2,
            kVTCompressionPropertyKey_YCbCrMatrix: kCVImageBufferYCbCrMatrix_ITU_R_709_2,
        ]
        for (k, v) in props { VTSessionSetProperty(s, key: k, value: v as CFTypeRef) }
        VTCompressionSessionPrepareToEncodeFrames(s)
        return s
    }
}

private func annexB(_ sb: CMSampleBuffer) -> (data: Data, key: Bool)? {
    guard let block = sb.dataBuffer else { return nil }
    let a = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: false) as? [[CFString: Any]]
    let key = a?.first?[kCMSampleAttachmentKey_NotSync] as? Bool != true, start: [UInt8] = [0, 0, 0, 1]
    var out = Data()
    if key, let f = sb.formatDescription {
        for i in 0..<3 {
            var p: UnsafePointer<UInt8>?, n = 0
            if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(f, parameterSetIndex: i, parameterSetPointerOut: &p, parameterSetSizeOut: &n, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr, let p {
                out.append(contentsOf: start)
                out.append(p, count: n)
            }
        }
    }
    let n = CMBlockBufferGetDataLength(block)
    var body = [UInt8](repeating: 0, count: n)
    guard CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: n, destination: &body) == noErr else { return nil }
    var i = 0
    while i + 4 <= n {      // each 4-byte length becomes a start code
        let len = Int(body[i]) << 24 | Int(body[i + 1]) << 16 | Int(body[i + 2]) << 8 | Int(body[i + 3])
        body[i] = 0; body[i + 1] = 0; body[i + 2] = 0; body[i + 3] = 1
        i += 4 + len
    }
    out.append(contentsOf: body)
    return (out, key)
}
