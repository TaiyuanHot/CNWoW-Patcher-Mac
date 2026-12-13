import Cocoa
import QuartzCore
import SwiftUI

// MARK: - View Model Bridging AppDelegate State to Native macOS SwiftUI Views
struct InstanceCardItem: Identifiable, Equatable {
    let id: UInt64
    let ordinal: Int
    let flavor: String
    let flavorLabel: String
    let launchTime: String
    let stateBadge: String
    let stateTone: StatusTone
    let extraBadge: String?
    let extraTone: StatusTone
    let detail: String
    let isStale: Bool
}

extension Notification.Name {
    static let cnwowFocusLogSearch = Notification.Name("CNWoWFocusLogSearch")
}

final class PatcherViewModel: ObservableObject {
    @Published var state = HelperState()
    @Published var controls = DaemonControlsState(
        primaryAction: .install,
        buttonTitle: "安装后台服务",
        buttonEnabled: true,
        menuDaemonTitle: "安装后台服务（一次授权，后续免密）",
        menuDaemonEnabled: true,
        menuUninstallHidden: true,
        menuUninstallEnabled: true
    )
    @Published var isSocketOpen = false
    @Published var daemonInstalled = false
    @Published var registrationStatus: LegacyDaemonRegistrationStatus = .unknown
    @Published var sipStatus: SIPDebugStatus? = nil
    @Published var sipText = "SIP：检测中…"
    @Published var sipTone: StatusTone = .gray
    @Published var helperText = "后台服务：未连接"
    @Published var helperTone: StatusTone = .orange
    @Published var bnetRunning = false
    @Published var statusText = "等待后台服务启动…"
    @Published var statusTone: StatusTone = .orange
    @Published var statusPulse = false
    @Published var hintText = "完成后台服务安装后，正常从战网启动游戏即可自动生效"
    @Published var hintTone: HintTone = .muted
    @Published var showPermActions = false
    @Published var externalWoWVolumes: [String] = []
    @Published var instanceCards: [InstanceCardItem] = []
    @Published var lastKnownCards: [InstanceCardItem] = []
    @Published var lastKnownUpdatedTime: String? = nil
    @Published var lastKnownEnabled: Bool? = nil
    @Published var canManualReconnect = false
    @Published var showSIPGuide = false
    @Published var showExternalDriveHint = false
    @Published var togglePendingLabel: String? = nil
    @Published var toggleFeedback: String? = nil
    @Published var copiedCmd: String? = nil
    @Published var logQuery = ""
    @Published var copiedDiag = false
    @Published var logEntries: [LogEntry] = []
    @Published var logLines: [String] = []
    @Published var logAutoFollowBottom = true
    @Published var logUnseenNewCount = 0
    @Published var logLastSeenEntryID: UInt64 = 0
    @Published var showDiagPreview = false
    @Published var diagPreviewReportText = ""
    @Published var maxWindowHeight: CGFloat = 680 // R29 C32: updated dynamically from screen visibleFrame

    // Preferences mirrored for native Settings window
    @Published var showDockIcon = true
    @Published var openWindowAtLaunch = true
    @Published var appearanceMode: AppAppearanceMode = .system

    // Action closures wired by AppDelegate
    var onToggleEnable: ((Bool) -> Void)?
    var onToggleFlip: (() -> Void)? // R38: shares single-source nextToggleTarget intent with tray menu
    var onOpenBattleNet: (() -> Void)?
    var onReconnectDaemon: (() -> Void)?
    var onToggleDaemon: (() -> Void)?
    var onUninstallDaemon: (() -> Void)?
    var onOpenSettings: (() -> Void)?
    var onOpenLoginItems: (() -> Void)?
    var onOpenReleasesPage: (() -> Void)?
    var onOpenLogWindow: (() -> Void)?
    var onOpenFullDiskAccess: (() -> Void)?
    var onRevealHelperInFinder: (() -> Void)?
    var onCopyDiagnostics: (() -> String)?
    var onClearLogs: (() -> Void)?
    var onSetShowDockIcon: ((Bool) -> Void)?
    var onSetOpenWindowAtLaunch: ((Bool) -> Void)?
    var onSetAppearanceMode: ((AppAppearanceMode) -> Void)?
    var onLayoutSizeChanged: (() -> Void)?

    var canToggleEnable: Bool {
        state.isControlsEnabled
    }

    var isDaemonMaintenanceBusy: Bool {
        controls.primaryAction == .busy
    }

    static func buildInstanceCards(from st: HelperState, timeZone: TimeZone = .current) -> [InstanceCardItem] {
        guard st.phase == .ready && st.hasInstanceSnapshots && st.negotiationState != .negotiatingV2 else {
            return []
        }
        return makeCards(from: st, forceHistorical: false, timeZone: timeZone)
    }

    /// M01/M05: Builds timestamped read-only cards from the last known connected snapshot when offline.
    static func buildHistoricalCards(from st: HelperState, timeZone: TimeZone = .current) -> [InstanceCardItem] {
        guard st.hasInstanceSnapshots && !st.instances.isEmpty else {
            return []
        }
        return makeCards(from: st, forceHistorical: true, timeZone: timeZone)
    }

    private static func makeCards(
        from st: HelperState,
        forceHistorical: Bool,
        timeZone: TimeZone
    ) -> [InstanceCardItem] {
        var minuteCounts: [Int64: Int] = [:]
        for inst in st.instances where inst.launchEpoch > 0 {
            minuteCounts[inst.launchEpoch / 60, default: 0] += 1
        }
        let showSeconds = minuteCounts.values.contains(where: { $0 >= 2 })

        var cards: [InstanceCardItem] = []
        var fallbackOrd: [String: Int] = [:]
        for inst in st.instances {
            let ord: Int
            if let s = st.instanceOrdinals[inst.id] {
                ord = s
            } else {
                let n = (fallbackOrd[inst.flavor] ?? 0) + 1
                fallbackOrd[inst.flavor] = n
                ord = n
            }
            let flavorLabel: String
            switch inst.flavor {
            case "forever": flavorLabel = "无限服"
            case "retail":  flavorLabel = "正式服"
            default:        flavorLabel = "未知端"
            }
            let launchStr = StatusFormatter.formatShortClockTime(
                epochSeconds: inst.launchEpoch,
                includeSeconds: showSeconds,
                timeZone: timeZone
            )

            if forceHistorical {
                let badge: String
                switch inst.state {
                case "active":         badge = "上次已验证"
                case "locked":         badge = "上次已锁定"
                case "paused":         badge = "上次已暂停"
                case "non_cn":         badge = "外服跳过"
                case "need_restart":   badge = "上次需重启"
                case "failed":         badge = "上次未命中"
                case "perm_denied":    badge = "上次权限受限"
                case "region_unknown": badge = "上次区服未知"
                default:               badge = "上次状态"
                }
                var detailParts: [String] = []
                if inst.confirmEpoch > 0 && (inst.state == "active" || inst.state == "locked") {
                    let cStr = StatusFormatter.formatClockTime(
                        Date(timeIntervalSince1970: TimeInterval(inst.confirmEpoch)),
                        timeZone: timeZone
                    )
                    detailParts.append("反和谐核对于 \(cStr)")
                }
                let extra: String? = (inst.flavor == "retail" && inst.retailPatch != nil) ? "载入界面状态待更新" : nil
                cards.append(InstanceCardItem(
                    id: inst.id,
                    ordinal: ord,
                    flavor: inst.flavor,
                    flavorLabel: flavorLabel,
                    launchTime: launchStr,
                    stateBadge: badge,
                    stateTone: .gray,
                    extraBadge: extra,
                    extraTone: .gray,
                    detail: detailParts.joined(separator: " · "),
                    isStale: true
                ))
                continue
            }

            let badge: String
            let tone: StatusTone
            var detailParts: [String] = []
            var extraBadge: String? = nil
            var extraTone: StatusTone = .green

            switch inst.state {
            case "active":
                badge = (inst.flavor == "retail") ? "反和谐已验证" : "已验证"
                tone = .green
                var retailProblemOrPending = false
                if inst.flavor == "retail", let rp = inst.retailPatch {
                    let rd = StatusFormatter.retailPatchDetailV2(rp, coverage: inst.retailCoverage, stability: inst.retailStability)
                    extraBadge = rd.label
                    retailProblemOrPending = !rd.isFinalConfirmed
                    if rd.isProblem || rd.isUnknown {
                        extraTone = (rp == 3) ? .red : .orange
                    } else if rd.isFinalConfirmed {
                        extraTone = .green
                    } else {
                        extraTone = .gray
                    }
                }
                if inst.confirmEpoch > 0 {
                    let cStr = StatusFormatter.formatClockTime(
                        Date(timeIntervalSince1970: TimeInterval(inst.confirmEpoch)),
                        timeZone: timeZone
                    )
                    // R47: Clearly scope timestamp to anti-censorship when Retail loading screen is not final-confirmed.
                    detailParts.append(retailProblemOrPending ? "反和谐核对于 \(cStr)" : "核对于 \(cStr)")
                } else {
                    detailParts.append("overrideArchive = 0")
                }
            case "locked":
                badge = "已锁定(未读回)"
                tone = .orange
                detailParts.append("默认值已写入，未读回 CVar 验证")
            case "need_restart":
                badge = "需重启"
                tone = .orange
                detailParts.append(StatusFormatter.restartDetailText(reason: inst.restartReason, persisted: inst.persisted))
                if inst.restartReason == "new_build_calibrated" {
                    extraBadge = inst.persisted ? "已缓存" : "未落盘"
                    extraTone = inst.persisted ? .green : .orange
                }
            case "calibrating":
                badge = "校准中"
                tone = .orange
                detailParts.append("发现新版本，正在自动校准偏移…")
            case "pinning":
                badge = "锁定中"
                tone = .orange
                detailParts.append("共享内存直写锁定中…")
            case "failed":
                badge = "未命中"
                tone = .red
                detailParts.append("本次未能验证生效，请查看日志后重启游戏")
            case "perm_denied":
                badge = "权限受限"
                tone = .orange
                detailParts.append("读取 Config.wtf 被 macOS 拦截（外置盘/受保护目录）")
            case "region_unknown":
                badge = "区服未知"
                tone = .orange
                detailParts.append("未检测到区服配置，已安全跳过")
            case "paused":
                badge = "已暂停"
                tone = .orange
                detailParts.append("启动时反和谐处于暂停，保持原版")
            case "non_cn":
                badge = "外服跳过"
                tone = .green
                detailParts.append("非国服客户端，无需处理")
            case "partial":
                badge = "部分生效"
                tone = .orange
                detailParts.append("同端存在暂停进程")
            default:
                badge = "状态未知"
                tone = .orange
                detailParts.append("收到未识别的运行状态枚举")
            }

            cards.append(InstanceCardItem(
                id: inst.id,
                ordinal: ord,
                flavor: inst.flavor,
                flavorLabel: flavorLabel,
                launchTime: launchStr,
                stateBadge: badge,
                stateTone: tone,
                extraBadge: extraBadge,
                extraTone: extraTone,
                detail: detailParts.joined(separator: " · "),
                isStale: st.isStateStale
            ))
        }
        return cards
    }
}

// MARK: - Semantic Adaptive macOS Color Helpers (Light & Dark Aqua + High Contrast)
private extension Color {
    static let cardSurface = Color(nsColor: .controlBackgroundColor)
    static let cardBorder  = Color(nsColor: .separatorColor).opacity(0.45)
    static let windowCanvas = Color(nsColor: .windowBackgroundColor)

    static func semanticTone(_ t: StatusTone) -> Color {
        switch t {
        case .green:  return Color(nsColor: .systemGreen)
        case .orange: return Color(nsColor: .systemOrange)
        case .red:    return Color(nsColor: .systemRed)
        case .gray:   return .secondary
        }
    }

    static func semanticHint(_ t: HintTone) -> Color {
        switch t {
        case .orange: return Color(nsColor: .systemOrange)
        case .gold:   return Color(nsColor: .controlAccentColor)
        case .muted:  return .secondary
        }
    }
}

// MARK: - Reduce-Motion Aware Pulsing Status Dot (M04)
private final class PulseDotNSView: NSView {
    private let haloLayer = CAShapeLayer()
    private let coreLayer = CAShapeLayer()
    private var currentPulse = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = false
        haloLayer.isHidden = true
        layer?.addSublayer(haloLayer)
        layer?.addSublayer(coreLayer)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func layout() {
        super.layout()
        let cx = bounds.midX
        let cy = bounds.midY
        let coreR: CGFloat = 4.5
        let haloR: CGFloat = 4.8
        haloLayer.frame = CGRect(x: cx - haloR, y: cy - haloR, width: haloR * 2, height: haloR * 2)
        haloLayer.path = CGPath(ellipseIn: haloLayer.bounds, transform: nil)
        coreLayer.frame = CGRect(x: cx - coreR, y: cy - coreR, width: coreR * 2, height: coreR * 2)
        coreLayer.path = CGPath(ellipseIn: coreLayer.bounds, transform: nil)
    }

    func configure(color: NSColor, pulse: Bool, reduceMotion: Bool) {
        let effectivePulse = pulse && !reduceMotion && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
        let resolved = color.usingColorSpace(.sRGB) ?? color
        coreLayer.fillColor = resolved.cgColor
        haloLayer.fillColor = resolved.withAlphaComponent(0.38).cgColor
        if effectivePulse != currentPulse {
            currentPulse = effectivePulse
            haloLayer.removeAnimation(forKey: "pulse")
            if effectivePulse {
                haloLayer.isHidden = false
                let scale = CABasicAnimation(keyPath: "transform.scale")
                scale.fromValue = 1.0
                scale.toValue = 2.0
                let opacity = CABasicAnimation(keyPath: "opacity")
                opacity.fromValue = 0.65
                opacity.toValue = 0.0
                let group = CAAnimationGroup()
                group.animations = [scale, opacity]
                group.duration = 1.6
                group.repeatCount = .infinity
                group.timingFunction = CAMediaTimingFunction(name: .easeOut)
                group.isRemovedOnCompletion = false
                haloLayer.add(group, forKey: "pulse")
            } else {
                haloLayer.isHidden = true
            }
        }
    }
}

private struct PulsingDotView: NSViewRepresentable {
    let tone: StatusTone
    let pulse: Bool
    let reduceMotion: Bool

    private static func nsColor(for tone: StatusTone) -> NSColor {
        switch tone {
        case .green:  return .systemGreen
        case .orange: return .systemOrange
        case .red:    return .systemRed
        case .gray:   return .secondaryLabelColor
        }
    }

    func makeNSView(context: Context) -> PulseDotNSView {
        let v = PulseDotNSView(frame: NSRect(x: 0, y: 0, width: 14, height: 14))
        v.configure(color: Self.nsColor(for: tone), pulse: pulse, reduceMotion: reduceMotion)
        return v
    }

    func updateNSView(_ nsView: PulseDotNSView, context: Context) {
        nsView.configure(color: Self.nsColor(for: tone), pulse: pulse, reduceMotion: reduceMotion)
    }
}

// MARK: - Native macOS Grouped Card Container
private struct NativeCard<Content: View>: View {
    let content: () -> Content
    init(@ViewBuilder content: @escaping () -> Content) {
        self.content = content
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            content()
        }
        .padding(14)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(Color.cardSurface)
        )
        .overlay(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .stroke(Color.cardBorder, lineWidth: 1)
        )
    }
}

// MARK: - Main Native macOS Control Center View (Light & Dark Aqua, M01-M05, R29 Scroll-Safe)
struct ControlCenterView: View {
    @ObservedObject var model: PatcherViewModel
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private var isConnectedLive: Bool {
        model.isSocketOpen || model.state.isConnected
    }

    private var isFirstTimeSetupScene: Bool {
        !isConnectedLive &&
        !model.daemonInstalled &&
        model.lastKnownCards.isEmpty &&
        !model.isDaemonMaintenanceBusy
    }

    private var isDisconnectedWithContextScene: Bool {
        !isConnectedLive && !isFirstTimeSetupScene
    }

    private var needsMiddleScroll: Bool {
        // R29 C32: Always enable middle ScrollView when height budget is tight (< 580pt) or tall content is active,
        // while keeping 0-2 instances on standard displays (maxWindowHeight >= 580pt) compact without scrollbars.
        if model.maxWindowHeight < 580 { return true }
        let cardCount = max(model.instanceCards.count, model.lastKnownCards.count)
        if cardCount >= 3 { return true }
        if model.showSIPGuide { return true }
        if cardCount >= 1 && (model.showPermActions || !model.externalWoWVolumes.isEmpty) { return true }
        return false
    }

    // MARK: - Scene 01: First-Time Setup (Onboarding)
    @ViewBuilder
    private var setupSceneContent: some View {
        VStack(alignment: .leading, spacing: 12) {
            VStack(alignment: .leading, spacing: 4) {
                Text("设置后台服务")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundColor(.primary)
                Text("服务会在开机后运行。即使退出界面，它也能检测新启动的游戏。")
                    .font(.system(size: 12.5))
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }

            NativeCard {
                // Row 1: Hardware & macOS requirement
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "checkmark.circle.fill")
                        .font(.system(size: 16))
                        .foregroundColor(.semanticTone(.green))
                        .accessibilityHidden(true)
                    VStack(alignment: .leading, spacing: 2) {
                        Text("机型与系统")
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundColor(.primary)
                        Text("Apple 芯片，macOS 14 或更高版本")
                            .font(.system(size: 12))
                            .foregroundColor(.secondary)
                    }
                    Spacer(minLength: 8)
                    Text("符合要求")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundColor(.primary)
                }
                .accessibilityElement(children: .combine)

                Divider()

                // Row 2: SIP Debugging Restriction
                VStack(alignment: .leading, spacing: 8) {
                    HStack(alignment: .top, spacing: 10) {
                        Image(systemName: sipSymbolName)
                            .font(.system(size: 16))
                            .foregroundColor(.semanticTone(model.sipTone))
                            .accessibilityHidden(true)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("系统调试权限")
                                .font(.system(size: 13, weight: .semibold))
                                .foregroundColor(.primary)
                            Text(sipRequirementDescription)
                                .font(.system(size: 12))
                                .foregroundColor(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                        Spacer(minLength: 8)
                        Text(sipShortStatusLabel)
                            .font(.system(size: 12.5, weight: .medium))
                            .foregroundColor(model.sipTone == .red ? .semanticTone(.red) : .primary)
                    }
                    .accessibilityElement(children: .combine)

                    if model.sipTone != .green {
                        HStack {
                            Button(model.showSIPGuide ? "收起说明" : "查看说明…") {
                                model.showSIPGuide.toggle()
                                model.onLayoutSizeChanged?()
                            }
                            .buttonStyle(.bordered)
                            .controlSize(.small)
                            Spacer()
                        }
                        .padding(.leading, 26)
                    }
                }
            }

            if model.showSIPGuide {
                sipGuideCard
            }

            Text("外置盘访问权限只在实际出现读取问题时再检查。")
                .font(.system(size: 12))
                .foregroundColor(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
    }

    // MARK: - Scene 05: Disconnected With Context / Approval / Busy
    @ViewBuilder
    private var disconnectedSceneContent: some View {
        VStack(alignment: .leading, spacing: 12) {
            NativeCard {
                HStack(spacing: 8) {
                    if model.statusPulse && !reduceMotion {
                        PulsingDotView(tone: model.statusTone, pulse: true, reduceMotion: reduceMotion)
                            .frame(width: 14, height: 14)
                            .accessibilityHidden(true)
                    } else {
                        Image(systemName: disconnectedHeaderSymbol)
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundColor(.semanticTone(model.statusTone))
                            .accessibilityHidden(true)
                    }
                    Text(disconnectedHeaderTitle)
                        .font(.system(size: 13.5, weight: .semibold))
                        .foregroundColor(.primary)
                        .lineLimit(1)
                    Spacer(minLength: 8)
                    if let updated = model.lastKnownUpdatedTime {
                        Text("上次更新 \(updated)")
                            .font(.system(size: 12))
                            .foregroundColor(.secondary)
                    } else {
                        Text(model.registrationStatus == .requiresApproval ? "待批准" : "未连接")
                            .font(.system(size: 12))
                            .foregroundColor(.secondary)
                    }
                }

                if model.registrationStatus == .requiresApproval {
                    Divider()
                    VStack(alignment: .leading, spacing: 8) {
                        Text("请在「系统设置 → 通用 → 登录项」中允许 CN-WoW Patcher 后台运行，批准后会自动连接。")
                            .font(.system(size: 12))
                            .foregroundColor(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                        Button("打开登录项设置…") {
                            model.onOpenLoginItems?()
                        }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                    }
                } else if model.sipTone != .green && model.sipStatus != nil {
                    Divider()
                    HStack(spacing: 8) {
                        Image(systemName: sipSymbolName)
                            .foregroundColor(.semanticTone(model.sipTone))
                        Text(model.sipText)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundColor(.primary)
                        Spacer()
                        Button(model.showSIPGuide ? "收起说明" : "查看说明…") {
                            model.showSIPGuide.toggle()
                            model.onLayoutSizeChanged?()
                        }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                    }
                }

                Divider()

                // Frozen last-known toggle
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Toggle(isOn: .constant(model.lastKnownEnabled ?? model.state.enabled)) {
                            Text("为新启动的游戏启用反和谐")
                                .font(.system(size: 13, weight: .medium))
                                .foregroundColor(.primary)
                        }
                        .toggleStyle(.switch)
                        .controlSize(.small)
                        .disabled(true)
                        .accessibilityLabel("为新启动的游戏启用反和谐")
                        .accessibilityValue((model.lastKnownEnabled ?? model.state.enabled) ? "上次为已启用，当前不可更改" : "上次为已暂停，当前不可更改")
                        .accessibilityHint("重新连接后台服务后才能更改")
                    }
                    Text(model.isDaemonMaintenanceBusy
                         ? model.statusText
                         : "开关显示上次收到的值。重新连接后才能更改。")
                        .font(.system(size: 12))
                        .foregroundColor(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            if model.showSIPGuide {
                sipGuideCard
            }

            // Last-known windows section (Scene 05)
            if !model.lastKnownCards.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    Text("上次连接时的窗口")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundColor(.primary)
                        .padding(.leading, 2)
                    NativeCard {
                        VStack(spacing: 10) {
                            ForEach(Array(model.lastKnownCards.enumerated()), id: \.element.id) { idx, card in
                                if idx > 0 { Divider() }
                                instanceCardRow(card, historical: true)
                            }
                        }
                    }
                }
            } else if !model.isDaemonMaintenanceBusy {
                Text(model.hintText)
                    .font(.system(size: 12))
                    .foregroundColor(.semanticHint(model.hintTone))
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    // MARK: - Scenes 02 / 03 / 04: Connected Live Control Center
    @ViewBuilder
    private var connectedSceneContent: some View {
        VStack(alignment: .leading, spacing: 12) {
            // Card 1: Service Status + Master Switch
            NativeCard {
                HStack(spacing: 8) {
                    if model.statusPulse && !reduceMotion {
                        PulsingDotView(tone: serviceIndicatorTone, pulse: true, reduceMotion: reduceMotion)
                            .frame(width: 14, height: 14)
                            .accessibilityHidden(true)
                    } else {
                        Image(systemName: serviceHeaderSymbol)
                            .font(.system(size: 14, weight: .medium))
                            .foregroundColor(.semanticTone(serviceIndicatorTone))
                            .accessibilityHidden(true)
                    }
                    Text(serviceHeaderTitle)
                        .font(.system(size: 13.5, weight: .semibold))
                        .foregroundColor(.primary)
                        .lineLimit(1)
                    Spacer(minLength: 8)
                    Text(serviceRightBadge)
                        .font(.system(size: 12))
                        .foregroundColor(model.helperTone == .orange ? .semanticTone(.orange) : .secondary)
                        .lineLimit(1)
                }
                .accessibilityElement(children: .combine)

                if model.sipTone != .green {
                    Divider()
                    HStack(spacing: 8) {
                        Image(systemName: sipSymbolName)
                            .foregroundColor(.semanticTone(model.sipTone))
                        Text(model.sipText)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundColor(.primary)
                        Spacer()
                        Button(model.showSIPGuide ? "收起说明" : "查看说明…") {
                            model.showSIPGuide.toggle()
                            model.onLayoutSizeChanged?()
                        }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                    }
                }

                Divider()

                // Master Toggle Row (M04: real accessible label, value & hint; R38/R50: daemon-confirmed state + instant reverse clear)
                VStack(alignment: .leading, spacing: 6) {
                    HStack(spacing: 8) {
                        Toggle(isOn: Binding(
                            get: { model.state.enabled },
                            set: { newVal in
                                if let onFlip = model.onToggleFlip {
                                    onFlip()
                                } else {
                                    model.onToggleEnable?(newVal)
                                }
                            }
                        )) {
                            Text("为新启动的游戏启用反和谐")
                                .font(.system(size: 13, weight: .medium))
                                .foregroundColor(.primary)
                        }
                        .toggleStyle(.switch)
                        .controlSize(.small)
                        .disabled(!model.canToggleEnable)
                        .accessibilityLabel("为新启动的游戏启用反和谐")
                        .accessibilityValue(toggleAccessibilityValue)
                        .accessibilityHint("只影响后续新启动的国服无限服和正式服窗口，已运行窗口不受影响")

                        if let pending = model.togglePendingLabel {
                            Text(pending)
                                .font(.system(size: 11.5, weight: .medium))
                                .foregroundColor(.semanticTone(.orange))
                                .lineLimit(1)
                                .fixedSize(horizontal: true, vertical: false)
                        }
                    }

                    Text(toggleScopeCaption)
                        .font(.system(size: 11.5))
                        .foregroundColor(toggleScopeCaptionColor)
                        .lineLimit(1)
                        .minimumScaleFactor(0.82)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
            }

            if model.showSIPGuide {
                sipGuideCard
            }

            // Card 2: Current Game Windows (or Waiting Card)
            if !model.instanceCards.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Text("当前游戏窗口")
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundColor(.primary)
                        Spacer()
                        if model.state.capTruncated {
                            Label("已达追踪上限", systemImage: "exclamationmark.triangle.fill")
                                .font(.system(size: 11))
                                .foregroundColor(.semanticTone(.orange))
                        }
                    }
                    .padding(.horizontal, 2)

                    NativeCard {
                        VStack(spacing: 10) {
                            ForEach(Array(model.instanceCards.enumerated()), id: \.element.id) { idx, card in
                                if idx > 0 { Divider() }
                                instanceCardRow(card, historical: false)
                            }
                        }
                    }
                }
            } else if model.state.isLegacySummaryOnly && model.state.gameRunning {
                NativeCard {
                    HStack(alignment: .top, spacing: 10) {
                        Image(systemName: "info.circle.fill")
                            .font(.system(size: 16))
                            .foregroundColor(.semanticTone(.orange))
                        VStack(alignment: .leading, spacing: 3) {
                            Text(model.statusText)
                                .font(.system(size: 13, weight: .semibold))
                                .foregroundColor(.primary)
                                .fixedSize(horizontal: false, vertical: true)
                            Text("当前连接旧版后台，仅有总体状态。请在「设置」中更新后台服务以查看逐窗口明细。")
                                .font(.system(size: 12))
                                .foregroundColor(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
            } else {
                // Waiting / Idle / Syncing / Paused Card (Scene 02)
                NativeCard {
                    HStack(alignment: .top, spacing: 10) {
                        Image(systemName: idleCardSymbol)
                            .font(.system(size: 17))
                            .foregroundColor(idleCardIconColor)
                            .frame(width: 22, alignment: .center)
                            .accessibilityHidden(true)
                        VStack(alignment: .leading, spacing: 3) {
                            Text(idleCardTitle)
                                .font(.system(size: 13.5, weight: .semibold))
                                .foregroundColor(.primary)
                                .lineLimit(1)
                                .minimumScaleFactor(0.85)
                            Text(idleCardSubtitle)
                                .font(.system(size: 11.5))
                                .foregroundColor(.secondary)
                                .lineLimit(1)
                                .minimumScaleFactor(0.82)
                        }
                        Spacer(minLength: 8)
                        Text(model.bnetRunning ? "战网已打开" : "战网未运行")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundColor(model.bnetRunning ? .primary : .secondary)
                    }
                    .accessibilityElement(children: .combine)
                }
            }

            // Actual TCC Permission Failure Guidance (M03: prominent ONLY when EPERM actually occurred)
            if model.showPermActions {
                NativeCard {
                    VStack(alignment: .leading, spacing: 8) {
                        Label("读取外置盘/受保护目录被 macOS 拦截", systemImage: "lock.shield.fill")
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundColor(.semanticTone(.orange))
                        Text("请在「系统设置 → 隐私与安全性 → 完全磁盘访问权限」中勾选 \(kLaunchDaemonLabel)，然后重启游戏。")
                            .font(.system(size: 12))
                            .foregroundColor(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                        HStack(spacing: 8) {
                            Button("打开权限设置…") {
                                model.onOpenFullDiskAccess?()
                            }
                            .buttonStyle(.borderedProminent)
                            .controlSize(.small)

                            Button("在 Finder 定位后台") {
                                model.onRevealHelperInFinder?()
                            }
                            .buttonStyle(.bordered)
                            .controlSize(.small)
                            .help("在 Finder 中高亮后台程序，可直接拖入「完全磁盘访问权限」列表")
                        }
                    }
                }
            } else if !model.externalWoWVolumes.isEmpty {
                // M03: Discreet collapsed disclosure for precheck (never looks like an active error)
                DisclosureGroup(
                    isExpanded: Binding(
                        get: { model.showExternalDriveHint },
                        set: { val in
                            model.showExternalDriveHint = val
                            model.onLayoutSizeChanged?()
                        }
                    )
                ) {
                    VStack(alignment: .leading, spacing: 6) {
                        Text("如游戏位于外置盘并遇到区服读取拦截，可为 \(kLaunchDaemonLabel) 放行完全磁盘访问权限。")
                            .font(.system(size: 11.5))
                            .foregroundColor(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                        HStack(spacing: 8) {
                            Button("打开权限设置…") { model.onOpenFullDiskAccess?() }
                                .buttonStyle(.bordered)
                                .controlSize(.small)
                            Button("在 Finder 定位后台") { model.onRevealHelperInFinder?() }
                                .buttonStyle(.bordered)
                                .controlSize(.small)
                        }
                    }
                    .padding(.top, 4)
                } label: {
                    Text("检测到外置盘游戏目录（仅遇权限拦截时需设置）")
                        .font(.system(size: 11.5))
                        .foregroundColor(.secondary)
                }
                .padding(.horizontal, 2)
            }
        }
    }

    // MARK: - Collapsible Apple Silicon 4-Step SIP Guide
    private var sipGuideCard: some View {
        NativeCard {
            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Label("系统调试权限（SIP）设置与还原说明", systemImage: "shield.lefthalf.filled")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundColor(.primary)
                    Spacer()
                    Button("收起") {
                        model.showSIPGuide = false
                        model.onLayoutSizeChanged?()
                    }
                    .buttonStyle(.borderless)
                    .font(.system(size: 11.5))
                }

                VStack(alignment: .leading, spacing: 4) {
                    ForEach(SIPGuide.appleSiliconSteps, id: \.self) { step in
                        Text(step)
                            .font(.system(size: 11.5))
                            .foregroundColor(.primary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }

                Text(SIPGuide.securityNote)
                    .font(.system(size: 11))
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)

                HStack(spacing: 8) {
                    copyCmdButton(title: "复制放行命令", cmd: SIPGuide.enableDebugCommand, prominent: true)
                    copyCmdButton(title: "复制还原命令", cmd: SIPGuide.restoreDefaultCommand, prominent: false)
                }
            }
        }
    }

    // MARK: - Main Body
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            // Top Bar (Shield + Title + Settings button)
            HStack(spacing: 8) {
                Image(systemName: "shield.lefthalf.filled")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundColor(.secondary)
                    .accessibilityHidden(true)
                Text("CN-WoW Patcher")
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundColor(.primary)
                Spacer()
                Button(action: { model.onOpenSettings?() }) {
                    Label("设置…", systemImage: "gearshape")
                        .font(.system(size: 12.5, weight: .medium))
                }
                .buttonStyle(.bordered)
                .controlSize(.regular)
                .help("打开设置与后台服务维护 (⌘,)")
            }
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)

            // Middle content (scroll-safe on compact displays or >=3 windows, zero scrollbar for 0-2 windows on regular screens)
            if needsMiddleScroll {
                ScrollView(.vertical, showsIndicators: true) {
                    sceneContent
                        .padding(.trailing, 4)
                }
                .frame(minHeight: 60)
                .layoutPriority(0)
            } else {
                sceneContent
                    .fixedSize(horizontal: false, vertical: true)
                    .layoutPriority(0)
            }

            // Footer Action Row (Always Visible)
            VStack(spacing: 12) {
                Divider()
                HStack(spacing: 10) {
                    Button("查看日志…") {
                        model.onOpenLogWindow?()
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.regular)
                    .help("查看运行日志与脱敏诊断报告 (⌘L)")

                    Spacer()

                    primaryFooterActionButton
                }
            }
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)
        }
        .padding(.horizontal, 18)
        .padding(.top, 14)
        .padding(.bottom, 16)
        .frame(width: 444)
        .frame(maxHeight: model.maxWindowHeight)
        .background(Color.windowCanvas)
    }

    @ViewBuilder
    private var sceneContent: some View {
        if isFirstTimeSetupScene {
            setupSceneContent
        } else if isDisconnectedWithContextScene {
            disconnectedSceneContent
        } else {
            connectedSceneContent
        }
    }

    @ViewBuilder
    private var primaryFooterActionButton: some View {
        if isConnectedLive {
            Button(model.bnetRunning ? "切换到战网" : "打开战网") {
                model.onOpenBattleNet?()
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.regular)
        } else if model.isDaemonMaintenanceBusy {
            Button(model.controls.buttonTitle) {}
                .buttonStyle(.borderedProminent)
                .controlSize(.regular)
                .disabled(true)
        } else if model.canManualReconnect {
            Button("重新连接") {
                model.onReconnectDaemon?()
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.regular)
        } else {
            let installBlockedBySIP = (model.sipStatus == .restricted)
            Button("安装后台服务…") {
                model.onToggleDaemon?()
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.regular)
            .disabled(!model.controls.buttonEnabled || installBlockedBySIP)
            .help(installBlockedBySIP ? "请先在恢复模式放行系统调试权限后再安装" : "安装常驻后台服务（仅需一次管理员授权）")
        }
    }

    // MARK: - Instance Row (Native, Non-Color-Only Glyph + Feature-Scoped Time + VoiceOver Combined)
    private func instanceCardRow(_ card: InstanceCardItem, historical: Bool) -> some View {
        let iconName = instanceSymbolName(card, historical: historical)
        let iconColor = instanceSymbolColor(card, historical: historical)
        let launchAndConfirm = card.detail.isEmpty
            ? "\(card.launchTime) 启动"
            : "\(card.launchTime) 启动 · \(card.detail)"
        let extraText = card.extraBadge.map { formattedRetailSubline($0, historical: historical) }

        return HStack(alignment: .top, spacing: 10) {
            Image(systemName: iconName)
                .font(.system(size: 16))
                .foregroundColor(iconColor)
                .frame(width: 20, alignment: .center)
                .padding(.top, 1)
                .accessibilityHidden(true)

            VStack(alignment: .leading, spacing: 2.5) {
                HStack(alignment: .firstTextBaseline, spacing: 6) {
                    if card.isStale && !historical {
                        Text("上次")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundColor(.semanticTone(.orange))
                            .padding(.horizontal, 5)
                            .padding(.vertical, 1)
                            .background(Color.semanticTone(.orange).opacity(0.14))
                            .cornerRadius(4)
                    }
                    Text("\(card.flavorLabel) #\(card.ordinal)")
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundColor(.primary)
                    Spacer(minLength: 8)
                    Text(card.stateBadge)
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundColor(historical ? .secondary : (card.stateTone == .red ? .semanticTone(.red) : .primary))
                        .lineLimit(1)
                }

                Text(launchAndConfirm)
                    .font(.system(size: 11.5))
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)

                if let line2 = extraText {
                    Text(line2)
                        .font(.system(size: 11.5))
                        .foregroundColor(historical ? .secondary : retailSublineColor(card.extraTone))
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel(instanceAccessibilityLabel(card, launchAndConfirm: launchAndConfirm, extraText: extraText))
    }

    private func formattedRetailSubline(_ badge: String, historical: Bool) -> String {
        if historical { return badge }
        if badge == "12.0 已确认" { return "载入界面 12.0 已确认" }
        if badge == "12.0 复核中" { return "载入界面 12.0 复核中…" }
        if badge == "12.0 扫描中" { return "载入界面扫描中…" }
        if badge == "12.0 写入失败" { return "载入界面写入失败，未能确认。" }
        if badge == "12.0 未匹配" { return "载入界面未匹配（反和谐不受影响）。" }
        if badge == "12.0 末轮未复核" { return "载入界面已写入，但末轮复核未验证。" }
        if badge == "12.0 部分生效" { return "载入界面部分生效。" }
        if badge == "12.0 复核异常" { return "载入界面复核异常，暂时无法确认。" }
        return badge
    }

    private func retailSublineColor(_ tone: StatusTone) -> Color {
        switch tone {
        case .red:    return .semanticTone(.red)
        case .orange: return .semanticTone(.orange)
        case .green:  return .secondary
        case .gray:   return .secondary
        }
    }

    private func instanceSymbolName(_ card: InstanceCardItem, historical: Bool) -> String {
        if historical { return "clock" }
        if card.stateTone == .red { return "xmark.circle.fill" }
        if card.extraBadge != nil && (card.extraTone == .orange || card.extraTone == .red) {
            return "exclamationmark.triangle.fill"
        }
        switch card.stateTone {
        case .green:
            return (card.extraBadge != nil && card.extraTone == .gray) ? "clock.badge.checkmark" : "checkmark.circle.fill"
        case .orange:
            return card.stateBadge.contains("暂停") ? "pause.circle.fill" : "exclamationmark.triangle.fill"
        case .red:
            return "xmark.circle.fill"
        case .gray:
            return "clock"
        }
    }

    private func instanceSymbolColor(_ card: InstanceCardItem, historical: Bool) -> Color {
        if historical { return .secondary }
        if card.stateTone == .red { return .semanticTone(.red) }
        if card.extraBadge != nil && (card.extraTone == .orange || card.extraTone == .red) {
            return .semanticTone(card.extraTone)
        }
        return .semanticTone(card.stateTone)
    }

    private func instanceAccessibilityLabel(
        _ card: InstanceCardItem,
        launchAndConfirm: String,
        extraText: String?
    ) -> String {
        var parts = ["\(card.flavorLabel) 窗口 \(card.ordinal)", card.stateBadge, launchAndConfirm]
        if let extraText = extraText {
            parts.append(extraText)
        }
        return parts.joined(separator: "，")
    }

    // MARK: - Computed Semantic Helpers
    private var sipSymbolName: String {
        switch model.sipTone {
        case .green:  return "checkmark.circle.fill"
        case .red:    return "exclamationmark.triangle.fill"
        case .orange: return "exclamationmark.circle.fill"
        case .gray:   return "clock"
        }
    }

    private var sipShortStatusLabel: String {
        switch model.sipTone {
        case .green:  return "已满足"
        case .red:    return "尚未满足"
        case .orange: return "检测失败"
        case .gray:   return "检测中…"
        }
    }

    private var sipRequirementDescription: String {
        switch model.sipTone {
        case .green:
            return "调试限制已放行，其余系统完整性保护保持开启。"
        case .red:
            return "这项系统设置会影响整台 Mac。请先阅读影响和恢复方法。"
        case .orange:
            return "暂时未能读取系统调试限制，可先安装后台服务复检或查看说明。"
        case .gray:
            return "正在检查当前系统的调试权限状态…"
        }
    }

    private var disconnectedHeaderSymbol: String {
        if model.isDaemonMaintenanceBusy { return "arrow.triangle.2.circlepath" }
        if model.registrationStatus == .requiresApproval { return "person.badge.key" }
        return "exclamationmark.triangle"
    }

    private var disconnectedHeaderTitle: String {
        if model.isDaemonMaintenanceBusy { return model.helperText }
        if model.registrationStatus == .requiresApproval { return "后台服务等待系统批准" }
        return "后台连接中断"
    }

    private var serviceIndicatorTone: StatusTone {
        if model.state.protocolIncompatible || model.state.isDaemonVersionUnknown || model.state.isStateStale {
            return .orange
        }
        if model.state.negotiationState == .negotiatingV2 || (model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan) {
            return .orange
        }
        return model.helperTone == .orange ? .orange : .green
    }

    private var serviceHeaderSymbol: String {
        if serviceIndicatorTone == .orange { return "exclamationmark.triangle" }
        return "checkmark.circle"
    }

    private var serviceHeaderTitle: String {
        if model.state.protocolIncompatible { return "后台协议版本不兼容" }
        if model.state.negotiationState == .negotiatingV2 {
            return model.state.initialSyncTimedOut ? "后台状态同步超时" : "正在同步后台状态…"
        }
        if model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan {
            return "后台首次扫描中…"
        }
        if model.state.isStateStale { return "后台状态暂未更新" }
        if model.state.isDaemonOutdated { return "后台服务待更新" }
        if model.state.isDaemonNewer { return "后台版本较新" }
        if model.state.isDaemonVersionUnknown { return "后台版本无法识别" }
        return "后台服务运行中"
    }

    private var serviceRightBadge: String {
        if model.state.protocolIncompatible || model.state.isDaemonVersionUnknown { return "只读保护" }
        if model.state.negotiationState == .negotiatingV2 { return "同步中" }
        if model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan { return "等待首扫" }
        if model.state.isStateStale { return "已过期" }
        if model.state.isDaemonOutdated { return "请更新" }
        if !model.state.gameRunning && !model.state.fastGear { return "已连接 · 省电" }
        return "已连接"
    }

    private var toggleAccessibilityValue: String {
        if let pending = model.togglePendingLabel {
            return pending
        }
        return model.state.enabled ? "已开启" : "已暂停"
    }

    private var toggleScopeCaption: String {
        if let fb = model.toggleFeedback {
            return fb
        }
        if model.state.protocolIncompatible || model.state.isDaemonVersionUnknown ||
           model.state.negotiationState == .negotiatingV2 ||
           (model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan) ||
           model.state.isStateStale {
            return model.hintText
        }
        if !model.state.enabled {
            return "新窗口将保持原版。已经生效的更改会保留到游戏退出。"
        }
        return "适用于国服无限服和正式服。"
    }

    private var toggleScopeCaptionColor: Color {
        if model.toggleFeedback != nil { return Color(nsColor: .controlAccentColor) }
        if model.state.protocolIncompatible || model.state.isDaemonVersionUnknown || model.state.isStateStale {
            return .semanticTone(.orange)
        }
        return .secondary
    }

    private var idleCardSymbol: String {
        if model.state.negotiationState == .negotiatingV2 ||
           (model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan) ||
           model.state.isStateStale {
            return "clock"
        }
        if !model.state.enabled { return "pause.circle" }
        return "gamecontroller"
    }

    private var idleCardIconColor: Color {
        if !model.state.enabled || model.state.isStateStale { return .semanticTone(.orange) }
        return .secondary
    }

    private var idleCardTitle: String {
        if model.state.negotiationState == .negotiatingV2 ||
           (model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan) ||
           model.state.isStateStale || model.state.protocolIncompatible {
            return model.statusText
        }
        return model.state.enabled ? "等待游戏启动" : "已暂停新窗口反和谐"
    }

    private var idleCardSubtitle: String {
        if model.state.negotiationState == .negotiatingV2 ||
           (model.state.negotiationState == .v2Ready && !model.state.hasCompletedInitialScan) ||
           model.state.isStateStale || model.state.protocolIncompatible {
            return model.hintText
        }
        if !model.state.enabled {
            return "重新开启上方开关后，新启动的游戏窗口会自动生效。"
        }
        return "从战网启动游戏后，窗口状态会显示在这里。"
    }

    private func copyCmdButton(title: String, cmd: String, prominent: Bool) -> some View {
        let isCopied = (model.copiedCmd == cmd)
        let action: () -> Void = {
            let vm = model
            NSPasteboard.general.clearContents()
            NSPasteboard.general.setString(cmd, forType: .string)
            vm.copiedCmd = cmd
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.8) { [weak vm] in
                if vm?.copiedCmd == cmd { vm?.copiedCmd = nil }
            }
        }
        return Group {
            if prominent {
                Button(action: action) {
                    Label(isCopied ? "已复制" : title, systemImage: isCopied ? "checkmark" : "doc.on.doc")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
            } else {
                Button(action: action) {
                    Label(isCopied ? "已复制" : title, systemImage: isCopied ? "checkmark" : "doc.on.doc")
                }
                .buttonStyle(.bordered)
                .controlSize(.small)
            }
        }
    }
}

// MARK: - Dedicated Native macOS Settings Window (⌘, — M01/M02/M03)
struct SettingsWindowView: View {
    @ObservedObject var model: PatcherViewModel

    private var serviceStatusSummary: String {
        if model.isDaemonMaintenanceBusy { return model.controls.buttonTitle }
        if model.isSocketOpen {
            if model.state.protocolIncompatible { return "协议不兼容（只读）" }
            if model.state.isDaemonVersionUnknown { return "版本未知（只读）" }
            if model.state.isDaemonNewer { return "运行中（版本较新）" }
            if model.state.isDaemonOutdated { return "运行中（待更新）" }
            return "运行中"
        }
        if model.registrationStatus == .requiresApproval { return "等待系统登录项批准" }
        return model.daemonInstalled ? "已安装（未连接）" : "未安装"
    }

    private var versionSummary: String {
        let appDisplay = "\(kExpectedHelperVer) (\(kExpectedHelperBuild))"
        guard model.isSocketOpen else { return appDisplay }
        if model.state.daemonVersionRelation == .exact {
            return appDisplay
        }
        let hv = model.state.helperVersion.isEmpty ? "未知" : model.state.helperVersion
        let hb = model.state.helperBuild.map { " (\($0))" } ?? ""
        return "界面 \(appDisplay) · 后台 \(hv)\(hb)"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack(spacing: 8) {
                Image(systemName: "gearshape")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundColor(.secondary)
                    .accessibilityHidden(true)
                Text("设置")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundColor(.primary)
            }

            // Section 1: Display & Launch Preferences (M02: fully decoupled)
            VStack(alignment: .leading, spacing: 6) {
                Text("显示与启动")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundColor(.primary)
                    .padding(.leading, 2)

                NativeCard {
                    Toggle("在 Dock 中显示图标", isOn: Binding(
                        get: { model.showDockIcon },
                        set: { model.onSetShowDockIcon?($0) }
                    ))
                    .toggleStyle(.checkbox)
                    .font(.system(size: 13))

                    Toggle("启动时显示主窗口", isOn: Binding(
                        get: { model.openWindowAtLaunch },
                        set: { model.onSetOpenWindowAtLaunch?($0) }
                    ))
                    .toggleStyle(.checkbox)
                    .font(.system(size: 13))

                    HStack {
                        Text("外观")
                            .font(.system(size: 13))
                            .foregroundColor(.primary)
                        Spacer()
                        Picker("外观", selection: Binding(
                            get: { model.appearanceMode },
                            set: { model.onSetAppearanceMode?($0) }
                        )) {
                            ForEach(AppAppearanceMode.allCases, id: \.self) { mode in
                                Text(mode.displayTitle).tag(mode)
                            }
                        }
                        .pickerStyle(.segmented)
                        .labelsHidden()
                        .frame(width: 210)
                    }

                    Divider()

                    Text("关闭主窗口后，仍可从菜单栏打开。退出界面后，已安装的后台服务会继续运行；重启后台服务后，开关会恢复为默认启用。")
                        .font(.system(size: 11.5))
                        .foregroundColor(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            // Section 2: Maintenance & Lifecycle (M01/M03)
            VStack(alignment: .leading, spacing: 6) {
                Text("维护")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundColor(.primary)
                    .padding(.leading, 2)

                NativeCard {
                    HStack {
                        Text("后台服务")
                            .font(.system(size: 13))
                            .foregroundColor(.secondary)
                        Text(serviceStatusSummary)
                            .font(.system(size: 13, weight: .medium))
                            .foregroundColor(.primary)
                        Spacer()
                        if model.registrationStatus != .unknown {
                            Text(model.registrationStatus.displayText)
                                .font(.system(size: 11.5))
                                .foregroundColor(model.registrationStatus == .requiresApproval ? .semanticTone(.orange) : .secondary)
                        }
                    }

                    HStack {
                        Text("界面与后台版本")
                            .font(.system(size: 13))
                            .foregroundColor(.secondary)
                        Text(versionSummary)
                            .font(.system(size: 13, design: .monospaced))
                            .foregroundColor(.primary)
                        Spacer()
                    }

                    if model.registrationStatus == .requiresApproval {
                        Button("打开系统登录项设置…") {
                            model.onOpenLoginItems?()
                        }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                    }

                    Divider()

                    HStack(spacing: 8) {
                        Button("打开发布页") {
                            model.onOpenReleasesPage?()
                        }
                        .buttonStyle(.bordered)
                        .controlSize(.regular)

                        Spacer()

                        if !model.controls.menuUninstallHidden && model.controls.menuUninstallEnabled {
                            Button("卸载后台服务…") {
                                model.onUninstallDaemon?()
                            }
                            .buttonStyle(.bordered)
                            .controlSize(.regular)
                        }

                        settingsPrimaryMaintenanceButton
                    }
                }
            }

            if model.showPermActions || !model.externalWoWVolumes.isEmpty {
                HStack(spacing: 8) {
                    Button("完全磁盘访问权限…") { model.onOpenFullDiskAccess?() }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                    Button("在 Finder 定位后台") { model.onRevealHelperInFinder?() }
                        .buttonStyle(.bordered)
                        .controlSize(.small)
                    Spacer()
                }
            }
        }
        .padding(18)
        .frame(width: 448)
        .background(Color.windowCanvas)
    }

    @ViewBuilder
    private var settingsPrimaryMaintenanceButton: some View {
        switch model.controls.primaryAction {
        case .uninstall:
            Button("卸载后台服务…") {
                model.onToggleDaemon?()
            }
            .buttonStyle(.bordered)
            .controlSize(.regular)
            .disabled(!model.controls.buttonEnabled)
        case .install, .update, .reinstall:
            let blockedBySIP = (model.controls.primaryAction == .install && model.sipStatus == .restricted)
            Button("\(model.controls.buttonTitle)…") {
                model.onToggleDaemon?()
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.regular)
            .disabled(!model.controls.buttonEnabled || blockedBySIP)
        case .busy, .newerDaemon:
            Button(model.controls.buttonTitle) {}
                .buttonStyle(.bordered)
                .controlSize(.regular)
                .disabled(true)
        }
    }
}

// MARK: - Native Adaptive Searchable Log & Sanitized Diagnostics Window (⌘L / ⌘F / Esc — M01/M02/M05)
struct LogWindowView: View {
    @ObservedObject var model: PatcherViewModel
    @FocusState private var searchFocused: Bool

    private var filteredEntries: [LogEntry] {
        let q = model.logQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !q.isEmpty else { return model.logEntries }
        return model.logEntries.filter { $0.text.localizedCaseInsensitiveContains(q) }
    }

    private func colorForLine(_ line: String) -> Color {
        if line.contains("[错误]") || line.contains("失败") || line.contains("拒绝") {
            return Color(nsColor: .systemRed)
        }
        if line.contains("[警告]") || line.contains("权限") || line.contains("需重启") || line.contains("未落盘") || line.contains("冲突") {
            return Color(nsColor: .systemOrange)
        }
        if line.contains("已验证") || line.contains("已生效") || line.contains("握手校验通过") || line.contains("复核稳定") {
            return Color(nsColor: .systemGreen)
        }
        if line.contains("[战网]") {
            return Color(nsColor: .systemBlue)
        }
        if line.contains("[系统]") || line.contains("[界面]") || line.contains("[提示]") {
            return .secondary
        }
        return .primary
    }

    var body: some View {
        VStack(spacing: 0) {
            // Toolbar
            HStack(spacing: 8) {
                HStack(spacing: 6) {
                    Image(systemName: "magnifyingglass")
                        .font(.system(size: 12))
                        .foregroundColor(.secondary)
                    TextField("筛选日志关键字… (⌘F)", text: $model.logQuery)
                        .textFieldStyle(.plain)
                        .font(.system(size: 12.5))
                        .focused($searchFocused)
                        .onExitCommand {
                            if !model.logQuery.isEmpty {
                                model.logQuery = ""
                            }
                        }
                    if !model.logQuery.isEmpty {
                        Button(action: { model.logQuery = "" }) {
                            Image(systemName: "xmark.circle.fill")
                                .font(.system(size: 12))
                                .foregroundColor(.secondary)
                        }
                        .buttonStyle(.plain)
                        .accessibilityLabel("清空筛选关键字")
                    }
                }
                .padding(.horizontal, 8)
                .padding(.vertical, 5)
                .background(Color.cardSurface)
                .overlay(RoundedRectangle(cornerRadius: 7).stroke(Color.cardBorder, lineWidth: 1))
                .cornerRadius(7)

                Button("预览诊断…") {
                    model.diagPreviewReportText = model.onCopyDiagnostics?() ?? ""
                    model.showDiagPreview = true
                }
                .buttonStyle(.bordered)
                .controlSize(.regular)
                .help("导出前预览将要复制的脱敏诊断内容")

                Button(action: {
                    let vm = model
                    if let report = vm.onCopyDiagnostics?() {
                        NSPasteboard.general.clearContents()
                        NSPasteboard.general.setString(report, forType: .string)
                        vm.copiedDiag = true
                        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak vm] in
                            vm?.copiedDiag = false
                        }
                    }
                }) {
                    Label(model.copiedDiag ? "已复制诊断" : "复制脱敏诊断", systemImage: model.copiedDiag ? "checkmark" : "doc.on.clipboard")
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.regular)
                .help("导出最近 40 条全部日志（不受搜索筛选影响），并自动脱敏用户名、卷名、PID 与绝对内存地址")

                Button("清空") {
                    model.onClearLogs?()
                    model.logUnseenNewCount = 0
                    model.logLastSeenEntryID = 0
                    model.logAutoFollowBottom = true
                }
                .buttonStyle(.bordered)
                .controlSize(.regular)
            }
            .padding(10)
            .background(Color.windowCanvas)

            Divider()

            // Log list with stable monotonic entry IDs (M05)
            ScrollViewReader { proxy in
                ZStack(alignment: .bottomTrailing) {
                    ScrollView {
                        LazyVStack(alignment: .leading, spacing: 3) {
                            ForEach(filteredEntries) { entry in
                                Text(entry.text)
                                    .font(.system(size: 11.5, design: .monospaced))
                                    .foregroundColor(colorForLine(entry.text))
                                    .frame(maxWidth: .infinity, alignment: .leading)
                                    .textSelection(.enabled)
                                    .id(entry.id)
                                    .onAppear {
                                        if entry.id == filteredEntries.last?.id {
                                            model.logAutoFollowBottom = true
                                            model.logUnseenNewCount = 0
                                        }
                                    }
                                    .onDisappear {
                                        if entry.id == filteredEntries.last?.id && model.logQuery.isEmpty {
                                            model.logAutoFollowBottom = false
                                        }
                                    }
                            }
                        }
                        .padding(12)
                    }
                    .background(Color(nsColor: .textBackgroundColor))
                    .onChange(of: model.logEntries.last?.id) {
                        guard let latestID = model.logEntries.last?.id else { return }
                        if latestID == model.logLastSeenEntryID { return }
                        let delta = (model.logLastSeenEntryID > 0 && latestID > model.logLastSeenEntryID) ? Int(latestID - model.logLastSeenEntryID) : 1
                        model.logLastSeenEntryID = latestID
                        if model.logAutoFollowBottom && model.logQuery.isEmpty {
                            proxy.scrollTo(latestID, anchor: .bottom)
                            model.logUnseenNewCount = 0
                        } else {
                            model.logUnseenNewCount += delta
                        }
                    }

                    if !model.logAutoFollowBottom && model.logUnseenNewCount > 0 && model.logQuery.isEmpty {
                        Button(action: {
                            model.logAutoFollowBottom = true
                            model.logUnseenNewCount = 0
                            if let lastID = filteredEntries.last?.id {
                                proxy.scrollTo(lastID, anchor: .bottom)
                            }
                        }) {
                            Label("新增 \(model.logUnseenNewCount) 条日志 · 回到底部", systemImage: "arrow.down.circle.fill")
                                .font(.system(size: 11.5, weight: .medium))
                        }
                        .buttonStyle(.borderedProminent)
                        .controlSize(.small)
                        .padding(12)
                    }
                }
            }

            Divider()

            HStack {
                Text("后台缓存上限 50 条 · 界面保留最近 200 条 · 脱敏诊断导出最近 40 条全部日志（不受筛选词影响）")
                    .font(.system(size: 11))
                    .foregroundColor(.secondary)
                    .lineLimit(1)
                    .minimumScaleFactor(0.85)
                Spacer()
                Text("当前显示 \(filteredEntries.count) / \(model.logEntries.count) 条")
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundColor(.secondary)
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .background(Color.windowCanvas)
        }
        .frame(minWidth: 600, minHeight: 360)
        .onReceive(NotificationCenter.default.publisher(for: .cnwowFocusLogSearch)) { _ in
            searchFocused = true
        }
        .sheet(isPresented: $model.showDiagPreview) {
            VStack(alignment: .leading, spacing: 12) {
                HStack {
                    Text("脱敏诊断报告预览")
                        .font(.system(size: 14, weight: .semibold))
                    Spacer()
                    Text("仅包含脱敏后的状态与最近 40 条日志")
                        .font(.system(size: 11.5))
                        .foregroundColor(.secondary)
                }
                ScrollView {
                    Text(model.diagPreviewReportText)
                        .font(.system(size: 11, design: .monospaced))
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .textSelection(.enabled)
                        .padding(10)
                }
                .background(Color(nsColor: .textBackgroundColor))
                .overlay(RoundedRectangle(cornerRadius: 8).stroke(Color.cardBorder, lineWidth: 1))
                .cornerRadius(8)

                HStack {
                    Spacer()
                    Button("关闭") { model.showDiagPreview = false }
                        .buttonStyle(.bordered)
                    Button("复制到剪贴板") {
                        let vm = model
                        NSPasteboard.general.clearContents()
                        NSPasteboard.general.setString(vm.diagPreviewReportText, forType: .string)
                        vm.copiedDiag = true
                        vm.showDiagPreview = false
                        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak vm] in
                            vm?.copiedDiag = false
                        }
                    }
                    .buttonStyle(.borderedProminent)
                }
            }
            .padding(16)
            .frame(width: 580, height: 420)
        }
    }
}
