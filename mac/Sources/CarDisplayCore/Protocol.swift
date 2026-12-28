import Foundation

/// 和车机 carplayd 之间的协议，与 src/mac/mac_display_protocol.h 保持一致。
/// 每条消息：u32 负载长度、u8 类型、u8 标志、u16 零，然后是负载。小端。
public enum CarProtocol {
    public static let port: UInt16 = 47110
    public static let version: UInt16 = 1
    public static let magic: UInt32 = 0x5044_4D54
    public static let headerLength = 8
    public static let maxPayload = 1 << 20 // 车机发来的消息都很小

    public enum Kind: UInt8 {
        case hello = 0x01, videoConfig, videoFrame, audioStart, audio, audioStop, ping
        case welcome = 0x81, frameShown, keyframeRequest, touch, bye, pong
    }

    public enum ByeReason: UInt8 { case stopped = 0, busy, version }

    public static func message(_ kind: Kind, flags: UInt8 = 0, _ payload: Data = Data()) -> Data {
        var d = Data(capacity: headerLength + payload.count)
        d.append(le: UInt32(payload.count))
        d.append(contentsOf: [kind.rawValue, flags, 0, 0])
        d.append(payload)
        return d
    }

    public static func hello(name: String) -> Data {
        var p = Data()
        p.append(le: magic)
        p.append(le: version)
        p.append(contentsOf: name.utf8.prefix(128))
        return message(.hello, p)
    }

    public static func videoConfig(width: Int, height: Int, avcC: Data) -> Data {
        var p = Data([0, 0])
        p.append(le: UInt16(width))
        p.append(le: UInt16(height))
        p.append(avcC)
        return message(.videoConfig, p)
    }

    public static func videoFrame(sequence: UInt32, keyframe: Bool, nalus: Data) -> Data {
        var p = Data(capacity: 4 + nalus.count)
        p.append(le: sequence)
        p.append(nalus)
        return message(.videoFrame, flags: keyframe ? 1 : 0, p)
    }

    public static func audioStart(sampleRate: Int, channels: Int) -> Data {
        var p = Data()
        p.append(le: UInt32(sampleRate))
        p.append(le: UInt16(channels))
        return message(.audioStart, p)
    }
}

public struct Welcome: Equatable {
    public var version, width, height, fps, widthMM, heightMM: Int

    public init?(_ p: Data) {
        guard p.count >= 12 else { return nil }
        let v = (0..<6).map { Int(p.u16(at: $0 * 2)) }
        (version, width, height, fps, widthMM, heightMM) = (v[0], v[1], v[2], v[3], v[4], v[5])
        // 尺寸来自网络，不合理的值不能拿去建显示器
        guard (640...3840).contains(width), (480...2400).contains(height), width % 2 == 0, height % 2 == 0,
              (10...120).contains(fps), widthMM > 0, heightMM > 0 else { return nil }
    }
}

/// 一根手指，坐标是画面的 0...1。
public struct Touch: Equatable {
    public var down: Bool
    public var x, y: Double

    public init(down: Bool, x: Double, y: Double) {
        (self.down, self.x, self.y) = (down, x, y)
    }

    /// 空数组 = 手势被取消。
    public static func parse(_ p: Data) -> [Touch]? {
        guard let n = p.first.map(Int.init), p.count >= 1 + n * 6 else { return nil }
        return (0..<n).map { i in
            let at = 1 + i * 6
            return Touch(down: p.byte(at: at + 1) != 0,
                         x: Double(p.u16(at: at + 2)) / 65535, y: Double(p.u16(at: at + 4)) / 65535)
        }
    }
}

/// 把 TCP 字节流切成消息。
public struct MessageParser {
    public struct Failure: Error {}
    private var buffer = Data()

    public init() {}

    /// 不认识的类型（更新的车机程序）会被跳过。
    public mutating func push(_ data: Data) throws -> [(CarProtocol.Kind, Data)] {
        buffer.append(data)
        var out: [(CarProtocol.Kind, Data)] = []
        while buffer.count >= CarProtocol.headerLength {
            let n = Int(buffer.u32(at: 0))
            guard n <= CarProtocol.maxPayload else { throw Failure() }
            let total = CarProtocol.headerLength + n
            guard buffer.count >= total else { break }
            if let kind = CarProtocol.Kind(rawValue: buffer.byte(at: 4)) {
                out.append((kind, Data(buffer.dropFirst(CarProtocol.headerLength).prefix(n))))
            }
            buffer = Data(buffer.dropFirst(total))
        }
        return out
    }
}

public extension Data {
    mutating func append(le v: UInt16) { append(contentsOf: [UInt8(v & 0xFF), UInt8(v >> 8)]) }
    mutating func append(le v: UInt32) { for s in [0, 8, 16, 24] { append(UInt8((v >> UInt32(s)) & 0xFF)) } }
    func byte(at i: Int) -> UInt8 { self[startIndex + i] }
    func u16(at i: Int) -> UInt16 { UInt16(byte(at: i)) | UInt16(byte(at: i + 1)) << 8 }
    func u32(at i: Int) -> UInt32 { UInt32(u16(at: i)) | UInt32(u16(at: i + 2)) << 16 }
}
