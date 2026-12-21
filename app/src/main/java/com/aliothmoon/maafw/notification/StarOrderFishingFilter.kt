package com.aliothmoon.maafw.notification

import androidx.compose.runtime.Immutable
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/**
 * #1268 星订单单段免打扰时间窗（左闭右开 `[fromHour, untilHour)`，支持跨午夜如 `23..8`）。
 */
@Immutable
data class StarOrderQuietPeriod(
    val fromHour: Int,
    val untilHour: Int,
) {
    init {
        require(fromHour in 0..23) { "fromHour must be in 0..23, got $fromHour" }
        require(untilHour in 0..23) { "untilHour must be in 0..23, got $untilHour" }
    }

    fun contains(hour: Int): Boolean {
        if (hour !in 0..23) return false
        return if (fromHour <= untilHour) {
            hour in fromHour until untilHour
        } else {
            hour >= fromHour || hour < untilHour
        }
    }

    fun encode(): String = "$fromHour-$untilHour"

    companion object {
        fun parse(token: String): StarOrderQuietPeriod? {
            val parts = token.trim().split("-")
            if (parts.size != 2) return null
            val from = parts[0].trim().toIntOrNull() ?: return null
            val until = parts[1].trim().toIntOrNull() ?: return null
            if (from !in 0..23 || until !in 0..23) return null
            return StarOrderQuietPeriod(from, until)
        }
    }
}

/**
 * #1268 星订单钓鱼巡逻自动查单、最低基础报酬与多段免打扰配置。
 */
@Immutable
data class StarOrderFishingOptions(
    val fishingAutoCheckEnabled: Boolean = false,
    val minBaseReward: Int = DEFAULT_MIN_BASE_REWARD,
    val quietEnabled: Boolean = false,
    val primaryQuiet: StarOrderQuietPeriod = DEFAULT_PRIMARY_QUIET,
    val extraQuietPeriods: List<StarOrderQuietPeriod> = emptyList(),
) {
    val allQuietPeriods: List<StarOrderQuietPeriod>
        get() = (listOf(primaryQuiet) + extraQuietPeriods).take(MAX_QUIET_PERIODS)

    fun isSilentAtHour(hour: Int): Boolean {
        if (!quietEnabled) return false
        return allQuietPeriods.any { it.contains(hour) }
    }

    fun isSilentAtEpochMs(epochMs: Long, zoneId: ZoneId = ZoneId.systemDefault()): Boolean {
        if (!quietEnabled) return false
        val localHour = Instant.ofEpochMilli(epochMs).atZone(zoneId).hour
        return isSilentAtHour(localHour)
    }

    fun encodeQuietPeriods(): String =
        allQuietPeriods.joinToString(",") { it.encode() }

    companion object {
        const val DEFAULT_MIN_BASE_REWARD: Int = 600
        const val MAX_BASE_REWARD: Int = 1000
        /** #1268 最多支持 4 段免打扰时段（1 主段 + 最多 3 附加段）。 */
        const val MAX_QUIET_PERIODS: Int = 4
        val VALID_BASE_REWARDS: List<Int> = listOf(150, 200, 300, 400, 450, 600, 750, 800, 1000)
        val DEFAULT_PRIMARY_QUIET: StarOrderQuietPeriod = StarOrderQuietPeriod(23, 8)

        fun normalizeMinBaseReward(raw: Int?): Int =
            if (raw != null && raw in VALID_BASE_REWARDS) raw else DEFAULT_MIN_BASE_REWARD

        fun parseQuietPeriods(raw: String): List<StarOrderQuietPeriod> {
            val parsed = raw.split(",")
                .mapNotNull { StarOrderQuietPeriod.parse(it) }
                .take(MAX_QUIET_PERIODS)
            return if (parsed.isEmpty()) listOf(DEFAULT_PRIMARY_QUIET) else parsed
        }

        fun fromSettings(settings: NotificationSettings): StarOrderFishingOptions {
            val periods = parseQuietPeriods(settings.starOrderQuietPeriods)
            return StarOrderFishingOptions(
                fishingAutoCheckEnabled = settings.starOrderFishingAutoCheckEnabled.toPrefBoolean(default = false),
                minBaseReward = normalizeMinBaseReward(settings.starOrderMinBaseReward.trim().toIntOrNull()),
                quietEnabled = settings.starOrderQuietEnabled.toPrefBoolean(default = false),
                primaryQuiet = periods.first(),
                extraQuietPeriods = periods.drop(1).take(MAX_QUIET_PERIODS - 1),
            )
        }
    }
}

/** #1268 单条星订单扫描条目。 */
@Immutable
data class StarOrderEntry(
    val baseReward: Int,
    val senderName: String,
    val dishName: String,
    val hasAcceptButton: Boolean = true,
    val bonusFee: Int? = null,
    val minutes: Int? = null,
    val stock: Int? = null,
)

/** #1268 巡逻空档查单原始报告。 */
@Immutable
data class StarOrderInspectionReport(
    val hourEpoch: Long,
    val patrolId: String,
    val status: String,
    val remainingQuota: Int?,
    val orders: List<StarOrderEntry> = emptyList(),
)

/** #1268 过滤与排序后的推送报价快照。 */
@Immutable
data class StarOrderQuote(
    val hourEpoch: Long,
    val remainingQuota: Int,
    val orders: List<StarOrderEntry>,
    val partial: Boolean,
)

sealed interface StarOrderFilterOutcome {
    data object Basic : StarOrderFilterOutcome
    data object Quiet : StarOrderFilterOutcome
    data class Matched(val quote: StarOrderQuote) : StarOrderFilterOutcome
}

/**
 * #1268 星订单过滤与文本格式化引擎：
 * - 仅统计带「接单」按钮且基础报酬在 `[minBaseReward, 1000]` 范围内的订单（不含额外加成费）；
 * - 按基础报酬从高到低排序；无符合条件订单或当日接单次数用完时静默（返回 `Quiet`）；
 * - 未知料理（`接单后揭晓`）保留下单方，无法确认库存时显示 `❓`。
 */
object StarOrderFilterEngine {
    const val HIDDEN_DISH_MARKER = "接单后揭晓"
    const val UNKNOWN_PLANET_MARKER = "来自未知星球"
    private val HIDDEN_DISH_MARKERS = setOf(HIDDEN_DISH_MARKER, "接單後揭曉")
    private val UNKNOWN_PLANET_MARKERS = setOf(UNKNOWN_PLANET_MARKER, "來自未知星球")

    fun isHiddenDish(raw: String): Boolean = raw.trim() in HIDDEN_DISH_MARKERS

    fun isUnknownPlanet(raw: String): Boolean = raw.trim() in UNKNOWN_PLANET_MARKERS

    private fun sanitizeField(raw: String): String =
        raw.filter { it.isLetterOrDigit() || it == '·' }.take(24)

    fun filterReport(
        report: StarOrderInspectionReport,
        expectedPatrolId: String,
        expectedHourEpoch: Long,
        minBaseReward: Int,
    ): StarOrderFilterOutcome {
        if (report.patrolId != expectedPatrolId || report.hourEpoch != expectedHourEpoch) {
            return StarOrderFilterOutcome.Quiet
        }
        if (report.status == "none" && report.remainingQuota == 0) {
            return StarOrderFilterOutcome.Quiet
        }
        val remaining = report.remainingQuota ?: return StarOrderFilterOutcome.Quiet
        if (remaining !in 1..3) {
            return StarOrderFilterOutcome.Quiet
        }
        if (report.status != "ok" && report.status != "partial") {
            return StarOrderFilterOutcome.Quiet
        }
        val threshold = StarOrderFishingOptions.normalizeMinBaseReward(minBaseReward)
        val matched = report.orders
            .asSequence()
            .filter { it.hasAcceptButton && it.baseReward in threshold..StarOrderFishingOptions.MAX_BASE_REWARD }
            .sortedByDescending { it.baseReward }
            .map { order ->
                order.copy(
                    senderName = sanitizeField(order.senderName),
                    dishName = sanitizeField(order.dishName),
                )
            }
            .toList()
        if (matched.isEmpty()) {
            return StarOrderFilterOutcome.Quiet
        }
        return StarOrderFilterOutcome.Matched(
            StarOrderQuote(
                hourEpoch = expectedHourEpoch,
                remainingQuota = remaining,
                orders = matched,
                partial = report.status == "partial",
            ),
        )
    }

    fun formatQuoteText(
        quote: StarOrderQuote,
        displayNameMapper: (String) -> String = { it },
    ): String {
        val lines = quote.orders
            .sortedByDescending { it.baseReward }
            .mapIndexed { idx, order ->
                val mappedSender = displayNameMapper(order.senderName).ifBlank { order.senderName }
                val sender = when {
                    isUnknownPlanet(order.senderName) -> "未知星球"
                    mappedSender.isBlank() -> "未知"
                    else -> mappedSender
                }
                val hidden = isHiddenDish(order.dishName)
                val mappedDish = displayNameMapper(order.dishName).ifBlank { order.dishName }
                val dish = when {
                    hidden -> "未知料理"
                    mappedDish.isBlank() -> "未知"
                    else -> mappedDish
                }
                val stockBadge = when {
                    hidden || order.dishName.isBlank() || order.stock == null -> "❓"
                    order.stock > 0 -> "✅"
                    else -> "❌"
                }
                val num = if (idx < 20) String(Character.toChars(0x2460 + idx)) else "${idx + 1}."
                val rewardParts = buildList {
                    add("🪙 基础 ${order.baseReward}")
                    if (order.bonusFee != null) add("加急 +${order.bonusFee}")
                }
                val detailParts = buildList {
                    if (order.minutes != null) add("⏱ ${order.minutes} 分钟")
                    add("库存 $stockBadge")
                }
                listOf(
                    "$num $sender · $dish",
                    rewardParts.joinToString("　"),
                    detailParts.joinToString("　"),
                ).joinToString("\n")
            }
        val sections = buildList {
            add("可接剩余 ${quote.remainingQuota} 次 · 符合条件 ${lines.size} 单")
            addAll(lines)
            if (quote.partial) {
                add("（仅扫描部分列表，可能仍有更多订单）")
            }
        }
        return sections.joinToString("\n\n")
    }
}

/**
 * #1268 按游戏日（06:00 切日）与账号 UID 隔离的星订单每日接单额度追踪器：
 * - 确认当日接单次数用完（`remaining == 0`）后暂停至下一游戏日；
 * - 未知账号绝不共享或污染其他账号状态。
 */
class StarOrderDailyQuotaTracker(
    private val zoneId: ZoneId = ZoneId.of("Asia/Shanghai"),
) {
    private val exhaustedByDayAndAccount = LinkedHashMap<String, MutableSet<String>>()

    fun gameDayKey(epochMs: Long): String {
        val local = Instant.ofEpochMilli(epochMs).atZone(zoneId).minusHours(GAME_DAY_ROLLOVER_HOUR)
        return DAY_FMT.format(local.toLocalDate())
    }

    fun isKnownAccount(accountKey: String?): Boolean = normalizeKnownAccount(accountKey) != null

    /**
     * #1268 忽略空串与 `"default"` 占位账号，依次从主/备账号标识中解析有效账号。
     */
    fun resolveActiveAccount(primary: String?, fallback: String? = null): String? {
        val candidates = listOf(primary, fallback)
        for (raw in candidates) {
            val trimmed = raw?.trim().orEmpty()
            if (trimmed.isNotEmpty() && !trimmed.equals(PLACEHOLDER_ACCOUNT_ID, ignoreCase = true)) {
                return trimmed
            }
        }
        return null
    }

    fun isExhausted(accountKey: String?, epochMs: Long): Boolean {
        val normalized = normalizeKnownAccount(accountKey) ?: return false
        val day = gameDayKey(epochMs)
        synchronized(this) {
            return exhaustedByDayAndAccount[day]?.contains(normalized) == true
        }
    }

    fun markExhausted(accountKey: String?, epochMs: Long) {
        val normalized = normalizeKnownAccount(accountKey) ?: return
        val day = gameDayKey(epochMs)
        synchronized(this) {
            // 仅保留当日记录，切日自动清理过期状态
            exhaustedByDayAndAccount.keys.retainAll(setOf(day))
            exhaustedByDayAndAccount.getOrPut(day) { LinkedHashSet() }.add(normalized)
        }
    }

    private fun normalizeKnownAccount(accountKey: String?): String? {
        val trimmed = accountKey?.trim() ?: return null
        if (trimmed.isEmpty() || trimmed.equals(PLACEHOLDER_ACCOUNT_ID, ignoreCase = true)) {
            return null
        }
        return trimmed.takeIf { ACCOUNT_REGEX.matches(it) }
    }

    companion object {
        private const val GAME_DAY_ROLLOVER_HOUR: Long = 6L
        private const val PLACEHOLDER_ACCOUNT_ID: String = "default"
        private val DAY_FMT: DateTimeFormatter = DateTimeFormatter.ISO_LOCAL_DATE
        private val ACCOUNT_REGEX = Regex("^CN:[0-9]{6,32}$")
    }
}
