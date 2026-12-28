import CarDisplayCore
import Foundation
import Network

/// 到车机的一条 TCP 连接。回调都在 `queue` 上；`onClosed` 恰好一次。
final class CarLink {
    enum Route: Equatable {
        case cable(interface: String)
        case remote(host: String, port: UInt16)
    }

    let route: Route
    var onReady: (() -> Void)?
    var onMessage: ((CarProtocol.Kind, Data) -> Void)?
    var onClosed: ((String) -> Void)?
    private(set) var lastReceived = uptime()

    private let connection: NWConnection
    private let queue: DispatchQueue
    private var parser = MessageParser()
    private var closed = false

    init(route: Route, queue: DispatchQueue) {
        self.route = route
        self.queue = queue
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        tcp.connectionTimeout = 4
        let parameters = NWParameters(tls: nil, tcp: tcp)
        parameters.preferNoProxies = true
        parameters.serviceClass = .interactiveVideo
        let (host, port): (String, UInt16) = switch route {
        case let .cable(interface): ("fe80::2%\(interface)", CarProtocol.port) // 车机端的固定地址
        case let .remote(host, port): (host, port)
        }
        connection = NWConnection(host: NWEndpoint.Host(host), port: NWEndpoint.Port(rawValue: port)!, using: parameters)
    }

    func start() {
        connection.stateUpdateHandler = { [weak self] state in
            guard let self, !closed else { return }
            switch state {
            case .ready:
                lastReceived = uptime()
                receive()
                onReady?()
            case let .waiting(error), let .failed(error): close("\(error)") // 由上层定时重试
            case .cancelled: close("cancelled")
            default: break
            }
        }
        connection.start(queue: queue)
    }

    func send(_ data: Data) {
        guard !closed else { return }
        connection.send(content: data, completion: .contentProcessed { [weak self] error in
            if let error { self?.close("\(error)") }
        })
    }

    func close(_ reason: String) {
        guard !closed else { return }
        closed = true
        connection.cancel()
        let callback = onClosed
        (onReady, onMessage, onClosed) = (nil, nil, nil)
        callback?(reason)
    }

    private func receive() {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] data, _, end, error in
            guard let self, !closed else { return }
            if let data, !data.isEmpty {
                lastReceived = uptime()
                do {
                    for (kind, payload) in try parser.push(data) { onMessage?(kind, payload) }
                } catch {
                    return close("protocol error")
                }
            }
            if let error { return close("\(error)") }
            if end { return close("closed by the car") }
            receive()
        }
    }
}
