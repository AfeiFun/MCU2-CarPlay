import ApplicationServices
import CarDisplayCore

/// 把手势变成这块显示器上的鼠标事件。需要“辅助功能”权限。
final class PointerInjector {
    private let display: CGDirectDisplayID
    private let source = CGEventSource(stateID: .hidSystemState)

    init(display: CGDirectDisplayID) { self.display = display }

    static var permitted: Bool { AXIsProcessTrusted() }
    static func askPermission() {
        _ = AXIsProcessTrustedWithOptions([kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary)
    }

    func perform(_ action: TouchGestures.Action) {
        switch action {
        case let .move(p): post(.mouseMoved, p)
        case let .press(p, clicks): post(.leftMouseDown, p, clicks: clicks)
        case let .drag(p): post(.leftMouseDragged, p)
        case let .release(p, clicks): post(.leftMouseUp, p, clicks: clicks)
        case let .rightClick(p):
            post(.rightMouseDown, p, button: .right, clicks: 1)
            post(.rightMouseUp, p, button: .right, clicks: 1)
        case let .scroll(dx, dy):
            CGEvent(scrollWheelEvent2Source: source, units: .pixel, wheelCount: 2,
                    wheel1: Int32(dy.rounded()), wheel2: Int32(dx.rounded()), wheel3: 0)?.post(tap: .cghidEventTap)
        }
    }

    private func post(_ type: CGEventType, _ p: CGPoint, button: CGMouseButton = .left, clicks: Int = 0) {
        let origin = CGDisplayBounds(display).origin // 用户可能随时改排列
        let at = CGPoint(x: origin.x + p.x, y: origin.y + p.y)
        guard let e = CGEvent(mouseEventSource: source, mouseType: type, mouseCursorPosition: at, mouseButton: button) else { return }
        if clicks > 0 { e.setIntegerValueField(.mouseEventClickState, value: Int64(clicks)) }
        e.post(tap: .cghidEventTap)
    }
}
