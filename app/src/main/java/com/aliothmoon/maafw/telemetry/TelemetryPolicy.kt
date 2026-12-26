package com.aliothmoon.maafw.telemetry

import android.content.Context
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.domain.TelemetryDefinition
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.update.UpdateChannel
import io.sentry.Breadcrumb
import io.sentry.ISpan
import io.sentry.NoOpSpan
import io.sentry.Sentry
import io.sentry.SentryAttributes
import io.sentry.SentryEvent
import io.sentry.SentryLevel
import io.sentry.SentryLogLevel
import io.sentry.SentryOptions
import io.sentry.android.core.SentryAndroid
import io.sentry.logger.SentryLogParameters
import io.sentry.protocol.User
import java.io.File
import java.util.Locale
import java.util.concurrent.atomic.AtomicLong

/** 结构化遥测采集端元数据（三条通道共享完整 `ingestKey` 与 `baseUrl`，严禁剥离 `pmk_` 前缀） */
internal data class TelemetryEndpoint(
    val dsn: String,
    val ingestKey: String,
    val baseUrl: String,
    val host: String,
    val projectId: String,
)

/** 已通过默认关闭开关与受信任域名白名单门禁的活跃遥测配置 */
internal data class ActiveTelemetry(
    val dsn: String,
    val tracing: Boolean,
    val tracesSampleRate: Double,
    val appName: String,
    val appVersion: String,
    val environment: String,
    /** 二级默认关闭开关（帮助我们优化）：仅主遥测与二级开关均由用户显式同意开启时为 true */
    val attachMaskedScreenshot: Boolean = false,
    val endpoint: TelemetryEndpoint? = TelemetryPolicy.parseEndpoint(dsn),
    val updateChannel: UpdateChannel = UpdateChannel.STABLE,
) {
    val ingestKey: String get() = endpoint?.ingestKey.orEmpty()
    val baseUrl: String get() = endpoint?.baseUrl.orEmpty()
    /** 默认 false（不受 PI `failure_attachments_sample_rate` 影响）；仅随用户二级显式开关开启 */
    val failureAttachmentsEnabled: Boolean get() = attachMaskedScreenshot
    val sendDefaultPii: Boolean = false
    /** Sentry SDK 自动截屏未涂黑右下角 UID，永远禁用 */
    val attachScreenshot: Boolean = false
    val attachViewHierarchy: Boolean = false

    /** 比较主 Sentry SDK 会话核心配置是否一致（忽略二级采集开关，供 [M-01] 解耦复用会话） */
    fun sameCoreSessionAs(other: ActiveTelemetry): Boolean =
        dsn == other.dsn &&
            tracing == other.tracing &&
            tracesSampleRate == other.tracesSampleRate &&
            appName == other.appName &&
            appVersion == other.appVersion &&
            environment == other.environment
}

/**
 * [M-01] 可控固定缓存目录管理：
 * 复用单一固定子目录 `cacheDir/petit_telemetry_cache`，严禁每次 init 生成随机 UUID 空目录；
 * 关闭遥测时主动清理缓存内容，并顺手回收历史遗留的 `petit_text_only_*` 碎片目录。
 */
internal object TelemetryCacheDir {
    const val SUBDIR_NAME = "petit_telemetry_cache"
    private const val LEGACY_UUID_PREFIX = "petit_text_only_"

    fun prepare(cacheRoot: File): File {
        sweepLegacyUuidDirs(cacheRoot)
        val dir = File(cacheRoot, SUBDIR_NAME).apply { mkdirs() }
        // NET-02: 启动初始化前清理上一次异常退出可能遗留的未带代次离线信封，防止重连后重放旧含图缓存
        purgeOfflineEnvelopes(cacheRoot)
        return dir
    }

    /** 仅清空固定缓存目录中的离线信封文件（保留目录本身，供运行期关闭二级开关时安全清理） */
    fun purgeOfflineEnvelopes(cacheRoot: File): Int {
        sweepLegacyUuidDirs(cacheRoot)
        val dir = File(cacheRoot, SUBDIR_NAME)
        if (!dir.isDirectory) return 0
        var removed = 0
        dir.listFiles().orEmpty().forEach { child ->
            if (runCatching { child.deleteRecursively() }.getOrDefault(false)) {
                removed++
            }
        }
        return removed
    }

    fun cleanup(cacheRoot: File) {
        sweepLegacyUuidDirs(cacheRoot)
        val dir = File(cacheRoot, SUBDIR_NAME)
        if (dir.exists()) {
            runCatching { dir.deleteRecursively() }
        }
    }

    private fun sweepLegacyUuidDirs(cacheRoot: File) {
        if (!cacheRoot.isDirectory) return
        cacheRoot.listFiles()
            ?.filter { it.isDirectory && it.name.startsWith(LEGACY_UUID_PREFIX) }
            ?.forEach { stale -> runCatching { stale.deleteRecursively() } }
    }
}

/**
 * 遥测准入与受信任接收端域名白名单校验（纯 Kotlin，便于 JVM 单测）。
 *
 * [M-05] 采用「受信任域名 / 构建期配置白名单」而非硬死锁单一项目 DSN，
 * 既防止被篡改的资源包将遥测重定向至任意不可信第三方，也允许通过配置切换自建 GlitchTip 接收端；
 * 同时不覆盖系统 HTTP 代理设置（严禁盲目强塞 `NO_PROXY` 阻断依赖系统代理的设备）。
 */
internal object TelemetryPolicy {

    /** 仅允许 HTTPS 自建采集密钥（pmk_<32-hex>）或标准 16..64 hex 公钥 DSN（禁明文 HTTP、查询串与片段） */
    private val VALID_DSN_RE = Regex(
        """^https://(pmk_[0-9a-f]{32}|[0-9a-fA-F]{16,64})@([A-Za-z0-9._-]+)(?::(\d+))?/(\d+)$""",
    )
    private val NUMERIC_VERSION_RE = Regex("""^\d+\.\d+""")
    private val IPV4_LITERAL_RE = Regex("""^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$""")
    private val DOMAIN_TOKEN_RE = Regex("""^[a-z0-9](?:[a-z0-9-]*[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]*[a-z0-9])?)+$""")
    private const val DEFAULT_APP_VERSION = "0.0.0"

    val DEFAULT_TRUSTED_DOMAINS: Set<String> = setOf(
        "petitmeow.cn",
        "sentry.io",
        "glitchtip.com",
    )

    fun parseTrustedDomains(raw: String?): Set<String> {
        if (raw.isNullOrBlank()) return emptySet()
        return raw.split(',', ';', ' ', '\n', '\r', '\t')
            .asSequence()
            .map { it.trim().trimStart('.').lowercase(Locale.ROOT) }
            .filter { it.isNotEmpty() && DOMAIN_TOKEN_RE.matches(it) && !IPV4_LITERAL_RE.matches(it) }
            .toSet()
    }

    fun configuredTrustedDomains(): Set<String> =
        DEFAULT_TRUSTED_DOMAINS + parseTrustedDomains(BuildConfig.TELEMETRY_TRUSTED_DOMAINS)

    /**
     * 解析并结构化校验 DSN，保留完整 `ingestKey`（含 `pmk_` 前缀）、`baseUrl`、`host`、`projectId`。
     * 严拒明文 HTTP、非法公钥前缀、查询串/片段、回环与私网 IPv4 地址。
     */
    fun parseEndpoint(dsn: String?): TelemetryEndpoint? {
        val trimmed = dsn?.trim() ?: return null
        val match = VALID_DSN_RE.matchEntire(trimmed) ?: return null
        val ingestKey = match.groupValues[1]
        val host = match.groupValues[2].lowercase(Locale.ROOT)
        if (!isAllowedPublicHost(host)) return null
        val port = match.groupValues[3]
        if (port.isNotEmpty()) {
            val portNum = port.toIntOrNull() ?: return null
            if (portNum !in 1..65535) return null
        }
        val projectId = match.groupValues[4]
        val baseUrl = if (port.isNotEmpty()) "https://$host:$port" else "https://$host"
        return TelemetryEndpoint(
            dsn = trimmed,
            ingestKey = ingestKey,
            baseUrl = baseUrl,
            host = host,
            projectId = projectId,
        )
    }

    fun extractHost(dsn: String?): String? = parseEndpoint(dsn)?.host

    /** 结构化 DSN 合法性校验（HTTPS + `pmk_<32-hex>` / 16..64 hex 公钥 + 合法公网主机名 + 数字项目 ID） */
    fun isValidDsn(dsn: String?): Boolean = parseEndpoint(dsn) != null

    private fun isAllowedPublicHost(host: String): Boolean {
        if (host.isEmpty()) return false
        if (host == "localhost" || host.endsWith(".localhost")) return false
        if (host.startsWith('.') || host.endsWith('.') || host.contains("..")) return false
        val ipv4 = IPV4_LITERAL_RE.matchEntire(host)
        if (ipv4 != null) {
            val a = ipv4.groupValues[1].toIntOrNull() ?: return false
            val b = ipv4.groupValues[2].toIntOrNull() ?: return false
            val c = ipv4.groupValues[3].toIntOrNull() ?: return false
            val d = ipv4.groupValues[4].toIntOrNull() ?: return false
            if (a !in 0..255 || b !in 0..255 || c !in 0..255 || d !in 0..255) return false
            if (a == 0 || a == 10 || a == 127) return false
            if (a == 169 && b == 254) return false
            if (a == 172 && b in 16..31) return false
            if (a == 192 && b == 168) return false
            if (a == 100 && b in 64..127) return false
        }
        return true
    }

    /** 校验主机名是否命中受信任接收端域名白名单（精确匹配或合法子域名后缀匹配） */
    fun isHostTrusted(host: String, trustedDomains: Set<String> = configuredTrustedDomains()): Boolean {
        val normalized = host.trim().lowercase(Locale.ROOT)
        if (normalized.isEmpty()) return false
        val allowlist = trustedDomains.ifEmpty { DEFAULT_TRUSTED_DOMAINS }
        return allowlist.any { allowed ->
            val domain = allowed.trim().trimStart('.').lowercase(Locale.ROOT)
            domain.isNotEmpty() && (normalized == domain || normalized.endsWith(".$domain"))
        }
    }

    fun isTrustedDsn(
        dsn: String?,
        trustedDomains: Set<String> = configuredTrustedDomains(),
    ): Boolean {
        if (!isValidDsn(dsn)) return false
        val host = extractHost(dsn) ?: return false
        return isHostTrusted(host, trustedDomains)
    }

    fun isDeclared(
        definition: TelemetryDefinition?,
        trustedDomains: Set<String> = configuredTrustedDomains(),
    ): Boolean = isTrustedDsn(definition?.dsn, trustedDomains)

    /**
     * 决定当前是否应当初始化 Sentry：
     * - 设置未读盘前返回 null，避免绕过用户关闭态；
     * - 默认关闭（enabled == false）返回 null；
     * - PI 未声明、DSN 非法或不在受信任域名白名单内返回 null。
     */
    fun resolveActive(
        project: ProjectState,
        settingsLoaded: Boolean,
        enabled: Boolean,
        channel: UpdateChannel,
        buildProjectVersion: String,
        attachScreenshots: Boolean = false,
        trustedDomains: Set<String> = configuredTrustedDomains(),
    ): ActiveTelemetry? {
        if (!settingsLoaded || !enabled) return null
        val definition = (project as? ProjectState.Ready)?.definition ?: return null
        val telemetry = definition.telemetry ?: return null
        val dsn = telemetry.dsn.trim()
        val endpoint = parseEndpoint(dsn) ?: return null
        if (!isHostTrusted(endpoint.host, trustedDomains)) return null

        val effectiveTracesRate = if (telemetry.tracing) {
            telemetry.tracesSampleRate.coerceIn(0.0, 1.0)
        } else {
            0.0
        }
        return ActiveTelemetry(
            dsn = endpoint.dsn,
            tracing = telemetry.tracing && effectiveTracesRate > 0.0,
            tracesSampleRate = effectiveTracesRate,
            appName = definition.name,
            appVersion = telemetryAppVersion(definition.version, buildProjectVersion),
            environment = telemetry.environment?.takeIf(String::isNotBlank) ?: channel.name.lowercase(),
            attachMaskedScreenshot = enabled && attachScreenshots,
            endpoint = endpoint,
            updateChannel = channel,
        )
    }

    fun telemetryAppVersion(piVersion: String?, buildVersion: String): String = when {
        buildVersion.isBlank() -> piVersion?.takeIf(String::isNotBlank) ?: DEFAULT_APP_VERSION
        piVersion?.startsWith("v", ignoreCase = true) == true && NUMERIC_VERSION_RE.containsMatchIn(buildVersion) ->
            "v$buildVersion"
        else -> buildVersion
    }
}

/** Sentry SDK 运行时抽象，便于单测验证未开启时不 init、切换二级开关不重启、关闭时立即 close */
internal interface TelemetryRuntime {
    fun init(
        telemetry: ActiveTelemetry,
        release: String,
        appVersion: String,
        buildType: String,
        secretsProvider: () -> List<String>,
    )

    /** [M-01] 动态切换二级优化采集授权态，绝不关闭或重启主 Sentry SDK */
    fun setSecondaryCaptureEnabled(enabled: Boolean) = Unit

    /** [NET-02] 主动清理残留的 Sentry 离线磁盘信封缓存（含冷启动禁用态兜底） */
    fun purgeOfflineCache() = Unit

    fun endSessionAndClose()
    fun startTransaction(name: String, op: String): ISpan
    fun setTag(key: String, value: String)
    fun addBreadcrumb(breadcrumb: Breadcrumb)
    fun captureEvent(event: SentryEvent): String
    fun captureEventWithMaskedSnapshot(event: SentryEvent, jpegBytes: ByteArray?): String = captureEvent(event)
    fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String)
}

internal class SentryTelemetryRuntime(
    private val context: Context,
) : TelemetryRuntime {

    private val hardware by lazy { TelemetryHardware.collect(context) }
    private val consentGeneration = AtomicLong(0L)
    private val secondaryConsentGeneration = AtomicLong(0L)

    @Volatile
    private var allowSecondaryCapture: Boolean = false

    @Volatile
    private var activeSecretsProvider: () -> List<String> = { emptyList() }

    override fun init(
        telemetry: ActiveTelemetry,
        release: String,
        appVersion: String,
        buildType: String,
        secretsProvider: () -> List<String>,
    ) {
        val sessionGen = consentGeneration.incrementAndGet()
        secondaryConsentGeneration.incrementAndGet()
        allowSecondaryCapture = telemetry.attachMaskedScreenshot
        val cacheDir = TelemetryCacheDir.prepare(context.cacheDir)
        SentryAndroid.init(context) { options ->
            options.dsn = telemetry.dsn
            options.environment = telemetry.environment
            options.release = release
            options.tracesSampleRate = telemetry.tracesSampleRate
            options.maxBreadcrumbs = MAX_BREADCRUMBS
            // 复用固定可控子目录，杜绝向 cacheDir 泄漏随机 UUID 空目录
            options.cacheDirPath = cacheDir.absolutePath

            // 强制零 PII、零 SDK 自动截屏、零视图树（绝不绕过系统代理）
            options.isSendDefaultPii = false
            options.isAttachScreenshot = false
            options.isAttachViewHierarchy = false
            options.isEnableUserInteractionBreadcrumbs = false
            options.isEnableUserInteractionTracing = false
            options.isEnableAutoActivityLifecycleTracing = false

            // 保留崩溃、ANR 摘要、原生 tombstone 解析与基础界面生命周期面包屑；
            // NET-01: 显式关闭 ANR ThreadDump 与 Raw Tombstone 独立文件附件，保证仅开主遥测时零文件附件
            options.isEnableAutoSessionTracking = true
            options.isAnrEnabled = true
            options.isAttachAnrThreadDump = false
            options.isTombstoneEnabled = true
            options.isAttachRawTombstone = false
            options.isEnableActivityLifecycleBreadcrumbs = true

            // Sentry Logs 仅承载任务失败脱敏尾部日志；GlitchTip 会忽略未知信封项并读取 event.contexts / extras / breadcrumbs
            options.logs.isEnabled = true
            options.logs.beforeSend = SentryOptions.Logs.BeforeSendLogCallback { logEvent ->
                if (consentGeneration.get() != sessionGen) {
                    null
                } else {
                    TelemetryScrubber.scrubLogEvent(logEvent, secretsProvider()).apply { bindDiagnosticTrace() }
                }
            }

            // 读取动态 @Volatile 授权态与同意代次，使主/二级撤回即时生效而无需重启主 SDK
            options.beforeSend = SentryOptions.BeforeSendCallback { event, hint ->
                if (consentGeneration.get() != sessionGen) {
                    return@BeforeSendCallback null
                }
                if (allowSecondaryCapture) {
                    TelemetryScrubber.sanitizeAttachments(hint, allowMaskedSnapshot = true)
                } else {
                    TelemetryScrubber.stripAttachments(hint)
                }
                TelemetryScrubber.scrubEvent(event, secretsProvider())
            }
            options.beforeBreadcrumb = SentryOptions.BeforeBreadcrumbCallback { breadcrumb, _ ->
                TelemetryScrubber.scrubBreadcrumb(breadcrumb, secretsProvider())
            }
            options.beforeSendTransaction = SentryOptions.BeforeSendTransactionCallback { tx, _ ->
                if (consentGeneration.get() != sessionGen || !telemetry.tracing || telemetry.tracesSampleRate <= 0.0) {
                    null
                } else {
                    TelemetryScrubber.scrubTransaction(tx, secretsProvider())
                }
            }
        }
        // 仅在用户主动同意开启后才计算匿名哈希设备 ID
        Sentry.setUser(User().apply { id = TelemetryUserId.get(context) })
        Sentry.setTag("app.name", telemetry.appName)
        Sentry.setTag("app.version", telemetry.appVersion)
        Sentry.setTag("client.version", appVersion)
        Sentry.setTag("client.build_type", buildType)
        applySecondaryTags(telemetry.attachMaskedScreenshot)
        Sentry.configureScope { it.setContexts("hardware", hardware) }
        activeSecretsProvider = secretsProvider
        activeRuntime = this
    }

    override fun setSecondaryCaptureEnabled(enabled: Boolean) {
        allowSecondaryCapture = enabled
        secondaryConsentGeneration.incrementAndGet()
        applySecondaryTags(enabled)
        if (!enabled) {
            // NET-02: 关闭二级开关时立即清空离线磁盘信封缓存，禁止重连时重放旧含图信封
            TelemetryCacheDir.purgeOfflineEnvelopes(context.cacheDir)
        }
    }

    override fun purgeOfflineCache() {
        TelemetryCacheDir.cleanup(context.cacheDir)
    }

    private fun applySecondaryTags(enabled: Boolean) {
        Sentry.setTag("telemetry.zero_screenshot", if (enabled) "false" else "true")
        Sentry.setTag("telemetry.masked_screenshot_opt_in", enabled.toString())
    }

    override fun endSessionAndClose() {
        // 先解除全局激活引用，确保关闭瞬间并发进入的 onTrimMemory 立即 O(1) 空返
        if (activeRuntime === this) {
            activeRuntime = null
        }
        activeSecretsProvider = { emptyList() }
        allowSecondaryCapture = false
        consentGeneration.incrementAndGet()
        secondaryConsentGeneration.incrementAndGet()
        // NET-02: 先作废同意代次并清空离线信封缓存，再 close()，最后清理整个缓存目录
        TelemetryCacheDir.purgeOfflineEnvelopes(context.cacheDir)
        Sentry.endSession()
        Sentry.close()
        TelemetryCacheDir.cleanup(context.cacheDir)
    }

    override fun startTransaction(name: String, op: String): ISpan =
        runCatching { Sentry.startTransaction(name, op) }.getOrElse { NoOpSpan.getInstance() }

    override fun setTag(key: String, value: String) {
        Sentry.setTag(key, value)
    }

    override fun addBreadcrumb(breadcrumb: Breadcrumb) {
        Sentry.addBreadcrumb(breadcrumb)
    }

    override fun captureEvent(event: SentryEvent): String =
        Sentry.captureEvent(event).toString()

    override fun captureEventWithMaskedSnapshot(event: SentryEvent, jpegBytes: ByteArray?): String {
        if (!allowSecondaryCapture ||
            jpegBytes == null ||
            jpegBytes.isEmpty() ||
            jpegBytes.size > RunDiagnosticsStore.MAX_SCREENSHOT_BYTES
        ) {
            return captureEvent(event)
        }
        val snapshot = io.sentry.Attachment(
            jpegBytes,
            RunDiagnosticsStore.MASKED_ATTACHMENT_FILENAME,
            "image/jpeg",
        )
        val hint = io.sentry.Hint().apply { addAttachment(snapshot) }
        return Sentry.captureEvent(event, hint).toString()
    }

    override fun captureLog(level: SentryLogLevel, attributes: Map<String, Any>, body: String) {
        // 不传 args：防止日志正文中的 % 被解析为格式串
        Sentry.logger().log(
            level,
            SentryLogParameters.create(SentryAttributes.fromMap(attributes)),
            body,
        )
    }

    private fun recordMemoryTrimBreadcrumb(level: Int, tierName: String): Boolean {
        if (activeRuntime !== this) return false
        return runCatching {
            val secrets = runCatching { activeSecretsProvider() }.getOrDefault(emptyList())
            addBreadcrumb(buildMemoryTrimBreadcrumb(level, tierName, secrets))
            true
        }.getOrDefault(false)
    }

    companion object {
        private const val MAX_BREADCRUMBS = 60
        internal const val MEMORY_TRIM_BREADCRUMB_CATEGORY = "memory.trim"

        @Volatile
        private var activeRuntime: SentryTelemetryRuntime? = null

        /**
         * 仅当遥测运行时处于激活态时记录脱敏内存压力面包屑；
         * 未开启或已关闭遥测时 O(1) 空返，绝不触碰 Sentry SDK 或反向解析 Koin 单例。
         */
        fun recordMemoryTrimIfActive(level: Int, tierName: String): Boolean {
            val runtime = activeRuntime ?: return false
            return runtime.recordMemoryTrimBreadcrumb(level, tierName)
        }

        internal fun buildMemoryTrimBreadcrumb(
            level: Int,
            tierName: String,
            dynamicSecrets: Collection<String> = emptyList(),
        ): Breadcrumb {
            val normalizedTier = tierName.trim().ifEmpty { "UNKNOWN" }
            val crumb = Breadcrumb().apply {
                category = MEMORY_TRIM_BREADCRUMB_CATEGORY
                type = "system"
                this.level = if (normalizedTier.equals("CRITICAL", ignoreCase = true)) {
                    SentryLevel.WARNING
                } else {
                    SentryLevel.INFO
                }
                message = "Memory trim level=$level tier=$normalizedTier"
                setData("trim_level", level)
                setData("trim_tier", normalizedTier)
            }
            return TelemetryScrubber.scrubBreadcrumb(crumb, dynamicSecrets)
        }
    }
}
