import Foundation

// MARK: - Apple Silicon SIP Recovery Guide (Pure Data)
enum SIPGuide {
    static let enableDebugCommand = "csrutil enable --without debug"
    static let restoreDefaultCommand = "csrutil enable"
    static let securityNote = "仅放行调试限制以便后台读写游戏内存，系统文件保护、内核扩展与其余 SIP 防护保持完整开启。"
    static let appleSiliconSteps: [String] = [
        "1. 将 Mac 完全关机，然后长按电源键不放，直到屏幕出现「正在载入启动选项」",
        "2. 点选「选项」进入恢复模式，在顶部菜单栏打开「实用工具 → 终端」",
        "3. 输入并执行：csrutil enable --without debug（如需日后还原，执行 csrutil enable）",
        "4. 重启进入 macOS 后打开本软件，确认「SIP 调试：已放行」即可"
    ]
}

// MARK: - Anonymized Diagnostics Builder (Privacy-First, Strictly Unit-Tested)
enum DiagnosticsBuilder {
    /// Redacts user home paths, external volume names, raw PIDs, and absolute 64-bit virtual addresses
    /// while preserving safe build UUID prefixes, small RVAs, error codes, and timestamps.
    static func sanitizeLogLine(_ line: String) -> String {
        var s = line
        let rules: [(String, String)] = [
            // /Users/<username>/... -> /Users/<user>/...
            (#"/Users/[^/\s"']+"#, "/Users/<user>"),
            // /Volumes/<volume>/... -> /Volumes/<volume>/...
            (#"/Volumes/[^/\s"']+"#, "/Volumes/<volume>"),
            // PID 12345 / pid=12345 / (PID 12345) -> redacted
            (#"\bPID\s+\d+"#, "PID <redacted>"),
            (#"\bpid=\d+"#, "pid=<redacted>"),
            // 9+ hex digits (runtime virtual address like 0x104C40000 or 0x600001234000) -> 0x<addr>
            (#"0[xX][0-9a-fA-F]{9,}"#, "0x<addr>")
        ]
        for (pattern, replacement) in rules {
            if let regex = try? NSRegularExpression(pattern: pattern, options: []) {
                let range = NSRange(s.startIndex..<s.endIndex, in: s)
                s = regex.stringByReplacingMatches(in: s, options: [], range: range, withTemplate: replacement)
            }
        }
        return s
    }

    static func buildReport(
        state: HelperState,
        cachedLocalSIP: SIPDebugStatus?,
        daemonInstalled: Bool,
        macOSVersion: String,
        externalWoWDetected: Bool,
        recentLogs: [String],
        now: Date = Date(),
        timeZone: TimeZone = .current
    ) -> String {
        let fmt = DateFormatter()
        fmt.locale = Locale(identifier: "en_US_POSIX")
        fmt.timeZone = timeZone
        fmt.dateFormat = "yyyy-MM-dd HH:mm:ss Z"
        let ts = fmt.string(from: now)

        let effSIP: SIPDebugStatus = state.isConnected ? state.sipStatus : (cachedLocalSIP ?? .unknown)
        let sipDesc: String
        switch effSIP {
        case .allowed:    sipDesc = "allowed"
        case .restricted: sipDesc = "restricted"
        case .unknown:    sipDesc = "unknown"
        }

        let phaseDesc: String
        switch state.phase {
        case .disconnected: phaseDesc = "disconnected"
        case .handshaking:  phaseDesc = "handshaking"
        case .ready:        phaseDesc = "ready"
        }

        let negDesc: String
        switch state.negotiationState {
        case .unnegotiated:  negDesc = "unnegotiated"
        case .negotiatingV2: negDesc = "negotiating_v2"
        case .v1Settled:     negDesc = "v1_settled"
        case .v2Ready:       negDesc = "v2_ready"
        case .incompatible:  negDesc = "incompatible"
        }

        var lines: [String] = [
            "=== CN-WoW Patcher for macOS · 脱敏诊断报告 ===",
            "Generated: \(ts)",
            "App Version: \(kAppVersion) (expected helper \(kExpectedHelperVer))",
            "macOS: \(macOSVersion)",
            "LaunchDaemon Installed: \(daemonInstalled ? "yes" : "no")",
            "External Volume WoW Precheck: \(externalWoWDetected ? "detected" : "none")",
            "Connection: phase=\(phaseDesc) | negotiation=\(negDesc) | proto=\(state.negotiatedProto) | daemon_mode=\(state.daemonMode ? 1 : 0)",
            "Helper Version: \(state.helperVersion.isEmpty ? "none" : state.helperVersion) (relation=\(state.daemonVersionRelation))",
            "SIP Debug: \(sipDesc) | Enabled: \(state.enabled ? "on" : "off") | Battle.net: \(state.bnetRunning ? "running" : "stopped")",
            "Freshness: stale=\(state.isStateStale ? "yes" : "no")\(state.staleReason.isEmpty ? "" : " (\(state.staleReason))") | wseq=\(state.workerTickSeq) | wage_ms=\(state.workerAgeMs)",
            "Summary: \(StatusFormatter.format(state, timeZone: timeZone).text)"
        ]

        let instLines = StatusFormatter.formatInstanceLines(state, timeZone: timeZone)
        if !instLines.isEmpty {
            lines.append("Instances (\(instLines.count)):")
            for il in instLines {
                lines.append("  - \(sanitizeLogLine(il))")
            }
        } else if state.isLegacySummaryOnly && state.gameRunning {
            lines.append("Instances: legacy_summary_only (procs=\(state.procCount))")
        }

        let tail = recentLogs.suffix(40)
        lines.append("Recent Logs (\(tail.count), sanitized):")
        if tail.isEmpty {
            lines.append("  (none)")
        } else {
            for logLine in tail {
                lines.append("  \(sanitizeLogLine(logLine))")
            }
        }
        return lines.joined(separator: "\n")
    }
}

// MARK: - External Drive Precheck (Proactive TCC Guidance, Pure & Read-Only)
enum ExternalDrivePrecheck {
    /// Detects whether any non-root mounted volume under `volumesRoot` contains a World of Warcraft installation.
    /// Skips symlinks (such as `/Volumes/Macintosh HD -> /`) so internal system volumes are never flagged.
    static func detectExternalWoWVolumes(
        volumesRoot: String = "/Volumes",
        fileManager: FileManager = .default
    ) -> [String] {
        guard let entries = try? fileManager.contentsOfDirectory(atPath: volumesRoot) else {
            return []
        }
        var found: [String] = []
        let subpaths = [
            "World of Warcraft/_retail_",
            "World of Warcraft/_forever_",
            "Applications/World of Warcraft/_retail_",
            "Applications/World of Warcraft/_forever_",
            "Games/World of Warcraft/_retail_",
            "Games/World of Warcraft/_forever_"
        ]
        for entry in entries.sorted() {
            if entry.hasPrefix(".") { continue }
            let volPath = (volumesRoot as NSString).appendingPathComponent(entry)
            if let attrs = try? fileManager.attributesOfItem(atPath: volPath),
               let ftype = attrs[.type] as? FileAttributeType,
               ftype == .typeSymbolicLink {
                continue
            }
            for sub in subpaths {
                let candidate = (volPath as NSString).appendingPathComponent(sub)
                var isDir: ObjCBool = false
                if fileManager.fileExists(atPath: candidate, isDirectory: &isDir), isDir.boolValue {
                    found.append(entry)
                    break
                }
            }
        }
        return found
    }
}

// MARK: - User-Initiated Manual Update Checker (Zero Background Network)
struct ReleaseInfo: Equatable {
    let tag: String
    let version: SemVer
    let name: String
    let notesSummary: String
    let htmlURL: String
}

enum UpdateCheckResult: Equatable {
    case upToDate(current: String, latestTag: String)
    case updateAvailable(ReleaseInfo)
    case failed(String)
}

enum UpdateChecker {
    static let latestReleaseEndpoint = "https://api.github.com/repos/vecelli12/CN_WoW_Uncensor_Patch_macOS/releases/latest"
    static let releasesPageURL = "https://github.com/vecelli12/CN_WoW_Uncensor_Patch_macOS/releases"

    /// Pure JSON parser comparing GitHub release `tag_name` against `currentVersion` using `SemVer`.
    /// Never recommends downgrading a newer prerelease/build to an older stable release.
    static func parseGitHubReleaseJSON(_ data: Data, currentVersion: String = kExpectedHelperVer) -> UpdateCheckResult {
        guard let curSemVer = SemVer.parse(currentVersion) else {
            return .failed("本地版本号无法解析")
        }
        guard let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            return .failed("返回数据格式无法解析")
        }
        if let draft = obj["draft"] as? Bool, draft {
            return .upToDate(current: currentVersion, latestTag: "v\(currentVersion)")
        }
        guard let tag = obj["tag_name"] as? String, !tag.isEmpty else {
            return .failed("未找到有效发布标签")
        }
        guard let remoteSemVer = SemVer.parse(tag) else {
            return .failed("远端版本号无法解析 (\(tag))")
        }
        guard remoteSemVer > curSemVer else {
            return .upToDate(current: currentVersion, latestTag: tag)
        }
        let name = (obj["name"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? tag
        let rawBody = (obj["body"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let summary: String
        if rawBody.count > 280 {
            summary = String(rawBody.prefix(280)) + "…"
        } else {
            summary = rawBody.isEmpty ? "请前往 GitHub Releases 查看完整更新说明。" : rawBody
        }
        let htmlURL = (obj["html_url"] as? String) ?? releasesPageURL
        return .updateAvailable(ReleaseInfo(
            tag: tag,
            version: remoteSemVer,
            name: name.isEmpty ? tag : name,
            notesSummary: summary,
            htmlURL: htmlURL
        ))
    }

    /// Invoked strictly on explicit user click; never called automatically on startup or timers.
    static func checkLatestRelease(
        currentVersion: String = kExpectedHelperVer,
        completion: @escaping (UpdateCheckResult) -> Void
    ) {
        guard let url = URL(string: latestReleaseEndpoint) else {
            DispatchQueue.main.async { completion(.failed("更新地址无效")) }
            return
        }
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 8.0)
        req.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        req.setValue("CN-WoW-Patcher-Mac/\(currentVersion)", forHTTPHeaderField: "User-Agent")
        URLSession.shared.dataTask(with: req) { data, resp, err in
            let result: UpdateCheckResult
            if let err = err {
                result = .failed("网络请求失败：\(err.localizedDescription)")
            } else if let http = resp as? HTTPURLResponse, http.statusCode != 200 {
                result = .failed("GitHub API 返回 HTTP \(http.statusCode)")
            } else if let data = data {
                result = parseGitHubReleaseJSON(data, currentVersion: currentVersion)
            } else {
                result = .failed("未收到服务器响应数据")
            }
            DispatchQueue.main.async { completion(result) }
        }.resume()
    }
}
