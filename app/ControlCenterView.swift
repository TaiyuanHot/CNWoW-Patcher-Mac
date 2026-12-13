import Cocoa
import QuartzCore
import SwiftUI

// MARK: - View Model Bridging AppDelegate State to Adaptive Glass Scheme C SwiftUI Views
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
                badge = "反和谐已验证"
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
                        extraTone = .gray // blue progress badge rendered specially
                    }
                }
                if inst.confirmEpoch > 0 {
                    let cStr = StatusFormatter.formatClockTime(
                        Date(timeIntervalSince1970: TimeInterval(inst.confirmEpoch)),
                        timeZone: timeZone
                    )
                    // R47: Clearly scope confirmation timestamp to anti-censorship when Retail loading screen is unconfirmed/problematic.
                    detailParts.append(retailProblemOrPending ? "反和谐核对于 \(cStr)" : "确认于 \(cStr)")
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

// MARK: - Adaptive Frosted-Glass Control Center Palette (Dark Obsidian Glass + Light Control Center Glass)
private struct GlassPalette {
    let isDark: Bool

    var textPrimary: Color   { isDark ? .white.opacity(0.96) : Color(red: 0x11/255.0, green: 0x18/255.0, blue: 0x27/255.0) }
    var textTitle: Color     { isDark ? .white.opacity(0.90) : Color(red: 0x11/255.0, green: 0x18/255.0, blue: 0x27/255.0) }
    var textBody: Color      { isDark ? .white.opacity(0.86) : Color(red: 0x1F/255.0, green: 0x29/255.0, blue: 0x37/255.0) }
    var textSecondary: Color { isDark ? .white.opacity(0.64) : Color.black.opacity(0.60) }
    var textMuted: Color     { isDark ? .white.opacity(0.48) : Color.black.opacity(0.48) }

    var heroFill: Color       { isDark ? .white.opacity(0.055) : .white.opacity(0.66) }
    var stripFill: Color      { isDark ? .white.opacity(0.038) : .white.opacity(0.52) }
    var stripBorder: Color    { isDark ? .white.opacity(0.085) : .black.opacity(0.09) }
    var subCardFill: Color    { isDark ? .black.opacity(0.22)  : .white.opacity(0.76) }
    var subCardBorder: Color  { isDark ? .white.opacity(0.075) : .black.opacity(0.085) }
    var divider: Color        { isDark ? .white.opacity(0.08)  : .black.opacity(0.09) }
    var pillBg: Color         { isDark ? .white.opacity(0.08)  : .black.opacity(0.065) }
    var btnFill: Color        { isDark ? .white.opacity(0.08)  : .white.opacity(0.68) }
    var btnDisabledFill: Color { isDark ? .white.opacity(0.04) : .white.opacity(0.35) }
    var btnBorder: Color      { isDark ? .white.opacity(0.12)  : .black.opacity(0.13) }
    var btnText: Color        { isDark ? .white.opacity(0.88)  : Color(red: 0x17/255.0, green: 0x20/255.0, blue: 0x2C/255.0) }
    var btnDisabledText: Color { isDark ? .white.opacity(0.40) : Color.black.opacity(0.32) }

    var cGreen: Color  { isDark ? Color(red: 0x35/255.0, green: 0xC4/255.0, blue: 0x7A/255.0) : Color(red: 0x14/255.0, green: 0x83/255.0, blue: 0x4A/255.0) }
    var cOrange: Color { isDark ? Color(red: 0xE8/255.0, green: 0x94/255.0, blue: 0x3A/255.0) : Color(red: 0xBF/255.0, green: 0x62/255.0, blue: 0x05/255.0) }
    var cRed: Color    { isDark ? Color(red: 0xE0/255.0, green: 0x52/255.0, blue: 0x52/255.0) : Color(red: 0xC6/255.0, green: 0x28/255.0, blue: 0x28/255.0) }
    var cGray: Color   { isDark ? Color(red: 0x7B/255.0, green: 0x84/255.0, blue: 0x94/255.0) : Color(red: 0x5C/255.0, green: 0x66/255.0, blue: 0x76/255.0) }
    var cBlue: Color   { isDark ? Color(red: 0x38/255.0, green: 0xA3/255.0, blue: 0xFF/255.0) : Color(red: 0x00/255.0, green: 0x66/255.0, blue: 0xCC/255.0) }
    var cGold: Color   { isDark ? Color(red: 0xFF/255.0, green: 0xD7/255.0, blue: 0x00/255.0) : Color(red: 0x00/255.0, green: 0x62/255.0, blue: 0xC8/255.0) }
    var cWarnText: Color { isDark ? Color(red: 0xF6/255.0, green: 0xB2/255.0, blue: 0x6B/255.0) : Color(red: 0x9A/255.0, green: 0x4E/255.0, blue: 0x04/255.0) }

    var retailTagFg: Color  { isDark ? Color(red: 0x7C/255.0, green: 0xC4/255.0, blue: 0xFF/255.0) : Color(red: 0x00/255.0, green: 0x58/255.0, blue: 0xB8/255.0) }
    var foreverTagFg: Color { isDark ? Color(red: 0xF5/255.0, green: 0xCB/255.0, blue: 0x74/255.0) : Color(red: 0x9B/255.0, green: 0x56/255.0, blue: 0x06/255.0) }

    func tone(_ t: StatusTone) -> Color {
        switch t {
        case .green:  return cGreen
        case .orange: return cOrange
        case .red:    return cRed
        case .gray:   return cGray
        }
    }

    func hint(_ t: HintTone) -> Color {
        switch t {
        case .orange: return isDark ? Color(red: 0xF5/255.0, green: 0xA7/255.0, blue: 0x56/255.0) : cOrange
        case .gold:   return cGold
        case .muted:  return textSecondary
        }
    }

    func heroBorder(tone t: StatusTone) -> Color {
        switch t {
        case .green:  return cGreen.opacity(isDark ? 0.28 : 0.42)
        case .orange: return cOrange.opacity(isDark ? 0.28 : 0.44)
        case .red:    return cRed.opacity(isDark ? 0.30 : 0.44)
        case .gray:   return isDark ? .white.opacity(0.14) : .black.opacity(0.12)
        }
    }
}

// MARK: - Reduce-Motion Aware Pulsing Status Dot (Zero-Macro CoreAnimation Layer for Standalone CLT Compatibility, M04)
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
        haloLayer.fillColor = resolved.withAlphaComponent(0.42).cgColor
        if effectivePulse != currentPulse {
            currentPulse = effectivePulse
            haloLayer.removeAnimation(forKey: "pulse")
            if effectivePulse {
                haloLayer.isHidden = false
                let scale = CABasicAnimation(keyPath: "transform.scale")
                scale.fromValue = 1.0
                scale.toValue = 2.0
                let opacity = CABasicAnimation(keyPath: "opacity")
                opacity.fromValue = 0.72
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
    let isDark: Bool
    let reduceMotion: Bool

    private static func nsColor(for tone: StatusTone, isDark: Bool) -> NSColor {
        if isDark {
            switch tone {
            case .green:  return NSColor(srgbRed: 0x35/255.0, green: 0xC4/255.0, blue: 0x7A/255.0, alpha: 1.0)
            case .orange: return NSColor(srgbRed: 0xE8/255.0, green: 0x94/255.0, blue: 0x3A/255.0, alpha: 1.0)
            case .red:    return NSColor(srgbRed: 0xE0/255.0, green: 0x52/255.0, blue: 0x52/255.0, alpha: 1.0)
            case .gray:   return NSColor(srgbRed: 0x7B/255.0, green: 0x84/255.0, blue: 0x94/255.0, alpha: 1.0)
            }
        } else {
            switch tone {
            case .green:  return NSColor(srgbRed: 0x14/255.0, green: 0x83/255.0, blue: 0x4A/255.0, alpha: 1.0)
            case .orange: return NSColor(srgbRed: 0xBF/255.0, green: 0x62/255.0, blue: 0x05/255.0, alpha: 1.0)
            case .red:    return NSColor(srgbRed: 0xC6/255.0, green: 0x28/255.0, blue: 0x28/255.0, alpha: 1.0)
            case .gray:   return NSColor(srgbRed: 0x5C/255.0, green: 0x66/255.0, blue: 0x76/255.0, alpha: 1.0)
            }
        }
    }

    func makeNSView(context: Context) -> PulseDotNSView {
        let v = PulseDotNSView(frame: NSRect(x: 0, y: 0, width: 14, height: 14))
        v.configure(color: Self.nsColor(for: tone, isDark: isDark), pulse: pulse, reduceMotion: reduceMotion)
        return v
    }

    func updateNSView(_ nsView: PulseDotNSView, context: Context) {
        nsView.configure(color: Self.nsColor(for: tone, isDark: isDark), pulse: pulse, reduceMotion: reduceMotion)
    }
}

// MARK: - Scheme C Adaptive Frosted-Glass Control Center (Dark + Light macOS Vibrancy, R29 Scroll-Safe, M01-M05)
struct ControlCenterView: View {
    @ObservedObject var model: PatcherViewModel
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private var pal: GlassPalette {
        GlassPalette(isDark: colorScheme == .dark)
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

    private var effectiveToggleEnabled: Bool {
        model.isSocketOpen ? model.state.enabled : (model.lastKnownEnabled ?? model.state.enabled)
    }

    @ViewBuilder
    private var middleContent: some View {
        VStack(alignment: .leading, spacing: 12) {
            // 1. Master Control Hero Card (Status + Master Switch + Dynamic Live / Historical Instance Cards)
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 8) {
                    PulsingDotView(tone: model.statusTone, pulse: model.statusPulse, isDark: pal.isDark, reduceMotion: reduceMotion)
                        .frame(width: 14, height: 14)
                        .accessibilityHidden(true)
                    Text("反和谐守护状态")
                        .font(.system(size: 11.5, weight: .medium))
                        .foregroundColor(pal.textSecondary)
                    Spacer()
                    HStack(spacing: 6) {
                        Text(model.togglePendingLabel ?? (effectiveToggleEnabled ? "反和谐" : "已暂停"))
                            .font(.system(size: 12, weight: .medium))
                            .foregroundColor(model.togglePendingLabel != nil
                                             ? pal.cGold
                                             : (effectiveToggleEnabled ? pal.cGreen : pal.cOrange))
                        Toggle(isOn: Binding(
                            get: { effectiveToggleEnabled },
                            set: { newVal in
                                if let onFlip = model.onToggleFlip {
                                    onFlip()
                                } else {
                                    model.onToggleEnable?(newVal)
                                }
                            }
                        )) {
                            Text("为新启动的游戏启用反和谐")
                        }
                        .toggleStyle(.switch)
                        .controlSize(.small)
                        .labelsHidden()
                        .disabled(!model.canToggleEnable)
                        .accessibilityLabel("为新启动的游戏启用反和谐")
                        .accessibilityValue(model.togglePendingLabel ?? (effectiveToggleEnabled ? "已开启" : "已暂停"))
                        .accessibilityHint("只影响后续新启动的国服无限服和正式服窗口，已运行窗口不受影响")
                        .help("一键暂停或启用新启动游戏的反和谐（已运行窗口不受影响）")
                    }
                }

                Text(model.statusText)
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundColor(pal.textPrimary)
                    .fixedSize(horizontal: false, vertical: true)

                // M03: Login Items approval prompt or zero-password reconnect right inside Hero Card when offline
                if !model.isSocketOpen && !model.isDaemonMaintenanceBusy {
                    if model.registrationStatus == .requiresApproval {
                        HStack(spacing: 8) {
                            Label("等待系统登录项批准", systemImage: "person.badge.key.fill")
                                .font(.system(size: 11.5, weight: .medium))
                                .foregroundColor(pal.cOrange)
                            Spacer()
                            Button(action: { model.onOpenLoginItems?() }) {
                                Text("打开登录项设置…")
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundColor(pal.cWarnText)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 4)
                                    .background(pal.cOrange.opacity(0.16))
                                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(pal.cOrange.opacity(0.36), lineWidth: 1))
                                    .cornerRadius(6)
                            }
                            .buttonStyle(.plain)
                        }
                    } else if model.canManualReconnect {
                        HStack(spacing: 8) {
                            if let updated = model.lastKnownUpdatedTime {
                                Text("上次连接更新于 \(updated)")
                                    .font(.system(size: 11))
                                    .foregroundColor(pal.textSecondary)
                            } else {
                                Text("后台文件已存在，可先免密尝试重连")
                                    .font(.system(size: 11))
                                    .foregroundColor(pal.textSecondary)
                            }
                            Spacer()
                            Button(action: { model.onReconnectDaemon?() }) {
                                Label("重新连接", systemImage: "arrow.clockwise")
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundColor(pal.cBlue)
                                    .padding(.horizontal, 9)
                                    .padding(.vertical, 4)
                                    .background(pal.cBlue.opacity(0.14))
                                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(pal.cBlue.opacity(0.36), lineWidth: 1))
                                    .cornerRadius(6)
                            }
                            .buttonStyle(.plain)
                            .help("免密重新连接后台常驻服务")
                        }
                    }
                }

                // Dynamic Live Per-Instance Cards (Protocol v2)
                if !model.instanceCards.isEmpty {
                    Divider().background(pal.divider)
                    VStack(spacing: 6) {
                        ForEach(model.instanceCards) { card in
                            instanceCardRow(card, historical: false)
                        }
                    }
                } else if !model.isSocketOpen && !model.lastKnownCards.isEmpty {
                    // M01/M05: Timestamped historical cards across unexpected disconnects
                    Divider().background(pal.divider)
                    VStack(alignment: .leading, spacing: 6) {
                        Text("上次连接时的窗口（离线只读）")
                            .font(.system(size: 10.5, weight: .medium))
                            .foregroundColor(pal.textSecondary)
                        ForEach(model.lastKnownCards) { card in
                            instanceCardRow(card, historical: true)
                        }
                    }
                } else if model.state.isLegacySummaryOnly && model.state.gameRunning {
                    HStack(spacing: 6) {
                        Image(systemName: "info.circle.fill")
                            .font(.system(size: 11))
                            .foregroundColor(pal.cOrange)
                        Text("当前连接旧版后台，仅有总体状态（更新后台后可查看逐窗口明细）")
                            .font(.system(size: 11))
                            .foregroundColor(pal.cWarnText)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    .padding(8)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .background(pal.cOrange.opacity(0.10))
                    .overlay(RoundedRectangle(cornerRadius: 8).stroke(pal.cOrange.opacity(0.28), lineWidth: 1))
                    .cornerRadius(8)
                }

                if model.state.capTruncated {
                    HStack(spacing: 6) {
                        Image(systemName: "exclamationmark.triangle.fill")
                            .font(.system(size: 11))
                            .foregroundColor(pal.cOrange)
                        Text("注意：已达追踪上限，部分运行窗口可能未完整列出")
                            .font(.system(size: 11))
                            .foregroundColor(pal.cWarnText)
                    }
                }
            }
            .padding(14)
            .background(pal.heroFill)
            .overlay(
                RoundedRectangle(cornerRadius: 12)
                    .stroke(pal.heroBorder(tone: model.statusTone), lineWidth: 1)
            )
            .cornerRadius(12)

            // 2. Quick Telemetry Strip (All 4 Core Environment Facts Preserved)
            VStack(spacing: 8) {
                HStack(spacing: 8) {
                    Button(action: {
                        model.showSIPGuide.toggle()
                        model.onLayoutSizeChanged?()
                    }) {
                        HStack(spacing: 6) {
                            Circle().fill(pal.tone(model.sipTone)).frame(width: 7.5, height: 7.5)
                            Text(model.sipText)
                                .font(.system(size: 12, weight: .medium))
                                .foregroundColor(pal.textBody)
                                .lineLimit(1)
                            if model.sipTone != .green {
                                Image(systemName: model.showSIPGuide ? "chevron.up" : "chevron.down")
                                    .font(.system(size: 9.5, weight: .semibold))
                                    .foregroundColor(pal.textSecondary)
                            }
                        }
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel(model.sipText)
                    .accessibilityHint("点击展开或收起 Apple Silicon 系统调试权限引导")
                    .help("点击展开或收起 Apple Silicon SIP 恢复模式引导")

                    Spacer(minLength: 8)

                    HStack(spacing: 6) {
                        Circle().fill(pal.tone(model.helperTone)).frame(width: 7.5, height: 7.5)
                        Text(model.helperText)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundColor(pal.textBody)
                            .lineLimit(1)
                    }
                    .accessibilityElement(children: .combine)
                }

                Divider().background(pal.divider)

                HStack(spacing: 8) {
                    HStack(spacing: 6) {
                        Circle().fill(model.bnetRunning ? pal.cGreen : pal.cGray).frame(width: 7.5, height: 7.5)
                        Text(model.bnetRunning ? "战网：运行中" : "战网：未运行")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundColor(pal.textBody)
                    }
                    .accessibilityElement(children: .combine)
                    Spacer()
                    Text("支持：国服正式服 / 无限服")
                        .font(.system(size: 11.5))
                        .foregroundColor(pal.textMuted)
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 10)
            .background(pal.stripFill)
            .overlay(RoundedRectangle(cornerRadius: 11).stroke(pal.stripBorder, lineWidth: 1))
            .cornerRadius(11)

            // 3. Collapsible Apple Silicon 4-Step SIP Guide (Zero-Friction Onboarding)
            if model.showSIPGuide {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Label("SIP 调试放行引导（Apple Silicon）", systemImage: "shield.lefthalf.filled")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundColor(pal.textPrimary)
                        Spacer()
                        Button("收起") {
                            model.showSIPGuide = false
                            model.onLayoutSizeChanged?()
                        }
                        .buttonStyle(.plain)
                        .font(.system(size: 11))
                        .foregroundColor(pal.textSecondary)
                    }

                    VStack(alignment: .leading, spacing: 4) {
                        ForEach(SIPGuide.appleSiliconSteps, id: \.self) { step in
                            Text(step)
                                .font(.system(size: 11.5))
                                .foregroundColor(pal.textBody)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }

                    Text(SIPGuide.securityNote)
                        .font(.system(size: 11))
                        .foregroundColor(pal.textSecondary)
                        .fixedSize(horizontal: false, vertical: true)

                    HStack(spacing: 8) {
                        copyCmdButton(title: "复制放行命令", cmd: SIPGuide.enableDebugCommand, primary: true)
                        copyCmdButton(title: "复制还原命令", cmd: SIPGuide.restoreDefaultCommand, primary: false)
                    }
                }
                .padding(12)
                .background(pal.cRed.opacity(pal.isDark ? 0.09 : 0.08))
                .overlay(RoundedRectangle(cornerRadius: 11).stroke(pal.cRed.opacity(0.30), lineWidth: 1))
                .cornerRadius(11)
            }
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            // Compact Top Header (below transparent macOS traffic lights, with discreet Settings gear button)
            ZStack {
                HStack(spacing: 6) {
                    Text("CN-WoW Patcher")
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundColor(pal.textTitle)
                    Text(kAppVersion)
                        .font(.system(size: 10.5, weight: .medium, design: .monospaced))
                        .foregroundColor(pal.textSecondary)
                        .padding(.horizontal, 6)
                        .padding(.vertical, 1.5)
                        .background(pal.pillBg)
                        .clipShape(Capsule())
                }
                HStack {
                    Spacer()
                    Button(action: { model.onOpenSettings?() }) {
                        Image(systemName: "gearshape")
                            .font(.system(size: 12.5, weight: .medium))
                            .foregroundColor(pal.textSecondary)
                            .padding(5)
                            .background(pal.pillBg)
                            .clipShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("打开设置")
                    .help("打开设置（外观、Dock 与启动偏好、后台维护 ⌘,）")
                }
            }
            .padding(.top, 2)
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)

            // Scroll-safe middle section (compact without scrollbars for 0-2 instances on regular screens;
            // layout-driven ScrollView for low heights / tall states so bottom controls are NEVER clipped, R29 C32)
            if needsMiddleScroll {
                ScrollView(.vertical, showsIndicators: true) {
                    middleContent
                        .padding(.trailing, 4)
                }
                .frame(minHeight: 60)
                .layoutPriority(0)
            } else {
                middleContent
                    .fixedSize(horizontal: false, vertical: true)
                    .layoutPriority(0)
            }

            // 4. Primary Action Row (Iconic Battle.net Blue CTA + Glass Log Button — ALWAYS visible)
            HStack(spacing: 8) {
                Button(action: { model.onOpenBattleNet?() }) {
                    HStack(spacing: 6) {
                        Image(systemName: model.bnetRunning ? "arrow.up.forward.app.fill" : "play.fill")
                            .font(.system(size: 12.5, weight: .semibold))
                        Text(model.bnetRunning ? "切换到战网" : "打开战网")
                            .font(.system(size: 14, weight: .semibold))
                    }
                    .foregroundColor(.white)
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 10)
                    .background(
                        LinearGradient(
                            colors: [Color(red: 0x16/255.0, green: 0x86/255.0, blue: 0xEE/255.0),
                                     Color(red: 0x00/255.0, green: 0x67/255.0, blue: 0xCE/255.0)],
                            startPoint: .top,
                            endPoint: .bottom
                        )
                    )
                    .overlay(RoundedRectangle(cornerRadius: 10).stroke(Color.white.opacity(0.24), lineWidth: 0.75))
                    .cornerRadius(10)
                    .shadow(color: Color(red: 0x00/255.0, green: 0x67/255.0, blue: 0xCE/255.0).opacity(pal.isDark ? 0.25 : 0.22), radius: 4, x: 0, y: 2)
                }
                .buttonStyle(.plain)

                Button(action: { model.onOpenLogWindow?() }) {
                    HStack(spacing: 5) {
                        Image(systemName: "doc.text")
                            .font(.system(size: 12))
                        Text("日志")
                            .font(.system(size: 12.5, weight: .medium))
                    }
                    .foregroundColor(pal.btnText)
                    .padding(.horizontal, 14)
                    .padding(.vertical, 10)
                    .background(pal.btnFill)
                    .overlay(RoundedRectangle(cornerRadius: 10).stroke(pal.btnBorder, lineWidth: 1))
                    .cornerRadius(10)
                }
                .buttonStyle(.plain)
                .help("查看运行日志与脱敏诊断报告 (⌘L)")
            }
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)

            // 5. Dynamic Bottom Hint (zero-bounce 1-line slot shared with R38/R50 feedback) + Actual-Only TCC Permission Buttons
            VStack(alignment: .leading, spacing: 6) {
                Text(model.toggleFeedback ?? model.hintText)
                    .font(.system(size: 11.5, weight: model.toggleFeedback != nil ? .medium : .regular))
                    .foregroundColor(model.toggleFeedback != nil ? pal.cGold : pal.hint(model.hintTone))
                    .lineLimit(1)
                    .minimumScaleFactor(0.82)
                    .frame(maxWidth: .infinity, alignment: .leading)

                if model.showPermActions {
                    HStack(spacing: 8) {
                        Button(action: { model.onOpenFullDiskAccess?() }) {
                            Label("打开权限设置", systemImage: "lock.open.display")
                                .font(.system(size: 11, weight: .medium))
                                .foregroundColor(pal.cWarnText)
                                .padding(.horizontal, 8)
                                .padding(.vertical, 4)
                                .background(pal.cOrange.opacity(0.16))
                                .overlay(RoundedRectangle(cornerRadius: 6).stroke(pal.cOrange.opacity(0.36), lineWidth: 1))
                                .cornerRadius(6)
                        }
                        .buttonStyle(.plain)

                        Button(action: { model.onRevealHelperInFinder?() }) {
                            Label("在 Finder 定位后台", systemImage: "folder")
                                .font(.system(size: 11, weight: .medium))
                                .foregroundColor(pal.btnText)
                                .padding(.horizontal, 8)
                                .padding(.vertical, 4)
                                .background(pal.btnFill)
                                .overlay(RoundedRectangle(cornerRadius: 6).stroke(pal.btnBorder, lineWidth: 1))
                                .cornerRadius(6)
                        }
                        .buttonStyle(.plain)
                        .help("在 Finder 中高亮后台程序，可直接拖入「完全磁盘访问权限」列表")
                    }
                } else if !model.externalWoWVolumes.isEmpty {
                    // M03: Discreet collapsed hint for external-drive precheck (never alarmist before an actual EPERM)
                    DisclosureGroup(
                        isExpanded: Binding(
                            get: { model.showExternalDriveHint },
                            set: { val in
                                model.showExternalDriveHint = val
                                model.onLayoutSizeChanged?()
                            }
                        )
                    ) {
                        HStack(spacing: 8) {
                            Button(action: { model.onOpenFullDiskAccess?() }) {
                                Label("打开权限设置", systemImage: "lock.open.display")
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundColor(pal.cWarnText)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 4)
                                    .background(pal.cOrange.opacity(0.14))
                                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(pal.cOrange.opacity(0.32), lineWidth: 1))
                                    .cornerRadius(6)
                            }
                            .buttonStyle(.plain)

                            Button(action: { model.onRevealHelperInFinder?() }) {
                                Label("在 Finder 定位后台", systemImage: "folder")
                                    .font(.system(size: 11, weight: .medium))
                                    .foregroundColor(pal.btnText)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 4)
                                    .background(pal.btnFill)
                                    .overlay(RoundedRectangle(cornerRadius: 6).stroke(pal.btnBorder, lineWidth: 1))
                                    .cornerRadius(6)
                            }
                            .buttonStyle(.plain)
                        }
                        .padding(.top, 4)
                    } label: {
                        Text("检测到外置盘游戏目录（仅遇权限拦截时需放行）")
                            .font(.system(size: 11))
                            .foregroundColor(pal.textMuted)
                    }
                }
            }
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)

            // 6. Compact Trust Footer (Trust Anchor + Releases Page + Daemon Maintenance Button — ALWAYS visible)
            VStack(spacing: 10) {
                Divider().background(pal.divider)
                HStack(alignment: .center, spacing: 6) {
                    Text("纯内存生效 · 不改暴雪文件 · 开机静默待命")
                        .font(.system(size: 10.5))
                        .foregroundColor(pal.textMuted)
                        .lineLimit(1)
                        .minimumScaleFactor(0.85)
                    Spacer(minLength: 4)
                    Button(action: { model.onOpenReleasesPage?() }) {
                        HStack(spacing: 4) {
                            Image(systemName: "arrow.up.right.square")
                                .font(.system(size: 10.5))
                            Text("打开发布页")
                                .font(.system(size: 11.5, weight: .medium))
                        }
                        .foregroundColor(pal.btnText)
                        .padding(.horizontal, 9)
                        .padding(.vertical, 5)
                        .background(pal.btnFill)
                        .overlay(RoundedRectangle(cornerRadius: 7).stroke(pal.btnBorder, lineWidth: 1))
                        .cornerRadius(7)
                    }
                    .buttonStyle(.plain)
                    .help("在浏览器中打开 GitHub Releases 发布页查看版本更新")

                    Button(action: { model.onToggleDaemon?() }) {
                        Text(model.controls.buttonTitle)
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundColor(model.controls.buttonEnabled ? pal.btnText : pal.btnDisabledText)
                            .padding(.horizontal, 10)
                            .padding(.vertical, 5)
                            .background(model.controls.buttonEnabled ? pal.btnFill : pal.btnDisabledFill)
                            .overlay(RoundedRectangle(cornerRadius: 7).stroke(pal.btnBorder, lineWidth: 1))
                            .cornerRadius(7)
                    }
                    .buttonStyle(.plain)
                    .disabled(!model.controls.buttonEnabled)
                }
            }
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)
        }
        .padding(.horizontal, 16)
        .padding(.top, 8)
        .padding(.bottom, 14)
        .frame(width: 444)
        .frame(maxHeight: model.maxWindowHeight)
    }

    private func instanceCardRow(_ card: InstanceCardItem, historical: Bool) -> some View {
        let isRetail = (card.flavor == "retail")
        let flavorBg = isRetail ? pal.cBlue.opacity(pal.isDark ? 0.16 : 0.12) : pal.cOrange.opacity(pal.isDark ? 0.16 : 0.12)
        let flavorFg = isRetail ? pal.retailTagFg : pal.foreverTagFg
        let badgeSymbol = instanceBadgeSymbol(card, historical: historical)
        return VStack(alignment: .leading, spacing: 5) {
            HStack(spacing: 6) {
                if card.isStale && !historical {
                    Text("上次状态")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundColor(pal.cOrange)
                        .padding(.horizontal, 5)
                        .padding(.vertical, 1.5)
                        .background(pal.cOrange.opacity(0.15))
                        .cornerRadius(4)
                }
                Text("\(card.flavorLabel) #\(card.ordinal)")
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundColor(flavorFg)
                    .padding(.horizontal, 6)
                    .padding(.vertical, 2)
                    .background(flavorBg)
                    .cornerRadius(5)
                Text("\(card.launchTime) 启动")
                    .font(.system(size: 10.5, design: .monospaced))
                    .foregroundColor(pal.textMuted)
                Spacer(minLength: 4)
                pillBadge(card.stateBadge, symbol: badgeSymbol, color: historical ? pal.cGray : pal.tone(card.stateTone))
            }
            if let extra = card.extraBadge {
                let eColor: Color = historical ? pal.cGray : ((card.extraTone == .gray) ? pal.cBlue : pal.tone(card.extraTone))
                let eSymbol: String? = historical ? "clock" : ((card.extraTone == .green) ? "checkmark.circle.fill" : (card.extraTone == .gray ? "clock" : "exclamationmark.triangle.fill"))
                HStack(alignment: .center, spacing: 6) {
                    pillBadge(extra, symbol: eSymbol, color: eColor)
                    if !card.detail.isEmpty {
                        Text(card.detail)
                            .font(.system(size: 11))
                            .foregroundColor(pal.textSecondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            } else if !card.detail.isEmpty {
                Text(card.detail)
                    .font(.system(size: 11))
                    .foregroundColor(pal.textSecondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 8)
        .background(pal.subCardFill)
        .overlay(RoundedRectangle(cornerRadius: 8).stroke(pal.subCardBorder, lineWidth: 1))
        .cornerRadius(8)
        .accessibilityElement(children: .combine)
        .accessibilityLabel(instanceAccessibilityLabel(card))
    }

    private func instanceBadgeSymbol(_ card: InstanceCardItem, historical: Bool) -> String? {
        if historical { return "clock" }
        switch card.stateTone {
        case .green:  return "checkmark.circle.fill"
        case .red:    return "xmark.circle.fill"
        case .orange: return card.stateBadge.contains("暂停") ? "pause.circle.fill" : "exclamationmark.triangle.fill"
        case .gray:   return "clock"
        }
    }

    private func instanceAccessibilityLabel(_ card: InstanceCardItem) -> String {
        var parts = ["\(card.flavorLabel) 窗口 \(card.ordinal)", "\(card.launchTime) 启动", card.stateBadge]
        if let extra = card.extraBadge { parts.append(extra) }
        if !card.detail.isEmpty { parts.append(card.detail) }
        return parts.joined(separator: "，")
    }

    private func pillBadge(_ title: String, symbol: String?, color: Color) -> some View {
        HStack(spacing: 3.5) {
            if let sym = symbol {
                Image(systemName: sym)
                    .font(.system(size: 9.5, weight: .semibold))
                    .accessibilityHidden(true)
            }
            Text(title)
                .font(.system(size: 10.5, weight: .medium))
                .lineLimit(1)
                .fixedSize(horizontal: true, vertical: false)
        }
        .foregroundColor(color)
        .padding(.horizontal, 7)
        .padding(.vertical, 2)
        .background(color.opacity(pal.isDark ? 0.15 : 0.12))
        .overlay(Capsule().stroke(color.opacity(pal.isDark ? 0.34 : 0.36), lineWidth: 0.75))
        .clipShape(Capsule())
    }

    private func copyCmdButton(title: String, cmd: String, primary: Bool) -> some View {
        let isCopied = (model.copiedCmd == cmd)
        return Button(action: {
            let vm = model
            NSPasteboard.general.clearContents()
            NSPasteboard.general.setString(cmd, forType: .string)
            vm.copiedCmd = cmd
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.8) { [weak vm] in
                if vm?.copiedCmd == cmd { vm?.copiedCmd = nil }
            }
        }) {
            Label(isCopied ? "已复制" : title, systemImage: isCopied ? "checkmark" : "doc.on.doc")
                .font(.system(size: 11, weight: .medium))
                .foregroundColor(primary ? (pal.isDark ? .white : pal.cBlue) : pal.btnText)
                .padding(.horizontal, 9)
                .padding(.vertical, 5)
                .background(primary ? pal.cBlue.opacity(pal.isDark ? 0.32 : 0.14) : pal.btnFill)
                .overlay(RoundedRectangle(cornerRadius: 7).stroke(primary ? pal.cBlue.opacity(0.48) : pal.btnBorder, lineWidth: 1))
                .cornerRadius(7)
        }
        .buttonStyle(.plain)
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

                VStack(alignment: .leading, spacing: 10) {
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
                .padding(14)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(RoundedRectangle(cornerRadius: 12, style: .continuous).fill(Color(nsColor: .controlBackgroundColor)))
                .overlay(RoundedRectangle(cornerRadius: 12, style: .continuous).stroke(Color(nsColor: .separatorColor).opacity(0.45), lineWidth: 1))
            }

            // Section 2: Maintenance & Lifecycle (M01/M03)
            VStack(alignment: .leading, spacing: 6) {
                Text("后台服务维护")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundColor(.primary)
                    .padding(.leading, 2)

                VStack(alignment: .leading, spacing: 10) {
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
                                .foregroundColor(model.registrationStatus == .requiresApproval ? Color(nsColor: .systemOrange) : .secondary)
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
                .padding(14)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(RoundedRectangle(cornerRadius: 12, style: .continuous).fill(Color(nsColor: .controlBackgroundColor)))
                .overlay(RoundedRectangle(cornerRadius: 12, style: .continuous).stroke(Color(nsColor: .separatorColor).opacity(0.45), lineWidth: 1))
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
        .background(Color(nsColor: .windowBackgroundColor))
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
                .background(Color(nsColor: .controlBackgroundColor))
                .overlay(RoundedRectangle(cornerRadius: 7).stroke(Color(nsColor: .separatorColor).opacity(0.45), lineWidth: 1))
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
            .background(Color(nsColor: .windowBackgroundColor))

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
            .background(Color(nsColor: .windowBackgroundColor))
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
                .overlay(RoundedRectangle(cornerRadius: 8).stroke(Color(nsColor: .separatorColor).opacity(0.45), lineWidth: 1))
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
