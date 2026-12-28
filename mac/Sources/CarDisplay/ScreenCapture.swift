import CoreMedia
import Foundation
import ScreenCaptureKit

/// 采集一块显示器，可选连同系统声音。回调都在 `queue` 上。
final class ScreenCapture: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
    var onImage: ((CVPixelBuffer) -> Void)?
    var onAudio: ((CMSampleBuffer) -> Void)?
    var onStopped: ((Error) -> Void)?

    private let queue: DispatchQueue
    private var stream: SCStream?

    init(queue: DispatchQueue) { self.queue = queue }

    static let sampleRate = 48000

    func start(display id: CGDirectDisplayID, width: Int, height: Int, fps: Int, audio: Bool) async throws {
        // 刚建好的显示器要过一会儿才会出现在列表里
        var target: SCDisplay?
        for _ in 0..<30 {
            let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
            target = content.displays.first { $0.displayID == id }
            if target != nil { break }
            try await Task.sleep(for: .milliseconds(100))
        }
        guard let target else { throw CocoaError(.featureUnsupported) }

        let c = SCStreamConfiguration()
        c.width = width
        c.height = height
        // 间隔正好写成 1/fps 时，采集会因为时间抖动隔帧丢弃；帧率上限由显示器自己的刷新率保证
        c.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(fps * 2))
        c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        c.colorMatrix = CGDisplayStream.yCbCrMatrix_ITU_R_709_2
        c.colorSpaceName = CGColorSpace.sRGB
        c.queueDepth = 6
        c.showsCursor = true
        c.capturesAudio = audio
        c.sampleRate = Self.sampleRate
        c.channelCount = 2
        c.excludesCurrentProcessAudio = true

        let stream = SCStream(filter: SCContentFilter(display: target, excludingWindows: []), configuration: c, delegate: self)
        try stream.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
        if audio { try stream.addStreamOutput(self, type: .audio, sampleHandlerQueue: queue) }
        try await stream.startCapture()
        self.stream = stream
    }

    func stop() {
        (onImage, onAudio, onStopped) = (nil, nil, nil)
        let s = stream
        stream = nil
        s?.stopCapture { _ in _ = s }
    }

    func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
        guard sample.isValid else { return }
        if type == .audio {
            onAudio?(sample)
            return
        }
        // 画面没有变化时也会有回调，但不带图像
        guard let info = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
              let raw = info.first?[.status] as? Int, SCFrameStatus(rawValue: raw) == .complete,
              let image = sample.imageBuffer else { return }
        onImage?(image)
    }

    func stream(_ stream: SCStream, didStopWithError error: Error) {
        queue.async { self.onStopped?(error) }
    }
}
