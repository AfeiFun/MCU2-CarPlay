import Foundation
import os

let log = Logger(subsystem: "io.github.afeifun.cardisplay", category: "main")

/// 界面只有中英文两种，默认跟随系统语言，也可以在菜单里指定。
func L(_ zh: String, _ en: String) -> String {
    switch Prefs.language {
    case .system: Locale.preferredLanguages.first?.hasPrefix("zh") == true ? zh : en
    case .chinese: zh
    case .english: en
    }
}

/// 单调时钟，秒。
func uptime() -> Double { ProcessInfo.processInfo.systemUptime }

enum Prefs {
    private static let d = UserDefaults.standard

    enum Language: String, CaseIterable {
        case system, chinese = "zh", english = "en"
        var title: String {
            switch self {
            case .system: L("跟随系统", "Same as System")
            case .chinese: "简体中文"
            case .english: "English"
            }
        }
    }

    static var language: Language {
        get { d.string(forKey: "language").flatMap(Language.init) ?? .system }
        set { d.set(newValue.rawValue, forKey: "language") }
    }

    enum TextSize: String, CaseIterable {
        case standard, larger, largest
        /// 显示器的“看起来像”宽度占画面像素的比例。小于 1 时用 HiDPI 渲染，再缩到车机的像素。
        var scale: Double { [.standard: 1, .larger: 0.75, .largest: 2.0 / 3][self]! }
        var title: String {
            switch self {
            case .standard: L("标准", "Standard")
            case .larger: L("较大", "Larger")
            case .largest: L("最大", "Largest")
            }
        }
    }

    static var textSize: TextSize {
        get { d.string(forKey: "textSize").flatMap(TextSize.init) ?? .standard }
        set { d.set(newValue.rawValue, forKey: "textSize") }
    }
    /// 默认关：打开后 Mac 本机会静音，声音改从车机播放。
    static var audio: Bool {
        get { d.bool(forKey: "audio") }
        set { d.set(newValue, forKey: "audio") }
    }
    static var touch: Bool {
        get { d.object(forKey: "touch") as? Bool ?? true }
        set { d.set(newValue, forKey: "touch") }
    }
    /// 车机的 Tailscale 名称或地址，可带端口；空 = 只用数据线。
    static var remoteHost: String {
        get { d.string(forKey: "remoteHost") ?? "" }
        set { d.set(newValue, forKey: "remoteHost") }
    }
}
