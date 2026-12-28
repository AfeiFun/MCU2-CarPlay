import AVFoundation
import CoreAudio
import CoreMedia

/// 系统声音 → 车机要的交错 16 位 PCM。没有声音时不占用车机的播放通道，车上的音乐可以照常放。
struct AudioSender {
    enum Output { case start, pcm(Data), stop }

    private static let quietBeforeStop = 3.0
    private var playing = false
    private var lastLoud = 0.0

    mutating func process(_ sample: CMSampleBuffer, at now: Double) -> [Output] {
        guard let pcm = Self.interleaved(sample) else { return [] }
        let loud = pcm.contains { $0 != 0 }
        if loud { lastLoud = now }
        if !playing {
            guard loud else { return [] }
            playing = true
            return [.start, .pcm(Self.bytes(pcm))]
        }
        if now - lastLoud > Self.quietBeforeStop {
            playing = false
            return [.stop]
        }
        return [.pcm(Self.bytes(pcm))]
    }

    private static func bytes(_ pcm: [Int16]) -> Data { pcm.withUnsafeBytes { Data($0) } } // Mac 是小端

    private static func interleaved(_ sample: CMSampleBuffer) -> [Int16]? {
        let frames = CMSampleBufferGetNumSamples(sample)
        guard frames > 0, let asbd = sample.formatDescription?.audioStreamBasicDescription,
              asbd.mFormatFlags & kAudioFormatFlagIsFloat != 0, asbd.mBitsPerChannel == 32 else { return nil }
        let planar = asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved != 0
        return try? sample.withAudioBufferList { list, _ in
            var out = [Int16](repeating: 0, count: frames * 2)
            for channel in 0..<2 {
                let buffer = list[planar ? min(channel, list.count - 1) : 0]
                let stride = planar ? 1 : Int(buffer.mNumberChannels)
                let offset = planar ? 0 : min(channel, stride - 1)
                guard let p = buffer.mData?.assumingMemoryBound(to: Float.self) else { return nil }
                let available = Int(buffer.mDataByteSize) / 4 / stride
                for i in 0..<min(frames, available) {
                    out[i * 2 + channel] = Int16(max(-1, min(1, p[i * stride + offset])) * 32767)
                }
            }
            return out
        }
    }
}

/// 声音从车机播放期间，把 Mac 默认输出设备静音，结束时恢复。用户自己静音过的不去动。
final class LocalMute {
    private var device: AudioDeviceID?
    private static var address = AudioObjectPropertyAddress(
        mSelector: kAudioDevicePropertyMute, mScope: kAudioDevicePropertyScopeOutput, mElement: kAudioObjectPropertyElementMain)

    init() {
        var id = AudioDeviceID(0)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var a = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice, mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain)
        guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a, 0, nil, &size, &id) == noErr else { return }
        var muted = UInt32(0)
        size = 4
        guard AudioObjectGetPropertyData(id, &Self.address, 0, nil, &size, &muted) == noErr, muted == 0 else { return }
        if Self.set(id, true) { device = id }
    }

    deinit { if let device { _ = Self.set(device, false) } }

    private static func set(_ id: AudioDeviceID, _ on: Bool) -> Bool {
        var v = UInt32(on ? 1 : 0)
        return AudioObjectSetPropertyData(id, &address, 0, nil, 4, &v) == noErr
    }
}
