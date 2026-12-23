package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.util.Locale
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * 物种图鉴元数据格式化器（纯 Kotlin，零 Android 依赖与零源码中文字面量）。
 * 将目录中的原始区域/栖息地/时间/天气/季节代码转为易读标签，并处理星级与多语副标题。
 */
internal object SpeciesMetadataFormatter {
    fun formatWhere(raw: String): String {
        val norm = raw.trim().lowercase(Locale.ROOT)
        if (norm.isEmpty()) return "-"
        return when (norm) {
            "home" -> "Home"
            "hexia" -> "Hexia"
            "tafa" -> "Taffeh"
            "starsea" -> "Starsea"
            "starsea-hexia" -> "Starsea (Hexia)"
            "starsea-tafa" -> "Starsea (Taffeh)"
            "starsea-snow" -> "Starsea (Snow)"
            else -> titleizeCode(norm)
        }
    }

    fun formatHabitat(raw: String): String {
        val norm = raw.trim().lowercase(Locale.ROOT)
        if (norm.isEmpty()) return "-"
        return when (norm) {
            "sea" -> "Sea"
            "river" -> "River"
            "highlake" -> "Highland Lake"
            "lowlake" -> "Lowland Lake"
            "waterfall" -> "Waterfall"
            "intertidal" -> "Intertidal"
            "air" -> "Air"
            "bushland" -> "Bushland"
            "cliff" -> "Cliff"
            "crop" -> "Crop"
            "flowers" -> "Flowers"
            "meadow" -> "Meadow"
            "ore" -> "Ore"
            "trees" -> "Trees"
            else -> titleizeCode(norm)
        }
    }

    fun formatTime(raw: String): String {
        val norm = raw.trim().lowercase(Locale.ROOT)
        return when (norm) {
            "", "all" -> "All Day"
            "day" -> "Day"
            "night" -> "Night"
            else -> titleizeCode(norm)
        }
    }

    fun formatWeather(raw: String): String {
        val norm = raw.trim().lowercase(Locale.ROOT)
        return when (norm) {
            "", "all" -> "Any Weather"
            "rain" -> "Rain"
            "snow" -> "Snow"
            else -> titleizeCode(norm)
        }
    }

    fun formatSeason(raw: String): String {
        val norm = raw.trim().lowercase(Locale.ROOT)
        return when (norm) {
            "spring" -> "Spring"
            "summer" -> "Summer"
            "autumn", "fall" -> "Autumn"
            "winter" -> "Winter"
            else -> titleizeCode(norm)
        }
    }

    fun formatSeasons(seasons: List<String>): String =
        seasons.mapNotNull { it.trim().takeIf(String::isNotEmpty)?.let(::formatSeason) }
            .joinToString(", ")

    fun formatRankStars(rank: Int): String =
        if (rank > 0) "★".repeat(rank.coerceIn(1, 5)) else ""

    fun formatSubtitle(displayName: String, nameTw: String, nameEn: String): String {
        val parts = LinkedHashSet<String>(2)
        val trimmedDisplay = displayName.trim()
        val tw = nameTw.trim()
        val en = nameEn.trim()
        if (tw.isNotEmpty() && tw != trimmedDisplay) {
            parts.add(tw)
        }
        if (en.isNotEmpty() && !en.equals(trimmedDisplay, ignoreCase = true)) {
            parts.add(en)
        }
        return parts.joinToString(" · ")
    }

    private fun titleizeCode(code: String): String =
        code.split('-', '_', ' ')
            .filter { it.isNotEmpty() }
            .joinToString(" ") { part ->
                part.replaceFirstChar { ch ->
                    if (ch.isLowerCase()) ch.titlecase(Locale.ROOT) else ch.toString()
                }
            }
            .ifEmpty { "-" }
}

/** 优先复用已预热的 [AlbumProgressBus] 或 [HarvestCatalog] 内存快照，未预热时在 IO 线程异步加载，避免首帧主线程磁盘读取。 */
@Composable
internal fun rememberHarvestCatalog(): HarvestCatalog {
    val preloaded = AlbumProgressBus.catalog().takeIf { it.species.isNotEmpty() }
        ?: HarvestCatalog.cachedOrNull()?.takeIf { it.species.isNotEmpty() }
    if (preloaded != null) return preloaded

    val context = LocalContext.current
    val appContext = remember(context) { context.applicationContext ?: context }
    val loaded by produceState(
        initialValue = HarvestCatalog.EMPTY,
        key1 = appContext,
    ) {
        val ready = AlbumProgressBus.catalog().takeIf { it.species.isNotEmpty() }
            ?: HarvestCatalog.cachedOrNull()?.takeIf { it.species.isNotEmpty() }
        value = ready ?: withContext(Dispatchers.IO) {
            HarvestCatalog.fromAssets(appContext)
        }
    }
    return loaded
}

/** 物种品质完整文案资源（用于详情弹窗徽章）。 */
@Composable
internal fun rarityLabelText(rarity: FishRarity): String = stringResource(
    when (rarity) {
        FishRarity.GOLD -> R.string.fishing_stats_species_tab_gold
        FishRarity.PURPLE -> R.string.fishing_stats_species_tab_purple
        FishRarity.NORMAL -> R.string.fishing_stats_species_tab_normal
        FishRarity.UNKNOWN -> R.string.stats_chart_price_unknown_rarity
    },
)

/**
 * 统一的物种弹窗头部：展示带品质淡底与微边框的 [HandbookItemIcon]、名称、品质徽章、星级与多语副标。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun SpeciesDialogHeader(
    itemName: String,
    titleText: String,
    rarity: FishRarity,
    rank: Int,
    nameTw: String,
    nameEn: String,
    iconSize: Dp,
    locked: Boolean = false,
) {
    val scheme = MaterialTheme.colorScheme
    val tone = rarityTone(rarity)
    val stars = remember(rank) { SpeciesMetadataFormatter.formatRankStars(rank) }
    val subtitle = remember(itemName, nameTw, nameEn) {
        SpeciesMetadataFormatter.formatSubtitle(
            displayName = itemName,
            nameTw = nameTw,
            nameEn = nameEn,
        )
    }
    val boxSize = iconSize + 6.dp
    val iconShape = RoundedCornerShape(10.dp)

    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        Box(
            modifier = Modifier
                .size(boxSize)
                .clip(iconShape)
                .background(
                    if (locked) {
                        scheme.surfaceVariant.copy(alpha = 0.45f)
                    } else {
                        tone.container.copy(alpha = 0.48f)
                    },
                )
                .border(
                    width = MaaDesignTokens.Separator.thickness,
                    color = if (locked) {
                        scheme.outlineVariant
                    } else {
                        tone.content.copy(alpha = 0.45f)
                    },
                    shape = iconShape,
                ),
            contentAlignment = Alignment.Center,
        ) {
            HandbookItemIcon(
                itemName = itemName,
                size = iconSize,
                locked = locked,
                contentDescription = itemName,
                fallback = {
                    RarityMiniPill(rarity = rarity, tone = tone)
                },
            )
        }

        Column(
            modifier = Modifier.weight(1f),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Text(
                text = titleText,
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
                color = scheme.onSurface,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                MaaToneBadge(text = rarityLabelText(rarity), tone = tone)
                if (stars.isNotEmpty()) {
                    Text(
                        text = stars,
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.Bold,
                        color = MaaTheme.palette.warning.content,
                        modifier = Modifier.align(Alignment.CenterVertically),
                    )
                }
            }
            if (subtitle.isNotEmpty()) {
                Text(
                    text = subtitle,
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

/**
 * 物种图鉴通用详情区块：依次展示体长、特别提示、本地化描述与出没条件/来源。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun SpeciesCatalogDetailSection(
    spec: HarvestSpeciesSpec,
    showConditionDivider: Boolean = true,
) {
    val scheme = MaterialTheme.colorScheme
    val alertTone = MaaTone(
        content = scheme.error,
        container = scheme.errorContainer,
    )
    val languageTag = remember { Locale.getDefault().toLanguageTag() }
    val description = remember(spec.id, languageTag) {
        spec.localizedDescription(languageTag).trim()
    }
    val sizeMinCm = spec.sizeMinCm
    val sizeMaxCm = spec.sizeMaxCm
    val hasSize = sizeMinCm != null && sizeMaxCm != null
    val hasHighlights = spec.highlights.isNotEmpty()
    val hasDescription = description.isNotEmpty()

    if (sizeMinCm != null && sizeMaxCm != null) {
        SpeciesMetricRow(
            label = stringResource(R.string.fish_detail_size_label),
            value = stringResource(
                R.string.fish_detail_size_fmt,
                sizeMinCm,
                sizeMaxCm,
            ),
        )
    }

    if (hasHighlights) {
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Text(
                text = stringResource(R.string.fish_detail_highlights_label),
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                spec.highlights.forEach { tag ->
                    if (tag.isNotBlank()) {
                        MaaToneBadge(text = tag, tone = alertTone)
                    }
                }
            }
        }
    }

    if (hasDescription) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .clip(RoundedCornerShape(8.dp))
                .background(scheme.surfaceVariant.copy(alpha = 0.45f))
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Text(
                text = stringResource(R.string.fish_detail_description_label),
                style = MaterialTheme.typography.labelSmall,
                fontWeight = FontWeight.SemiBold,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = description,
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurface,
            )
        }
    }

    val hasAnyTopSection = hasSize || hasHighlights || hasDescription
    if (showConditionDivider && hasAnyTopSection) {
        HorizontalDivider()
    }

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        Text(
            text = stringResource(
                R.string.album_detail_where_fmt,
                SpeciesMetadataFormatter.formatWhere(spec.where),
                SpeciesMetadataFormatter.formatHabitat(spec.habitat),
            ),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurface,
        )
        Text(
            text = stringResource(
                R.string.album_detail_time_weather_fmt,
                SpeciesMetadataFormatter.formatTime(spec.time),
                SpeciesMetadataFormatter.formatWeather(spec.weather),
            ),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurface,
        )
        val seasonsText = remember(spec.seasons) {
            SpeciesMetadataFormatter.formatSeasons(spec.seasons)
        }
        if (seasonsText.isNotEmpty()) {
            Text(
                text = stringResource(R.string.album_detail_seasons_fmt, seasonsText),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurface,
            )
        }
        if (spec.sources.isNotEmpty()) {
            Text(
                text = stringResource(
                    R.string.album_detail_sources_fmt,
                    spec.sources.joinToString(" / "),
                ),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
internal fun SpeciesMetricRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            text = value,
            style = MaterialTheme.typography.bodyMedium,
            fontFamily = FontFamily.Monospace,
            fontWeight = FontWeight.Medium,
            color = MaterialTheme.colorScheme.onSurface,
        )
    }
}
