// Keys, the other way around from macwin (on a Mac server, Alt is Command again): Control is Ctrl, Command is Alt, and Option stays on the Mac
// (AeroSpace uses it) unless the keyboard is locked to the server, when it is Super.
// In browser windows Command is Ctrl too, and Option is Alt, except for what AeroSpace takes first.
import AppKit

enum Keys {
    static let ctrlL: UInt32 = 29, ctrlR: UInt32 = 97, altL: UInt32 = 56, altR: UInt32 = 100
    static let shiftL: UInt32 = 42, shiftR: UInt32 = 54, superL: UInt32 = 125, superR: UInt32 = 126
    static let insert: UInt32 = 110

    /// Mac virtual key to Linux key code. Both name positions, so any layout works.
    static let linux: [UInt16: UInt32] = [
        0: 30, 11: 48, 8: 46, 2: 32, 14: 18, 3: 33, 5: 34, 4: 35, 34: 23, 38: 36, 40: 37, 37: 38, 46: 50, 45: 49, 31: 24, 35: 25, 12: 16, 15: 19,
        1: 31, 17: 20, 32: 22, 9: 47, 13: 17, 7: 45, 16: 21, 6: 44,
        18: 2, 19: 3, 20: 4, 21: 5, 23: 6, 22: 7, 26: 8, 28: 9, 25: 10, 29: 11,
        122: 59, 120: 60, 99: 61, 118: 62, 96: 63, 97: 64, 98: 65, 100: 66, 101: 67, 109: 68, 103: 87, 111: 88,
        105: 183, 107: 184, 113: 185, 106: 186, 64: 187, 79: 188, 80: 189, 90: 190,
        83: 79, 84: 80, 85: 81, 86: 75, 87: 76, 88: 77, 89: 71, 91: 72, 92: 73, 82: 82, 75: 98, 67: 55, 78: 74, 69: 78, 76: 96, 65: 83, 81: 117,
        36: 28, 53: 1, 51: 14, 48: 15, 49: 57, 27: 12, 24: 13, 33: 26, 30: 27, 42: 43, 41: 39, 39: 40, 50: 41, 10: 86, 43: 51, 47: 52, 44: 53,
        114: 110, 115: 102, 116: 104, 117: 111, 119: 107, 121: 109, 124: 106, 123: 105, 125: 108, 126: 103,
    ]

    /// Modifiers held, as Linux keys. The low bits of the flags say which side.
    static func modifiers(_ f: NSEvent.ModifierFlags, locked: Bool, browser: Bool) -> Set<UInt32> {
        let raw = f.rawValue
        var s = Set<UInt32>()
        func add(_ on: NSEvent.ModifierFlags, _ l: UInt, _ r: UInt, _ lk: UInt32, _ rk: UInt32) {
            guard f.contains(on) else { return }
            if raw & r != 0 { s.insert(rk) }
            if raw & l != 0 || raw & r == 0 { s.insert(lk) }
        }
        add(.control, 0x1, 0x2000, ctrlL, ctrlR)
        add(.shift, 0x2, 0x4, shiftL, shiftR)
        if browser { add(.command, 0x8, 0x10, ctrlL, ctrlR); add(.option, 0x20, 0x40, altL, altR); return s }
        add(.command, 0x8, 0x10, altL, altR)
        if locked { add(.option, 0x20, 0x40, superL, superR) }
        return s
    }

    /// A web app's window has no tabs.
    static func hasTabs(_ cls: String) -> Bool { let c = cls.lowercased(); return isBrowser(c) && !["chrome-", "crx_", "msedge-", "com.google.chrome.app."].contains { c.hasPrefix($0) } }
    /// By Wayland app ID, X11 class or, on a Mac, bundle ID. Web apps are browser windows as well: chrome-HOST__-Default.
    static func isBrowser(_ cls: String) -> Bool {
        let c = cls.lowercased()
        return ["google-chrome", "chromium", "chrome-", "crx_", "brave-", "microsoft-edge", "msedge-", "vivaldi", "opera", "firefox", "org.mozilla.firefox", "librewolf", "zen",
                "com.google.chrome", "com.apple.safari", "org.chromium.", "com.brave.browser", "com.microsoft.edgemac", "company.thebrowser."].contains { c.hasPrefix($0) }
    }
}

/// Sends the keyboard to one remote window at a time.
final class Keyboard {
    var send: (UInt32, Bool) -> Void = { _, _ in }
    var sendCaps: (Bool) -> Void = { _ in }
    var paste: () -> Void = {}              // the Mac's clipboard, ahead of a Shift+Insert
    var closeApp: () -> Void = {}
    var closeWindow: () -> Void = {}
    var toggleStats: () -> Void = {}
    var lockChanged: () -> Void = {}
    var browser: () -> Bool = { false }     // is it a browser's window that has the keyboard?
    var tabs: () -> Bool = { false }        // and one with tabs, which Cmd+W closes?
    private(set) var locked = false
    private func modifiers(_ f: NSEvent.ModifierFlags) -> Set<UInt32> { Keys.modifiers(f, locked: locked, browser: browser()) }
    private var down = Set<UInt32>(), mods = Set<UInt32>(), caps: Bool?
    private var local = Set<UInt16>()       // pressed for the Mac: their release is not for the server either

    func forget() { down.removeAll(); mods.removeAll(); local.removeAll(); caps = nil }

    private func set(_ want: Set<UInt32>) {
        for k in mods.subtracting(want) { send(k, false) }
        for k in want.subtracting(mods) { send(k, true) }
        mods = want
    }

    /// Alt goes out only with the next key or click, or when tapped on its own. Cmd+Tab would otherwise
    /// look like a tap of Alt to the app, which opens menus.
    private var altHeld = Set<UInt32>()
    private static let alts: Set<UInt32> = [Keys.altL, Keys.altR]

    func flags(_ e: NSEvent) {
        let want = modifiers(e.modifierFlags), alt = want.intersection(Keyboard.alts)
        // In a browser Alt is Option, which AeroSpace's shortcuts also begin with: a tap says nothing there.
        if !browser() { for k in altHeld.subtracting(alt) where !mods.contains(k) { send(k, true); send(k, false) } }
        altHeld = alt
        set(want.subtracting(alt).union(alt.intersection(mods)))
        // macOS does not report keys let go while Cmd is down, so let go of them with Cmd.
        if !e.modifierFlags.contains(.command) && !cmdKeys.isEmpty { for k in cmdKeys where down.remove(k) != nil { send(k, false) }; cmdKeys.removeAll() }
        capsLock(e)
    }
    private var cmdKeys = Set<UInt32>()
    func cancelAlt() { altHeld.removeAll() }

    private func capsLock(_ e: NSEvent) {
        let on = e.modifierFlags.contains(.capsLock)
        if on != (caps ?? false) { sendCaps(on) }
        caps = on
    }
    /// Before a click or scroll, so that Ctrl+click and the like arrive whole.
    func sync(_ e: NSEvent) { set(modifiers(e.modifierFlags)) }

    func setLocked(_ on: Bool) {
        for k in down { send(k, false) }
        down.removeAll()
        set([])
        altHeld.removeAll()
        locked = on
        lockChanged()
    }

    func key(_ e: NSEvent, isDown: Bool, repeated: Bool) {
        let f = e.modifierFlags, code = e.keyCode
        if isDown, f.isSuperset(of: [.control, .command, .shift]) {
            if code == 6 { local.insert(code); if !repeated { setLocked(!locked) }; return }                    // Ctrl+Cmd+Shift+Z
            if code == 1, !locked { local.insert(code); if !repeated { toggleStats() }; return }                // Ctrl+Cmd+Shift+S
        }
        if !isDown, local.remove(code) != nil { return }
        guard let k = Keys.linux[code] else { return }
        if !isDown { if down.remove(k) != nil { send(k, false) }; return }
        if repeated { return }                  // the server repeats keys itself
        if !locked {
            // Option+key is for this computer, even if nothing here uses it.
            if !browser(), f.contains(.option), f.isDisjoint(with: [.command, .control]) { local.insert(code); return }
            if code == 12, f.intersection([.command, .control, .shift, .option]) == .command { local.insert(code); closeApp(); return }     // Cmd+Q
            if code == 13, !tabs(), f.intersection([.command, .control, .shift, .option]) == .command { local.insert(code); closeWindow(); return }  // Cmd+W
            // Cmd+V typed by another program (dictation, Raycast) means paste; from the keyboard it is Alt+V, or Ctrl+V in a browser.
            if code == 9, f.contains(.command), let c = e.cgEvent, c.getIntegerValueField(.eventSourceUnixProcessID) != 0 {
                local.insert(code)
                set([])
                paste()
                for (k, d) in [(Keys.shiftL, true), (Keys.insert, true), (Keys.insert, false), (Keys.shiftL, false)] { send(k, d) }
                return
            }
        }
        capsLock(e)
        if code == 9 { paste() }      // copied a moment ago
        set(modifiers(f))
        if f.contains(.command) { cmdKeys.insert(k) }
        down.insert(k)
        send(k, true)
    }
}
