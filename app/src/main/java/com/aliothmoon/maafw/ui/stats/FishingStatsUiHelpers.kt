package com.aliothmoon.maafw.ui.stats

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.FishingMode
import com.aliothmoon.maafw.stats.StarWeights
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.theme.isPureBlackSurface
import java.time.Instant
import java.time.LocalDate
import java.time.YearMonth
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

internal enum class StatsSectionTab(@param:StringRes val labelRes: Int) {
    FISHING(R.string.harvest_tab_fishing),
    SHORE(R.string.harvest_tab_shore),
    INSECT(R.string.harvest_tab_insect),
    PICKUP(R.string.pickup_tab_title),
    DAILY_TODO(R.string.daily_todo_tab_title),
    NEIGHBOR_REPORT(R.string.neighbor_rpt_tab_title),
    ALBUM(R.string.album_tab_title),
}

internal enum class StatsRange(@param:StringRes val labelRes: Int) {
    ALL(R.string.fishing_stats_range_all),
    MONTH(R.string.fishing_stats_range_month),
    TODAY(R.string.fishing_stats_range_today),
    DAY(R.string.fishing_stats_range_day),
    SESSION(R.string.fishing_stats_range_session),
}

internal enum class TrendMetric(@param:StringRes val labelRes: Int) {
    CATCHES(R.string.fishing_stats_trend_catches),
    RARE(R.string.fishing_stats_trend_rare),
    RATE(R.string.fishing_stats_trend_rate),
    DURATION(R.string.fishing_stats_trend_duration),
}

internal enum class SpeciesFilterTab(@param:StringRes val labelRes: Int) {
    ALL(R.string.fishing_stats_species_tab_all),
    GOLD(R.string.fishing_stats_species_tab_gold),
    PURPLE(R.string.fishing_stats_species_tab_purple),
    NORMAL(R.string.fishing_stats_species_tab_normal),
    RADIANT(R.string.fishing_stats_species_tab_radiant),
}

internal enum class StarWeightPreset(
    @param:StringRes val labelRes: Int,
    val weights: StarWeights,
) {
    DEFAULT(R.string.fishing_stats_profit_weight_default, StarWeights.DEFAULT),
    EQUAL(R.string.fishing_stats_profit_weight_equal, StarWeights.EQUAL),
    CONSERVATIVE(R.string.fishing_stats_profit_weight_conservative, StarWeights.CONSERVATIVE),
    HIGH_STAR(R.string.fishing_stats_profit_weight_high, StarWeights.HIGH_STAR),
}

internal const val STABLE_SAMPLE_SECS = 180L
internal const val INITIAL_SPECIES_LIMIT = 15
internal const val INITIAL_SESSIONS_LIMIT = 12

internal val TIME_ONLY_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm")
internal val DATE_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")


@Composable
internal fun RarityMiniPill(rarity: FishRarity, tone: MaaTone) {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(4.dp))
            .background(tone.container)
            .padding(horizontal = 5.dp, vertical = 1.dp),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            text = stringResource(rarityShortRes(rarity)),
            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
            fontWeight = FontWeight.Bold,
            color = tone.content,
            maxLines = 1,
        )
    }
}

@Composable
internal fun MiniCountPill(
    label: String,
    count: Int,
    tone: MaaTone,
) {
    Row(
        modifier = Modifier
            .clip(RoundedCornerShape(5.dp))
            .background(tone.container)
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(2.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
            fontWeight = FontWeight.Bold,
            color = tone.content,
        )
        Text(
            text = count.toString(),
            style = MaterialTheme.typography.labelSmall.copy(
                fontSize = 10.sp,
                fontFeatureSettings = "tnum",
            ),
            fontWeight = FontWeight.SemiBold,
            color = tone.content,
        )
    }
}

@Composable
internal fun isDarkSurface(): Boolean =
    // 使用 onBackground 亮度判断明暗，兼容壁纸玻璃态下 background == Color.Transparent 的场景
    MaterialTheme.colorScheme.onBackground.luminance() > 0.5f

@Composable
internal fun innerTileContainerColor(): Color {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    return when {
        scheme.isPureBlackSurface() -> scheme.surfaceContainer
        style.isArcFlatLedger -> scheme.surfaceContainer
        style.useTonalElevationOnly -> scheme.surfaceContainerLow
        else -> scheme.surfaceVariant.copy(alpha = if (isDarkSurface()) 0.45f else 0.65f)
    }
}

@Composable
internal fun innerTileBorder(): BorderStroke? {
    val scheme = MaterialTheme.colorScheme
    val style = MaaTheme.style
    val isPureBlack = scheme.isPureBlackSurface()
    val isGlass = scheme.background == Color.Transparent
    return when {
        isPureBlack -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.6f))
        isGlass -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.45f))
        style.useTonalElevationOnly -> null
        else -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant)
    }
}

@Composable
internal fun rarityTone(rarity: FishRarity): MaaTone {
    val palette = MaaTheme.palette
    return when (rarity) {
        FishRarity.GOLD -> palette.warning
        FishRarity.PURPLE -> palette.violet
        FishRarity.NORMAL -> palette.info
        FishRarity.UNKNOWN -> palette.neutral
    }
}

@Composable
internal fun radiantTone(): MaaTone = if (isDarkSurface()) {
    MaaTone(content = Color(0xFFF472B6), container = Color(0xFF4C1D3A))
} else {
    MaaTone(content = Color(0xFFDB2777), container = Color(0xFFFCE7F3))
}

@StringRes
internal fun rarityShortRes(rarity: FishRarity): Int = when (rarity) {
    FishRarity.GOLD -> R.string.fishing_stats_rarity_gold_short
    FishRarity.PURPLE -> R.string.fishing_stats_rarity_purple_short
    FishRarity.NORMAL -> R.string.fishing_stats_rarity_normal_short
    FishRarity.UNKNOWN -> R.string.fishing_stats_rarity_unknown_short
}

@StringRes
internal fun modeLabelRes(mode: FishingMode): Int = when (mode) {
    FishingMode.COASTAL -> R.string.fishing_stats_mode_coastal
    FishingMode.RIVER -> R.string.fishing_stats_mode_river
    FishingMode.BAZAAR_BRIDGE -> R.string.fishing_stats_mode_bazaar_bridge
    FishingMode.POND -> R.string.fishing_stats_mode_pond
    FishingMode.SIX_POND -> R.string.fishing_stats_mode_six_pond
    FishingMode.SPOT -> R.string.fishing_stats_mode_spot
    FishingMode.ASSIST -> R.string.fishing_stats_mode_assist
}

@Composable
internal fun formatDuration(durationSecs: Long): String {
    val safe = durationSecs.coerceAtLeast(0L)
    val hours = safe / 3600L
    val mins = (safe % 3600L) / 60L
    val secs = safe % 60L
    return when {
        hours > 0L -> stringResource(R.string.fishing_stats_duration_hm, hours.toInt(), mins.toInt())
        mins > 0L -> stringResource(R.string.fishing_stats_duration_m, mins.toInt())
        else -> stringResource(R.string.fishing_stats_duration_s, secs.toInt())
    }
}

internal fun formatRate2(value: Double): String = String.format(Locale.US, "%.2f", value)

internal fun formatRate1(value: Double): String = String.format(Locale.US, "%.1f", value)

internal fun formatSessionTime(
    startedAtMs: Long,
    endedAtMs: Long? = null,
    rolloverSplit: Boolean = false,
    singleDay: Boolean,
): String {
    if (startedAtMs <= 0L) return "--:--"
    val zone = ZoneId.systemDefault()
    val startZdt = Instant.ofEpochMilli(startedAtMs).atZone(zone)
    val startText = (if (singleDay) TIME_ONLY_FMT else DATE_TIME_FMT).format(startZdt)
    if (rolloverSplit && endedAtMs != null && endedAtMs > startedAtMs) {
        val endText = TIME_ONLY_FMT.format(Instant.ofEpochMilli(endedAtMs).atZone(zone))
        return "$startText-$endText"
    }
    return startText
}

internal fun parseYearMonthSafe(raw: String): YearMonth =
    runCatching { YearMonth.parse(raw) }.getOrElse {
        val today = LocalDate.now()
        YearMonth.of(today.year, today.month)
    }
