import AppKit

/// 菜单栏图标：屏幕里一个 T 形标。没有投屏时是线框，投屏时屏幕变成实心、T 镂空。
enum StatusIcon {
    static func image(active: Bool) -> NSImage {
        let image = NSImage(size: NSSize(width: 23, height: 17), flipped: true) { _ in
            NSColor.black.set()
            if active {
                let screen = NSBezierPath(roundedRect: NSRect(x: 0.5, y: 0.5, width: 22, height: 16), xRadius: 3.5, yRadius: 3.5)
                screen.fill()
                NSGraphicsContext.current?.compositingOperation = .destinationOut
            } else {
                let screen = NSBezierPath(roundedRect: NSRect(x: 1.25, y: 1.25, width: 20.5, height: 14.5), xRadius: 2.75, yRadius: 2.75)
                screen.lineWidth = 1.5
                screen.stroke()
            }
            mark().fill()
            return true
        }
        image.isTemplate = true // 颜色由系统按菜单栏深浅决定
        image.accessibilityDescription = "CarDisplay"
        return image
    }

    private static func mark() -> NSBezierPath {
        func p(_ x: Double, _ y: Double) -> NSPoint { NSPoint(x: x, y: y) }
        let path = NSBezierPath()
        // 上面的弧
        path.move(to: p(5.9, 4.6))
        path.curve(to: p(17.1, 4.6), controlPoint1: p(9.4, 3.2), controlPoint2: p(13.6, 3.2))
        path.line(to: p(16.7, 5.7))
        path.curve(to: p(6.3, 5.7), controlPoint1: p(13.5, 4.4), controlPoint2: p(9.5, 4.4))
        path.close()
        // 下面的 T
        path.move(to: p(6.7, 6.7))
        path.curve(to: p(16.3, 6.7), controlPoint1: p(9.7, 5.5), controlPoint2: p(13.3, 5.5))
        path.curve(to: p(13.3, 8.0), controlPoint1: p(15.9, 7.6), controlPoint2: p(14.9, 7.9))
        path.line(to: p(11.5, 14))
        path.line(to: p(9.7, 8.0))
        path.curve(to: p(6.7, 6.7), controlPoint1: p(8.1, 7.9), controlPoint2: p(7.1, 7.6))
        path.close()
        return path
    }
}
