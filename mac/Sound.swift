// Plays the sound of the server's apps, with just enough buffer for the network.
import AVFoundation
import os

final class Sound {
    static let frame = 480, rate = 48000.0              // 10 ms frames, stereo
    private static let least = 1920, most = 9600        // what to collect before playing: 40 to 200 ms

    private let engine = AVAudioEngine()
    private let format = AVAudioFormat(standardFormatWithSampleRate: rate, channels: 2)!
    private var source: AVAudioSourceNode!
    private let q = DispatchQueue(label: "sound")
    private var timer: DispatchSourceTimer?

    // Link's thread.
    private var next: UInt32?
    private var converter: AVAudioConverter?
    private let packet: AVAudioCompressedBuffer
    private let pcm: AVAudioPCMBuffer
    private var tail = [Float](repeating: 0, count: frame * 2)

    // Shared with the audio thread, under the lock.
    private var lock = os_unfair_lock_s()
    private let ring = UnsafeMutablePointer<Float>.allocate(capacity: size * 2)
    private static let size = 1 << 15
    private var head = 0, count = 0
    private var want = 7200, level = 0.0                // want: learned from the network's pauses
    private var playing = false, ranDry = false, noted = false, ramp = 0, running = false
    private var low = Int.max, watched = 0              // the least that was left lately: more than a little is only delay
    private var old = 0, fade = 0, excess = 0
    private var lastL: Float = 0, lastR: Float = 0
    private var lastPush = 0.0, driedAt = 0.0, output = 0.0
    private(set) var dry = 0, missed = 0, skipped = 0

    init(silent: Bool) {
        var d = AudioStreamBasicDescription(mSampleRate: Sound.rate, mFormatID: kAudioFormatOpus, mFormatFlags: 0, mBytesPerPacket: 0,
                                            mFramesPerPacket: UInt32(Sound.frame), mBytesPerFrame: 0, mChannelsPerFrame: 2, mBitsPerChannel: 0, mReserved: 0)
        let opus = AVAudioFormat(streamDescription: &d)!
        packet = AVAudioCompressedBuffer(format: opus, packetCapacity: 1, maximumPacketSize: 1500)
        pcm = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(Sound.frame))!
        converter = AVAudioConverter(from: opus, to: format)
        if converter == nil { log("no sound: this Mac can't decode Opus") }
        source = AVAudioSourceNode(format: format) { [unowned self] _, _, n, out in render(Int(n), UnsafeMutableAudioBufferListPointer(out)); return noErr }
        engine.attach(source)
        engine.connect(source, to: engine.mainMixerNode, format: format)
        if silent { engine.mainMixerNode.outputVolume = 0 }
        // Another output was picked, or it changed its format.
        NotificationCenter.default.addObserver(forName: .AVAudioEngineConfigurationChange, object: engine, queue: nil) { [weak self] _ in
            guard let self else { return }
            q.async { if self.isRunning { self.run() } }
        }
        let t = DispatchSource.makeTimerSource(queue: q)
        t.schedule(deadline: .now() + 2, repeating: 2)
        t.setEventHandler { [weak self] in self?.look() }
        t.resume()
        timer = t
    }

    private func locked<T>(_ f: () -> T) -> T { os_unfair_lock_lock(&lock); defer { os_unfair_lock_unlock(&lock) }; return f() }
    private var isRunning: Bool { locked { running } }

    // MARK: engine, on q

    private func run() {
        guard !engine.isRunning else { return }
        engine.prepare()
        do { try engine.start() } catch { log("can't play sound: \(error.localizedDescription)"); locked { running = false } }
    }
    private func look() {
        let now = nowMs()
        let idle = locked { () -> Bool in
            guard running, now - lastPush > 10000 else { return false }
            running = false
            return true
        }
        if idle { engine.stop() } else if isRunning {
            run()
            let l = engine.outputNode.presentationLatency * 1000        // Bluetooth has a lot
            locked { output = l }
        }
    }

    // MARK: link's thread

    /// A new connection counts from another number.
    func reset() { next = nil; converter?.reset() }

    func got(_ r: inout Reader) {
        let newest = r.u32()
        var frames: [(UInt32, ArraySlice<UInt8>)] = []
        for k in 0..<UInt32(r.u8()) {
            let n = r.u16()
            guard n > 0, n <= min(r.left, 1500) else { break }
            frames.append((newest &- k, r.d[r.i..<r.i + n]))
            r.i += n
        }
        for (seq, d) in frames.reversed() {
            let gap = next.map { Int(Int32(bitPattern: seq &- $0)) }
            if let gap, gap < 0, gap > -500 { continue }        // had it already
            let joined = gap.map { $0 >= 0 && $0 < 20 } ?? false
            if joined, gap! > 0 {                               // lost for good: let the last frame fade out
                locked { missed += gap! }
                for _ in 0..<gap! {
                    for i in 0..<tail.count { tail[i] *= 0.5 * Float(tail.count - i) / Float(tail.count) }
                    push(tail, joined: true)
                }
            }
            next = seq &+ 1
            if decode(d) { push(tail, joined: joined) }
        }
    }

    private func decode(_ d: ArraySlice<UInt8>) -> Bool {
        guard let converter else { return false }
        d.withUnsafeBytes { packet.data.copyMemory(from: $0.baseAddress!, byteCount: $0.count) }
        packet.byteLength = UInt32(d.count)
        packet.packetCount = 1
        packet.packetDescriptions![0] = AudioStreamPacketDescription(mStartOffset: 0, mVariableFramesInPacket: 0, mDataByteSize: UInt32(d.count))
        var fed = false, e: NSError?
        pcm.frameLength = 0
        converter.convert(to: pcm, error: &e) { [packet] _, s in
            if fed { s.pointee = .noDataNow; return nil }
            fed = true
            s.pointee = .haveData
            return packet
        }
        let n = Int(pcm.frameLength), l = pcm.floatChannelData![0], r = pcm.floatChannelData![1]
        guard n > 0 else { return false }
        // The first packet can come out short; keep frames whole, with the gap in front.
        let pad = Sound.frame - n
        for i in 0..<Sound.frame { tail[i * 2] = i < pad ? 0 : l[i - pad]; tail[i * 2 + 1] = i < pad ? 0 : r[i - pad] }
        return true
    }

    private func push(_ s: [Float], joined: Bool) {
        let now = nowMs()
        var start = false
        locked {
            if ranDry, !noted {
                noted = true
                if !joined { ranDry = false } else {                                     // the network paused: start with that much next time
                    dry += 1
                    want = min(max(want, Int((now - driedAt) * 48) + Sound.least), Sound.most)
                }
            }
            if count > 28000 { head += count - Sound.most; count = Sound.most; fade = 0; ramp = 0 }     // after a long stall
            else if count > 14400 { excess = count - Sound.most }
            for i in 0..<Sound.frame {
                let at = (head + count + i) & (Sound.size - 1)
                ring[at * 2] = s[i * 2]
                ring[at * 2 + 1] = s[i * 2 + 1]
            }
            count += Sound.frame
            lastPush = now
            if !running { running = true; start = true }
        }
        if start { q.async { self.run() } }
    }

    // MARK: audio thread

    private func render(_ n: Int, _ out: UnsafeMutableAudioBufferListPointer) {
        let l = out[0].mData!.assumingMemoryBound(to: Float.self), r = out[1].mData!.assumingMemoryBound(to: Float.self)
        locked {
            if !playing, count >= max(ranDry ? 2880 : want, n) { playing = true; ranDry = false; noted = false; ramp = 0; fade = 0; low = .max; watched = 0; level = Double(count) }
            if playing, excess > 0 { skip(); excess = 0 }
            for i in 0..<n {
                if playing, count > 0 {
                    let at = (head & (Sound.size - 1)) * 2, g = min(1, Float(ramp) / 96)
                    var x = ring[at], y = ring[at + 1]
                    if fade > 0 {
                        let o = (old & (Sound.size - 1)) * 2, f = Float(fade) / Float(Sound.frame)
                        x += (ring[o] - x) * f
                        y += (ring[o + 1] - y) * f
                        old += 1; fade -= 1
                    }
                    lastL = x * g
                    lastR = y * g
                    head += 1; count -= 1; ramp += 1
                } else {
                    if playing { playing = false; ranDry = true; driedAt = nowMs() }
                    lastL *= 0.985; lastR *= 0.985                // no click
                }
                l[i] = lastL
                r[i] = lastR
            }
            guard playing else { return }
            level += (Double(count) - level) * 0.01
            low = min(low, count)
            watched += n
            if watched > 30 * 48000 {                           // a delay nothing needed for half a minute
                if low > 2400 { excess = low - 1440; want = max(Sound.least, want - excess) }
                low = .max
                watched = 0
            }
        }
    }

    /// Jump ahead by about `excess`, to where the sound looks the same, and blend over. Nothing to hear.
    private func skip() {
        guard fade == 0, count > excess + Sound.frame * 2 else { return }
        var best = excess, most = -Float.infinity
        for d in stride(from: max(1, excess - 240), through: excess + 240, by: 2) {
            var sum: Float = 0, power: Float = 1e-6
            for i in stride(from: 0, to: Sound.frame, by: 4) {
                let a = ring[((head + i) & (Sound.size - 1)) * 2], b = ring[((head + d + i) & (Sound.size - 1)) * 2]
                sum += a * b; power += b * b
            }
            let score = sum / power.squareRoot()
            if score > most { most = score; best = d }
        }
        old = head
        fade = Sound.frame
        head += best
        count -= best
        skipped += best / 48
    }

    // MARK: looking in

    /// How far the sound is behind its arrival, in ms; 0 when nothing plays.
    var delay: Double { locked { nowMs() - lastPush < 1000 ? level / 48 + output : 0 } }
    var text: String {
        let (on, l, o, d, m, k) = locked { (playing, level, output, dry, missed, skipped) }
        return "sound " + (on ? String(format: "%.0f+%.0f ms", l / 48, o) : "off") + "  gaps \(d)  missed \(m)  skipped \(k) ms"
    }
    /// For tests: what is played, to a file, and when each sound after a silence begins.
    func record(_ path: String, _ began: @escaping (Double) -> Void) {
        let f = try? AVAudioFile(forWriting: URL(fileURLWithPath: path), settings: format.settings)
        var quiet = Int.max / 2
        source.installTap(onBus: 0, bufferSize: 1024, format: format) { b, t in
            try? f?.write(from: b)
            for i in 0..<Int(b.frameLength) {
                if abs(b.floatChannelData![0][i]) < 0.02 { quiet += 1; continue }
                if quiet > 12000 { began(Double(AVAudioTime.seconds(forHostTime: t.hostTime)) * 1000 + Double(i) / 48) }
                quiet = 0
            }
        }
    }
    func stopRecording() { source.removeTap(onBus: 0) }
}
