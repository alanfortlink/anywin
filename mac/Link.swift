// UDP link to anywin-server: reliable messages, and pictures with loss repair.
import Darwin
import Foundation

struct Writer {
    var d = Data()
    mutating func u8(_ v: UInt8) { d.append(v) }
    mutating func u16(_ v: UInt16) { withUnsafeBytes(of: v.littleEndian) { d.append(contentsOf: $0) } }
    mutating func u32(_ v: UInt32) { withUnsafeBytes(of: v.littleEndian) { d.append(contentsOf: $0) } }
    mutating func i32(_ v: Int) { u32(UInt32(bitPattern: Int32(clamping: v))) }
    mutating func str(_ s: String) { let b = Data(s.utf8); u32(UInt32(b.count)); d.append(b) }
    mutating func f32(_ v: Double) { u32(Float(v).bitPattern) }
}

struct Reader {
    let d: [UInt8]
    var i = 0
    init(_ d: [UInt8], at i: Int = 0) { self.d = d; self.i = i }
    var left: Int { d.count - i }
    mutating func u8() -> UInt8 { guard left >= 1 else { i = d.count; return 0 }; defer { i += 1 }; return d[i] }
    mutating func u16() -> Int { let a = Int(u8()), b = Int(u8()); return a | b << 8 }
    mutating func u32() -> UInt32 { let a = UInt32(u16()), b = UInt32(u16()); return a | b << 16 }
    mutating func i32() -> Int { Int(Int32(bitPattern: u32())) }
    mutating func str() -> String {
        let n = min(Int(u32()), left)
        defer { i += n }
        return String(decoding: d[i..<i + n], as: UTF8.self)
    }
    mutating func rest() -> Data { defer { i = d.count }; return Data(d[i...]) }
}

func nowMs() -> Double { Double(DispatchTime.now().uptimeNanoseconds) / 1e6 }

struct Picture {
    var win: UInt32
    let type: UInt8, key: Bool
    let w, h, pw, ph: Int       // visible part, and the whole picture with its padding
    let input: UInt32
    let body: Data
}

struct LinkStats { var rtt = 0.0, queue = 0.0, lost = 0, repaired = 0, resent = 0, bytes = 0 }

final class Link {
    enum Kind { static let hello: UInt8 = 0, rel: UInt8 = 1, ack: UInt8 = 2, nack: UInt8 = 3, ping: UInt8 = 4, feedback: UInt8 = 5, video: UInt8 = 6, bye: UInt8 = 7, audio: UInt8 = 8 }
    static let frag = 1180, head = 13, vhead = 40, window: UInt32 = 1024

    // Called on the link's thread.
    var onUp: () -> Void = {}
    var onDown: () -> Void = {}             // lost: it keeps trying
    var onTakenOver: () -> Void = {}
    var onMessage: (UInt8, [UInt8]) -> Void = { _, _ in }
    var onPicture: (Picture) -> Void = { _ in }
    var onSound: (inout Reader) -> Void = { _ in }
    var findServer: (_ fresh: Bool) -> (addr: String, port: UInt16, token: UInt64)? = { _ in nil }

    private let lock = NSLock()
    private var sock: Int32 = -1
    var device: UInt64 = 0
    private var token: UInt64 = 0, sess: UInt32 = 0
    private(set) var up = false
    private var stopped = false, running = false
    private var heard = 0.0
    private var _stats = LinkStats()
    var stats: LinkStats { lock.withLock { _stats } }

    /// Also after another computer took over, which stops the link.
    func start() {
        guard lock.withLock({ stopped = false; defer { running = true }; return !running }) else { return }
        let t = Thread { [self] in run() }
        t.qualityOfService = .userInteractive
        t.start()
    }
    func stop() {
        lock.withLock {
            stopped = true
            if up { put(packet(Kind.bye)) }
        }
    }

    private func packet(_ kind: UInt8) -> Writer {
        var w = Writer()
        w.d.reserveCapacity(Link.head + 4 + Link.frag)
        withUnsafeBytes(of: token.littleEndian) { w.d.append(contentsOf: $0) }
        w.u32(sess)
        w.u8(kind)
        return w
    }
    private func put(_ w: Writer) { w.d.withUnsafeBytes { _ = Darwin.send(sock, $0.baseAddress, $0.count, 0) } }

    private func open(_ addr: String, _ port: UInt16) -> Bool {
        if sock >= 0 { close(sock) }
        sock = socket(AF_INET, SOCK_DGRAM, 0)
        var a = sockaddr_in()
        a.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        a.sin_family = sa_family_t(AF_INET)
        a.sin_port = port.bigEndian
        guard inet_pton(AF_INET, addr, &a.sin_addr) == 1 else { return false }
        var big: Int32 = 4 << 20, tv = timeval(tv_sec: 0, tv_usec: 4000)
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &big, 4)
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        return withUnsafePointer(to: &a) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(sock, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0 }
        }
    }

    private func run() {
        var fresh = false
        while lock.withLock({ running = !stopped; return running }) {
            guard let s = findServer(fresh), lock.withLock({ token = s.token; return open(s.addr, s.port) }) else {
                fresh = true
                Thread.sleep(forTimeInterval: 2)
                continue
            }
            fresh = !session()          // it didn't answer: ask over SSH next time
        }
    }

    /// One connection, until it is lost. False if the server never answered.
    private func session() -> Bool {
        lock.withLock { sess = UInt32.random(in: 1 ... .max); reset() }
        var buf = [UInt8](repeating: 0, count: 2048)
        let began = nowMs()
        var asked = 0.0
        while !stopped {
            var n = recv(sock, &buf, buf.count, 0)
            var budget = 500
            while n > 0 {
                if n >= Link.head { if !got(buf, n) { return true } }
                budget -= 1
                n = budget > 0 ? recv(sock, &buf, buf.count, MSG_DONTWAIT) : 0
            }
            let now = nowMs()
            if !up {
                if now - began > 1200 { return false }
                if now - asked > 300 { asked = now; lock.withLock { var w = packet(Kind.hello); w.u32(UInt32(truncatingIfNeeded: device)); w.u32(UInt32(device >> 32)); put(w) } }
                continue
            }
            if now - heard > 3500 { lock.withLock { up = false }; onDown(); return true }
            tick(now)
        }
        return true
    }

    private func reset() {
        out.removeAll(); outNext = 0; outUna = 0; pending.removeAll()
        inn.removeAll(); inNext = 0; stream.removeAll(); ackDue = false
        wins.removeAll(); missing.removeAll(); highest = nil
        got = 0; lost = 0; delays.removeAll()
    }

    private func got(_ b: [UInt8], _ n: Int) -> Bool {
        var r = Reader(b)
        let t = UInt64(r.u32()) | UInt64(r.u32()) << 32
        guard t == token, r.u32() == sess else { return true }
        let kind = r.u8()
        heard = nowMs()
        switch kind {
        case Kind.hello: if !up { lock.withLock { up = true }; onUp() }
        case Kind.rel where up: gotRel(b, n)
        case Kind.ack: lock.withLock { gotAck(&r) }
        case Kind.ping:
            let d = r.d[13..<21].reversed().reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
            let rtt = nowMs() - Double(bitPattern: d)
            if rtt >= 0, rtt < 10000 { lock.withLock { _stats.rtt = _stats.rtt == 0 ? rtt : _stats.rtt * 0.8 + rtt * 0.2 } }
        case Kind.audio where up:
            var a = Reader(Array(b[Link.head..<n]))
            onSound(&a)
        case Kind.video where n > Link.vhead: gotVideo(b, n)
        case Kind.bye:
            lock.withLock { up = false; stopped = true }
            onTakenOver()
            return false
        default: break
        }
        return true
    }

    // MARK: reliable messages

    private struct Out { var d: Writer; var sends = 0; var at = 0.0; var acked = false }
    private var out: [UInt32: Out] = [:]
    private var outNext: UInt32 = 0, outUna: UInt32 = 0
    private var pending = Data()
    private var inn: [UInt32: ArraySlice<UInt8>] = [:]
    private var inNext: UInt32 = 0
    private var stream: [UInt8] = []
    private var ackDue = false

    func send(_ type: Character, _ body: Writer = Writer()) {
        lock.withLock {
            guard up else { return }
            var w = Writer()
            w.u32(UInt32(body.d.count))
            w.u8(type.asciiValue!)
            pending.append(w.d)
            pending.append(body.d)
            fill()
        }
    }
    private func fill() {
        while !pending.isEmpty, outNext &- outUna < Link.window {
            let chunk = pending.prefix(Link.frag)
            var w = packet(Kind.rel)
            w.u32(outNext)
            w.d.append(chunk)
            pending = pending.count > chunk.count ? Data(pending.dropFirst(chunk.count)) : Data()
            out[outNext] = Out(d: w)
            resend(outNext)
            outNext &+= 1
        }
    }
    private func resend(_ s: UInt32) {
        guard let o = out[s] else { return }
        put(o.d)
        out[s]!.sends += 1
        out[s]!.at = nowMs()
    }
    private func gotAck(_ r: inout Reader) {
        let cum = r.u32()
        let bits = UInt64(r.u32()) | UInt64(r.u32()) << 32
        guard cum &- outUna <= outNext &- outUna else { return }
        while outUna != cum { out[outUna] = nil; outUna &+= 1 }
        let top = bits == 0 ? -1 : 63 - bits.leadingZeroBitCount
        let now = nowMs()
        for k in stride(from: -1, to: top + 1, by: 1) {
            let s = cum &+ UInt32(k + 1)
            if k >= 0, bits >> UInt64(k) & 1 == 1 { out[s]?.acked = true }
            else if k < top, let o = out[s], !o.acked, now - o.at > (o.sends > 1 ? _stats.rtt : 15) { resend(s) }
        }
        fill()
    }
    private func gotRel(_ b: [UInt8], _ n: Int) {
        var r = Reader(b, at: Link.head)
        let seq = r.u32()
        ackDue = true
        guard seq &- inNext < Link.window else { return }
        if inn[seq] == nil { inn[seq] = b[(Link.head + 4)..<n] }
        while let d = inn.removeValue(forKey: inNext) { stream.append(contentsOf: d); inNext &+= 1 }
        var off = 0
        while stream.count - off >= 5 {
            var h = Reader(stream, at: off)
            let len = Int(h.u32()), type = h.u8()
            guard stream.count - off >= 5 + len else { break }
            onMessage(type, Array(stream[(off + 5)..<(off + 5 + len)]))
            off += 5 + len
        }
        if off > 0 { stream.removeFirst(off) }
    }

    // MARK: pictures

    private final class Asm {
        let base: UInt32, nd: Int, np: Int, len: Int
        var data: [UInt8], have: [Bool], count = 0, parity: [Int: ArraySlice<UInt8>] = [:], at = 0.0, done = false
        init(base: UInt32, nd: Int, np: Int, len: Int) {
            self.base = base; self.nd = nd; self.np = np; self.len = len
            data = [UInt8](repeating: 0, count: nd * Link.frag)
            have = [Bool](repeating: false, count: nd)
        }
        /// Rebuild what one lost packet in a group took with it.
        func repair(_ g: Int) -> Bool {
            guard let p = parity[g] else { return false }
            var hole = -1
            for k in stride(from: g, to: nd, by: np) where !have[k] { if hole >= 0 { return false }; hole = k }
            if hole < 0 { return false }
            var x = Array(p)
            for k in stride(from: g, to: nd, by: np) where k != hole {
                let o = k * Link.frag
                for j in 0..<Link.frag { x[j] ^= data[o + j] }
            }
            data.replaceSubrange(hole * Link.frag..<(hole + 1) * Link.frag, with: x)
            have[hole] = true
            count += 1
            return true
        }
    }
    private final class Win { var next: UInt32?; var asm: [UInt32: Asm] = [:]; var asked = 0.0; var stuck = 0.0 }
    private var wins: [UInt32: Win] = [:]
    private struct Miss { var since: Double; var asked: Double }
    private var missing: [UInt32: Miss] = [:]
    private var highest: UInt32?
    private var got = 0, lost = 0
    private var delays: [(at: Double, low: Double)] = []
    private var queue = 0.0

    private func gotVideo(_ b: [UInt8], _ n: Int) {
        var r = Reader(b, at: Link.head)
        let base = r.u32(), idx = r.u16(), nd = r.u16(), np = r.u16(), again = r.u8() & 1 == 1
        let win = r.u32(), frame = r.u32(), len = Int(r.u32()), sent = r.u32()
        guard nd > 0, np > 0, idx < nd + np, len <= nd * Link.frag, len > (nd - 1) * Link.frag else { return }
        let now = nowMs(), v = base &+ UInt32(idx)
        lock.withLock { _stats.bytes += n }
        if !again {
            got += 1
            let d = now - Double(sent)
            if let l = delays.last, now - l.at < 1000 { delays[delays.count - 1].low = min(l.low, d) } else { delays.append((now, d)) }
            if delays.count > 15 { delays.removeFirst() }
            queue = max(queue, d - (delays.map(\.low).min() ?? d))
        }
        missing[v] = nil
        if let h = highest {
            let gap = Int32(bitPattern: v &- h)
            if gap > 0 {
                if gap > 1, gap < 4000 { for k in 1..<UInt32(gap) { missing[h &+ k] = Miss(since: now, asked: 0) }; lost += Int(gap) - 1 }
                highest = v
            }
        } else { highest = v }

        let w = wins[win] ?? { let w = Win(); wins[win] = w; return w }()
        if let next = w.next, Int32(bitPattern: frame &- next) < 0 { return }
        let a = w.asm[frame] ?? { let a = Asm(base: base, nd: nd, np: np, len: len); w.asm[frame] = a; return a }()
        guard !a.done, a.nd == nd, a.np == np else { return }
        a.at = now
        let body = b[Link.vhead..<n]
        if idx < nd {
            guard !a.have[idx] else { return }
            a.have[idx] = true
            a.count += 1
            a.data.replaceSubrange(idx * Link.frag..<idx * Link.frag + body.count, with: body)
            if a.count < nd, a.repair(idx % np) { lock.withLock { _stats.repaired += 1 } }
        } else if body.count == Link.frag, a.count < nd {
            a.parity[idx - nd] = body
            if a.repair(idx - nd) { lock.withLock { _stats.repaired += 1 } }
        }
        guard a.count == nd else { return }
        a.done = true
        for k in 0..<UInt32(nd + np) { missing[base &+ k] = nil }
        if a.data[1] == 1 {                     // stands on its own: skip whatever is before it
            w.next = frame
            for f in w.asm.keys where Int32(bitPattern: f &- frame) < 0 {
                let o = w.asm.removeValue(forKey: f)!
                for k in 0..<UInt32(o.nd + o.np) { missing[o.base &+ k] = nil }
            }
        }
        while let next = w.next, let f = w.asm[next], f.done {
            w.asm[next] = nil
            w.next = next &+ 1
            w.stuck = 0
            var h = Reader(f.data)
            let type = h.u8(), key = h.u8() == 1
            let vw = h.u16(), vh = h.u16(), pw = h.u16(), ph = h.u16()
            _ = h.u32()
            let input = h.u32()
            onPicture(Picture(win: win, type: type, key: key, w: vw, h: vh, pw: pw, ph: ph, input: input, body: Data(f.data[h.i..<f.len])))
        }
    }

    private func askWhole(_ win: UInt32) { var w = Writer(); w.u32(win); send("K", w) }

    // MARK: timers

    private var pinged = 0.0, reported = 0.0

    private func tick(_ now: Double) {
        let rtt = stats.rtt == 0 ? 200 : stats.rtt
        var ask: [UInt32] = []
        for (win, w) in wins {
            for a in w.asm.values where !a.done && now - a.at > 30 {            // its tail never came
                for k in 0..<a.nd where !a.have[k] {
                    let v = a.base &+ UInt32(k)
                    if missing[v] == nil { missing[v] = Miss(since: now - 20, asked: 0) }
                }
            }
            if !w.asm.isEmpty {
                if w.stuck == 0 { w.stuck = now }
                if now - w.stuck > rtt * 3 + 300, now - w.asked > rtt * 2 + 300 { w.asked = now; askWhole(win) }
            }
        }
        for (v, m) in missing {
            if now - m.since > 1500 { missing[v] = nil }
            else if now - m.since > 8, m.asked == 0 || now - m.asked > rtt * 1.2 + 20 { missing[v]!.asked = now; ask.append(v) }
        }
        lock.withLock {
            for chunk in stride(from: 0, to: ask.count, by: 250) {
                var w = packet(Kind.nack)
                for v in ask[chunk..<min(chunk + 250, ask.count)] { w.u32(v) }
                put(w)
            }
            _stats.resent += ask.count
            if ackDue {
                ackDue = false
                var w = packet(Kind.ack), bits: UInt64 = 0
                for s in inn.keys { let k = s &- inNext &- 1; if k < 64 { bits |= 1 << UInt64(k) } }
                w.u32(inNext); w.u32(UInt32(truncatingIfNeeded: bits)); w.u32(UInt32(truncatingIfNeeded: bits >> 32))
                put(w)
            }
            for (s, o) in out where !o.acked {
                // Small ones go out twice, 12 ms apart, so a lost key press costs no round trip.
                let wait = o.sends == 1 && o.d.d.count < 300 ? 12 : (rtt * 1.5 + 30) * (o.sends > 3 ? 2 : 1)
                if now - o.at > wait { resend(s) }
            }
            if now - pinged > 400 {
                pinged = now
                var w = packet(Kind.ping)
                withUnsafeBytes(of: now.bitPattern.littleEndian) { w.d.append(contentsOf: $0) }
                put(w)
            }
            if now - reported > 100 {
                reported = now
                var w = packet(Kind.feedback)
                for x in [lost, got, Int(queue), Int(rtt)] { w.u16(UInt16(clamping: x)) }
                put(w)
                _stats.lost += lost
                _stats.queue = queue
                got = 0; lost = 0; queue = 0
            }
        }
    }
}
