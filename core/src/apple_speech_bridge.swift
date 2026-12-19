/*
 * apple_speech_bridge.swift -- Apple SpeechAnalyzer + SpeechTranscriber（ANE）纯 C 桥接
 *
 * 该文件只被 CMake 的独立静态库 `whispr_apple_speech` 编译（macOS 26+ SDK），
 * 与 C 核心完全隔离：不生成 `-Swift.h`、不共享对象、不跨语言 malloc/free。
 * 所有入口都是 `@_cdecl` 导出的扁平 C 函数，输出写入调用方缓冲区。
 *
 * 实机验证过的 5 条硬红线：
 *
 * 1. 部署目标保持 14.0：文件里所有 Speech API 调用都包在
 *    `@available(macOS 26.0, *)` 或 `if #available(macOS 26.0, *)` 里。
 * 2. **严禁 @MainActor**：C 主线程阻塞在 `kevent()` 里，Swift 侧一律用
 *    `Task.detached` 跑异步工作，再用 `DispatchSemaphore` 带超时地同步回
 *    调用线程（消费线程），绝不反过来要求主线程跑协程。
 * 3. **精确 Locale 归一化**：`"zh"` / `"zh-CN"` / `"zh_CN"` / `"auto"` / `""`
 *    一律解析成 `zh_CN` 并与 installedLocales 精确比对；实测前缀模糊匹配
 *    `"zh"` 会命中 `zh_TW` 繁体，这里彻底禁止。
 * 4. **音频格式协商**：`SpeechAnalyzer.bestAvailableAudioFormat(compatibleWith:)`
 *    给的最佳格式不一定是 Float32（实测 M2 Pro 上是 Int16 16 kHz），因此必
 *    须按“完整 AVAudioFormat”比较并交给 AVAudioConverter 转换，否则
 *    `AnalyzerInput(buffer:)` 会内部断言崩溃。
 * 5. **非阻塞资产处理**：语种未安装时立刻返回可读进度提示（非零状态码），
 *    后台 `Task.detached` 拉起 `AssetInventory.assetInstallationRequest`，
 *    绝不把 IPC 循环挂死。
 */
import Foundation
import AVFoundation
import Speech

/* ============================== 小工具 ============================== */

/// 把 Swift String 写进 C 缓冲区（按 UTF-8 完整字符截断，绝不切半个码点）。
@inline(__always)
private func swWriteString(_ text: String, _ out: UnsafeMutablePointer<CChar>?, _ cap: Int) {
    guard let out, cap > 0 else { return }
    var written = 0
    for scalar in text.unicodeScalars {
        let len = UTF8.length(of: scalar)
        if written + len >= cap { break }
        var buffer = [UInt8](repeating: 0, count: 4)
        var count = 0
        UTF8.encode(scalar) { byte in
            if count < 4 { buffer[count] = byte }
            count += 1
        }
        for i in 0..<count where written + i < cap - 1 {
            out[written + i] = CChar(bitPattern: buffer[i])
        }
        written += count
    }
    out[written < cap ? written : cap - 1] = 0
}

private enum UTF8 {
    static func length(of scalar: Unicode.Scalar) -> Int {
        switch scalar.value {
        case 0..<0x80: return 1
        case 0x80..<0x800: return 2
        case 0x800..<0x10000: return 3
        default: return 4
        }
    }

    static func encode(_ scalar: Unicode.Scalar, _ body: (UInt8) -> Void) {
        let v = scalar.value
        switch v {
        case 0..<0x80:
            body(UInt8(v))
        case 0x80..<0x800:
            body(UInt8(0xC0 | (v >> 6)))
            body(UInt8(0x80 | (v & 0x3F)))
        case 0x800..<0x10000:
            body(UInt8(0xE0 | (v >> 12)))
            body(UInt8(0x80 | ((v >> 6) & 0x3F)))
            body(UInt8(0x80 | (v & 0x3F)))
        default:
            body(UInt8(0xF0 | (v >> 18)))
            body(UInt8(0x80 | ((v >> 12) & 0x3F)))
            body(UInt8(0x80 | ((v >> 6) & 0x3F)))
            body(UInt8(0x80 | (v & 0x3F)))
        }
    }
}

@inline(__always)
private func swWriteError(_ buf: UnsafeMutablePointer<CChar>?, _ cap: Int, _ msg: String) {
    swWriteString(msg, buf, cap)
}

/// 把整段 JSON 写进 C 缓冲区，并返回写入的字节数（不含 '\0'）。
/// 缓冲区装不下时**不截断**：写空串并返回 0（调用方拿到的是可预测的“失败 +
/// 合法 C 串”，不会去解析半截 JSON）。
@inline(__always)
private func swWriteJSON(_ json: String, _ out: UnsafeMutablePointer<CChar>?, _ cap: Int) -> Int32 {
    guard let out, cap > 0 else { return 0 }
    let bytes = json.utf8.count
    guard bytes + 1 <= cap else {
        out[0] = 0
        return 0
    }
    swWriteString(json, out, cap)
    return Int32(bytes)
}

/// 跨线程结果搬运盒（Task.detached 写、调用线程读）。
private final class SwBox<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var stored: T?

    func set(_ value: T) {
        lock.lock()
        stored = value
        lock.unlock()
    }

    func get() -> T? {
        lock.lock()
        defer { lock.unlock() }
        return stored
    }
}

/// detached Task 句柄盒：超时后必须能 cancel 掉跑飞的任务，否则音频早已作废、
/// Task 却还抓着 ANE 会话与缓冲区继续跑，多来几次会吃掉并发预算与内存。
private final class SwTaskRef: @unchecked Sendable {
    private let lock = NSLock()
    private var task: Task<Void, Never>?

    func set(_ t: Task<Void, Never>) {
        lock.lock()
        task = t
        lock.unlock()
    }

    func cancel() {
        lock.lock()
        let t = task
        lock.unlock()
        t?.cancel()
    }
}

/// 在后台 Task 里跑 async body，调用线程用信号量**带超时**地等结果。
/// 返回 nil 表示超时：**先 cancel 那个 Task**（body 里的 await 与
/// `Task.isCancelled` 检查会尽快退出），再返回错误，不留下继续跑的后台任务。
@inline(__always)
private func swRunSync<T: Sendable>(timeoutSeconds: Double,
                                    _ body: @escaping @Sendable () async -> T) -> T? {
    let semaphore = DispatchSemaphore(value: 0)
    let box = SwBox<T>()
    let ref = SwTaskRef()
    let task = Task.detached(priority: .userInitiated) {
        let value = await body()
        box.set(value)
        semaphore.signal()
    }
    ref.set(task)
    let deadline = DispatchTime.now() + timeoutSeconds
    if semaphore.wait(timeout: deadline) == .timedOut {
        ref.cancel()
        return nil
    }
    return box.get()
}

/* ============================== 资产快照缓存 ============================== */

/// 离线语种资产的进程内快照。
///
/// `whispr_apple_query_assets_json` 会被 `hello` 在 **IPC 事件循环线程**上调用，
/// 而底层 `SpeechTranscriber.installedLocales / AssetInventory.status` 都是
/// async 系统调用（冷启动首次可达数秒）。所以这里维护一份缓存 + 后台刷新：
///   * 命中缓存 → 立刻返回（30 s 内直接复用，超过 30 s 后台刷新但不阻塞）；
///   * 未命中   → 最多等 1 s（`waitFor`），等不到就返回“可用性同源 + unknown”
///     的最小合法 JSON，下一次调用即命中缓存。
/// 任何情况下都不把 8 s 的系统查询压到主线程上。
private final class SwAssetCacheBox: @unchecked Sendable {
    private let lock = NSLock()
    private var json: String?
    private var stamp: Double = 0
    private var refreshing = false
    /// 当前所有等待快照的调用方（通常 1 个，但 hello 可能被多个连接线程同时
    /// 触发）。store/refreshFailed 时**广播**唤醒全部等待者，而不是只 signal
    /// 最后一个注册的 —— 否则先到者会白等到超时。
    private var waiters: [DispatchSemaphore] = []

    private static func now() -> Double {
        Double(DispatchTime.now().uptimeNanoseconds) / 1e9
    }

    /// 需要刷新吗？返回 true 表示调用方应立刻拉起后台刷新任务。
    func needsRefresh() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        if refreshing { return false }
        if let _ = json, SwAssetCacheBox.now() - stamp < 30.0 { return false }
        refreshing = true
        return true
    }

    /// 后台刷新完成后写入快照并向**所有**等待者广播。
    func store(_ newJSON: String) {
        lock.lock()
        json = newJSON
        stamp = SwAssetCacheBox.now()
        refreshing = false
        let pending = waiters
        waiters.removeAll()
        lock.unlock()
        for sem in pending { sem.signal() }
    }

    /// 刷新任务异常收尾（查询超时/取消）：解除 in-flight 标记，旧快照继续可用。
    func refreshFailed() {
        lock.lock()
        refreshing = false
        let pending = waiters
        waiters.removeAll()
        lock.unlock()
        for sem in pending { sem.signal() }
    }

    /// 有缓存就立刻返回；没有则最多等 timeoutSeconds 秒（无缓存时返回 nil）。
    func waitFor(timeoutSeconds: Double) -> String? {
        lock.lock()
        if let json = json {
            lock.unlock()
            return json
        }
        let sem = DispatchSemaphore(value: 0)
        waiters.append(sem)
        lock.unlock()
        _ = sem.wait(timeout: .now() + timeoutSeconds)
        lock.lock()
        if let idx = waiters.firstIndex(where: { $0 === sem }) {
            waiters.remove(at: idx)
        }
        let result = json
        lock.unlock()
        return result
    }

    /// 最小合法 JSON（与 `whispr_apple_is_available()` 同源的可用性）。
    func serialize(available: Bool, installedIDs: [String], supportedIDs: [String],
                   statuses: [String]) -> String {
        let installedJSON = installedIDs.map { "\"\(swJSONEscape($0))\"" }.joined(separator: ",")
        let supportedJSON = supportedIDs.prefix(64).map { "\"\(swJSONEscape($0))\"" }.joined(separator: ",")
        let zh = statuses.count > 0 ? statuses[0] : "unknown"
        let en = statuses.count > 1 ? statuses[1] : "unknown"
        let yue = statuses.count > 2 ? statuses[2] : "unknown"
        return "{\"available\":\(available ? "true" : "false"),"
            + "\"installed_locales\":[\(installedJSON)],"
            + "\"supported_locales\":[\(supportedJSON)],"
            + "\"zh_cn_status\":\"\(zh)\"," 
            + "\"en_us_status\":\"\(en)\"," 
            + "\"yue_cn_status\":\"\(yue)\"," 
            + "\"requested_locale\":\"zh_CN\"}"
    }
}

private let swAssetCache = SwAssetCacheBox()

/// 后台刷新资产快照：不能阻塞调用线程，所以整段查询跑在 detached Task 里。
private func kickAssetRefreshIfNeeded() {
    guard swAssetCache.needsRefresh() else { return }
    Task.detached(priority: .utility) {
        guard #available(macOS 26.0, *) else {
            swAssetCache.store(swAssetCache.serialize(available: false,
                                                      installedIDs: [],
                                                      supportedIDs: [],
                                                      statuses: ["unavailable", "unavailable", "unavailable"]))
            return
        }
        let installed = await SpeechTranscriber.installedLocales
        let supported = await SpeechTranscriber.supportedLocales
        let installedIDs = installed.map { swNormalizedID($0) }.sorted()
        let supportedIDs = supported.map { swNormalizedID($0) }.sorted()
        let available = SpeechTranscriber.isAvailable
        var statuses: [String] = []
        for id in ["zh_CN", "en_US", "yue_CN"] {
            if Task.isCancelled { break }
            if installedIDs.contains(id) {
                statuses.append("installed")
                continue
            }
            if !supportedIDs.contains(id) {
                statuses.append("unsupported")
                continue
            }
            statuses.append(await swAssetStatusString(Locale(identifier: id)))
        }
        if statuses.count < 3 || Task.isCancelled {
            swAssetCache.refreshFailed()
            return
        }
        swAssetCache.store(swAssetCache.serialize(available: available,
                                                  installedIDs: installedIDs,
                                                  supportedIDs: supportedIDs,
                                                  statuses: statuses))
    }
}

/* ============================== Locale 归一化 ============================== */

/// 语言码 -> 缺省地区。只用于“用户只给了语言”的情况；单字 `zh` 已在前面
/// 硬映射成 `zh_CN`，绝不会因为这里有表而落到 `zh_TW`。
private let swDefaultRegions: [String: String] = [
    "en": "US", "ja": "JP", "ko": "KR", "fr": "FR", "de": "DE", "es": "ES",
    "it": "IT", "pt": "BR", "ru": "RU", "ar": "SA", "hi": "IN", "th": "TH",
    "vi": "VN", "id": "ID", "ms": "MY", "nl": "NL", "pl": "PL", "tr": "TR",
]

@available(macOS 26.0, *)
@inline(__always)
private func swNormalizedID(_ locale: Locale) -> String {
    let lang = (locale.language.languageCode?.identifier ?? locale.identifier)
        .lowercased()
        .replacingOccurrences(of: "-", with: "_")
    let region = (locale.region?.identifier ?? "").uppercased()
    if region.isEmpty {
        return lang
    }
    return "\(lang)_\(region)"
}

/// 用户/上层传入的语种串 -> 目标规范化标识（`zh_CN` / `en_US` / `yue_CN` / 精确 BCP-47）。
@available(macOS 26.0, *)
private func swRequestedID(_ raw: String?) -> String {
    var s = (raw ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    s = s.replacingOccurrences(of: "-", with: "_").lowercased()
    if s.isEmpty || s == "auto" {
        return "zh_CN"                       // 缺省中文优先（简体）
    }
    switch s {
    case "zh", "zh_cn", "zh_hans", "zh_hans_cn", "cmn", "cmn_cn":
        return "zh_CN"                       // 简体中文，绝不落到 zh_TW
    case "en", "en_us", "en_gb":
        return s == "en_gb" ? "en_GB" : "en_US"
    case "yue", "yue_cn", "yue_hans", "yue_hans_cn":
        return "yue_CN"                      // 粤语
    default:
        break
    }
    if !s.contains("_"), let region = swDefaultRegions[s] {
        return "\(s)_\(region.uppercased())"
    }
    return s
}

/// 在 supportedLocales 里精确匹配目标标识；单语言码再按「语言前缀 + 确定
/// 顺序」兜底（`zh*` 已在上游硬映射，不参与这里的兜底，故不会误中 zh_TW）。
@available(macOS 26.0, *)
private func swResolveLocale(_ requested: String,
                             supported: [Locale],
                             installed: [Locale]) -> (Locale, String)? {
    let supportedIDs = supported.map { swNormalizedID($0) }
    let installedIDs = Set(installed.map { swNormalizedID($0) })

    if let idx = supportedIDs.firstIndex(of: requested) {
        let id = requested
        let locale = installedIDs.contains(id)
            ? (installed.first { swNormalizedID($0) == id } ?? supported[idx])
            : supported[idx]
        return (locale, id)
    }
    if !requested.contains("_") {
        // 纯语言码：只在同语言里按排序取第一个（确定性），zh 已在上面被硬映射。
        let candidates = zip(supportedIDs, supported)
            .filter { $0.0.hasPrefix(requested + "_") }
            .sorted { $0.0 < $1.0 }
        if let first = candidates.first {
            let id = first.0
            let locale = installedIDs.contains(id)
                ? (installed.first { swNormalizedID($0) == id } ?? first.1)
                : first.1
            return (locale, id)
        }
    }
    return nil
}

@available(macOS 26.0, *)
private func swAssetStatusString(_ locale: Locale) async -> String {
    let transcriber = SpeechTranscriber(locale: locale, preset: .transcription)
    let status = await AssetInventory.status(forModules: [transcriber])
    switch status {
    case .installed: return "installed"
    case .downloading: return "downloading"
    case .supported: return "supported"
    case .unsupported: return "unsupported"
    default: return "unknown"
    }
}

/// 纯字符串处理，与系统版本无关（资产快照缓存在老系统上也要能生成 JSON）
private func swJSONEscape(_ s: String) -> String {
    var out = ""
    out.reserveCapacity(s.count + 2)
    for ch in s.unicodeScalars {
        switch ch {
        case "\"": out += "\\\""
        case "\\": out += "\\\\"
        case "\n": out += "\\n"
        case "\r": out += "\\r"
        case "\t": out += "\\t"
        default:
            if ch.value < 0x20 {
                out += String(format: "\\u%04x", ch.value)
            } else {
                out.unicodeScalars.append(ch)
            }
        }
    }
    return out
}

/* ============================== 句柄 ============================== */

@available(macOS 26.0, *)
private final class SwAppleSpeechHandle: @unchecked Sendable {
    /// 已解析（且受支持）的 Locale；资产未安装时也保留目标 Locale，供下载使用。
    var locale: Locale
    /// 规范化标识，如 `zh_CN`（下划线形式，全链路统一）。
    var localeID: String
    /// 最近一次请求的原始语种串（诊断用）。
    var requested: String
    /// 是否已经拉起过一次后台资产下载，避免重复请求。
    var installStarted = false

    /* V5-3b：AnalysisContext 热词。
     * transcribe 在消费线程上读、set_hotwords 可能在事件循环线程上写，
     * 所以用 NSLock 保护一份不可变快照（读方拿到的是数组副本，锁外使用）。 */
    private let hotwordsLock = NSLock()
    private var hotwordsList: [String] = []

    init(locale: Locale, localeID: String, requested: String) {
        self.locale = locale
        self.localeID = localeID
        self.requested = requested
    }

    func setHotwords(_ words: [String]) {
        hotwordsLock.lock()
        hotwordsList = words
        hotwordsLock.unlock()
    }

    /// 当前热词快照（锁内拷贝数组头部，调用方拿到独立副本）。
    func hotwords() -> [String] {
        hotwordsLock.lock()
        defer { hotwordsLock.unlock() }
        return hotwordsList
    }
}

/* ============================== 热词解析（V5-3b） ============================== */

/// AnalysisContext.contextualStrings[.general] 的硬上限：条目数与单条字符数。
/// 128 × 64 已经能覆盖一场技术会议的专名表，再大只会挤占解码预算。
private let swMaxHotwordCount = 128
private let swMaxHotwordChars = 64

/// 把调用方的词表串切成规范化的热词数组：
///   * 分隔符：ASCII 逗号 / 中文逗号（，U+FF0C）/ 顿号（、U+3001）/ 换行；
///   * 每条 trim 空白（含全角空格与制表符），空串丢弃；
///   * 单条最多 `swMaxHotwordChars` 个字符（按 Character 截断，绝不切半个码点）；
///   * 去重（区分大小写，保持首次出现的顺序），最多 `swMaxHotwordCount` 条。
/// 纯字符串逻辑，与系统版本无关。
private func swParseHotwords(_ csv: String?) -> [String] {
    guard let csv, !csv.isEmpty else { return [] }
    var seen = Set<String>()
    var words: [String] = []
    for raw in csv.split(whereSeparator: { ch in
        ch == "," || ch == "\u{FF0C}" || ch == "\u{3001}" || ch == "\n" || ch == "\r"
    }) {
        let trimmed = String(raw).trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { continue }
        let bounded = trimmed.count > swMaxHotwordChars
            ? String(trimmed.prefix(swMaxHotwordChars))
            : trimmed
        if seen.contains(bounded) { continue }
        seen.insert(bounded)
        words.append(bounded)
        if words.count >= swMaxHotwordCount { break }
    }
    return words
}

/// 只在 WHISPR_DEBUG 下往 stderr 打一行诊断（与 C 侧 AP_DEBUG 同一开关）。
/// **绝不**在热路径上构造字符串：调用点在进入前就先判空/判开关。
private func swDebugLog(_ message: String) {
    if ProcessInfo.processInfo.environment["WHISPR_DEBUG"] == nil { return }
    guard let data = ("whispr-asr(apple): " + message + "\n").data(using: .utf8) else { return }
    FileHandle.standardError.write(data)
}

@available(macOS 26.0, *)
private func swHandle(_ raw: UnsafeMutableRawPointer?) -> SwAppleSpeechHandle? {
    guard let raw else { return nil }
    return Unmanaged<SwAppleSpeechHandle>.fromOpaque(raw).takeUnretainedValue()
}

/// 语种资产是否就绪（能拿到最佳音频格式即视为可以转写）。
@available(macOS 26.0, *)
private func swLocaleReady(_ locale: Locale) async -> Bool {
    if Task.isCancelled { return false }
    let transcriber = SpeechTranscriber(locale: locale, preset: .transcription)
    let format = await SpeechAnalyzer.bestAvailableAudioFormat(compatibleWith: [transcriber])
    // 被 cancel（swRunSync 超时）时不要把 “false” 当成真实结论，但那也只是
    // 一次瞬时的就绪探测：返回 false 即可，调用方下一个命令会重新探测。
    if Task.isCancelled { return false }
    return format != nil
}

/// 后台拉起系统离线资产下载（不阻塞、失败静默：下次 transcribe 仍会重试提示）。
@available(macOS 26.0, *)
private func swStartAssetInstall(_ handle: SwAppleSpeechHandle) {
    if handle.installStarted { return }
    handle.installStarted = true
    let locale = handle.locale
    Task.detached(priority: .utility) {
        let transcriber = SpeechTranscriber(locale: locale, preset: .transcription)
        do {
            if let request = try await AssetInventory.assetInstallationRequest(supporting: [transcriber]) {
                try await request.downloadAndInstall()
            }
        } catch {
            // 系统拒绝 / 网络失败：不写全局状态，调用方下次仍会拿到“未安装”提示。
        }
    }
}

/* ============================== 音频格式转换 ============================== */

@available(macOS 26.0, *)
private func swMakeInputBuffer(samples: [Float], sampleRate: Int) -> AVAudioPCMBuffer? {
    guard !samples.isEmpty, sampleRate > 0 else { return nil }
    guard let format = AVAudioFormat(commonFormat: .pcmFormatFloat32,
                                     sampleRate: Double(sampleRate),
                                     channels: 1,
                                     interleaved: false) else { return nil }
    guard let buffer = AVAudioPCMBuffer(pcmFormat: format,
                                       frameCapacity: AVAudioFrameCount(samples.count)) else {
        return nil
    }
    buffer.frameLength = AVAudioFrameCount(samples.count)
    guard let dst = buffer.floatChannelData?[0] else { return nil }
    samples.withUnsafeBufferPointer { src in
        if let base = src.baseAddress {
            dst.update(from: base, count: samples.count)
        }
    }
    return buffer
}

/// 把任意 Float32 单声道 buffer 转成 analyzer 要求的最佳格式（同一格式则原样返回）。
@available(macOS 26.0, *)
private func swConvert(_ buffer: AVAudioPCMBuffer, to target: AVAudioFormat) -> AVAudioPCMBuffer? {
    if buffer.format.isEqual(target) {
        return buffer
    }
    guard let converter = AVAudioConverter(from: buffer.format, to: target) else { return nil }
    let ratio = target.sampleRate / buffer.format.sampleRate
    let capacity = AVAudioFrameCount(Double(buffer.frameLength) * ratio) + 4096
    guard let out = AVAudioPCMBuffer(pcmFormat: target, frameCapacity: capacity) else { return nil }

    var supplied = false
    let block: AVAudioConverterInputBlock = { _, status in
        if supplied {
            status.pointee = .noDataNow
            return nil
        }
        supplied = true
        status.pointee = .haveData
        return buffer
    }
    var error: NSError?
    let result = converter.convert(to: out, error: &error, withInputFrom: block)
    if result == .error || error != nil || out.frameLength == 0 {
        return nil
    }
    return out
}

/* ============================== 单次转写 ============================== */

private enum SwTranscribeOutcome: Sendable {
    case ok(String)
    case assetsMissing(String)
    case failed(String)
}

@available(macOS 26.0, *)
private func swTranscribeOnce(locale: Locale,
                              samples: [Float],
                              sampleRate: Int,
                              hotwords: [String]) async -> SwTranscribeOutcome {
    let transcriber = SpeechTranscriber(locale: locale, preset: .transcription)
    // V5-3b：`.lingering` 让 ANE 模型在句间驻留（否则每句都要冷加载数秒），
    // `.userInitiated` 与消费线程的实时优先级对齐（听写链路不能被降权）。
    let analyzer = SpeechAnalyzer(
        modules: [transcriber],
        options: SpeechAnalyzer.Options(priority: .userInitiated, modelRetention: .lingering))

    // V5-3b：热词走系统原生偏置（AnalysisContext.contextualStrings[.general]）。
    // setContext 偶发抛错（系统换模型 / 语种资产重装）绝不能中断正常转写：
    // 只记 debug 日志，然后照常 prepareToAnalyze + analyzeSequence。
    if !hotwords.isEmpty {
        let context = AnalysisContext()
        context.contextualStrings[.general] = hotwords
        do {
            try await analyzer.setContext(context)
            /* 成功路径也在 WHISPR_DEBUG 下留一行（先判环境变量再拼字符串） */
            if ProcessInfo.processInfo.environment["WHISPR_DEBUG"] != nil {
                swDebugLog("AnalysisContext 已注入 \(hotwords.count) 条热词："
                           + hotwords.joined(separator: ","))
            }
        } catch {
            swDebugLog("AnalysisContext 热词下发失败（忽略，继续转写）：\(error.localizedDescription)")
        }
    }

    guard let format = await SpeechAnalyzer.bestAvailableAudioFormat(compatibleWith: [transcriber]) else {
        return .assetsMissing("语种 \(swNormalizedID(locale)) 的系统离线模型尚未安装")
    }
    guard let source = swMakeInputBuffer(samples: samples, sampleRate: sampleRate) else {
        return .failed("无法构造 AVAudioPCMBuffer（音频为空或格式不支持）")
    }
    guard let input = swConvert(source, to: format) else {
        return .failed("AVAudioConverter 无法把 \(sampleRate) Hz Float32 转成 \(format)")
    }

    // 调用方（swRunSync）超时后会 cancel 这个 Task：在真正把音频推进 ANE 之前
    // 先认掉取消，避免“音频早已作废、模型还在跑”的白烧。
    if Task.isCancelled {
        return .failed("已取消（调用方超时）")
    }

    do {
        try await analyzer.prepareToAnalyze(in: format)
    } catch {
        if Task.isCancelled {
            return .failed("已取消（调用方超时）")
        }
        return .failed("SpeechAnalyzer 准备失败：\(error.localizedDescription)")
    }

    // 结果消费与音频输入并发进行：把整段音频切成 1 s 的 AnalyzerInput 推进去，
    // 结果侧收集所有 isFinal 片段并拼接（避免流提前结束导致尾部丢字）。
    let chunkFrames = max(1, Int(format.sampleRate))
    let sequence = AsyncStream<AnalyzerInput> { continuation in
        var offset = 0
        let total = Int(input.frameLength)
        while offset < total {
            let want = min(chunkFrames, total - offset)
            guard let slice = AVAudioPCMBuffer(pcmFormat: input.format,
                                               frameCapacity: AVAudioFrameCount(want)) else { break }
            slice.frameLength = AVAudioFrameCount(want)
            if let src = input.floatChannelData?[0], let dst = slice.floatChannelData?[0] {
                dst.update(from: src + offset, count: want)
            } else if let src = input.int16ChannelData?[0], let dst = slice.int16ChannelData?[0] {
                dst.update(from: src + offset, count: want)
            } else if let src = input.int32ChannelData?[0], let dst = slice.int32ChannelData?[0] {
                dst.update(from: src + offset, count: want)
            } else {
                break
            }
            continuation.yield(AnalyzerInput(buffer: slice))
            offset += want
        }
        continuation.finish()
    }

    async let collected: String = {
        var text = ""
        do {
            for try await result in transcriber.results where result.isFinal {
                if Task.isCancelled { break }      /* 超时取消：立刻停止收集 */
                text += String(result.text.characters)
            }
        } catch {
            // 结果流异常不该吞掉已经拿到的 final 文本，保留前缀即可。
        }
        return text
    }()

    if Task.isCancelled {
        return .failed("已取消（调用方超时）")
    }

    do {
        _ = try await analyzer.analyzeSequence(sequence)
        if Task.isCancelled {
            return .failed("已取消（调用方超时）")
        }
        try await analyzer.finalizeAndFinishThroughEndOfInput()
    } catch {
        if Task.isCancelled {
            return .failed("已取消（调用方超时）")
        }
        return .failed("SpeechAnalyzer 分析失败：\(error.localizedDescription)")
    }

    return .ok(await collected)
}

/// 转写超时：随音频时长放宽（≈ 5× 时长），下限 8 s、上限 120 s。
private func swTranscribeTimeout(seconds: Double) -> Double {
    min(120.0, max(8.0, seconds * 5.0))
}

/* ============================== C ABI ============================== */

@_cdecl("whispr_apple_is_available")
public func whisprAppleIsAvailable() -> Int32 {
    if #available(macOS 26.0, *) {
        return SpeechTranscriber.isAvailable ? 1 : 0
    }
    return 0
}

@_cdecl("whispr_apple_query_assets_json")
public func whisprAppleQueryAssetsJson(_ outJson: UnsafeMutablePointer<CChar>?, _ outCap: Int) -> Int32 {
    guard let outJson, outCap > 16 else {
        if let outJson, outCap > 0 { outJson[0] = 0 }
        return 0
    }

    // 老系统：本构建没有 SpeechAnalyzer，可用性与 whispered 的 stub 判定同源。
    guard #available(macOS 26.0, *) else {
        let json = swAssetCache.serialize(available: false,
                                          installedIDs: [],
                                          supportedIDs: [],
                                          statuses: ["unavailable", "unavailable", "unavailable"])
        return swWriteJSON(json, outJson, outCap)
    }

    // **绝不在这条线程上等 8 秒**：hello 就运行在 IPC 事件循环线程上。
    // 缓存命中 → 立即返回；未命中 → 后台刷新 + 最多等 1 s，等不到就返回
    // “可用性同源 + unknown 状态”的最小合法 JSON（绝不谎报 installed）。
    kickAssetRefreshIfNeeded()
    if let cached = swAssetCache.waitFor(timeoutSeconds: 1.0) {
        return swWriteJSON(cached, outJson, outCap)
    }
    kickAssetRefreshIfNeeded()
    let available = SpeechTranscriber.isAvailable
    let json = swAssetCache.serialize(available: available,
                                      installedIDs: [],
                                      supportedIDs: [],
                                      statuses: ["unknown", "unknown", "unknown"])
    return swWriteJSON(json, outJson, outCap)
}

@_cdecl("whispr_apple_create")
public func whisprAppleCreate(_ langCode: UnsafePointer<CChar>?,
                              _ errBuf: UnsafeMutablePointer<CChar>?,
                              _ errCap: Int) -> UnsafeMutableRawPointer? {
    guard #available(macOS 26.0, *) else {
        swWriteError(errBuf, errCap, "本机 macOS 低于 26.0，无法使用 Apple SpeechAnalyzer 引擎")
        return nil
    }
    guard SpeechTranscriber.isAvailable else {
        swWriteError(errBuf, errCap, "本机系统未启用 SpeechTranscriber（SpeechAnalyzer 不可用）")
        return nil
    }

    let raw = langCode.map { String(cString: $0) }
    let requested = swRequestedID(raw)

    let resolved = swRunSync(timeoutSeconds: 8.0) { () -> (Locale, String)? in
        let installed = await SpeechTranscriber.installedLocales
        let supported = await SpeechTranscriber.supportedLocales
        return swResolveLocale(requested, supported: supported, installed: installed)
    }.flatMap { $0 }

    guard let resolved else {
        swWriteError(errBuf, errCap,
                     "Apple SpeechAnalyzer 不支持语种 \(requested)（可运行 doctor 查看已支持语种）")
        return nil
    }

    let handle = SwAppleSpeechHandle(locale: resolved.0, localeID: resolved.1, requested: requested)

    // 语种资产未安装：后台拉起下载，句柄照样返回（transcribe 会立刻给进度提示）。
    let ready = swRunSync(timeoutSeconds: 8.0) { await swLocaleReady(resolved.0) } ?? false
    if !ready {
        swStartAssetInstall(handle)
    }
    return Unmanaged.passRetained(handle).toOpaque()
}

@_cdecl("whispr_apple_reconfigure")
public func whisprAppleReconfigure(_ rawHandle: UnsafeMutableRawPointer?,
                                   _ langCode: UnsafePointer<CChar>?,
                                   _ errBuf: UnsafeMutablePointer<CChar>?,
                                   _ errCap: Int) -> Int32 {
    guard #available(macOS 26.0, *) else {
        swWriteError(errBuf, errCap, "本机 macOS 低于 26.0，Apple 引擎不可用")
        return WHISPR_APPLE_ERR_UNAVAILABLE_I32
    }
    guard let handle = swHandle(rawHandle) else {
        swWriteError(errBuf, errCap, "Apple 引擎句柄为空")
        return WHISPR_APPLE_ERR_ARG_I32
    }
    let raw = langCode.map { String(cString: $0) }
    let requested = swRequestedID(raw)

    let resolved = swRunSync(timeoutSeconds: 8.0) { () -> (Locale, String)? in
        let installed = await SpeechTranscriber.installedLocales
        let supported = await SpeechTranscriber.supportedLocales
        return swResolveLocale(requested, supported: supported, installed: installed)
    }.flatMap { $0 }
    guard let resolved else {
        swWriteError(errBuf, errCap,
                     "Apple SpeechAnalyzer 不支持语种 \(requested)，继续保持 \(handle.localeID)")
        return WHISPR_APPLE_ERR_ARG_I32
    }

    handle.locale = resolved.0
    handle.localeID = resolved.1
    handle.requested = requested
    handle.installStarted = false

    let ready = swRunSync(timeoutSeconds: 8.0) { await swLocaleReady(resolved.0) } ?? false
    if !ready {
        swStartAssetInstall(handle)
    }
    return WHISPR_APPLE_OK_I32
}

@_cdecl("whispr_apple_transcribe")
public func whisprAppleTranscribe(_ rawHandle: UnsafeMutableRawPointer?,
                                  _ samples: UnsafePointer<Float>?,
                                  _ nSamples: Int,
                                  _ sampleRate: Int32,
                                  _ outText: UnsafeMutablePointer<CChar>?,
                                  _ outCap: Int,
                                  _ errBuf: UnsafeMutablePointer<CChar>?,
                                  _ errCap: Int) -> Int32 {
    if let outText, outCap > 0 { outText[0] = 0 }
    guard #available(macOS 26.0, *) else {
        swWriteError(errBuf, errCap, "本机 macOS 低于 26.0，Apple 引擎不可用")
        return WHISPR_APPLE_ERR_UNAVAILABLE_I32
    }
    guard let handle = swHandle(rawHandle) else {
        swWriteError(errBuf, errCap, "Apple 引擎句柄为空")
        return WHISPR_APPLE_ERR_ARG_I32
    }
    guard let samples, nSamples > 0 else {
        return WHISPR_APPLE_OK_I32      /* 空音频 = 空文本，不是错误 */
    }
    if outText == nil || outCap == 0 {
        swWriteError(errBuf, errCap, "输出缓冲区无效")
        return WHISPR_APPLE_ERR_ARG_I32
    }

    // **同步拷贝**：C 侧 samples 可能在调用返回后立刻失效，Swift 任务里绝不持有它。
    let frameCount = Int(nSamples)
    let rate = sampleRate > 0 ? Int(sampleRate) : WHISPR_APPLE_DEFAULT_RATE
    let copy = Array(UnsafeBufferPointer(start: samples, count: frameCount))

    let locale = handle.locale
    let localeID = handle.localeID
    if !handle.installStarted {
        // 资产可能已经装好了（上次是别的进程装的）：只在确实不可用时才触发下载。
        let installNeeded = swRunSync(timeoutSeconds: 6.0) { await !swLocaleReady(locale) } ?? false
        if installNeeded {
            swStartAssetInstall(handle)
        }
    }

    let timeout = swTranscribeTimeout(seconds: Double(frameCount) / Double(max(1, rate)))
    // 热词快照在调用线程上取（NSLock 一次），随后整段转写不再碰句柄状态。
    let hotwords = handle.hotwords()
    let outcome = swRunSync(timeoutSeconds: timeout) { await swTranscribeOnce(locale: locale,
                                                                             samples: copy,
                                                                             sampleRate: rate,
                                                                             hotwords: hotwords) }
    guard let outcome else {
        swWriteError(errBuf, errCap,
                     "Apple 引擎转写超时（> \(Int(timeout)) s），已放弃本次请求且不阻塞录音")
        return WHISPR_APPLE_ERR_ENGINE_I32
    }

    switch outcome {
    case .ok(let text):
        swWriteString(text, outText, outCap)
        return WHISPR_APPLE_OK_I32
    case .assetsMissing(let why):
        swWriteError(errBuf, errCap,
                     "\(why)：已在后台开始下载（系统设置 > 通用 > 语言与地区 > 翻译语言），"
                     + "下载完成后重试即可，期间录音与 IPC 不受影响")
        return WHISPR_APPLE_ERR_ASSETS_I32
    case .failed(let why):
        swWriteError(errBuf, errCap, "\(why)（语种 \(localeID)）")
        return WHISPR_APPLE_ERR_ENGINE_I32
    }
}

@_cdecl("whispr_apple_set_hotwords")
public func whisprAppleSetHotwords(_ rawHandle: UnsafeMutableRawPointer?,
                                   _ hotwordsCSV: UnsafePointer<CChar>?,
                                   _ errBuf: UnsafeMutablePointer<CChar>?,
                                   _ errCap: Int) -> Int32 {
    /* handle == NULL 一律先判：stub 实现同语义，调用方（engine_apple.c）不用分支。 */
    guard let rawHandle else {
        swWriteError(errBuf, errCap, "Apple 引擎句柄为空")
        return WHISPR_APPLE_ERR_ARG_I32
    }
    guard #available(macOS 26.0, *) else {
        swWriteError(errBuf, errCap, "本机 macOS 低于 26.0，Apple 引擎没有热词能力")
        return WHISPR_APPLE_ERR_UNAVAILABLE_I32
    }
    guard let handle = swHandle(rawHandle) else {
        swWriteError(errBuf, errCap, "Apple 引擎句柄不可用")
        return WHISPR_APPLE_ERR_ARG_I32
    }
    /* NULL / 空串 / 只有分隔符 -> 空数组 = 清空热词（OK 而非错误）。 */
    let words = swParseHotwords(hotwordsCSV.map { String(cString: $0) })
    handle.setHotwords(words)
    if !words.isEmpty {
        swDebugLog("热词已更新：\(words.count) 条（\(words.joined(separator: ","))）")
    }
    return WHISPR_APPLE_OK_I32
}

@_cdecl("whispr_apple_locale_ready")
public func whisprAppleLocaleReady(_ rawHandle: UnsafeMutableRawPointer?) -> Int32 {
    guard #available(macOS 26.0, *) else { return 0 }
    guard let handle = swHandle(rawHandle) else { return -1 }
    let locale = handle.locale
    let ready = swRunSync(timeoutSeconds: 8.0) { await swLocaleReady(locale) } ?? false
    if !ready {
        swStartAssetInstall(handle)
        return 0
    }
    return 1
}

@_cdecl("whispr_apple_destroy")
public func whisprAppleDestroy(_ rawHandle: UnsafeMutableRawPointer?) {
    guard let rawHandle else { return }
    if #available(macOS 26.0, *) {
        let handle = Unmanaged<SwAppleSpeechHandle>.fromOpaque(rawHandle)
        handle.release()
    } else {
        Unmanaged<AnyObject>.fromOpaque(rawHandle).release()
    }
}

/* 桥接层内部常量（与 apple_speech_bridge.h 保持一致；Swift 无法直接看见宏）。 */
private let WHISPR_APPLE_OK_I32: Int32 = 0
private let WHISPR_APPLE_ERR_UNAVAILABLE_I32: Int32 = 1
private let WHISPR_APPLE_ERR_ASSETS_I32: Int32 = 2
private let WHISPR_APPLE_ERR_ENGINE_I32: Int32 = 3
private let WHISPR_APPLE_ERR_ARG_I32: Int32 = 4
private let WHISPR_APPLE_DEFAULT_RATE: Int = 16000
