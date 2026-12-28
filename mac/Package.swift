// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "CarDisplay",
    platforms: [.macOS("14.0")],
    targets: [
        // 声明 CoreGraphics 里未公开的虚拟显示器类
        .target(name: "CVirtualDisplay", linkerSettings: [.linkedFramework("CoreGraphics")]),
        // 协议、流量控制和手势识别：不碰系统，可以单独测试
        .target(name: "CarDisplayCore", swiftSettings: [.swiftLanguageMode(.v5)]),
        .executableTarget(
            name: "CarDisplay",
            dependencies: ["CVirtualDisplay", "CarDisplayCore"],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
        .testTarget(
            name: "CarDisplayCoreTests",
            dependencies: ["CarDisplayCore"],
            swiftSettings: [.swiftLanguageMode(.v5)]
        ),
    ]
)
