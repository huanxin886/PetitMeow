package com.aliothmoon.maafw.announcement

import kotlinx.serialization.Serializable
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import java.math.BigInteger
import java.time.Instant
import java.time.OffsetDateTime
import java.util.Locale

/** 公告严重级别；[priority] 用于排序与首屏单弹窗优先级仲裁。 */
enum class AnnouncementSeverity(
    val wire: String,
    val priority: Int,
) {
    INFO("info", 1),
    WARNING("warning", 2),
    CRITICAL("critical", 3);

    companion object {
        fun fromWire(raw: String?): AnnouncementSeverity =
            when (raw?.trim()?.lowercase(Locale.ROOT)) {
                "critical" -> CRITICAL
                "warning" -> WARNING
                else -> INFO
            }
    }
}

/** 公告弹窗策略：`none` 仅在公告中心展示，`once` 按 `revision` 弹出一次。 */
enum class AnnouncementPopupMode(val wire: String) {
    NONE("none"),
    ONCE("once");

    companion object {
        fun fromWire(raw: String?): AnnouncementPopupMode =
            when (raw?.trim()?.lowercase(Locale.ROOT)) {
                "once" -> ONCE
                else -> NONE
            }
    }
}

/** 公告目标通道：客户端根据自身版本号是否含预发布段判定所属通道。 */
enum class AnnouncementTargetChannel(val wire: String) {
    ALL("all"),
    STABLE("stable"),
    BETA("beta");

    companion object {
        fun fromWireOrNull(raw: String?): AnnouncementTargetChannel? =
            when (raw?.trim()?.lowercase(Locale.ROOT)) {
                null, "", "all" -> ALL
                "stable" -> STABLE
                "beta" -> BETA
                else -> null
            }
    }
}

/** 公告同步状态，供公告中心展示离线缓存提示或错误重试条。 */
enum class AnnouncementSyncStatus {
    IDLE,
    SYNCING,
    OFFLINE_FALLBACK,
    ERROR,
}

/** 类型化同步错误码：领域层绝不就地解析字符串资源，由 UI 层映射为本地化文案。 */
enum class AnnouncementSyncError {
    NETWORK,
    HTTP_ERROR,
    RESPONSE_TOO_LARGE,
    INVALID_SCHEMA,
    UNTRUSTED_ENDPOINT,
}

/** Stage 1 轻量索引条目，与服务端 `/api/v1/public/announcements/index` 契约严格对齐。 */
@Serializable
data class AnnouncementIndexItem(
    val id: String,
    val revision: Int = 1,
    val contentVersion: Int = 1,
    val severity: String = "info",
    val pinned: Boolean = false,
    val popupMode: String = "none",
    val publishedAt: String = "",
    val updatedAt: String? = null,
    val startsAt: String? = null,
    val expiresAt: String? = null,
    val minVersion: String? = null,
    val maxVersion: String? = null,
    val targetChannel: String = "all",
)

/** 多语言字段增量覆写；任意字段缺省或空白时逐字段回落主文案。 */
@Serializable
data class AnnouncementLocaleOverride(
    val title: String? = null,
    val summary: String? = null,
    val bodyMarkdown: String? = null,
    val actionLabel: String? = null,
)

/** Stage 2 完整公告正文详情，与 `/batch` 及 `/{id}` 契约对齐。 */
@Serializable
data class AnnouncementDetail(
    val id: String,
    val revision: Int = 1,
    val contentVersion: Int = 1,
    val severity: String = "info",
    val pinned: Boolean = false,
    val popupMode: String = "none",
    val publishedAt: String = "",
    val updatedAt: String? = null,
    val startsAt: String? = null,
    val expiresAt: String? = null,
    val minVersion: String? = null,
    val maxVersion: String? = null,
    val targetChannel: String = "all",
    val title: String = "",
    val summary: String? = null,
    val bodyMarkdown: String = "",
    val actionLabel: String? = null,
    val actionUrl: String? = null,
    val i18n: Map<String, AnnouncementLocaleOverride> = emptyMap(),
)

@Serializable
internal data class AnnouncementIndexResponse(
    val ok: Boolean = false,
    val schemaVersion: Int = 0,
    val generatedAt: String = "",
    val items: List<AnnouncementIndexItem> = emptyList(),
)

@Serializable
internal data class AnnouncementBatchResponse(
    val ok: Boolean = false,
    val schemaVersion: Int = 0,
    val items: List<AnnouncementDetail> = emptyList(),
    val missingIds: List<String> = emptyList(),
)

@Serializable
internal data class AnnouncementSingleResponse(
    val ok: Boolean = false,
    val schemaVersion: Int = 0,
    val item: AnnouncementDetail? = null,
)

/** 按指定 Locale 解析完成后的可读展示文案。 */
data class LocalizedAnnouncementText(
    val title: String,
    val summary: String,
    val bodyMarkdown: String,
    val actionLabel: String?,
)

/** 经客户端定向过滤、排序与状态归并后的只读公告视图模型。 */
data class AnnouncementDisplayItem(
    val id: String,
    val revision: Int,
    val contentVersion: Int,
    val severity: AnnouncementSeverity,
    val pinned: Boolean,
    val popupMode: AnnouncementPopupMode,
    val publishedAt: String,
    val publishedAtEpochMs: Long?,
    val updatedAt: String?,
    val title: String,
    val summary: String,
    val bodyMarkdown: String,
    val actionLabel: String?,
    val actionUrl: String?,
    val actionUrlTrusted: Boolean,
    val isRead: Boolean,
    val isPopupAcknowledged: Boolean,
    private val defaultTitle: String = title,
    private val defaultSummary: String = summary,
    private val defaultBodyMarkdown: String = bodyMarkdown,
    private val defaultActionLabel: String? = actionLabel,
    private val i18n: Map<String, AnnouncementLocaleOverride> = emptyMap(),
) {
    /** 支持应用内热切语言后立即按当前界面 Locale 重新解析字段，无需重拉网络。 */
    fun localizedFor(locale: Locale): LocalizedAnnouncementText =
        AnnouncementLocalization.resolve(
            defaultTitle = defaultTitle,
            defaultSummary = defaultSummary,
            defaultBodyMarkdown = defaultBodyMarkdown,
            defaultActionLabel = defaultActionLabel,
            i18n = i18n,
            locale = locale,
        )
}

/** 首页红点、启动弹窗与公告中心共同订阅的不可变聚合状态。 */
data class AnnouncementUiState(
    val loaded: Boolean = false,
    val items: List<AnnouncementDisplayItem> = emptyList(),
    val unreadCount: Int = 0,
    val activePopup: AnnouncementDisplayItem? = null,
    val otherUnreadCount: Int = 0,
    val syncStatus: AnnouncementSyncStatus = AnnouncementSyncStatus.IDLE,
    val lastError: AnnouncementSyncError? = null,
    val lastSyncEpochMs: Long? = null,
    val etag: String? = null,
)

/** 纯 Kotlin 公告校验、版本定向、时窗判断、排序与弹窗选择器（无 Android 依赖，便于单测）。 */
object AnnouncementRules {

    const val MAX_ACTION_URL_LENGTH = 512

    private val ID_REGEX = Regex("^[a-zA-Z0-9_-]{3,64}$")
    private val DIGITS_ONLY_REGEX = Regex("^[0-9]+$")
    private val CORE_PART_REGEX = Regex("^([0-9]+)\\.([0-9]+)(?:\\.([0-9]+))?(?:\\.([0-9]+))?$")

    private const val TRUSTED_GITHUB_REPO_PATH = "/huanxin886/PetitMeow"

    fun isValidAnnouncementId(id: String): Boolean = ID_REGEX.matches(id)

    /**
     * 校验操作外链：仅允许无内嵌账号信息、无反斜杠的标准 `https://` URL，长度 <= 512，
     * 且主机名必须为包含点号的合法域名（拒绝 `http://`、`javascript:`、`intent:`、反斜杠解析差异与无点内网主机）。
     */
    fun isValidHttpsUrl(rawUrl: String?): Boolean {
        val trimmed = rawUrl?.trim() ?: return false
        if (trimmed.isEmpty() || trimmed.length > MAX_ACTION_URL_LENGTH) return false
        if (trimmed.any { it.isWhitespace() || it.code < 0x20 || it == '\\' }) return false
        val parsed = trimmed.toHttpUrlOrNull() ?: return false
        if (!parsed.isHttps) return false
        if (parsed.username.isNotEmpty() || parsed.password.isNotEmpty()) return false
        val host = parsed.host
        if (host.isBlank() || !host.contains('.') || host.startsWith('.') || host.endsWith('.')) {
            return false
        }
        return true
    }

    /** 将通过严格校验的 HTTPS 链接规整为 OkHttp 规范串，消除跨解析器差异。 */
    fun canonicalizeHttpsUrl(rawUrl: String?): String? {
        if (!isValidHttpsUrl(rawUrl)) return null
        return rawUrl!!.trim().toHttpUrlOrNull()?.toString()?.takeIf { '\\' !in it }
    }

    /** 提取合法 HTTPS 链接的小写主机名，用于未受信外链确认弹窗向用户明示目标域。 */
    fun extractHttpsHost(rawUrl: String?): String? {
        if (!isValidHttpsUrl(rawUrl)) return null
        return rawUrl!!.trim().toHttpUrlOrNull()?.host?.lowercase(Locale.ROOT)
    }

    /**
     * 判定合法 HTTPS 链接是否属于免确认受信域名：
     * - `petitmeow.cn` 及子域
     * - `mirrorchyan.com` 及子域
     * - `github.com` 且路径严格位于 `/huanxin886/PetitMeow`（含精确匹配或下级路径）
     */
    fun isTrustedActionDomain(rawUrl: String?): Boolean {
        if (!isValidHttpsUrl(rawUrl)) return false
        val parsed = rawUrl!!.trim().toHttpUrlOrNull() ?: return false
        val host = parsed.host.lowercase(Locale.ROOT)
        if (host == "petitmeow.cn" || host.endsWith(".petitmeow.cn")) return true
        if (host == "mirrorchyan.com" || host.endsWith(".mirrorchyan.com")) return true
        if (host == "github.com") {
            val path = parsed.encodedPath
            return path == TRUSTED_GITHUB_REPO_PATH ||
                path.startsWith("$TRUSTED_GITHUB_REPO_PATH/")
        }
        return false
    }

    /**
     * 按 SemVer 2.0 语义比较两个版本号（兼容 `v` 前缀、`0.3.11`、`0.3.11-beta.6`、`0.3.11-beta.1.86` 及 `+build`）。
     * 返回负数表示 `current < bound`，0 表示相等，正数表示 `current > bound`，任一侧非法返回 null。
     */
    fun compareSemVer(current: String, bound: String): Int? {
        val left = parseSemVer(current) ?: return null
        val right = parseSemVer(bound) ?: return null
        return left.compareTo(right)
    }

    /** 判定当前客户端版本是否属于 beta 预发布通道（剔除 `+build` 后仍含 `-` 预发布段）。 */
    fun isBetaVersion(version: String): Boolean {
        val withoutBuild = version.trim().substringBefore('+')
        return '-' in withoutBuild
    }

    /** 解析 ISO-8601 时间戳为毫秒时间戳；兼容 `Z` 与显式时区偏移。 */
    fun parseIsoEpochMs(raw: String?): Long? {
        val trimmed = raw?.trim()?.takeIf(String::isNotEmpty) ?: return null
        return runCatching { Instant.parse(trimmed).toEpochMilli() }.getOrNull()
            ?: runCatching { OffsetDateTime.parse(trimmed).toInstant().toEpochMilli() }.getOrNull()
    }

    /** 客户端定向与生效时间窗校验：`[startsAt, expiresAt)`、通道、最小/最大版本全部满足才展示。 */
    fun matchesTargeting(
        item: AnnouncementIndexItem,
        currentVersion: String,
        nowEpochMs: Long,
    ): Boolean {
        if (!isValidAnnouncementId(item.id)) return false
        if (item.revision < 1 || item.contentVersion < 1) return false

        val channel = AnnouncementTargetChannel.fromWireOrNull(item.targetChannel) ?: return false
        val isBeta = isBetaVersion(currentVersion)
        when (channel) {
            AnnouncementTargetChannel.ALL -> Unit
            AnnouncementTargetChannel.STABLE -> if (isBeta) return false
            AnnouncementTargetChannel.BETA -> if (!isBeta) return false
        }

        val minVer = item.minVersion?.trim()?.takeIf(String::isNotEmpty)
        if (minVer != null) {
            val cmp = compareSemVer(currentVersion, minVer) ?: return false
            if (cmp < 0) return false
        }

        val maxVer = item.maxVersion?.trim()?.takeIf(String::isNotEmpty)
        if (maxVer != null) {
            val cmp = compareSemVer(currentVersion, maxVer) ?: return false
            if (cmp > 0) return false
        }

        val startsRaw = item.startsAt?.trim()?.takeIf(String::isNotEmpty)
        if (startsRaw != null) {
            val startsMs = parseIsoEpochMs(startsRaw) ?: return false
            if (nowEpochMs < startsMs) return false
        }

        val expiresRaw = item.expiresAt?.trim()?.takeIf(String::isNotEmpty)
        if (expiresRaw != null) {
            val expiresMs = parseIsoEpochMs(expiresRaw) ?: return false
            if (nowEpochMs >= expiresMs) return false
        }

        return true
    }

    /**
     * 将服务端最新索引元数据覆写到已缓存详情上，再应用排序、已读状态与单弹窗优先级仲裁。
     * 即使服务端只调整 `pinned` / `severity` / `expiresAt` 而未改动正文，本地也能即时生效。
     */
    fun buildDisplayItems(
        indexItems: List<AnnouncementIndexItem>,
        detailsById: Map<String, AnnouncementDetail>,
        readRevisions: Map<String, Int>,
        popupAckRevisions: Map<String, Int>,
        currentVersion: String,
        nowEpochMs: Long,
        locale: Locale,
    ): List<AnnouncementDisplayItem> {
        val displayItems = mutableListOf<AnnouncementDisplayItem>()
        for (idx in indexItems) {
            if (!matchesTargeting(idx, currentVersion, nowEpochMs)) continue
            val detail = detailsById[idx.id] ?: continue
            val merged = detail.copy(
                revision = idx.revision,
                contentVersion = idx.contentVersion,
                severity = idx.severity,
                pinned = idx.pinned,
                popupMode = idx.popupMode,
                publishedAt = idx.publishedAt.ifBlank { detail.publishedAt },
                updatedAt = idx.updatedAt ?: detail.updatedAt,
                startsAt = idx.startsAt,
                expiresAt = idx.expiresAt,
                minVersion = idx.minVersion,
                maxVersion = idx.maxVersion,
                targetChannel = idx.targetChannel,
            )
            val resolved = AnnouncementLocalization.resolve(
                defaultTitle = merged.title,
                defaultSummary = merged.summary.orEmpty(),
                defaultBodyMarkdown = merged.bodyMarkdown,
                defaultActionLabel = merged.actionLabel,
                i18n = merged.i18n,
                locale = locale,
            )
            val validUrl = canonicalizeHttpsUrl(merged.actionUrl)
            val trusted = validUrl != null && isTrustedActionDomain(validUrl)
            val readRev = readRevisions[merged.id] ?: 0
            val ackRev = popupAckRevisions[merged.id] ?: 0
            displayItems += AnnouncementDisplayItem(
                id = merged.id,
                revision = merged.revision,
                contentVersion = merged.contentVersion,
                severity = AnnouncementSeverity.fromWire(merged.severity),
                pinned = merged.pinned,
                popupMode = AnnouncementPopupMode.fromWire(merged.popupMode),
                publishedAt = merged.publishedAt,
                publishedAtEpochMs = parseIsoEpochMs(merged.publishedAt),
                updatedAt = merged.updatedAt,
                title = resolved.title,
                summary = resolved.summary,
                bodyMarkdown = resolved.bodyMarkdown,
                actionLabel = resolved.actionLabel,
                actionUrl = validUrl,
                actionUrlTrusted = trusted,
                isRead = readRev >= merged.revision,
                isPopupAcknowledged = ackRev >= merged.revision,
                defaultTitle = merged.title,
                defaultSummary = merged.summary.orEmpty(),
                defaultBodyMarkdown = merged.bodyMarkdown,
                defaultActionLabel = merged.actionLabel?.trim()?.takeIf(String::isNotEmpty),
                i18n = merged.i18n,
            )
        }
        return displayItems.sortedWith(DISPLAY_COMPARATOR)
    }

    /** 按 `pinned DESC`, `severity DESC`, `publishedAt DESC`, `id DESC` 确定最终展示与弹窗顺序。 */
    val DISPLAY_COMPARATOR: Comparator<AnnouncementDisplayItem> = Comparator { a, b ->
        if (a.pinned != b.pinned) return@Comparator if (a.pinned) -1 else 1
        val sevDiff = b.severity.priority.compareTo(a.severity.priority)
        if (sevDiff != 0) return@Comparator sevDiff
        val aTime = a.publishedAtEpochMs ?: Long.MIN_VALUE
        val bTime = b.publishedAtEpochMs ?: Long.MIN_VALUE
        val timeDiff = bTime.compareTo(aTime)
        if (timeDiff != 0) return@Comparator timeDiff
        b.id.compareTo(a.id)
    }

    /** 最多选出 1 条最高优先级待弹公告，并计算除该弹窗外的其余未读条数。 */
    fun selectPopup(sortedItems: List<AnnouncementDisplayItem>): Pair<AnnouncementDisplayItem?, Int> {
        val popup = sortedItems.firstOrNull {
            it.popupMode == AnnouncementPopupMode.ONCE && !it.isPopupAcknowledged
        }
        val otherUnread = if (popup == null) {
            sortedItems.count { !it.isRead }
        } else {
            sortedItems.count { !it.isRead && it.id != popup.id }
        }
        return popup to otherUnread
    }

    private data class ParsedSemVer(
        val major: BigInteger,
        val minor: BigInteger,
        val patch: BigInteger,
        val extraCore: BigInteger,
        val preRelease: List<String>,
    ) : Comparable<ParsedSemVer> {
        override fun compareTo(other: ParsedSemVer): Int {
            major.compareTo(other.major).takeIf { it != 0 }?.let { return it }
            minor.compareTo(other.minor).takeIf { it != 0 }?.let { return it }
            patch.compareTo(other.patch).takeIf { it != 0 }?.let { return it }
            extraCore.compareTo(other.extraCore).takeIf { it != 0 }?.let { return it }

            val leftPre = preRelease
            val rightPre = other.preRelease
            if (leftPre.isEmpty() && rightPre.isEmpty()) return 0
            if (leftPre.isEmpty()) return 1
            if (rightPre.isEmpty()) return -1

            val common = minOf(leftPre.size, rightPre.size)
            for (i in 0 until common) {
                val l = leftPre[i]
                val r = rightPre[i]
                if (l == r) continue
                val lNum = DIGITS_ONLY_REGEX.matches(l)
                val rNum = DIGITS_ONLY_REGEX.matches(r)
                val diff = when {
                    lNum && rNum -> BigInteger(l).compareTo(BigInteger(r))
                    lNum -> -1
                    rNum -> 1
                    else -> l.compareTo(r)
                }
                if (diff != 0) return diff
            }
            return leftPre.size.compareTo(rightPre.size)
        }
    }

    private fun parseSemVer(raw: String): ParsedSemVer? {
        val cleaned = raw.trim()
            .removePrefix("v")
            .removePrefix("V")
            .substringBefore('+')
        if (cleaned.isEmpty()) return null
        val dashIdx = cleaned.indexOf('-')
        val coreText = if (dashIdx >= 0) cleaned.substring(0, dashIdx) else cleaned
        val preText = if (dashIdx >= 0) cleaned.substring(dashIdx + 1) else ""
        if (dashIdx >= 0 && preText.isEmpty()) return null

        val match = CORE_PART_REGEX.matchEntire(coreText) ?: return null
        val major = match.groupValues[1].toBigIntegerOrNull() ?: return null
        val minor = match.groupValues[2].toBigIntegerOrNull() ?: return null
        val patch = match.groupValues[3].takeIf(String::isNotEmpty)?.toBigIntegerOrNull() ?: BigInteger.ZERO
        val extra = match.groupValues[4].takeIf(String::isNotEmpty)?.toBigIntegerOrNull() ?: BigInteger.ZERO

        val preIds = if (preText.isEmpty()) {
            emptyList()
        } else {
            val parts = preText.split('.')
            if (parts.any(String::isEmpty)) return null
            parts
        }
        return ParsedSemVer(major, minor, patch, extra, preIds)
    }
}

/** 公告三语解析器：繁体中文优先 `zh-TW`，非中文优先 `en`，缺失字段逐项回落默认主文案。 */
object AnnouncementLocalization {

    private val TRADITIONAL_REGIONS = setOf("TW", "HK", "MO")

    fun resolveLocaleKey(locale: Locale): String? {
        val language = locale.language.lowercase(Locale.ROOT)
        if (language == "zh") {
            val script = locale.script
            val country = locale.country.uppercase(Locale.ROOT)
            return if (script.equals("Hant", ignoreCase = true) || country in TRADITIONAL_REGIONS) {
                "zh-TW"
            } else {
                null
            }
        }
        return "en"
    }

    fun resolve(
        defaultTitle: String,
        defaultSummary: String,
        defaultBodyMarkdown: String,
        defaultActionLabel: String?,
        i18n: Map<String, AnnouncementLocaleOverride>,
        locale: Locale,
    ): LocalizedAnnouncementText {
        val key = resolveLocaleKey(locale)
        val override = key?.let { targetKey ->
            i18n[targetKey] ?: i18n.entries.firstOrNull { it.key.equals(targetKey, ignoreCase = true) }?.value
        }
        val title = override?.title?.trim()?.takeIf(String::isNotEmpty) ?: defaultTitle.trim()
        val summary = override?.summary?.trim()?.takeIf(String::isNotEmpty) ?: defaultSummary.trim()
        val bodyMarkdown = override?.bodyMarkdown?.takeIf(String::isNotBlank) ?: defaultBodyMarkdown
        val actionLabel = override?.actionLabel?.trim()?.takeIf(String::isNotEmpty)
            ?: defaultActionLabel?.trim()?.takeIf(String::isNotEmpty)
        return LocalizedAnnouncementText(
            title = title,
            summary = summary,
            bodyMarkdown = bodyMarkdown,
            actionLabel = actionLabel,
        )
    }
}
