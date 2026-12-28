// The way in: a panel with everything that is open and installed on the servers. Type, press Return.
import AppKit

/// What there is to set up. In the list too, so that it's found by looking or typing.
enum Setup: String, CaseIterable {
    case add = "Add a Computer…", phone = "Connect a Phone…", share = "Share This Mac's Windows…"
    var icon: String { switch self { case .phone: "iphone"; case .add: "plus"; case .share: "macwindow.on.rectangle" } }
    var words: String { switch self { case .phone: "android device pair qr code scan"; case .add: "connect server pair mac linux"; case .share: "allow permissions server" } }
}

private enum Row {
    case head(String)
    case window(Computer, UInt32, RemoteInfo)
    case app(Computer, RemoteApp)
    case all(Computer, RemoteApp), new(Computer, RemoteApp)
    case setup(Setup)
    var isHead: Bool { if case .head = self { return true }; return false }
    /// To stay on the same row when the list changes.
    var key: String {
        switch self {
        case .head(let s): "h" + s
        case .window(_, let id, _): "w\(id)"
        case .app(let c, let a): "a\(c.index)/\(a.id)"
        case .all: "all"
        case .new: "new"
        case .setup(let s): "s" + s.rawValue
        }
    }
    var isSetup: Bool { if case .setup = self { return true }; return false }
}

final class Launcher: NSPanel, NSTextFieldDelegate, NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate {
    private unowned let app: App
    private let field = NSTextField(), chips = NSSegmentedControl(), more = NSButton(), phone = NSButton(), table = LauncherTable(), scroll = NSScrollView()
    private let foot = NSTextField(labelWithString: ""), empty = NSTextField(labelWithString: "")
    private var rows: [Row] = []
    private var filter: UInt32 = 0              // a computer's index; 0 is all of them
    private var choosing: (Computer, RemoteApp)?
    private var said = "", due = false

    init(app: App) {
        self.app = app
        super.init(contentRect: NSRect(x: 0, y: 0, width: 680, height: 460), styleMask: [.titled, .fullSizeContentView, .nonactivatingPanel], backing: .buffered, defer: false)
        titleVisibility = .hidden
        titlebarAppearsTransparent = true
        isMovableByWindowBackground = true
        isReleasedWhenClosed = false
        level = .floating
        hidesOnDeactivate = false
        collectionBehavior = [.moveToActiveSpace, .fullScreenAuxiliary]
        backgroundColor = .clear
        isOpaque = false
        delegate = self
        let back = NSVisualEffectView()
        back.material = .popover
        back.state = .active
        contentView = back

        field.placeholderString = "Open an app or window…"
        field.font = .systemFont(ofSize: 20)
        field.isBordered = false
        field.drawsBackground = false
        field.focusRingType = .none
        field.delegate = self
        chips.segmentStyle = .rounded
        chips.trackingMode = .selectOne
        chips.target = self
        chips.action = #selector(chipPicked)
        more.image = NSImage(systemSymbolName: "gearshape", accessibilityDescription: "Computers and Phones")
        more.toolTip = "Computers and Phones"
        more.isBordered = false
        more.target = self
        more.action = #selector(showMenu)
        more.refusesFirstResponder = true
        phone.title = Setup.phone.rawValue
        phone.image = NSImage(systemSymbolName: Setup.phone.icon, accessibilityDescription: nil)
        phone.imagePosition = .imageLeading
        phone.isBordered = false
        phone.font = .systemFont(ofSize: 11)
        phone.contentTintColor = .secondaryLabelColor
        phone.target = self
        phone.action = #selector(phonePressed)
        phone.refusesFirstResponder = true
        phone.setContentCompressionResistancePriority(.required, for: .horizontal)
        table.addTableColumn(NSTableColumn(identifier: .init("row")))
        table.headerView = nil
        table.backgroundColor = .clear
        table.style = .inset
        table.rowHeight = 34
        table.intercellSpacing = NSSize(width: 0, height: 2)
        table.dataSource = self
        table.delegate = self
        table.target = self
        table.action = #selector(clicked)
        table.refusesFirstResponder = true
        scroll.documentView = table
        scroll.drawsBackground = false
        scroll.hasVerticalScroller = true
        foot.font = .systemFont(ofSize: 11)
        foot.textColor = .secondaryLabelColor
        foot.lineBreakMode = .byTruncatingTail
        empty.textColor = .secondaryLabelColor
        empty.alignment = .center
        let line = NSBox(), line2 = NSBox()
        line.boxType = .separator; line2.boxType = .separator
        for v in [field, chips, more, line, scroll, line2, foot, phone, empty] as [NSView] { v.translatesAutoresizingMaskIntoConstraints = false; back.addSubview(v) }
        chips.setContentHuggingPriority(.required, for: .horizontal)
        chips.setContentCompressionResistancePriority(.required, for: .horizontal)
        foot.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        NSLayoutConstraint.activate([
            field.topAnchor.constraint(equalTo: back.topAnchor, constant: 16), field.leadingAnchor.constraint(equalTo: back.leadingAnchor, constant: 18),
            field.trailingAnchor.constraint(equalTo: chips.leadingAnchor, constant: -12),
            chips.centerYAnchor.constraint(equalTo: field.centerYAnchor), chips.trailingAnchor.constraint(equalTo: more.leadingAnchor, constant: -10),
            more.centerYAnchor.constraint(equalTo: field.centerYAnchor), more.trailingAnchor.constraint(equalTo: back.trailingAnchor, constant: -16), more.widthAnchor.constraint(equalToConstant: 22),
            line.topAnchor.constraint(equalTo: field.bottomAnchor, constant: 12), line.leadingAnchor.constraint(equalTo: back.leadingAnchor), line.trailingAnchor.constraint(equalTo: back.trailingAnchor),
            scroll.topAnchor.constraint(equalTo: line.bottomAnchor), scroll.leadingAnchor.constraint(equalTo: back.leadingAnchor), scroll.trailingAnchor.constraint(equalTo: back.trailingAnchor),
            scroll.bottomAnchor.constraint(equalTo: line2.topAnchor), line2.leadingAnchor.constraint(equalTo: back.leadingAnchor), line2.trailingAnchor.constraint(equalTo: back.trailingAnchor),
            line2.bottomAnchor.constraint(equalTo: foot.topAnchor, constant: -7),
            foot.leadingAnchor.constraint(equalTo: back.leadingAnchor, constant: 18), foot.trailingAnchor.constraint(lessThanOrEqualTo: phone.leadingAnchor, constant: -12), phone.trailingAnchor.constraint(equalTo: back.trailingAnchor, constant: -16), phone.centerYAnchor.constraint(equalTo: foot.centerYAnchor), foot.bottomAnchor.constraint(equalTo: back.bottomAnchor, constant: -8),
            empty.centerXAnchor.constraint(equalTo: scroll.centerXAnchor), empty.centerYAnchor.constraint(equalTo: scroll.centerYAnchor), empty.widthAnchor.constraint(lessThanOrEqualTo: scroll.widthAnchor, constant: -60),
        ])
    }
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }

    // MARK: showing

    func show() {
        choosing = nil
        said = ""
        field.stringValue = ""
        fill()
        select(first: true)
        for c in app.computers where c.connected { c.askApps() }        // what is installed now, not what was
        if let s = NSScreen.screens.first(where: { $0.frame.contains(NSEvent.mouseLocation) }) ?? NSScreen.main {
            let v = s.visibleFrame
            setFrameOrigin(NSPoint(x: v.midX - frame.width / 2, y: v.minY + (v.height - frame.height) * 0.62))
        }
        makeKeyAndOrderFront(nil)
        makeFirstResponder(field)
    }
    func windowDidResignKey(_ n: Notification) { orderOut(nil) }
    /// Something the server wants to tell.
    func say(_ s: String) {
        log(s)
        if !isVisible, !App.background { show() }
        said = s
        fill()
    }
    func reload() {
        guard isVisible || App.background, !due else { return }
        due = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [self] in due = false; fill() }
    }

    // MARK: list

    /// How well it fits what was typed; nil if it doesn't.
    private func score(_ name: String, _ more: String) -> Int? {
        let q = field.stringValue.folding(options: [.caseInsensitive, .diacriticInsensitive], locale: nil).split(separator: " ")
        if q.isEmpty { return 0 }
        let n = name.folding(options: [.caseInsensitive, .diacriticInsensitive], locale: nil), all = n + " " + more.folding(options: [.caseInsensitive, .diacriticInsensitive], locale: nil)
        guard q.allSatisfy({ all.contains($0) }) else { return nil }
        if n.hasPrefix(q[0]) { return 0 }
        if n.contains(" " + q[0]) { return 1 }
        return n.contains(q[0]) ? 2 : 3
    }
    private func fill() {
        let computers = app.computers
        if !computers.contains(where: { $0.index == filter }) { filter = 0 }
        chips.isHidden = computers.count < 2
        chips.segmentCount = computers.count + 1
        chips.setLabel("All", forSegment: 0)
        for (i, c) in computers.enumerated() { chips.setLabel(c.name, forSegment: i + 1) }
        chips.selectedSegment = (computers.firstIndex { $0.index == filter } ?? -1) + 1

        let key = table.selectedRow >= 0 && table.selectedRow < rows.count ? rows[table.selectedRow].key : ""
        let from = computers.filter { filter == 0 || $0.index == filter }
        let onlySetup = rows.allSatisfy { $0.isHead || $0.isSetup }
        rows = []
        if let (c, a) = choosing {
            let these = c.windows(of: a.id).compactMap { id in c.known[id].map { Row.window(c, id, $0) } }
            rows = [.all(c, a)] + these + [.new(c, a)]
            field.placeholderString = "Which \(a.name) window?"
            let q = field.stringValue
            if !q.isEmpty { rows = rows.filter { if case .window(_, _, let i) = $0 { return score(i.title, "") != nil }; return false } }
            foot.stringValue = "↩ Open    esc Back"
        } else {
            field.placeholderString = "Open an app or window…"
            var open: [(Int, Row)] = [], apps: [(Int, String, Row)] = []
            for c in from {
                for (id, i) in c.known.sorted(by: { $0.key < $1.key }) where i.app != screenApp {
                    let name = c.apps.first { $0.id.lowercased() == i.app.lowercased() }?.name ?? i.app
                    if let s = score(i.title, "\(name) \(c.name)") { open.append((s, .window(c, id, i))) }
                }
                for a in c.apps { if let s = score(a.name, "\(a.words) \(c.name)") { apps.append((s, a.name.lowercased(), .app(c, a))) } }
            }
            let w = open.enumerated().sorted { ($0.element.0, $0.offset) < ($1.element.0, $1.offset) }.map(\.element.1)
            let l = apps.sorted { ($0.0, $0.1) < ($1.0, $1.1) }.map(\.2)
            // Looking for an app by its name is the usual thing; its windows come with it.
            let appsFirst = !field.stringValue.isEmpty && (apps.map(\.0).min() ?? 9) <= (open.map(\.0).min() ?? 9)
            let a: [Row] = l.isEmpty ? [] : [.head("Apps")] + l, b: [Row] = w.isEmpty ? [] : [.head("Open Windows")] + w
            rows = appsFirst ? a + b : b + a
            let set = Setup.allCases.filter { ($0 != .share || !App.canShare) && score($0.rawValue, $0.words) != nil }.map { Row.setup($0) }
            if !set.isEmpty { rows += [.head("Set Up")] + set }
            foot.stringValue = "↩ Open    ⌘↩ All Windows    ⌘N New Window" + (computers.count > 1 ? "    ⇥ Next Computer" : "")
        }
        let away = from.filter { !$0.connected }.map(\.name)
        if !said.isEmpty { foot.stringValue = said } else if !away.isEmpty, choosing == nil { foot.stringValue = "Connecting to \(ListFormatter.localizedString(byJoining: away))…" }
        empty.isHidden = !rows.isEmpty
        if said.isEmpty, computers.isEmpty { foot.stringValue = "No computers yet. Add one to open its apps here." }
        empty.stringValue = "Nothing called “\(field.stringValue)”"
        table.reloadData()
        // The first app takes over from what was only there for want of one.
        if let i = rows.firstIndex(where: { $0.key == key }), !(onlySetup && rows[i].isSetup) { table.selectRowIndexes([i], byExtendingSelection: false) } else { select(first: true) }
    }
    private func select(first: Bool) {
        guard let i = rows.firstIndex(where: { !$0.isHead }) else { return }
        table.selectRowIndexes([i], byExtendingSelection: false)
        table.scrollRowToVisible(0)
    }
    private func move(_ d: Int) {
        var i = table.selectedRow
        repeat { i += d } while rows.indices.contains(i) && rows[i].isHead
        guard rows.indices.contains(i) else { return }
        table.selectRowIndexes([i], byExtendingSelection: false)
        table.scrollRowToVisible(i == 1 ? 0 : i)
    }
    func numberOfRows(in t: NSTableView) -> Int { rows.count }
    func tableView(_ t: NSTableView, shouldSelectRow r: Int) -> Bool { !rows[r].isHead }
    func tableView(_ t: NSTableView, heightOfRow r: Int) -> CGFloat { rows[r].isHead ? 22 : 34 }
    func tableView(_ t: NSTableView, viewFor c: NSTableColumn?, row r: Int) -> NSView? {
        func symbol(_ n: String) -> NSImage? { NSImage(systemSymbolName: n, accessibilityDescription: nil) }
        let several = app.computers.count > 1 && filter == 0
        func icon(_ c: Computer, _ id: String) -> NSImage? {
            if id == screenApp { return symbol("display") }
            return c.apps.first { $0.id.lowercased() == id.lowercased() }?.icon ?? symbol("macwindow")
        }
        switch rows[r] {
        case .head(let s):
            let v = NSTableCellView(), l = NSTextField(labelWithString: s)
            l.font = .systemFont(ofSize: 11, weight: .semibold)
            l.textColor = .secondaryLabelColor
            l.translatesAutoresizingMaskIntoConstraints = false
            v.addSubview(l)
            NSLayoutConstraint.activate([l.leadingAnchor.constraint(equalTo: v.leadingAnchor, constant: 4), l.bottomAnchor.constraint(equalTo: v.bottomAnchor, constant: -3)])
            return v
        case .window(let c, let id, let i):
            let state = app.windows[id] != nil ? "here" : i.away ? "on another device" : ""
            return LauncherCell(icon(c, i.app), i.title, [state, several ? c.name : ""])
        case .app(let c, let a):
            let n = c.windows(of: a.id).count
            return LauncherCell(icon(c, a.id), a.name, [n > 1 ? "\(n) windows" : "", several ? c.name : ""])
        case .all: return LauncherCell(symbol("rectangle.on.rectangle"), "All Windows", [])
        case .new: return LauncherCell(symbol("plus"), "New Window", [])
        case .setup(let s): return LauncherCell(symbol(s.icon), s.rawValue, [])
        }
    }

    // MARK: choosing

    private enum How { case normal, all, new }
    private func go(_ how: How) {
        guard rows.indices.contains(table.selectedRow) else { return }
        switch rows[table.selectedRow] {
        case .head: return
        case .window(let c, let id, let i):
            if how == .normal { app.show(id) } else { app.request(how == .new ? "N" : "O", i.app, on: c) }
        case .app(let c, let a):
            if how == .normal, c.connected, c.windows(of: a.id).count > 1 {
                choosing = (c, a)
                field.stringValue = ""
                fill()
                select(first: true)
                return
            }
            app.request(how == .new ? "N" : "O", a.id, on: c)
        case .all(let c, let a): app.request("O", a.id, on: c)
        case .new(let c, let a): app.request("N", a.id, on: c)
        case .setup(let s): orderOut(nil); return app.setUp(s)
        }
        orderOut(nil)
    }
    @objc private func clicked() { if table.clickedRow >= 0 { go(.normal) } }
    @objc private func phonePressed() { orderOut(nil); app.setUp(.phone) }
    @objc private func showMenu() { app.menu.popUp(positioning: nil, at: NSPoint(x: 0, y: more.bounds.maxY + 6), in: more) }
    @objc private func chipPicked() { pick(chips.selectedSegment) }
    private func pick(_ n: Int) {
        guard n == 0 || app.computers.indices.contains(n - 1) else { return }
        filter = n == 0 ? 0 : app.computers[n - 1].index
        choosing = nil
        fill()
        select(first: true)
        makeFirstResponder(field)
    }
    private func back() {
        if choosing != nil { choosing = nil; field.stringValue = ""; fill(); select(first: true) }
        else if !field.stringValue.isEmpty { field.stringValue = ""; fill(); select(first: true) }
        else { orderOut(nil) }
    }

    func controlTextDidChange(_ n: Notification) { said = ""; fill(); select(first: true) }
    func control(_ c: NSControl, textView: NSTextView, doCommandBy s: Selector) -> Bool {
        let n = app.computers.count + 1
        switch s {
        case #selector(moveUp(_:)): move(-1)
        case #selector(moveDown(_:)): move(1)
        case #selector(scrollPageUp(_:)), #selector(pageUp(_:)): for _ in 0..<8 { move(-1) }
        case #selector(scrollPageDown(_:)), #selector(pageDown(_:)): for _ in 0..<8 { move(1) }
        case #selector(insertNewline(_:)): go(.normal)
        case #selector(cancelOperation(_:)): back()
        case #selector(insertTab(_:)): if n > 2 { pick((chips.selectedSegment + 1) % n) }
        case #selector(insertBacktab(_:)): if n > 2 { pick((chips.selectedSegment + n - 1) % n) }
        default: return false
        }
        return true
    }
    override func performKeyEquivalent(with e: NSEvent) -> Bool {
        guard e.modifierFlags.intersection([.command, .control, .option]) == .command else { return super.performKeyEquivalent(with: e) }
        let k = e.charactersIgnoringModifiers?.lowercased() ?? ""
        if e.keyCode == 36 || e.keyCode == 76 { go(.all); return true }
        if let n = Int(k), n >= 1, n <= 9 { pick(n - 1); return true }
        switch k {
        case "n": go(.new)
        case "w": orderOut(nil)
        case "a": field.currentEditor()?.selectAll(nil)
        case "c": field.currentEditor()?.copy(nil)
        case "x": field.currentEditor()?.cut(nil)
        case "v": field.currentEditor()?.paste(nil)
        default: return super.performKeyEquivalent(with: e)
        }
        return true
    }

    /// For --debug.
    func shot(_ path: String) -> String {
        fill()
        guard let v = contentView else { return "nothing" }
        v.layoutSubtreeIfNeeded()
        guard let r = v.bitmapImageRepForCachingDisplay(in: v.bounds) else { return "nothing" }
        v.cacheDisplay(in: v.bounds, to: r)
        try? r.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: path))
        return "saved, \(rows.count) rows"
    }
}

/// Always looks selected, though the keyboard is in the field above it.
private final class LauncherTable: NSTableView {
    override var acceptsFirstResponder: Bool { false }
}

private final class LauncherCell: NSTableCellView {
    init(_ icon: NSImage?, _ title: String, _ notes: [String]) {
        super.init(frame: .zero)
        let i = NSImageView(), t = NSTextField(labelWithString: title), n = NSTextField(labelWithString: notes.filter { !$0.isEmpty }.joined(separator: "  ·  "))
        i.image = icon
        i.imageScaling = .scaleProportionallyUpOrDown
        t.font = .systemFont(ofSize: 14)
        t.lineBreakMode = .byTruncatingTail
        n.font = .systemFont(ofSize: 12)
        n.textColor = .secondaryLabelColor
        for v in [i, t, n] { v.translatesAutoresizingMaskIntoConstraints = false; addSubview(v) }
        t.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        n.setContentCompressionResistancePriority(.required, for: .horizontal)
        textField = t
        NSLayoutConstraint.activate([
            i.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 4), i.centerYAnchor.constraint(equalTo: centerYAnchor), i.widthAnchor.constraint(equalToConstant: 24), i.heightAnchor.constraint(equalToConstant: 24),
            t.leadingAnchor.constraint(equalTo: i.trailingAnchor, constant: 10), t.centerYAnchor.constraint(equalTo: centerYAnchor),
            n.leadingAnchor.constraint(greaterThanOrEqualTo: t.trailingAnchor, constant: 12), n.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -6), n.centerYAnchor.constraint(equalTo: centerYAnchor),
        ])
    }
    required init?(coder: NSCoder) { fatalError() }
}
