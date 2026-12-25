package com.aliothmoon.maafw.notification

import androidx.compose.runtime.Immutable
import io.github.huanxin886.petitmeow.core.notification.QuietPeriod
import java.time.Instant
import java.time.ZoneId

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

    /** 升级转换为全局通用的 [QuietPeriod]，保持跨午夜时间窗语义完全一致。 */
    fun toCoreQuietPeriod(): QuietPeriod = QuietPeriod(fromHour, untilHour)

    companion object {
        fun fromCoreQuietPeriod(period: QuietPeriod): StarOrderQuietPeriod =
            StarOrderQuietPeriod(period.fromHour, period.untilHour)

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
