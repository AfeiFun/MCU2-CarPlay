import Foundation
import IOKit
import SystemConfiguration

/// Apple 芯片的 Mac 插到 USB 主机（车机）上时，会变成一块 USB 网卡，对应本机一个平时没有连接的 en 接口。
/// 这里找出这些接口，并看哪一个接通了。
struct USBNetwork {
    enum State: Equatable {
        case noCable
        case cable                     // 主机认出了 Mac，但还没有启用网卡（车机没有进入投屏）
        case noAddress(interface: String) // 网卡通了，但系统没有给它 IPv6 地址
        case ready(interface: String)
    }

    static func state() -> State {
        let store = SCDynamicStoreCreate(nil, "CarDisplay" as CFString, nil, nil)
        for name in interfaces() {
            let link = SCDynamicStoreCopyValue(store, "State:/Network/Interface/\(name)/Link" as CFString) as? [String: Any]
            guard link?["Active"] as? Bool == true else { continue }
            return hasLinkLocalAddress(name) ? .ready(interface: name) : .noAddress(interface: name)
        }
        return cableConnected() ? .cable : .noCable
    }

    /// 设备模式的网卡：上级里有 IOUSBDeviceInterface。普通 USB 网卡没有；私有的 anpi 接口不是 en 开头。
    private static func interfaces() -> [String] {
        services("IOEthernetInterface").compactMap { service in
            guard let name = IORegistryEntryCreateCFProperty(service.id, "BSD Name" as CFString, nil, 0)?
                .takeRetainedValue() as? String, name.hasPrefix("en") else { return nil }
            var node = service.id
            IOObjectRetain(node)
            defer { IOObjectRelease(node) }
            for _ in 0..<4 {
                var parent: io_registry_entry_t = 0
                guard IORegistryEntryGetParentEntry(node, kIOServicePlane, &parent) == KERN_SUCCESS else { return nil }
                IOObjectRelease(node)
                node = parent
                if IOObjectConformsTo(node, "IOUSBDeviceInterface") != 0 { return name }
            }
            return nil
        }.sorted()
    }

    private static func cableConnected() -> Bool {
        services("IOUSBDeviceController").contains { service in
            let s = IORegistryEntryCreateCFProperty(service.id, "CurrentState" as CFString, nil, 0)?
                .takeRetainedValue() as? [String: Any]
            guard let state = s?["DeviceState"] as? String else { return false }
            return state != "Disconnected"
        }
    }

    private static func hasLinkLocalAddress(_ name: String) -> Bool {
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0 else { return false }
        defer { freeifaddrs(list) }
        return sequence(first: list, next: { $0?.pointee.ifa_next }).contains { entry in
            guard let e = entry?.pointee, String(cString: e.ifa_name) == name,
                  let addr = e.ifa_addr, addr.pointee.sa_family == UInt8(AF_INET6) else { return false }
            return addr.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) {
                $0.pointee.sin6_addr.__u6_addr.__u6_addr8.0 == 0xFE && $0.pointee.sin6_addr.__u6_addr.__u6_addr8.1 & 0xC0 == 0x80
            }
        }
    }

    /// 系统不给没有“网络服务”的接口分配地址。为它建一个（默认就是自动配置 IPv6），需要管理员密码。
    static func createService(for interface: String) -> String? {
        guard interface.allSatisfy({ $0.isASCII && ($0.isLetter || $0.isNumber) }) else { return nil }
        let script = "do shell script \"/usr/sbin/networksetup -createnetworkservice 'CarDisplay \(interface)' \(interface)\" with administrator privileges"
        var error: NSDictionary?
        NSAppleScript(source: script)?.executeAndReturnError(&error)
        return error?[NSAppleScript.errorMessage] as? String
    }

    private final class Service {
        let id: io_object_t
        init(_ id: io_object_t) { self.id = id }
        deinit { IOObjectRelease(id) }
    }

    private static func services(_ className: String) -> [Service] {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(className), &iterator) == KERN_SUCCESS else { return [] }
        defer { IOObjectRelease(iterator) }
        var out: [Service] = []
        while case let s = IOIteratorNext(iterator), s != 0 { out.append(Service(s)) }
        return out
    }
}
