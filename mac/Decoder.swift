// HEVC from the link to pictures on the GPU.
import CoreVideo
import Foundation
import VideoToolbox

final class Decoder {
    private var session: VTDecompressionSession?
    private var format: CMVideoFormatDescription?
    private var sets: [Data] = []
    private let out: (CVPixelBuffer, Picture) -> Void
    private let failed: () -> Void

    init(out: @escaping (CVPixelBuffer, Picture) -> Void, failed: @escaping () -> Void) { self.out = out; self.failed = failed }
    deinit { if let session { VTDecompressionSessionInvalidate(session) } }

    func decode(_ p: Picture) {
        var params: [Data] = [], sample = Data(capacity: p.body.count + 16)
        p.body.withUnsafeBytes { (b: UnsafeRawBufferPointer) in
            let n = b.count
            var starts: [(code: Int, nal: Int)] = []
            var i = 0
            while i + 3 <= n {
                if b[i + 2] > 1 { i += 3; continue }
                if b[i] == 0, b[i + 1] == 0, b[i + 2] == 1 { starts.append((i > 0 && b[i - 1] == 0 ? i - 1 : i, i + 3)); i += 3 } else { i += 1 }
            }
            for (k, s) in starts.enumerated() {
                let end = k + 1 < starts.count ? starts[k + 1].code : n
                guard end > s.nal else { continue }
                let nal = UnsafeRawBufferPointer(rebasing: b[s.nal..<end])
                switch nal[0] >> 1 & 0x3f {
                case 32, 33, 34: params.append(Data(nal))
                default:
                    withUnsafeBytes(of: UInt32(nal.count).bigEndian) { sample.append(contentsOf: $0) }
                    sample.append(contentsOf: nal)
                }
            }
        }
        if params.count >= 3, params != sets || session == nil { open(params) }
        guard let session, let format, !sample.isEmpty else { failed(); return }

        var block: CMBlockBuffer?, buffer: CMSampleBuffer?
        let len = sample.count
        guard CMBlockBufferCreateWithMemoryBlock(allocator: nil, memoryBlock: nil, blockLength: len, blockAllocator: nil, customBlockSource: nil,
                                                 offsetToData: 0, dataLength: len, flags: kCMBlockBufferAssureMemoryNowFlag, blockBufferOut: &block) == 0, let block,
              sample.withUnsafeBytes({ CMBlockBufferReplaceDataBytes(with: $0.baseAddress!, blockBuffer: block, offsetIntoDestination: 0, dataLength: len) }) == 0
        else { return }
        var size = len
        guard CMSampleBufferCreateReady(allocator: nil, dataBuffer: block, formatDescription: format, sampleCount: 1, sampleTimingEntryCount: 0, sampleTimingArray: nil,
                                        sampleSizeEntryCount: 1, sampleSizeArray: &size, sampleBufferOut: &buffer) == 0, let buffer else { return }
        let r = VTDecompressionSessionDecodeFrame(session, sampleBuffer: buffer, flags: [._EnableAsynchronousDecompression, ._1xRealTimePlayback], infoFlagsOut: nil) { [weak self] status, _, image, _, _ in
            guard let self else { return }
            if status == 0, let image { self.out(image, p) } else { self.failed() }
        }
        if r != 0 { close(); failed() }
    }

    private func close() {
        if let session { VTDecompressionSessionInvalidate(session) }
        session = nil
        sets = []
    }

    private func open(_ params: [Data]) {
        if let session { VTDecompressionSessionWaitForAsynchronousFrames(session) }
        close()
        let raw = params.map { [UInt8]($0) }
        var f: CMFormatDescription?
        let copies = raw.map { a -> UnsafeMutablePointer<UInt8> in let p = UnsafeMutablePointer<UInt8>.allocate(capacity: a.count); p.initialize(from: a, count: a.count); return p }
        defer { copies.forEach { $0.deallocate() } }
        let status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(allocator: nil, parameterSetCount: raw.count, parameterSetPointers: copies.map { UnsafePointer($0) },
                                                                        parameterSetSizes: raw.map(\.count), nalUnitHeaderLength: 4, extensions: nil, formatDescriptionOut: &f)
        guard status == 0, let f else { log("bad video format: \(status)"); return }
        let want = [kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_32BGRA, kCVPixelBufferIOSurfacePropertiesKey: [:], kCVPixelBufferMetalCompatibilityKey: true] as CFDictionary
        var s: VTDecompressionSession?
        let made = VTDecompressionSessionCreate(allocator: nil, formatDescription: f, decoderSpecification: nil, imageBufferAttributes: want, outputCallback: nil, decompressionSessionOut: &s)
        guard made == 0, let s else { log("can't start the video decoder: \(made)"); return }
        VTSessionSetProperty(s, key: kVTDecompressionPropertyKey_RealTime, value: kCFBooleanTrue)
        var hw: CFTypeRef?
        VTSessionCopyProperty(s, key: kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, allocator: nil, valueOut: &hw)
        log("video decoder: hardware \((hw as? Bool) ?? false)")
        session = s
        format = f
        sets = params
    }
}
