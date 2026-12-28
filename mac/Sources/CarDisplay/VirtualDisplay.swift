import CVirtualDisplay
import CoreGraphics
import Foundation

/// 一块虚拟显示器，对象在它就在。
final class VirtualDisplay: @unchecked Sendable {
    private let display: CGVirtualDisplay
    private let points: (width: Int, height: Int)
    private let pixelWidth: Int
    var id: CGDirectDisplayID { display.displayID }

    /// `scale` 小于 1 时用 HiDPI：桌面的点数变少（文字变大），但仍按两倍像素渲染，画面不糊。
    init?(name: String, width: Int, height: Int, fps: Int, sizeMM: CGSize, scale: Double) {
        let hiDPI = scale < 1
        // 点数取偶数；HiDPI 的像素是点数的两倍
        let w = Int(Double(width) * scale / 2) * 2, h = Int(Double(height) * scale / 2) * 2
        let descriptor = CGVirtualDisplayDescriptor()
        descriptor.queue = .main
        descriptor.name = name
        // 编号固定，系统才会记住这块屏的排列位置；不同文字大小算不同的屏
        descriptor.vendorID = 0x7E51
        descriptor.productID = 0x0CD1
        descriptor.serialNum = UInt32(w)
        descriptor.maxPixelsWide = UInt32(hiDPI ? w * 2 : w)
        descriptor.maxPixelsHigh = UInt32(hiDPI ? h * 2 : h)
        descriptor.sizeInMillimeters = sizeMM
        // sRGB
        descriptor.redPrimary = CGPoint(x: 0.64, y: 0.33)
        descriptor.greenPrimary = CGPoint(x: 0.30, y: 0.60)
        descriptor.bluePrimary = CGPoint(x: 0.15, y: 0.06)
        descriptor.whitePoint = CGPoint(x: 0.3127, y: 0.3290)

        guard let display = CGVirtualDisplay(descriptor: descriptor) else { return nil }
        let settings = CGVirtualDisplaySettings()
        settings.hiDPI = hiDPI ? 1 : 0
        settings.modes = [CGVirtualDisplayMode(width: UInt32(w), height: UInt32(h), refreshRate: Double(fps))]
        guard display.apply(settings), display.displayID != 0 else { return nil }
        self.display = display
        points = (w, h)
        pixelWidth = hiDPI ? w * 2 : w
    }

    /// 系统会自己挑一个默认模式，常常只有一半大小（1920×1200 的屏变成 960×600），所以要明确选定。
    func selectMode() async throws {
        for attempt in 0..<50 {
            if attempt > 0 { try await Task.sleep(for: .milliseconds(100)) }
            if let now = CGDisplayCopyDisplayMode(id), matches(now), Int(CGDisplayBounds(id).width) == points.width { return }
            let options = [kCGDisplayShowDuplicateLowResolutionModes: true] as CFDictionary
            guard let modes = CGDisplayCopyAllDisplayModes(id, options) as? [CGDisplayMode],
                  let wanted = modes.first(where: matches) else { continue } // 刚建好，还没有上线
            CGDisplaySetDisplayMode(id, wanted, nil)
        }
        throw CocoaError(.featureUnsupported)
    }

    private func matches(_ m: CGDisplayMode) -> Bool {
        m.width == points.width && m.height == points.height && m.pixelWidth == pixelWidth
    }
}
