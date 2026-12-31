import CarDisplayCore
import CoreMedia
import Foundation
import ScreenCaptureKit

/// 从找车机到出画面的整个过程。内部状态只在 `queue` 上访问。
final class DisplaySession: @unchecked Sendable {
    struct Stats: Equatable {
        var fps = 0
        var mbps = 0.0
        var latencyMS = 0
        var byCable = true
    }

    enum Status: Equatable {
        case paused
        case searching(USBNetwork.State)
        case needsScreenRecording
        case starting
        case streaming(Stats)
        case refused(CarProtocol.ByeReason)
        case failed(String)
    }

    /// 在主线程调用
    var onStatus: ((Status) -> Void)?

    private let queue = DispatchQueue(label: "cardisplay.session", qos: .userInteractive)
    private var timer: DispatchSourceTimer?
    private var status: Status?
    private var paused = false

    // 连接
    private var link: CarLink?
    private var welcome: Welcome?
    private var nextAttempt = 0.0
    private var attempts = 0
    private var refusedUntil = 0.0
    private var lastPing = 0.0

    // 画面。`generation` 每次开始或结束都变，用来丢弃迟到的异步结果
    private var generation = 0
    private var display: VirtualDisplay?
    private var encoder: VideoEncoder?
    private var capture: ScreenCapture?
    private var activity: NSObjectProtocol?
    private var retryDisplayAt: Double?
    private var askedForRecording = false
    private var window = FlowWindow()
    private var latest: CVPixelBuffer?
    private var latestIsNew = false
    private var needsKeyframe = true
    private var sentConfig: Data?

    // 声音与触摸
    private var audio = AudioSender()
    private var mute: LocalMute?
    private var gestures: TouchGestures?
    private var pointer: PointerInjector?

    // 统计
    private var statsSince = 0.0
    private var statsFrames = 0
    private var statsBytes = 0

    func start() {
        queue.async { [self] in
            // 一打开就申请，不要等到连上车机
            if !CGPreflightScreenCaptureAccess() {
                askedForRecording = true
                CGRequestScreenCaptureAccess()
            }
            let t = DispatchSource.makeTimerSource(queue: queue)
            t.schedule(deadline: .now(), repeating: .milliseconds(100), leeway: .milliseconds(10))
            t.setEventHandler { [weak self] in self?.tick() }
            t.activate()
            timer = t
        }
    }

    /// 退出前调用：鼠标键、静音和虚拟显示器都要还原。
    func shutdown() {
        queue.sync {
            timer?.cancel()
            disconnect("quit")
        }
    }

    func setPaused(_ on: Bool) {
        queue.async { [self] in
            paused = on
            refusedUntil = 0
            nextAttempt = 0
            if on { disconnect("paused") }
            tick()
        }
    }

    /// 文字大小、声音开关或地址变了。
    func settingsChanged(reconnect: Bool) {
        queue.async { [self] in
            if reconnect {
                nextAttempt = 0
                disconnect("settings")
            } else if welcome != nil {
                stopDisplay()
                startDisplay()
            }
        }
    }

    // MARK: - 定时

    private func tick() {
        let now = uptime()
        guard !paused else { return publish(.paused) }
        guard let link else {
            guard now >= nextAttempt else { return }
            nextAttempt = now + 1.5
            return connect()
        }
        perform(gestures?.tick(at: now) ?? [])
        if now - lastPing >= 1 {
            lastPing = now
            if welcome != nil { link.send(CarProtocol.message(.ping)) }
        }
        if now - link.lastReceived > 5 { return link.close("nothing heard from the car") }
        if window.recoverIfStalled(at: now) {
            log.notice("no answer for the frames under way, starting over with a keyframe")
            requestKeyframe()
        }
        if let at = retryDisplayAt, now >= at { startDisplay() }
        if capture != nil, now - statsSince >= 1 {
            let span = now - statsSince
            let s = Stats(fps: Int((Double(statsFrames) / span).rounded()),
                          mbps: (Double(statsBytes) * 8 / span / 1e5).rounded() / 10,
                          latencyMS: Int(((window.latency ?? 0) * 1000).rounded()), byCable: byCable)
            log.debug("\(s.fps) fps, \(s.mbps) Mbit/s, \(s.latencyMS) ms")
            publish(.streaming(s))
            (statsSince, statsFrames, statsBytes) = (now, 0, 0)
        }
    }

    private func publish(_ s: Status) {
        guard s != status else { return }
        status = s
        DispatchQueue.main.async { self.onStatus?(s) }
    }

    // MARK: - 连接

    private var byCable: Bool { if case .cable = link?.route { true } else { false } }

    private func connect() {
        let usb = USBNetwork.state()
        var routes: [CarLink.Route] = []
        if case let .ready(interface) = usb { routes.append(.cable(interface: interface)) }
        if let remote = Self.remoteRoute(Prefs.remoteHost) { routes.append(remote) }
        if uptime() >= refusedUntil { publish(.searching(usb)) }
        guard !routes.isEmpty else { return }
        let l = CarLink(route: routes[attempts % routes.count], queue: queue)
        attempts += 1
        l.onReady = { [weak l] in
            log.notice("connected to the car")
            l?.send(CarProtocol.hello(name: Host.current().localizedName ?? "Mac"))
        }
        l.onMessage = { [weak self] kind, payload in self?.handle(kind, payload) }
        l.onClosed = { [weak self] reason in
            guard let self else { return }
            log.info("link closed: \(reason, privacy: .public)")
            stopDisplay()
            welcome = nil
            link = nil
        }
        link = l
        l.start()
    }

    static func remoteRoute(_ text: String) -> CarLink.Route? {
        let t = text.trimmingCharacters(in: .whitespaces)
        guard !t.isEmpty else { return nil }
        let parts = t.split(separator: ":", omittingEmptySubsequences: false)
        if parts.count == 2, let port = UInt16(parts[1]), port > 0, !parts[0].isEmpty {
            return .remote(host: String(parts[0]), port: port)
        }
        return .remote(host: t, port: CarProtocol.port)
    }

    private func disconnect(_ reason: String) {
        if let link { link.close(reason) } else { stopDisplay() }
    }

    private func handle(_ kind: CarProtocol.Kind, _ payload: Data) {
        switch kind {
        case .welcome:
            guard welcome == nil, let w = Welcome(payload) else { link?.close("bad welcome"); return }
            log.notice("the car's display: \(w.width)x\(w.height) at \(w.fps) fps")
            welcome = w
            startDisplay()
        case .frameShown:
            guard payload.count >= 4 else { return }
            window.shown(payload.u32(at: 0), at: uptime())
            pump()
        case .keyframeRequest:
            requestKeyframe()
        case .touch:
            guard Prefs.touch, let touches = Touch.parse(payload) else { return }
            perform(gestures?.update(touches, at: uptime()) ?? [])
        case .bye:
            let reason = payload.first.flatMap(CarProtocol.ByeReason.init) ?? .stopped
            if reason != .stopped {
                refusedUntil = uptime() + 10
                publish(.refused(reason))
            }
            nextAttempt = uptime() + 2
            link?.close("the car said goodbye")
        default: break
        }
    }

    private func perform(_ actions: [TouchGestures.Action]) {
        actions.forEach { pointer?.perform($0) }
    }

    // MARK: - 画面

    private func startDisplay() {
        retryDisplayAt = nil
        guard let w = welcome, display == nil else { return }
        guard CGPreflightScreenCaptureAccess() else {
            if !askedForRecording {
                askedForRecording = true
                CGRequestScreenCaptureAccess()
            }
            publish(.needsScreenRecording)
            retryDisplayAt = uptime() + 2
            return
        }
        publish(.starting)
        generation += 1
        let g = generation
        do {
            guard let d = VirtualDisplay(name: "Tesla", width: w.width, height: w.height, fps: w.fps,
                                         sizeMM: CGSize(width: w.widthMM, height: w.heightMM), scale: Prefs.textSize.scale)
            else { return fail(L("这个 macOS 版本不能创建虚拟显示器", "This macOS version cannot create a virtual display")) }
            // USB 2.0 实际能跑两三百 Mbps，40 Mbps 时文字边缘已经很清楚；走 Wi-Fi 要省着用
            encoder = try VideoEncoder(width: w.width, height: w.height, fps: w.fps, bitrate: byCable ? 40_000_000 : 15_000_000)
            display = d
        } catch {
            return fail(error.localizedDescription)
        }
        // 在途越少延迟越低；数据线往返不到 1 ms，3 帧就够，走网络要多留一些
        window = byCable ? FlowWindow(limits: 3 ... 3) : FlowWindow(limits: 6 ... 30, stallTimeout: 5)
        (latest, latestIsNew, needsKeyframe, sentConfig) = (nil, false, true, nil)
        audio = AudioSender()
        let withAudio = Prefs.audio
        let c = ScreenCapture(queue: queue)
        c.onImage = { [weak self] image in
            guard let self, g == generation else { return }
            latest = image
            latestIsNew = true
            pump()
        }
        c.onAudio = { [weak self] sample in
            guard let self, g == generation else { return }
            for out in audio.process(sample, at: uptime()) {
                switch out {
                case .start: link?.send(CarProtocol.audioStart(sampleRate: ScreenCapture.sampleRate, channels: 2))
                case let .pcm(d): link?.send(CarProtocol.message(.audio, d))
                case .stop: link?.send(CarProtocol.message(.audioStop))
                }
            }
        }
        c.onStopped = { [weak self] error in
            guard let self, g == generation else { return }
            log.error("capture stopped: \(error.localizedDescription, privacy: .public)")
            if (error as? SCStreamError)?.code == .userStopped {
                // 在系统的录屏菜单里点了停止：不要自作主张再开
                paused = true
                disconnect("stopped by the user")
            } else {
                fail(error.localizedDescription)
            }
        }
        guard let display else { return }
        let id = display.id
        Task { [weak self, queue] in
            var failure: Error?
            do {
                try await display.selectMode()
                try await c.start(display: id, width: w.width, height: w.height, fps: w.fps, audio: withAudio)
            } catch { failure = error }
            queue.async { [failure] in
                guard let self, g == self.generation else { return c.stop() }
                self.captureStarted(c, display: id, audio: withAudio, failure: failure)
            }
        }
    }

    private func captureStarted(_ c: ScreenCapture, display id: CGDirectDisplayID, audio: Bool, failure: Error?) {
        if let failure {
            c.stop()
            return fail(failure.localizedDescription)
        }
        log.notice("streaming display \(id)")
        capture = c
        gestures = TouchGestures(size: CGDisplayBounds(id).size)
        pointer = PointerInjector(display: id)
        if audio { mute = LocalMute() }
        activity = ProcessInfo.processInfo.beginActivity(
            options: [.userInitiated, .idleDisplaySleepDisabled, .idleSystemSleepDisabled], reason: "Showing a display in the car")
        (statsSince, statsFrames, statsBytes) = (uptime(), 0, 0)
    }

    private func fail(_ message: String) {
        log.error("display failed: \(message, privacy: .public)")
        stopDisplay()
        publish(.failed(message))
        retryDisplayAt = uptime() + 5
    }

    private func stopDisplay() {
        generation += 1
        retryDisplayAt = nil
        perform(gestures?.cancel() ?? [])
        capture?.stop()
        window.reset()
        if capture != nil, Prefs.audio || mute != nil { link?.send(CarProtocol.message(.audioStop)) }
        if let activity { ProcessInfo.processInfo.endActivity(activity) }
        (capture, encoder, display, latest, gestures, pointer, mute, activity) = (nil, nil, nil, nil, nil, nil, nil, nil)
    }

    private func requestKeyframe() {
        needsKeyframe = true
        window.reset()
        latestIsNew = latest != nil // 画面静止时也要重发一张
        pump()
    }

    private func pump() {
        guard latestIsNew, window.isOpen, let latest, let encoder else { return }
        latestIsNew = false
        let g = generation
        let now = uptime()
        let sequence = window.begin(at: now)
        let keyframe = needsKeyframe
        needsKeyframe = false
        encoder.encode(latest, at: CMTime(seconds: now, preferredTimescale: 1_000_000), keyframe: keyframe) { [weak self, queue] frame in
            queue.async { self?.send(frame, sequence: sequence, generation: g) }
        }
    }

    private func send(_ frame: VideoEncoder.Frame?, sequence: UInt32, generation g: Int) {
        guard g == generation, let link, let welcome else { return }
        guard let frame else {
            window.abandon(sequence)
            needsKeyframe = true
            return
        }
        if let avcC = frame.avcC, avcC != sentConfig {
            sentConfig = avcC
            link.send(CarProtocol.videoConfig(width: welcome.width, height: welcome.height, avcC: avcC))
        }
        statsFrames += 1
        statsBytes += frame.nalus.count
        link.send(CarProtocol.videoFrame(sequence: sequence, keyframe: frame.keyframe, nalus: frame.nalus))
    }
}
