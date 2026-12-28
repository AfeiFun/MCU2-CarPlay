import CoreMedia
import Foundation
import VideoToolbox

/// 低延迟 H.264 硬件编码。车机的 iPhone 投屏用的就是 H.264，这条解码路径已经实车验证过。
final class VideoEncoder {
    struct Frame {
        var keyframe: Bool
        var avcC: Data? // 只有关键帧才带
        var nalus: Data // 4 字节大端长度 + NAL
    }

    private let session: VTCompressionSession

    init(width: Int, height: Int, fps: Int, bitrate: Int) throws {
        var s: VTCompressionSession?
        let spec = [kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: true] as CFDictionary
        let status = VTCompressionSessionCreate(
            allocator: nil, width: Int32(width), height: Int32(height), codecType: kCMVideoCodecType_H264,
            encoderSpecification: spec, imageBufferAttributes: nil, compressedDataAllocator: nil,
            outputCallback: nil, refcon: nil, compressionSessionOut: &s)
        guard status == noErr, let s else {
            throw NSError(domain: NSOSStatusErrorDomain, code: Int(status))
        }
        session = s
        let properties: [CFString: Any] = [
            kVTCompressionPropertyKey_RealTime: true,
            kVTCompressionPropertyKey_ProfileLevel: kVTProfileLevel_H264_High_AutoLevel,
            kVTCompressionPropertyKey_AllowFrameReordering: false,
            kVTCompressionPropertyKey_MaxFrameDelayCount: 0,
            kVTCompressionPropertyKey_ExpectedFrameRate: fps,
            // 关键帧只在开头和车机要求时发；定期插入会让画面周期性地顿一下
            kVTCompressionPropertyKey_MaxKeyFrameInterval: 1 << 30,
            kVTCompressionPropertyKey_AverageBitRate: bitrate,
            // 上限：任意 1 秒内不超过平均的 1.5 倍
            kVTCompressionPropertyKey_DataRateLimits: [bitrate / 8 * 3 / 2, 1],
            kVTCompressionPropertyKey_ColorPrimaries: kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
            kVTCompressionPropertyKey_TransferFunction: kCMFormatDescriptionTransferFunction_ITU_R_709_2,
            kVTCompressionPropertyKey_YCbCrMatrix: kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
        ]
        for (key, value) in properties {
            let rc = VTSessionSetProperty(s, key: key, value: value as CFTypeRef)
            if rc != noErr { log.notice("encoder property \(key as String, privacy: .public): \(rc)") }
        }
        VTCompressionSessionPrepareToEncodeFrames(s)
    }

    deinit { VTCompressionSessionInvalidate(session) }

    /// `done` 在编码器的线程上调用，恰好一次；nil = 这一帧没有编出来。
    func encode(_ image: CVPixelBuffer, at time: CMTime, keyframe: Bool, done: @escaping (Frame?) -> Void) {
        let options = keyframe ? [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary : nil
        let rc = VTCompressionSessionEncodeFrame(
            session, imageBuffer: image, presentationTimeStamp: time, duration: .invalid,
            frameProperties: options, infoFlagsOut: nil) { status, _, sample in
            done(status == noErr ? sample.flatMap(Self.unpack) : nil)
        }
        if rc != noErr { done(nil) }
    }

    private static func unpack(_ sample: CMSampleBuffer) -> Frame? {
        guard let block = CMSampleBufferGetDataBuffer(sample) else { return nil }
        let length = CMBlockBufferGetDataLength(block)
        var nalus = Data(count: length)
        let rc = nalus.withUnsafeMutableBytes {
            CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: length, destination: $0.baseAddress!)
        }
        guard length > 0, rc == noErr else { return nil }
        let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[CFString: Any]]
        let keyframe = attachments?.first?[kCMSampleAttachmentKey_NotSync] as? Bool != true
        let atoms = CMSampleBufferGetFormatDescription(sample).flatMap {
            CMFormatDescriptionGetExtension($0, extensionKey: kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms)
        } as? [String: Any]
        return Frame(keyframe: keyframe, avcC: keyframe ? atoms?["avcC"] as? Data : nil, nalus: nalus)
    }
}
