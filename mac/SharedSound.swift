// The sound of this Mac's apps whose windows are in use elsewhere: taken from them, silent here, sent as Opus.
import AVFoundation
import CoreAudio

private func caGet<T>(_ obj: AudioObjectID, _ sel: AudioObjectPropertySelector, _ initial: T) -> T? {
    var a = AudioObjectPropertyAddress(mSelector: sel, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
    var v = initial, n = UInt32(MemoryLayout<T>.size)
    return withUnsafeMutablePointer(to: &v) { AudioObjectGetPropertyData(obj, &a, 0, nil, &n, $0) } == noErr ? v : nil
}
/// The app that a helper process, such as a browser's for sound, works for.
private let responsiblePid: (pid_t) -> pid_t = {
    typealias F = @convention(c) (pid_t) -> pid_t
    guard let f = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "responsibility_get_pid_responsible_for_pid") else { return { $0 } }
    return unsafeBitCast(f, to: F.self)
}()

final class SharedSound {
    private static let frame = 480
    private let q = DispatchQueue(label: "serve.sound"), io = DispatchQueue(label: "serve.sound.io", qos: .userInteractive)
    // On q.
    private var timer: DispatchSourceTimer?
    private var pids = Set<pid_t>(), ids: [AudioObjectID] = [], output = "", rate = 0.0
    private var tap = AudioObjectID(0), device = AudioObjectID(0), proc: AudioDeviceIOProcID?
    // On io.
    private var to: Int32 = -1
    private var toStereo: AVAudioConverter?, toOpus: AVAudioConverter?
    private var waiting: [Float] = [], quiet = 1000, seq: UInt32 = 0, sent: [Data] = []
    private let stereo = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: 48000, channels: 2, interleaved: true)!

    /// The sound of these apps goes to that viewer. 0 is everything.
    func play(_ pids: Set<pid_t>, to who: Int32) {
        q.async { [self] in
            io.async { [self] in if to != who { to = who; sent.removeAll() } }
            guard pids != self.pids else { return }
            self.pids = pids
            timer?.cancel(); timer = nil
            if pids.isEmpty { teardown(); ids = []; output = ""; return }
            let t = DispatchSource.makeTimerSource(queue: q)
            t.schedule(deadline: .now(), repeating: .milliseconds(500))
            t.setEventHandler { [weak self] in self?.update() }
            t.resume()
            timer = t
        }
    }

    /// Follows the apps' audio processes and the Mac's output device as they change.
    private func update() {
        let system = AudioObjectID(kAudioObjectSystemObject)
        var a = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyProcessObjectList, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
        var size: UInt32 = 0
        AudioObjectGetPropertyDataSize(system, &a, 0, nil, &size)
        var all = [AudioObjectID](repeating: 0, count: Int(size) / 4)
        guard AudioObjectGetPropertyData(system, &a, 0, nil, &size, &all) == noErr else { return }
        let whole = pids.contains(0), me = getpid()
        // For everything: all but AnyWin, which plays what comes from other computers.
        let now = all.filter { id in
            guard let p = caGet(id, kAudioProcessPropertyPID, pid_t(0)) else { return false }
            return whole ? p == me : pids.contains(p) || pids.contains(responsiblePid(p))
        }.sorted()
        let out = caGet(system, kAudioHardwarePropertyDefaultOutputDevice, AudioObjectID(0)).flatMap { caGet($0, kAudioDevicePropertyDeviceUID, "" as CFString) } as String? ?? ""
        let hz = device == 0 ? rate : caGet(device, kAudioDevicePropertyNominalSampleRate, 0.0) ?? rate
        if now == ids, out == output, hz == rate { return }
        teardown()
        ids = now
        output = out
        if whole || !ids.isEmpty, !out.isEmpty { begin(whole) }
    }
    private func begin(_ whole: Bool) {
        let d = whole ? CATapDescription(stereoGlobalTapButExcludeProcesses: ids) : CATapDescription(stereoMixdownOfProcesses: ids)
        d.uuid = UUID()
        d.isPrivate = true
        d.muteBehavior = .mutedWhenTapped
        guard AudioHardwareCreateProcessTap(d, &tap) == noErr else { tap = 0; output = ""; return }
        let spec: [String: Any] = [
            kAudioAggregateDeviceNameKey: "AnyWin", kAudioAggregateDeviceUIDKey: UUID().uuidString,
            kAudioAggregateDeviceMainSubDeviceKey: output, kAudioAggregateDeviceIsPrivateKey: true,
            kAudioAggregateDeviceIsStackedKey: false, kAudioAggregateDeviceTapAutoStartKey: true,
            kAudioAggregateDeviceSubDeviceListKey: [[kAudioSubDeviceUIDKey: output]],
            kAudioAggregateDeviceTapListKey: [[kAudioSubTapDriftCompensationKey: true, kAudioSubTapUIDKey: d.uuid.uuidString]],
        ]
        guard AudioHardwareCreateAggregateDevice(spec as CFDictionary, &device) == noErr else { device = 0; output = ""; return teardown() }
        // The sound arrives at this device's rate, not the one the tap reports.
        rate = caGet(device, kAudioDevicePropertyNominalSampleRate, 0.0) ?? 48000
        guard let from = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: rate, channels: 2, interleaved: true) else { return teardown() }
        io.async { [self] in toStereo = rate == 48000 ? nil : AVAudioConverter(from: from, to: stereo); waiting.removeAll() }
        let st = AudioDeviceCreateIOProcIDWithBlock(&proc, device, io) { [weak self] _, input, _, _, _ in
            let bufs = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: input))
            guard let self, let b = bufs.last, let p = b.mData, b.mNumberChannels > 0 else { return }
            let ch = Int(b.mNumberChannels), n = Int(b.mDataByteSize) / 4 / ch, f = p.assumingMemoryBound(to: Float32.self)
            guard n > 0, let pcm = AVAudioPCMBuffer(pcmFormat: from, frameCapacity: AVAudioFrameCount(n)) else { return }
            pcm.frameLength = AVAudioFrameCount(n)
            let o = pcm.floatChannelData![0]
            for i in 0..<n { o[i * 2] = f[i * ch]; o[i * 2 + 1] = f[i * ch + min(1, ch - 1)] }
            got(pcm)
        }
        guard st == noErr, AudioDeviceStart(device, proc) == noErr else { output = ""; return teardown() }      // tried again shortly
    }
    private func teardown() {
        if device != 0 {
            if let proc { AudioDeviceStop(device, proc); AudioDeviceDestroyIOProcID(device, proc) }
            AudioHardwareDestroyAggregateDevice(device)
        }
        if tap != 0 { AudioHardwareDestroyProcessTap(tap) }
        device = 0; tap = 0; proc = nil
    }

    // MARK: sending, on io

    private func got(_ b: AVAudioPCMBuffer) {
        var b = b
        if let toStereo {
            guard let o = AVAudioPCMBuffer(pcmFormat: stereo, frameCapacity: AVAudioFrameCount(Double(b.frameLength) * 48000 / b.format.sampleRate) + 32) else { return }
            var given = false
            toStereo.convert(to: o, error: nil) { _, s in
                if given { s.pointee = .noDataNow; return nil }
                given = true
                s.pointee = .haveData
                return b
            }
            b = o
        }
        waiting.append(contentsOf: UnsafeBufferPointer(start: b.floatChannelData![0], count: Int(b.frameLength) * 2))
        let n = SharedSound.frame * 2
        while waiting.count >= n { frame(Array(waiting[..<n])); waiting.removeFirst(n) }
    }
    private func frame(_ s: [Float]) {
        quiet = s.contains { abs($0) > 1e-5 } ? 0 : quiet + 1
        guard quiet < 50, to >= 0 else { return }           // silence costs nothing
        if toOpus == nil {
            var d = AudioStreamBasicDescription(mSampleRate: 48000, mFormatID: kAudioFormatOpus, mFormatFlags: 0, mBytesPerPacket: 0,
                                                mFramesPerPacket: UInt32(SharedSound.frame), mBytesPerFrame: 0, mChannelsPerFrame: 2, mBitsPerChannel: 0, mReserved: 0)
            toOpus = AVAudioFormat(streamDescription: &d).flatMap { AVAudioConverter(from: stereo, to: $0) }
            toOpus?.bitRate = 128000
            if toOpus == nil { log("no sound: this Mac can't encode Opus") }
        }
        guard let toOpus, let pcm = AVAudioPCMBuffer(pcmFormat: stereo, frameCapacity: AVAudioFrameCount(SharedSound.frame)) else { return }
        pcm.frameLength = AVAudioFrameCount(SharedSound.frame)
        s.withUnsafeBufferPointer { pcm.floatChannelData![0].update(from: $0.baseAddress!, count: s.count) }
        let o = AVAudioCompressedBuffer(format: toOpus.outputFormat, packetCapacity: 4, maximumPacketSize: max(toOpus.maximumOutputPacketSize, 400))
        var given = false
        toOpus.convert(to: o, error: nil) { _, st in
            if given { st.pointee = .noDataNow; return nil }
            given = true
            st.pointee = .haveData
            return pcm
        }
        guard let p = o.packetDescriptions else { return }
        for i in 0..<Int(o.packetCount) {
            sent.insert(Data(bytes: o.data + Int(p[i].mStartOffset), count: Int(p[i].mDataByteSize)), at: 0)
            if sent.count > 3 { sent.removeLast() }
            seq &+= 1
            var w = Writer()
            w.u32(seq); w.u8(UInt8(sent.count))
            for d in sent { w.u16(UInt16(d.count)); w.d.append(d) }
            w.d.withUnsafeBytes { net_audio(to, $0.bindMemory(to: UInt8.self).baseAddress, $0.count) }
        }
    }
}
