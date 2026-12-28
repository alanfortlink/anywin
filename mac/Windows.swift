// Finding and moving this Mac's windows.
import AppKit
import ApplicationServices

@_silgen_name("_AXUIElementGetWindow")
func _AXUIElementGetWindow(_ element: AXUIElement, _ id: UnsafeMutablePointer<CGWindowID>) -> AXError

struct MacWindow { let id: CGWindowID, pid: pid_t, layer: Int, frame: CGRect, owner: String, title: String }

/// Titles can hold anything, such as a file name with terminal codes in it.
private func clean(_ s: String) -> String { String(String.UnicodeScalarView(s.unicodeScalars.filter { $0.properties.generalCategory != .control })) }

/// On-screen windows, front to back.
func macWindows() -> [MacWindow] {
    let raw = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] ?? []
    return raw.compactMap { d in
        guard let id = d[kCGWindowNumber as String] as? CGWindowID, let pid = d[kCGWindowOwnerPID as String] as? pid_t,
              let b = d[kCGWindowBounds as String] as? NSDictionary, let frame = CGRect(dictionaryRepresentation: b as CFDictionary),
              (d[kCGWindowAlpha as String] as? Double ?? 1) > 0 else { return nil }
        return MacWindow(id: id, pid: pid, layer: d[kCGWindowLayer as String] as? Int ?? 0, frame: frame,
                         owner: clean(d[kCGWindowOwnerName as String] as? String ?? "?"), title: clean(d[kCGWindowName as String] as? String ?? ""))
    }
}

func axValue(_ e: AXUIElement, _ key: String) -> CFTypeRef? {
    var v: CFTypeRef?
    return AXUIElementCopyAttributeValue(e, key as CFString, &v) == .success ? v : nil
}
func axWindow(pid: pid_t, id: CGWindowID) -> AXUIElement? {
    for w in axValue(AXUIElementCreateApplication(pid), kAXWindowsAttribute) as? [AXUIElement] ?? [] {
        var wid: CGWindowID = 0
        if _AXUIElementGetWindow(w, &wid) == .success, wid == id { return w }
    }
    return nil
}
func setFrame(_ win: AXUIElement, _ r: CGRect) {
    var o = r.origin, s = r.size
    AXUIElementSetAttributeValue(win, kAXPositionAttribute as CFString, AXValueCreate(.cgPoint, &o)!)
    AXUIElementSetAttributeValue(win, kAXSizeAttribute as CFString, AXValueCreate(.cgSize, &s)!)
}

func screenIsLocked() -> Bool {
    let d = CGSessionCopyCurrentDictionary() as? [String: Any]
    return d == nil || d?["CGSSessionScreenIsLocked"] as? Bool == true
}
func displayFor(_ r: CGRect) -> CGDirectDisplayID {
    var ids = [CGDirectDisplayID](repeating: 0, count: 8), n: UInt32 = 0
    CGGetActiveDisplayList(8, &ids, &n)
    func area(_ d: CGDirectDisplayID) -> CGFloat { let i = CGDisplayBounds(d).intersection(r); return i.isNull ? 0 : i.width * i.height }
    return ids.prefix(Int(n)).max { area($0) < area($1) } ?? CGMainDisplayID()
}
/// What the menu bar and Dock leave of a display, counted from the top left.
func usableArea(_ display: CGDirectDisplayID) -> CGRect {
    DispatchQueue.main.sync {
        let key = NSDeviceDescriptionKey("NSScreenNumber")
        guard let s = NSScreen.screens.first(where: { $0.deviceDescription[key] as? CGDirectDisplayID == display }), let primary = NSScreen.screens.first else { return CGDisplayBounds(display) }
        let v = s.visibleFrame
        return CGRect(x: v.minX, y: primary.frame.maxY - v.maxY, width: v.width, height: v.height)
    }
}

// MARK: AeroSpace, if installed

let aeroPath = ["/opt/homebrew/bin/aerospace", "/usr/local/bin/aerospace"].first { FileManager.default.isExecutableFile(atPath: $0) }

@discardableResult
func aero(_ args: String...) -> String {
    guard let aeroPath else { return "" }
    let p = Process(), out = Pipe()
    p.executableURL = URL(fileURLWithPath: aeroPath)
    p.arguments = args
    p.standardOutput = out
    p.standardError = FileHandle.nullDevice
    p.standardInput = FileHandle.nullDevice
    guard (try? p.run()) != nil else { return "" }
    let d = out.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    return String(decoding: d, as: UTF8.self)
}
