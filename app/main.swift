import Cocoa
import Foundation

// MARK: - Palette matching Windows CN-WoW Patcher v1.11.0
private extension NSColor {
    static let bgDark     = NSColor(srgbRed: 0x16/255.0, green: 0x17/255.0, blue: 0x1D/255.0, alpha: 1)
    static let panelDark  = NSColor(srgbRed: 0x1E/255.0, green: 0x20/255.0, blue: 0x26/255.0, alpha: 1)
    static let borderDark = NSColor(srgbRed: 0x2C/255.0, green: 0x30/255.0, blue: 0x3A/255.0, alpha: 1)
    static let textLight  = NSColor(srgbRed: 0xF8/255.0, green: 0xF8/255.0, blue: 0xF8/255.0, alpha: 1)
    static let textMuted  = NSColor(srgbRed: 0x8F/255.0, green: 0x96/255.0, blue: 0xA3/255.0, alpha: 1)
    static let accentBlue = NSColor(srgbRed: 0x00/255.0, green: 0x74/255.0, blue: 0xE0/255.0, alpha: 1)
    static let accentHov  = NSColor(srgbRed: 0x1F/255.0, green: 0x8A/255.0, blue: 0xF0/255.0, alpha: 1)
    static let accentDown = NSColor(srgbRed: 0x44/255.0, green: 0xA4/255.0, blue: 0xFC/255.0, alpha: 1)
    static let dotGreen   = NSColor(srgbRed: 0x35/255.0, green: 0xC4/255.0, blue: 0x7A/255.0, alpha: 1)
    static let dotOrange  = NSColor(srgbRed: 0xE8/255.0, green: 0x94/255.0, blue: 0x3A/255.0, alpha: 1)
    static let dotRed     = NSColor(srgbRed: 0xE0/255.0, green: 0x52/255.0, blue: 0x52/255.0, alpha: 1)
    static let dotGray    = NSColor(srgbRed: 0x5C/255.0, green: 0x64/255.0, blue: 0x70/255.0, alpha: 1)
    static let hintGold   = NSColor(srgbRed: 0xFF/255.0, green: 0xD7/255.0, blue: 0x00/255.0, alpha: 1)
}

private let kAppVersion = "v1.11.2"
private let kSockPath = "/tmp/cnwow-patcher.sock"
private let kLaunchDaemonLabel = "com.cnwow.patcher.helper"
private let kLaunchDaemonPlist = "/Library/LaunchDaemons/com.cnwow.patcher.helper.plist"

// MARK: - Custom Views
final class StatusDotView: NSView {
    var color: NSColor = .dotGray {
        didSet { needsDisplay = true }
    }
    override func draw(_ dirtyRect: NSRect) {
        let inset = bounds.insetBy(dx: 1, dy: 1)
        let path = NSBezierPath(ovalIn: inset)
        color.setFill()
        path.fill()
    }
}

final class PrimaryButton: NSButton {
    private var tracking: NSTrackingArea?
    private var isHovered = false
    private var isPressed = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        isBordered = false
        wantsLayer = true
        layer?.cornerRadius = 8
        font = NSFont.systemFont(ofSize: 17, weight: .semibold)
    }
    required init?(coder: NSCoder) { fatalError() }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let t = tracking { removeTrackingArea(t) }
        let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeAlways], owner: self, userInfo: nil)
        addTrackingArea(area)
        tracking = area
    }

    override func mouseEntered(with event: NSEvent) {
        isHovered = true
        needsDisplay = true
    }

    override func mouseExited(with event: NSEvent) {
        isHovered = false
        isPressed = false
        needsDisplay = true
    }

    override func mouseDown(with event: NSEvent) {
        isPressed = true
        needsDisplay = true
        super.mouseDown(with: event)
        isPressed = false
        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        let bg: NSColor = isPressed ? .accentDown : (isHovered ? .accentHov : .accentBlue)
        let path = NSBezierPath(roundedRect: bounds, xRadius: 8, yRadius: 8)
        bg.setFill()
        path.fill()

        let attrs: [NSAttributedString.Key: Any] = [
            .font: font ?? NSFont.systemFont(ofSize: 17, weight: .semibold),
            .foregroundColor: NSColor.white
        ]
        let str = NSAttributedString(string: title, attributes: attrs)
        let sz = str.size()
        let pt = NSPoint(x: (bounds.width - sz.width) / 2, y: (bounds.height - sz.height) / 2 - 1)
        str.draw(at: pt)
    }
}

final class ChaosCheckbox: NSButton {
    var onRightClick: ((NSEvent) -> Void)?
    override func rightMouseUp(with event: NSEvent) {
        onRightClick?(event)
    }
}

// MARK: - Helper Socket Client
struct HelperState {
    var connected = false
    var daemonMode = false
    var sipOK = false
    var bnetRunning = false
    var gameRunning = false
    var hasForever = false
    var hasRetail = false
    var procCount = 0
    var uncensorState = "idle"
    var expValue = 11
    var chaosOn = false
    var chaosFixed = 0
}

final class HelperClient {
    private var fd: Int32 = -1
    private var readSource: DispatchSourceRead?
    private var buffer = Data()
    private let queue = DispatchQueue(label: "com.cnwow.patcher.ipc")
    var onState: ((HelperState) -> Void)?
    var onLog: ((String) -> Void)?
    var onDisconnect: (() -> Void)?

    private(set) var state = HelperState()

    var isConnected: Bool { fd >= 0 }

    func connect() -> Bool {
        disconnect(sendQuit: false)
        let s = socket(AF_UNIX, SOCK_STREAM, 0)
        guard s >= 0 else { return false }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = kSockPath.utf8CString
        guard pathBytes.count <= MemoryLayout.size(ofValue: addr.sun_path) else {
            close(s)
            return false
        }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: pathBytes.count) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }

        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(s, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if rc != 0 {
            close(s)
            return false
        }

        var nosig: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, socklen_t(MemoryLayout<Int32>.size))
        _ = fcntl(s, F_SETFL, O_NONBLOCK)
        fd = s
        state.connected = true

        let src = DispatchSource.makeReadSource(fileDescriptor: s, queue: queue)
        src.setEventHandler { [weak self] in
            self?.handleReadable()
        }
        src.setCancelHandler {
            close(s)
        }
        readSource = src
        src.resume()
        return true
    }

    func sendCommand(_ cmd: String) {
        queue.async { [weak self] in
            guard let self = self, self.fd >= 0 else { return }
            let line = cmd.hasSuffix("\n") ? cmd : (cmd + "\n")
            _ = line.withCString { cstr in
                Darwin.send(self.fd, cstr, strlen(cstr), 0)
            }
        }
    }

    func disconnect(sendQuit: Bool) {
        if sendQuit && fd >= 0 {
            let q = "QUIT\n"
            _ = q.withCString { Darwin.send(fd, $0, strlen($0), 0) }
        }
        if let src = readSource {
            readSource = nil
            fd = -1
            src.cancel()
        } else if fd >= 0 {
            close(fd)
            fd = -1
        }
        state.connected = false
    }

    private func handleReadable() {
        guard fd >= 0 else { return }
        var tmp = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = Darwin.recv(fd, &tmp, tmp.count, 0)
            if n > 0 {
                buffer.append(contentsOf: tmp[0..<n])
            } else if n == 0 {
                handleDrop()
                return
            } else {
                if errno == EAGAIN || errno == EWOULDBLOCK { break }
                handleDrop()
                return
            }
        }
        while let nl = buffer.firstIndex(of: 0x0A) {
            let lineData = buffer.subdata(in: 0..<nl)
            buffer.removeSubrange(0...nl)
            if let line = String(data: lineData, encoding: .utf8) {
                parseLine(line)
            }
        }
    }

    private func handleDrop() {
        let src = readSource
        readSource = nil
        fd = -1
        src?.cancel()
        state.connected = false
        let st = state
        DispatchQueue.main.async { [weak self] in
            self?.onState?(st)
            self?.onDisconnect?()
        }
    }

    private func parseLine(_ line: String) {
        let parts = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
        guard let tag = parts.first else { return }
        if tag == "READY" {
            if parts.count >= 4 {
                state.sipOK = (parts[2] == "1")
                state.daemonMode = (parts[3] == "1")
            }
            let st = state
            DispatchQueue.main.async { [weak self] in self?.onState?(st) }
        } else if tag == "LOG" {
            let msg = parts.dropFirst().joined(separator: "\t")
            DispatchQueue.main.async { [weak self] in self?.onLog?(msg) }
        } else if tag == "STATE" {
            for kv in parts.dropFirst() {
                let pair = kv.split(separator: "=", maxSplits: 1).map(String.init)
                guard pair.count == 2 else { continue }
                switch pair[0] {
                case "sip":      state.sipOK = (pair[1] == "1")
                case "bnet":     state.bnetRunning = (pair[1] == "1")
                case "game":     state.gameRunning = (pair[1] == "1")
                case "forever":  state.hasForever = (pair[1] == "1")
                case "retail":   state.hasRetail = (pair[1] == "1")
                case "procs":    state.procCount = Int(pair[1]) ?? 0
                case "uncensor": state.uncensorState = pair[1]
                case "exp":      state.expValue = Int(pair[1]) ?? 11
                case "chaos":    state.chaosOn = (pair[1] == "1")
                case "fixed":    state.chaosFixed = Int(pair[1]) ?? 0
                default: break
                }
            }
            let st = state
            DispatchQueue.main.async { [weak self] in self?.onState?(st) }
        }
    }
}

// MARK: - Flavor Info
struct WowInstall {
    let label: String
    let uidArg: String
    let appBundlePath: String
    let execPath: String
}

// MARK: - Main Application Delegate
final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private var mainWindow: NSWindow!
    private var logWindow: NSWindow?
    private var logTextView: NSTextView?
    private var statusItem: NSStatusItem!
    private var statusMenuInfoItem: NSMenuItem!
    private var statusMenuDaemonItem: NSMenuItem!

    private let dotSIP = StatusDotView()
    private let lblSIP = NSTextField(labelWithString: "SIP：检测中…")
    private let dotHelper = StatusDotView()
    private let lblHelper = NSTextField(labelWithString: "核心服务：未连接")
    private let btnAuth = NSButton(title: "授权启动", target: nil, action: nil)

    private let dotBnet = StatusDotView()
    private let lblBnet = NSTextField(labelWithString: "战网：检测中…")
    private let flavorPopup = NSPopUpButton(frame: .zero, pullsDown: false)

    private let btnStart = PrimaryButton(frame: .zero)

    private let dotStatus = StatusDotView()
    private let lblStatus = NSTextField(labelWithString: "等待核心服务启动…")

    private let lblHint = NSTextField(labelWithString: "")
    private let chkChaos = ChaosCheckbox(checkboxWithTitle: "混乱模式", target: nil, action: nil)
    private let btnLog = NSButton(title: "日志", target: nil, action: nil)
    private let btnDaemon = NSButton(title: "免密服务", target: nil, action: nil)

    private let client = HelperClient()
    private var wowInstalls: [WowInstall] = []
    private var logLines: [String] = []
    private var chaosOn = false
    private var chaosFixed = 0
    private var launchingHelper = false
    private var pollTimer: Timer?
    private var keyMonitor: Any?
    private var wordBuf = ""

    private var helperBinaryPath: String {
        let bundled = Bundle.main.bundlePath + "/Contents/Helpers/cnwow-helper"
        if FileManager.default.isExecutableFile(atPath: bundled) { return bundled }
        return "/Applications/CN-WoW Patcher.app/Contents/Helpers/cnwow-helper"
    }

    private var isLaunchDaemonInstalled: Bool {
        FileManager.default.fileExists(atPath: kLaunchDaemonPlist)
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.appearance = NSAppearance(named: .darkAqua)
        detectInstalledClients()
        buildMainWindow()
        buildStatusItem()
        setupKeyEasterEgg()

        client.onState = { [weak self] st in self?.applyState(st) }
        client.onLog = { [weak self] line in self?.appendLog(line) }
        client.onDisconnect = { [weak self] in
            self?.appendLog("[系统] 与核心服务断开连接")
            self?.refreshLocalIndicators()
        }

        refreshLocalIndicators()
        connectOrStartHelper(interactive: true)

        pollTimer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            if self.client.isConnected {
                self.client.sendCommand("PING")
            } else {
                _ = self.client.connect()
                self.refreshLocalIndicators()
            }
        }
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        showMainWindow()
        return true
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        if sender == mainWindow {
            mainWindow.orderOut(nil)
            return false
        }
        return true
    }

    // MARK: - Build UI
    private func buildMainWindow() {
        let W: CGFloat = 560
        let H: CGFloat = 382
        mainWindow = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: W, height: H),
            styleMask: [.titled, .closable, .miniaturizable],
            backing: .buffered,
            defer: false
        )
        mainWindow.title = "CN-WoW Patcher  \(kAppVersion)  (macOS)"
        mainWindow.titlebarAppearsTransparent = true
        mainWindow.backgroundColor = .bgDark
        mainWindow.isReleasedWhenClosed = false
        mainWindow.delegate = self
        mainWindow.center()

        let root = NSView(frame: NSRect(x: 0, y: 0, width: W, height: H))
        root.wantsLayer = true
        root.layer?.backgroundColor = NSColor.bgDark.cgColor
        mainWindow.contentView = root

        // Top subtitle
        let topLbl = NSTextField(labelWithString: "保持本程序运行，从战网或点击下方按钮启动游戏")
        topLbl.font = NSFont.systemFont(ofSize: 13)
        topLbl.textColor = .textMuted
        topLbl.alignment = .center
        topLbl.frame = NSRect(x: 20, y: H - 36, width: W - 40, height: 20)
        root.addSubview(topLbl)

        // Status Card
        let card = NSView(frame: NSRect(x: 24, y: H - 134, width: W - 48, height: 86))
        card.wantsLayer = true
        card.layer?.backgroundColor = NSColor.panelDark.cgColor
        card.layer?.cornerRadius = 10
        card.layer?.borderColor = NSColor.borderDark.cgColor
        card.layer?.borderWidth = 1
        root.addSubview(card)

        // Row 1: SIP & Helper
        dotSIP.frame = NSRect(x: 16, y: 55, width: 12, height: 12)
        lblSIP.font = NSFont.systemFont(ofSize: 13, weight: .medium)
        lblSIP.textColor = .textLight
        lblSIP.frame = NSRect(x: 34, y: 52, width: 195, height: 18)
        card.addSubview(dotSIP)
        card.addSubview(lblSIP)

        dotHelper.frame = NSRect(x: 240, y: 55, width: 12, height: 12)
        lblHelper.font = NSFont.systemFont(ofSize: 13, weight: .medium)
        lblHelper.textColor = .textLight
        lblHelper.frame = NSRect(x: 258, y: 52, width: 165, height: 18)
        card.addSubview(dotHelper)
        card.addSubview(lblHelper)

        btnAuth.bezelStyle = .rounded
        btnAuth.controlSize = .small
        btnAuth.target = self
        btnAuth.action = #selector(onAuthClicked)
        btnAuth.frame = NSRect(x: card.bounds.width - 88, y: 49, width: 76, height: 24)
        card.addSubview(btnAuth)

        // Divider inside card
        let div = NSView(frame: NSRect(x: 14, y: 42, width: card.bounds.width - 28, height: 1))
        div.wantsLayer = true
        div.layer?.backgroundColor = NSColor.borderDark.cgColor
        card.addSubview(div)

        // Row 2: Battle.net & Client selector
        dotBnet.frame = NSRect(x: 16, y: 15, width: 12, height: 12)
        lblBnet.font = NSFont.systemFont(ofSize: 13, weight: .medium)
        lblBnet.textColor = .textLight
        lblBnet.frame = NSRect(x: 34, y: 12, width: 195, height: 18)
        card.addSubview(dotBnet)
        card.addSubview(lblBnet)

        let cliLbl = NSTextField(labelWithString: "客户端：")
        cliLbl.font = NSFont.systemFont(ofSize: 13)
        cliLbl.textColor = .textMuted
        cliLbl.frame = NSRect(x: 240, y: 12, width: 54, height: 18)
        card.addSubview(cliLbl)

        flavorPopup.frame = NSRect(x: 294, y: 8, width: card.bounds.width - 306, height: 25)
        flavorPopup.controlSize = .small
        populateFlavorPopup()
        card.addSubview(flavorPopup)

        // Big Start Game button
        btnStart.title = "▶   进入游戏"
        btnStart.frame = NSRect(x: 24, y: H - 208, width: W - 48, height: 54)
        btnStart.target = self
        btnStart.action = #selector(onLaunchGame)
        root.addSubview(btnStart)

        // Live Patch Status box
        let statusCard = NSView(frame: NSRect(x: 24, y: H - 278, width: W - 48, height: 54))
        statusCard.wantsLayer = true
        statusCard.layer?.backgroundColor = NSColor.panelDark.cgColor
        statusCard.layer?.cornerRadius = 10
        statusCard.layer?.borderColor = NSColor.borderDark.cgColor
        statusCard.layer?.borderWidth = 1
        root.addSubview(statusCard)

        dotStatus.frame = NSRect(x: 16, y: 21, width: 13, height: 13)
        lblStatus.font = NSFont.systemFont(ofSize: 14, weight: .semibold)
        lblStatus.textColor = .textLight
        lblStatus.frame = NSRect(x: 38, y: 17, width: statusCard.bounds.width - 52, height: 22)
        statusCard.addSubview(dotStatus)
        statusCard.addSubview(lblStatus)

        // Hint line
        lblHint.font = NSFont.systemFont(ofSize: 12.5)
        lblHint.textColor = .dotOrange
        lblHint.frame = NSRect(x: 26, y: 58, width: W - 52, height: 20)
        root.addSubview(lblHint)

        // Bottom controls
        chkChaos.font = NSFont.systemFont(ofSize: 13)
        chkChaos.contentTintColor = .textLight
        chkChaos.target = self
        chkChaos.action = #selector(onChaosToggled)
        chkChaos.toolTip = "仅正式服 (_retail_) 生效：右键可固定 1.0~12.0 载入界面"
        chkChaos.frame = NSRect(x: 24, y: 20, width: 120, height: 22)
        chkChaos.onRightClick = { [weak self] ev in self?.showChaosMenu(event: ev) }
        root.addSubview(chkChaos)

        btnDaemon.bezelStyle = .rounded
        btnDaemon.target = self
        btnDaemon.action = #selector(onToggleDaemon)
        btnDaemon.frame = NSRect(x: W - 216, y: 16, width: 112, height: 28)
        root.addSubview(btnDaemon)

        btnLog.bezelStyle = .rounded
        btnLog.target = self
        btnLog.action = #selector(onOpenLogWindow)
        btnLog.frame = NSRect(x: W - 96, y: 16, width: 72, height: 28)
        root.addSubview(btnLog)

        updateDaemonButtonTitle()
        NSApp.activate(ignoringOtherApps: true)
        mainWindow.makeKeyAndOrderFront(nil)
    }

    private func buildStatusItem() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let btn = statusItem.button {
            btn.image = makeTrayImage(active: false)
            btn.toolTip = "CN-WoW Patcher \(kAppVersion)"
        }
        let menu = NSMenu()
        statusMenuInfoItem = NSMenuItem(title: "CN-WoW Patcher · 等待启动", action: nil, keyEquivalent: "")
        statusMenuInfoItem.isEnabled = false
        menu.addItem(statusMenuInfoItem)
        menu.addItem(.separator())

        let showItem = NSMenuItem(title: "显示主窗口", action: #selector(showMainWindow), keyEquivalent: "")
        showItem.target = self
        menu.addItem(showItem)

        let logItem = NSMenuItem(title: "查看运行日志", action: #selector(onOpenLogWindow), keyEquivalent: "l")
        logItem.target = self
        menu.addItem(logItem)

        menu.addItem(.separator())
        statusMenuDaemonItem = NSMenuItem(title: "安装免密后台服务", action: #selector(onToggleDaemon), keyEquivalent: "")
        statusMenuDaemonItem.target = self
        menu.addItem(statusMenuDaemonItem)

        menu.addItem(.separator())
        let quitItem = NSMenuItem(title: "彻底退出", action: #selector(onQuitApp), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)

        statusItem.menu = menu
        updateDaemonButtonTitle()
    }

    private func makeTrayImage(active: Bool) -> NSImage {
        let sz = NSSize(width: 18, height: 18)
        let img = NSImage(size: sz)
        img.lockFocus()
        let rect = NSRect(x: 1, y: 1, width: 16, height: 16)
        let path = NSBezierPath(roundedRect: rect, xRadius: 4, yRadius: 4)
        (active ? NSColor.dotGreen : NSColor.accentBlue).setFill()
        path.fill()
        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 10.5, weight: .bold),
            .foregroundColor: NSColor.white
        ]
        let s = NSAttributedString(string: "12", attributes: attrs)
        let tsz = s.size()
        s.draw(at: NSPoint(x: (sz.width - tsz.width) / 2, y: (sz.height - tsz.height) / 2))
        img.unlockFocus()
        img.isTemplate = false
        return img
    }

    private func setupKeyEasterEgg() {
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] ev in
            guard let self = self, let chars = ev.charactersIgnoringModifiers?.lowercased(), !chars.isEmpty else { return ev }
            for ch in chars where ch.isLetter {
                self.wordBuf.append(ch)
                if self.wordBuf.count > 13 { self.wordBuf.removeFirst(self.wordBuf.count - 13) }
                if self.wordBuf == "whosyourdaddy" {
                    self.wordBuf = ""
                    self.appendLog("秘籍生效！Log 模式开启")
                    self.onOpenLogWindow()
                }
            }
            return ev
        }
    }

    // MARK: - Client & Environment Detection
    private func detectInstalledClients() {
        wowInstalls.removeAll()
        let candidates: [(String, String, String)] = [
            ("魔兽 Forever (_forever_)", "wowf", "/Applications/World of Warcraft/_forever_/World of Warcraft.app"),
            ("正式服 (_retail_)", "wow", "/Applications/World of Warcraft/_retail_/World of Warcraft.app")
        ]
        for (label, uid, bundlePath) in candidates {
            let execPath = bundlePath + "/Contents/MacOS/World of Warcraft"
            if FileManager.default.isExecutableFile(atPath: execPath) {
                wowInstalls.append(WowInstall(label: label, uidArg: uid, appBundlePath: bundlePath, execPath: execPath))
            }
        }
    }

    private func populateFlavorPopup() {
        flavorPopup.removeAllItems()
        if wowInstalls.isEmpty {
            flavorPopup.addItem(withTitle: "未检测到客户端")
            flavorPopup.isEnabled = false
        } else {
            for item in wowInstalls { flavorPopup.addItem(withTitle: item.label) }
            flavorPopup.isEnabled = true
        }
    }

    private func checkSIPLocally() -> Bool {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/csrutil")
        p.arguments = ["status"]
        let pipe = Pipe()
        p.standardOutput = pipe
        p.standardError = pipe
        do {
            try p.run()
            p.waitUntilExit()
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            let text = String(data: data, encoding: .utf8) ?? ""
            return text.contains("Debugging Restrictions: disabled") || text.contains("status: disabled")
        } catch {
            return false
        }
    }

    private func isBattleNetRunningLocally() -> Bool {
        NSWorkspace.shared.runningApplications.contains {
            $0.bundleIdentifier == "net.battle.app" || $0.localizedName == "Battle.net"
        }
    }

    private func refreshLocalIndicators() {
        if client.isConnected { return }
        let sipOK = checkSIPLocally()
        dotSIP.color = sipOK ? .dotGreen : .dotRed
        lblSIP.stringValue = sipOK ? "SIP 调试：已放行" : "SIP 调试：未放行"

        dotHelper.color = .dotOrange
        lblHelper.stringValue = "核心服务：未授权"
        btnAuth.isHidden = false

        let bnet = isBattleNetRunningLocally()
        dotBnet.color = bnet ? .dotGreen : .dotGray
        lblBnet.stringValue = bnet ? "战网：运行中" : "战网：未运行"

        dotStatus.color = .dotOrange
        lblStatus.stringValue = sipOK ? "请点击右上角「授权启动」激活反和谐引擎" : "请先在恢复模式执行 csrutil enable --without debug"
        lblHint.stringValue = bnet ? "多开/重开自动独立处理" : "⚠ 战网未运行，仅可查看登录界面"
        lblHint.textColor = bnet ? .hintGold : .dotOrange
        statusItem.button?.image = makeTrayImage(active: false)
        statusMenuInfoItem.title = "CN-WoW Patcher · 未授权"
    }

    private func applyState(_ st: HelperState) {
        dotSIP.color = st.sipOK ? .dotGreen : .dotRed
        lblSIP.stringValue = st.sipOK ? "SIP 调试：已放行" : "SIP 调试：未放行"

        dotHelper.color = st.connected ? .dotGreen : .dotOrange
        lblHelper.stringValue = st.connected ? (st.daemonMode ? "核心服务：后台常驻" : "核心服务：运行中") : "核心服务：未连接"
        btnAuth.isHidden = st.connected

        dotBnet.color = st.bnetRunning ? .dotGreen : .dotGray
        lblBnet.stringValue = st.bnetRunning ? "战网：运行中" : "战网：未运行"
        lblHint.stringValue = st.bnetRunning ? "多开/重开自动独立处理 · 关闭窗口自动最小化到菜单栏" : "⚠ 战网未运行，仅可查看登录界面"
        lblHint.textColor = st.bnetRunning ? .hintGold : .dotOrange

        var statusText = "等待游戏启动…"
        var color = NSColor.dotGray
        var activeIcon = false

        if !st.connected {
            statusText = "核心服务未连接，请点击「授权启动」"
            color = .dotOrange
        } else if !st.sipOK {
            statusText = "SIP 调试限制未放行，无法读写游戏内存"
            color = .dotRed
        } else if st.gameRunning {
            switch st.uncensorState {
            case "calibrating":
                statusText = "发现新版本，正在自动校准反和谐偏移…"
                color = .dotOrange
            case "pinning":
                statusText = "已捕获游戏启动 · 正在锁定反和谐 (overrideArchive → 0)…"
                color = .dotOrange
            case "need_restart":
                statusText = "请重启一次游戏（反和谐需在游戏启动前开启本程序）"
                color = .dotOrange
            case "failed":
                statusText = "反和谐窗口未命中，请重启游戏重试（查看日志获取详情）"
                color = .dotRed
            case "active":
                activeIcon = true
                color = .dotGreen
                if st.hasRetail && st.hasForever {
                    statusText = "已生效 · 魔兽 Forever + 正式服 (\(st.expValue + 1).0)"
                } else if st.hasRetail {
                    statusText = st.chaosOn
                        ? "已生效 · 正式服反和谐 + 混乱模式 → \(st.expValue + 1).0"
                        : "已生效 · 正式服反和谐 + 载入界面 → \(st.expValue + 1).0"
                } else {
                    statusText = "已生效 · 魔兽 Forever 反和谐 (overrideArchive = 0)"
                }
            default:
                statusText = "检测到运行中游戏 (\(st.procCount) 个进程)"
                color = .dotOrange
            }
        }

        lblStatus.stringValue = statusText
        dotStatus.color = color
        statusItem.button?.image = makeTrayImage(active: activeIcon)
        statusMenuInfoItem.title = activeIcon ? "已生效 · 反和谐运行中" : "CN-WoW Patcher · \(statusText)"
        updateDaemonButtonTitle()
    }

    // MARK: - Privileged Helper Launch & LaunchDaemon
    private func connectOrStartHelper(interactive: Bool) {
        if client.connect() {
            appendLog("[系统] 已连接到核心服务")
            client.sendCommand("MODE\t\(chaosOn ? 1 : 0)\t\(chaosFixed)")
            return
        }
        guard interactive, !launchingHelper else { return }
        launchingHelper = true

        let bin = helperBinaryPath
        guard FileManager.default.isExecutableFile(atPath: bin) else {
            launchingHelper = false
            appendLog("[错误] 找不到核心组件: \(bin)")
            return
        }

        let uid = getuid()
        let pid = ProcessInfo.processInfo.processIdentifier
        let cmd = "\"\(bin)\" --uid \(uid) --parent-pid \(pid) >/dev/null 2>&1 &"
        let escaped = cmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"")
        let script = "do shell script \"\(escaped)\" with administrator privileges"

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", script]
            let errPipe = Pipe()
            proc.standardError = errPipe
            do {
                try proc.run()
                proc.waitUntilExit()
            } catch {
                DispatchQueue.main.async {
                    self?.launchingHelper = false
                    self?.appendLog("[错误] 拉起授权失败: \(error.localizedDescription)")
                }
                return
            }

            if proc.terminationStatus != 0 {
                let msg = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                DispatchQueue.main.async {
                    self?.launchingHelper = false
                    self?.appendLog("[提示] 未完成管理员授权: \(msg.trimmingCharacters(in: .whitespacesAndNewlines))")
                    self?.refreshLocalIndicators()
                }
                return
            }

            // Wait up to 3s for helper socket to come online
            var connected = false
            for _ in 0..<30 {
                if self?.client.connect() == true {
                    connected = true
                    break
                }
                usleep(100_000)
            }
            DispatchQueue.main.async {
                self?.launchingHelper = false
                if connected {
                    self?.appendLog("[系统] 核心服务已启动并连接成功")
                    self?.client.sendCommand("MODE\t\(self?.chaosOn == true ? 1 : 0)\t\(self?.chaosFixed ?? 0)")
                } else {
                    self?.appendLog("[错误] 核心服务启动超时，请检查日志")
                    self?.refreshLocalIndicators()
                }
            }
        }
    }

    private func updateDaemonButtonTitle() {
        let installed = isLaunchDaemonInstalled
        btnDaemon.title = installed ? "卸载免密服务" : "安装免密服务"
        statusMenuDaemonItem?.title = installed ? "卸载免密后台服务" : "安装免密后台服务（下次免输密码）"
    }

    @objc private func onToggleDaemon() {
        if isLaunchDaemonInstalled {
            let cmd = "launchctl bootout system/\(kLaunchDaemonLabel) 2>/dev/null || true; rm -f '\(kLaunchDaemonPlist)' '\(kSockPath)'"
            runAdminScript(cmd) { [weak self] ok, err in
                if ok {
                    self?.appendLog("[系统] 已卸载免密后台服务")
                    self?.client.disconnect(sendQuit: false)
                    self?.updateDaemonButtonTitle()
                    self?.refreshLocalIndicators()
                } else if !err.isEmpty {
                    self?.appendLog("[错误] 卸载失败: \(err)")
                }
            }
        } else {
            let bin = helperBinaryPath
            let plist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0">
            <dict>
                <key>Label</key>
                <string>\(kLaunchDaemonLabel)</string>
                <key>ProgramArguments</key>
                <array>
                    <string>\(bin)</string>
                    <string>--daemon</string>
                </array>
                <key>RunAtLoad</key>
                <true/>
                <key>KeepAlive</key>
                <true/>
                <key>ProcessType</key>
                <string>Interactive</string>
            </dict>
            </plist>
            """
            let tmp = "/tmp/cnwow-daemon.plist"
            try? plist.write(toFile: tmp, atomically: true, encoding: .utf8)
            let cmd = "pkill -f cnwow-helper 2>/dev/null || true; sleep 0.2; cp '\(tmp)' '\(kLaunchDaemonPlist)'; chown root:wheel '\(kLaunchDaemonPlist)'; chmod 644 '\(kLaunchDaemonPlist)'; rm -f '\(tmp)'; launchctl bootout system/\(kLaunchDaemonLabel) 2>/dev/null || true; launchctl bootstrap system '\(kLaunchDaemonPlist)'"
            runAdminScript(cmd) { [weak self] ok, err in
                if ok {
                    self?.appendLog("[系统] 已安装免密后台服务，以后双击 App 无需再输密码")
                    self?.updateDaemonButtonTitle()
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
                        _ = self?.client.connect()
                    }
                } else if !err.isEmpty {
                    self?.appendLog("[错误] 安装免密服务失败: \(err)")
                }
            }
        }
    }

    private func runAdminScript(_ shellCmd: String, completion: @escaping (Bool, String) -> Void) {
        let escaped = shellCmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"")
        let script = "do shell script \"\(escaped)\" with administrator privileges"
        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            p.arguments = ["-e", script]
            let errPipe = Pipe()
            p.standardError = errPipe
            do {
                try p.run()
                p.waitUntilExit()
                let err = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8)?
                    .trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                DispatchQueue.main.async { completion(p.terminationStatus == 0, err) }
            } catch {
                DispatchQueue.main.async { completion(false, error.localizedDescription) }
            }
        }
    }

    // MARK: - Actions
    @objc private func onAuthClicked() {
        connectOrStartHelper(interactive: true)
    }

    @objc private func onLaunchGame() {
        detectInstalledClients()
        populateFlavorPopup()
        guard !wowInstalls.isEmpty else {
            let alert = NSAlert()
            alert.messageText = "未找到魔兽世界客户端"
            alert.informativeText = "未在 /Applications/World of Warcraft 下检测到 _forever_ 或 _retail_ 客户端。您也可以直接从战网点击「进入游戏」，本程序会在后台自动生效。"
            alert.runModal()
            return
        }
        let idx = max(0, min(flavorPopup.indexOfSelectedItem, wowInstalls.count - 1))
        let chosen = wowInstalls[idx]

        if !client.isConnected {
            let alert = NSAlert()
            alert.messageText = "核心服务尚未授权启动"
            alert.informativeText = "请先点击右上角「授权启动」后再启动游戏，否则反和谐不会在本次启动中生效。"
            alert.addButton(withTitle: "立即授权")
            alert.addButton(withTitle: "取消")
            if alert.runModal() == .alertFirstButtonReturn {
                connectOrStartHelper(interactive: true)
            }
            return
        }

        let appURL = URL(fileURLWithPath: chosen.appBundlePath)
        let config = NSWorkspace.OpenConfiguration()
        config.createsNewApplicationInstance = true
        config.activates = true
        let bnet = client.state.bnetRunning || isBattleNetRunningLocally()
        if bnet {
            config.arguments = ["-launcherlogin", "-uid", chosen.uidArg]
        }
        NSWorkspace.shared.openApplication(at: appURL, configuration: config) { [weak self] runningApp, error in
            DispatchQueue.main.async {
                if let error = error {
                    self?.appendLog("[错误] 启动游戏失败: \(error.localizedDescription)")
                } else if let app = runningApp {
                    self?.appendLog("[启动] 已启动 \(chosen.label) (PID \(app.processIdentifier))")
                }
            }
        }
    }

    @objc private func onChaosToggled() {
        chaosOn = (chkChaos.state == .on)
        updateChaosLabel()
        client.sendCommand("MODE\t\(chaosOn ? 1 : 0)\t\(chaosFixed)")
    }

    private func updateChaosLabel() {
        if chaosOn && chaosFixed >= 1 && chaosFixed <= 12 {
            chkChaos.title = "混乱: \(chaosFixed).0"
        } else {
            chkChaos.title = "混乱模式"
        }
    }

    private func showChaosMenu(event: NSEvent) {
        let menu = NSMenu()
        let randItem = NSMenuItem(title: "混乱模式（随机）", action: #selector(onSelectChaosVersion(_:)), keyEquivalent: "")
        randItem.tag = 0
        randItem.state = (chaosFixed == 0) ? .on : .off
        randItem.target = self
        menu.addItem(randItem)
        menu.addItem(.separator())
        for v in 1...12 {
            let it = NSMenuItem(title: "\(v).0", action: #selector(onSelectChaosVersion(_:)), keyEquivalent: "")
            it.tag = v
            it.state = (chaosFixed == v) ? .on : .off
            it.target = self
            menu.addItem(it)
        }
        NSMenu.popUpContextMenu(menu, with: event, for: chkChaos)
    }

    @objc private func onSelectChaosVersion(_ sender: NSMenuItem) {
        chaosFixed = sender.tag
        chaosOn = true
        chkChaos.state = .on
        updateChaosLabel()
        client.sendCommand("MODE\t1\t\(chaosFixed)")
    }

    @objc private func showMainWindow() {
        NSApp.activate(ignoringOtherApps: true)
        mainWindow.makeKeyAndOrderFront(nil)
    }

    @objc private func onOpenLogWindow() {
        if logWindow == nil {
            let win = NSWindow(
                contentRect: NSRect(x: 0, y: 0, width: 640, height: 380),
                styleMask: [.titled, .closable, .resizable, .miniaturizable],
                backing: .buffered,
                defer: false
            )
            win.title = "CN-WoW Patcher · 运行日志"
            win.backgroundColor = .panelDark
            win.isReleasedWhenClosed = false

            let scroll = NSScrollView(frame: win.contentView!.bounds)
            scroll.autoresizingMask = [.width, .height]
            scroll.hasVerticalScroller = true
            scroll.drawsBackground = true
            scroll.backgroundColor = .panelDark

            let tv = NSTextView(frame: scroll.bounds)
            tv.isEditable = false
            tv.isSelectable = true
            tv.backgroundColor = .panelDark
            tv.textColor = .textLight
            tv.font = NSFont.monospacedSystemFont(ofSize: 12, weight: .regular)
            tv.autoresizingMask = [.width]
            scroll.documentView = tv

            win.contentView?.addSubview(scroll)
            logWindow = win
            logTextView = tv
            refreshLogTextView()
        }
        if let lw = logWindow {
            var pt = mainWindow.frame.origin
            pt.x += mainWindow.frame.width + 12
            lw.setFrameOrigin(pt)
            NSApp.activate(ignoringOtherApps: true)
            lw.makeKeyAndOrderFront(nil)
        }
    }

    private func appendLog(_ line: String) {
        logLines.append(line)
        if logLines.count > 200 { logLines.removeFirst(logLines.count - 200) }
        refreshLogTextView()
    }

    private func refreshLogTextView() {
        guard let tv = logTextView else { return }
        tv.string = logLines.joined(separator: "\n")
        tv.scrollToEndOfDocument(nil)
    }

    @objc private func onQuitApp() {
        if !client.state.daemonMode {
            client.disconnect(sendQuit: true)
        } else {
            client.disconnect(sendQuit: false)
        }
        NSApp.terminate(nil)
    }
}

// MARK: - Entry Point
let app = NSApplication.shared
app.setActivationPolicy(.regular)
let delegate = AppDelegate()
app.delegate = delegate
app.run()
