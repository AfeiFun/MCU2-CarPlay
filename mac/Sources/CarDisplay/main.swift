import AppKit
import CarDisplayCore

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.accessory)
app.run()

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private let session = DisplaySession()
    private let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
    private let menu = NSMenu()
    private var status = DisplaySession.Status.searching(.noCable)

    func applicationDidFinishLaunching(_ notification: Notification) {
        menu.delegate = self
        menu.autoenablesItems = false
        item.menu = menu
        session.onStatus = { [weak self] in self?.show($0) }
        show(status)
        session.start()
    }

    func applicationWillTerminate(_ notification: Notification) { session.shutdown() }

    private func show(_ s: DisplaySession.Status) {
        status = s
        var streaming = false
        if case .streaming = s { streaming = true }
        item.button?.image = StatusIcon.image(active: streaming)
        if menu.highlightedItem == nil { rebuild() } // 正在选菜单时不要换掉它
    }

    func menuNeedsUpdate(_ menu: NSMenu) { rebuild() }

    // MARK: - 菜单

    private func rebuild() {
        menu.removeAllItems()
        for line in describe(status) { add(line, nil) }
        if case let .searching(.noAddress(interface)) = status {
            add(L("修复 USB 网络…（需要密码）", "Repair USB Network… (password needed)"), #selector(repairNetwork)).representedObject = interface
        }
        if status == .needsScreenRecording {
            add(L("打开“屏幕录制”设置…", "Open Screen Recording Settings…"), #selector(openRecordingSettings))
        }
        menu.addItem(.separator())

        let sizes = NSMenu()
        for size in Prefs.TextSize.allCases {
            let i = NSMenuItem(title: size.title, action: #selector(chooseSize), keyEquivalent: "")
            i.target = self
            i.representedObject = size.rawValue
            i.state = size == Prefs.textSize ? .on : .off
            sizes.addItem(i)
        }
        add(L("文字大小", "Text Size"), nil, enabled: true).submenu = sizes
        add(L("声音从车机播放", "Play Sound in the Car"), #selector(toggleAudio)).state = Prefs.audio ? .on : .off
        add(L("用车机触屏操作 Mac", "Control the Mac by Touch"), #selector(toggleTouch)).state = Prefs.touch ? .on : .off
        if Prefs.touch, !PointerInjector.permitted {
            add(L("    需要“辅助功能”权限，点此授权…", "    Needs Accessibility permission. Allow…"), #selector(allowTouch))
        }
        let remote = Prefs.remoteHost
        add(remote.isEmpty ? L("通过 Tailscale 连接…", "Connect over Tailscale…")
                           : L("Tailscale：\(remote)…", "Tailscale: \(remote)…"), #selector(editRemote))
        let languages = NSMenu()
        for language in Prefs.Language.allCases {
            let i = NSMenuItem(title: language.title, action: #selector(chooseLanguage), keyEquivalent: "")
            i.target = self
            i.representedObject = language.rawValue
            i.state = language == Prefs.language ? .on : .off
            languages.addItem(i)
        }
        // 两种文字都写上：选错语言后也找得回来
        add("语言 / Language", nil, enabled: true).submenu = languages
        menu.addItem(.separator())
        add(status == .paused ? L("开始连接", "Connect") : L("断开并暂停", "Disconnect"), #selector(togglePause))
        add(L("退出", "Quit"), #selector(NSApplication.terminate), target: NSApp)
    }

    @discardableResult
    private func add(_ title: String, _ action: Selector?, target: AnyObject? = nil, enabled: Bool? = nil) -> NSMenuItem {
        let i = NSMenuItem(title: title, action: action, keyEquivalent: "")
        i.target = target ?? self
        i.isEnabled = enabled ?? (action != nil)
        menu.addItem(i)
        return i
    }

    private func describe(_ s: DisplaySession.Status) -> [String] {
        switch s {
        case .paused: return [L("已暂停", "Paused")]
        case .searching(.noCable):
            return [L("等待连接车机", "Waiting for the car"),
                    L("用数据线把 Mac 接到车机 USB 口，并在车机上打开“投屏”", "Plug the Mac into the car's USB port and open Mirror in the car")]
        case .searching(.cable):
            return [L("已连上车机的 USB", "Connected to the car's USB port"),
                    L("请在车机上打开“投屏”", "Now open Mirror in the car")]
        case .searching(.noAddress):
            return [L("USB 网络已接通，但系统没有分配地址", "USB network is up but has no address")]
        case .searching(.ready): return [L("USB 网络已接通，正在连接…", "USB network is up, connecting…")]
        case .needsScreenRecording:
            return [L("需要“屏幕录制”权限", "Screen Recording permission needed"),
                    L("允许后如果没有反应，请退出并重新打开 CarDisplay", "If nothing happens after allowing it, reopen CarDisplay")]
        case .starting: return [L("正在建立显示器…", "Setting up the display…")]
        case let .streaming(v):
            return [v.byCable ? L("已作为副屏显示（数据线）", "Display active (cable)") : L("已作为副屏显示（Tailscale）", "Display active (Tailscale)"),
                    L("\(v.fps) 帧 · \(v.mbps) Mbps · 延迟 \(v.latencyMS) ms", "\(v.fps) fps · \(v.mbps) Mbps · \(v.latencyMS) ms")]
        case .refused(.busy): return [L("车机正在投屏别的设备", "The car is mirroring another device")]
        case .refused(.version): return [L("车机程序和 CarDisplay 版本不匹配，请一起更新", "Update CarDisplay and the car's software together")]
        case .refused(.stopped): return [L("车机已退出投屏", "The car left Mirror")]
        case let .failed(m): return [L("出错，稍后重试", "Failed, retrying"), m]
        }
    }

    // MARK: - 操作

    @objc private func chooseSize(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String, let size = Prefs.TextSize(rawValue: raw), size != Prefs.textSize else { return }
        Prefs.textSize = size
        session.settingsChanged(reconnect: false)
    }

    @objc private func chooseLanguage(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String, let language = Prefs.Language(rawValue: raw) else { return }
        Prefs.language = language // 菜单每次打开都会重建
    }

    @objc private func toggleAudio() {
        Prefs.audio.toggle()
        session.settingsChanged(reconnect: false)
    }

    @objc private func toggleTouch() {
        Prefs.touch.toggle()
        if Prefs.touch, !PointerInjector.permitted { PointerInjector.askPermission() }
    }

    @objc private func allowTouch() { PointerInjector.askPermission() }

    @objc private func togglePause() { session.setPaused(status != .paused) }

    @objc private func openRecordingSettings() {
        NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture")!)
    }

    @objc private func repairNetwork(_ sender: NSMenuItem) {
        guard let interface = sender.representedObject as? String, let error = USBNetwork.createService(for: interface) else { return }
        let a = NSAlert()
        a.messageText = L("没有修复成功", "Could not repair the network")
        a.informativeText = error
        NSApp.activate()
        a.runModal()
    }

    @objc private func editRemote() {
        let a = NSAlert()
        a.messageText = L("车机的 Tailscale 地址", "The car's Tailscale address")
        a.informativeText = L("没有数据线时，经 Tailscale 连接车机。车机要先装好 Tailscale，并打开“投屏”。\n\n请填 100 开头的地址；填名称时，Mac 上的代理软件可能会把它解析错。留空则只用数据线。",
                              "Used when there is no cable. The car needs Tailscale and has to be in Mirror.\n\nEnter the address starting with 100: proxy apps on the Mac may resolve names wrongly. Leave empty to use the cable only.")
        let field = NSTextField(frame: NSRect(x: 0, y: 0, width: 260, height: 24))
        field.stringValue = Prefs.remoteHost
        field.placeholderString = "100.x.y.z"
        a.accessoryView = field
        a.window.initialFirstResponder = field
        a.addButton(withTitle: L("保存", "Save"))
        a.addButton(withTitle: L("取消", "Cancel"))
        NSApp.activate()
        guard a.runModal() == .alertFirstButtonReturn else { return }
        Prefs.remoteHost = field.stringValue.trimmingCharacters(in: .whitespaces)
        session.settingsChanged(reconnect: true)
    }
}
