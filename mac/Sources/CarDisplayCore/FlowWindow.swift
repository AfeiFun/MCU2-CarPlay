/// 只允许少量画面在途：车机解码完一帧才回一个确认，所以线路或解码变慢时，
/// 降低的是帧率，而不是越积越久的延迟。往返时间长的线路（例如经中继）需要更多在途画面才跑得满，
/// 所以上限按测到的最短延迟放宽；用最短值而不是平均值，排队造成的延迟就不会让上限继续变大。
public struct FlowWindow {
    public let limits: ClosedRange<Int>
    public let stallTimeout: Double
    private var fastest: Double?
    private var pending: [(sequence: UInt32, sentAt: Double)] = []
    public private(set) var nextSequence: UInt32 = 1
    /// 从送去编码到车机解码完的时间，平滑过。
    public private(set) var latency: Double?

    public init(limits: ClosedRange<Int> = 3 ... 3, stallTimeout: Double = 1.0) {
        self.limits = limits
        self.stallTimeout = stallTimeout
    }

    /// 高延迟线路上争取的帧率。
    static let targetRate = 40.0

    public var limit: Int {
        let wanted = Int(((fastest ?? 0) * Self.targetRate).rounded(.up)) + 2
        return min(max(wanted, limits.lowerBound), limits.upperBound)
    }

    public var isOpen: Bool { pending.count < limit }
    public var inFlight: Int { pending.count }

    /// 开始编码一帧，返回它的序号。
    public mutating func begin(at now: Double) -> UInt32 {
        defer { nextSequence &+= 1 }
        pending.append((nextSequence, now))
        return nextSequence
    }

    /// 编码器没有给出这一帧。
    public mutating func abandon(_ sequence: UInt32) {
        pending.removeAll { $0.sequence == sequence }
    }

    public mutating func shown(_ sequence: UInt32, at now: Double) {
        guard let i = pending.firstIndex(where: { $0.sequence == sequence }) else { return }
        let sample = now - pending[i].sentAt
        latency = latency.map { $0 * 0.9 + sample * 0.1 } ?? sample
        fastest = min(fastest ?? sample, sample)
        pending.removeFirst(i + 1) // 更早的没有确认也不会再有了
    }

    /// 车机很久没有确认：放弃等待，调用者应该从关键帧重新开始。
    public mutating func recoverIfStalled(at now: Double) -> Bool {
        guard let first = pending.first, now - first.sentAt > stallTimeout + 2 * (fastest ?? 0) else { return false }
        reset()
        return true
    }

    /// 从关键帧重新开始，之前的确认不再等。
    public mutating func reset() { pending.removeAll() }
}
