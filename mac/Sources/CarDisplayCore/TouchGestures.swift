import CoreGraphics
import Foundation

/// 触摸 → 鼠标：点一下是单击，连点两下是双击，按住拖动是拖拽，长按是右键，双指是滚动。
/// 坐标单位是显示器上的点，原点在左上角。
public struct TouchGestures {
    public enum Action: Equatable {
        case move(CGPoint)
        case press(CGPoint, clicks: Int)
        case drag(CGPoint)
        case release(CGPoint, clicks: Int)
        case rightClick(CGPoint)
        case scroll(dx: Double, dy: Double) // 内容跟着手指走
    }

    private enum State {
        case idle
        case pending(start: CGPoint, since: Double)
        case dragging(last: CGPoint, clicks: Int)
        case scrolling(center: CGPoint)
        case finished // 等所有手指离开
    }

    static let slop = 12.0
    static let longPress = 0.6
    static let doubleTapInterval = 0.4
    static let doubleTapDistance = 40.0

    private let size: CGSize
    private var state = State.idle
    private var lastTap: (at: Double, point: CGPoint, clicks: Int)?

    public init(size: CGSize) { self.size = size }

    public mutating func update(_ touches: [Touch], at now: Double) -> [Action] {
        guard !touches.isEmpty else { return cancel() }
        let down = touches.filter(\.down).map(point)
        switch state {
        case .idle:
            guard let p = down.first else { return [] }
            if down.count > 1 {
                state = .scrolling(center: center(down))
                return [.move(center(down))]
            }
            state = .pending(start: p, since: now)
            return [.move(p)]
        case let .pending(start, _):
            if down.count > 1 {
                state = .scrolling(center: center(down))
                return []
            }
            if let p = down.first {
                guard distance(p, start) > Self.slop else { return tick(at: now) }
                let clicks = clickCount(at: start, now)
                state = .dragging(last: p, clicks: clicks)
                return [.press(start, clicks: clicks), .drag(p)]
            }
            state = .idle
            let clicks = clickCount(at: start, now)
            lastTap = (now, start, clicks)
            return [.press(start, clicks: clicks), .release(start, clicks: clicks)]
        case let .dragging(last, clicks):
            // 另一根手指不影响正在进行的拖拽
            if let p = down.min(by: { distance($0, last) < distance($1, last) }) {
                guard p != last else { return [] }
                state = .dragging(last: p, clicks: clicks)
                return [.drag(p)]
            }
            state = .idle
            let end = touches.map(point).min(by: { distance($0, last) < distance($1, last) }) ?? last
            return [.release(end, clicks: clicks)]
        case let .scrolling(old):
            guard down.count > 1 else {
                state = down.isEmpty ? .idle : .finished
                return []
            }
            let new = center(down)
            state = .scrolling(center: new)
            return new == old ? [] : [.scroll(dx: new.x - old.x, dy: new.y - old.y)]
        case .finished:
            if down.isEmpty { state = .idle }
            return []
        }
    }

    /// 手指不动时车机不发消息，长按靠定时调用识别。
    public mutating func tick(at now: Double) -> [Action] {
        guard case let .pending(start, since) = state, now - since >= Self.longPress else { return [] }
        state = .finished
        return [.rightClick(start)]
    }

    /// 手势被取消或连接断开：不能让鼠标键一直按着。
    public mutating func cancel() -> [Action] {
        defer { state = .idle }
        if case let .dragging(last, clicks) = state { return [.release(last, clicks: clicks)] }
        return []
    }

    private func clickCount(at p: CGPoint, _ now: Double) -> Int {
        guard let t = lastTap, now - t.at < Self.doubleTapInterval, distance(p, t.point) < Self.doubleTapDistance
        else { return 1 }
        return t.clicks + 1
    }

    private func point(_ t: Touch) -> CGPoint {
        CGPoint(x: min(t.x * size.width, size.width - 1), y: min(t.y * size.height, size.height - 1))
    }

    private func center(_ p: [CGPoint]) -> CGPoint {
        CGPoint(x: (p[0].x + p[1].x) / 2, y: (p[0].y + p[1].y) / 2)
    }

    private func distance(_ a: CGPoint, _ b: CGPoint) -> Double { hypot(a.x - b.x, a.y - b.y) }
}
