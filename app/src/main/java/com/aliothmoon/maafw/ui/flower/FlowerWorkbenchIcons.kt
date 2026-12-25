package com.aliothmoon.maafw.ui.flower

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.FilterChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerColorSwatch
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.flower.FlowerRecipe
import com.aliothmoon.maafw.ui.handbook.HandbookFlowerIcon
import java.util.Locale

/** 花卉品质分级，与 `flower_details.json` 的 `quality` 字段一一对应。 */
internal enum class FlowerQualityTier(val rawKey: String) {
    COMMON("common"),
    BLUE("blue"),
    PURPLE("purple"),
    GOLD("gold");

    companion object {
        fun fromRaw(raw: String?): FlowerQualityTier? {
            val normalized = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            return entries.firstOrNull { it.rawKey == normalized }
        }

        fun fromGeneration(generation: Int): FlowerQualityTier = when {
            generation <= 0 -> COMMON
            generation == 1 -> BLUE
            generation == 2 -> PURPLE
            else -> GOLD
        }
    }
}

private val QualityBlueBorder = Color(0xFF4A90E2)
private val QualityPurpleBorder = Color(0xFF9B66D9)
private val QualityGoldBorder = Color(0xFFE5A93B)

private const val DIMMED_ICON_ALPHA: Float = 0.56f
private const val LOCKED_FALLBACK_ALPHA: Float = 0.48f

/**
 * 解析花卉品质：优先使用显式 [qualityHint]，其次查询 [details]，
 * 若详情尚未加载则按该花色的杂交代数安全回退，避免首帧闪烁。
 */
internal fun resolveFlowerQualityTier(
    familyId: FlowerFamilyId,
    colorId: FlowerColorId,
    details: Map<String, FlowerDetailEntry> = emptyMap(),
    qualityHint: String? = null,
): FlowerQualityTier {
    FlowerQualityTier.fromRaw(qualityHint)?.let { return it }
    FlowerQualityTier.fromRaw(FlowerCatalog.lookupDetail(details, familyId, colorId)?.quality)?.let { return it }
    val generation = FlowerCatalog.getFamilyColorTiers(familyId)
        .firstOrNull { it.first == colorId }
        ?.second ?: 0
    return FlowerQualityTier.fromGeneration(generation)
}

/** 获取花系代表花色（取第 0 代首个基础花色，与上游 `FlowerWorkbenchModal` 保持一致）。 */
internal fun resolveFamilyRepresentativeColor(familyId: FlowerFamilyId): FlowerColorId =
    FlowerCatalog.getFamilyColorTiers(familyId).firstOrNull()?.first ?: FlowerColorId.WHITE

/** 构造花色背景笔刷；含 [FlowerColorSwatch.accentHex] 时自动渲染双色柔和渐变底。 */
internal fun flowerSwatchBrush(
    swatch: FlowerColorSwatch,
    alpha: Float,
    desaturated: Boolean = false,
): Brush {
    val start = Color(swatch.bgHex).let { if (desaturated) it.toDesaturatedGray() else it }.copy(alpha = alpha)
    val accentHex = swatch.accentHex
    return if (accentHex != null) {
        val end = Color(accentHex).let { if (desaturated) it.toDesaturatedGray() else it }.copy(alpha = alpha)
        Brush.linearGradient(colors = listOf(start, end))
    } else {
        SolidColor(start)
    }
}

/** 将色板颜色转为等亮度灰度色，使离线回退色点与在线灰化图标保持一致的未收集视觉。 */
internal fun Color.toDesaturatedGray(): Color {
    val gray = luminance().coerceIn(0.18f, 0.82f)
    return Color(red = gray, green = gray, blue = gray, alpha = alpha)
}

/** 返回与品质分级匹配的柔和外框描边色。 */
@Composable
internal fun flowerQualityBorderColor(
    tier: FlowerQualityTier,
    locked: Boolean = false,
    dimmed: Boolean = false,
): Color {
    val outlineFallback = MaterialTheme.colorScheme.outline
    val base = when (tier) {
        FlowerQualityTier.COMMON -> outlineFallback
        FlowerQualityTier.BLUE -> QualityBlueBorder
        FlowerQualityTier.PURPLE -> QualityPurpleBorder
        FlowerQualityTier.GOLD -> QualityGoldBorder
    }
    val targetAlpha = when {
        locked -> when (tier) {
            FlowerQualityTier.COMMON -> 0.28f
            FlowerQualityTier.BLUE -> 0.34f
            FlowerQualityTier.PURPLE -> 0.36f
            FlowerQualityTier.GOLD -> 0.42f
        }
        dimmed -> when (tier) {
            FlowerQualityTier.COMMON -> 0.32f
            FlowerQualityTier.BLUE -> 0.45f
            FlowerQualityTier.PURPLE -> 0.48f
            FlowerQualityTier.GOLD -> 0.54f
        }
        else -> when (tier) {
            FlowerQualityTier.COMMON -> 0.45f
            FlowerQualityTier.BLUE -> 0.85f
            FlowerQualityTier.PURPLE -> 0.88f
            FlowerQualityTier.GOLD -> 0.95f
        }
    }
    return base.copy(alpha = targetAlpha)
}

/**
 * 杂交种花工作台统一花卉变体徽章图标：
 * - 从 [FlowerCatalog] 解析中文花系/花色名与色板（自动支持双色渐变底）；
 * - 外框按花卉品质（`common` / `blue` / `purple` / `gold`）着柔和描边；
 * - 内部渲染 [HandbookFlowerIcon]，离线或加载中无缝回退到双色 [FlowerColorDot] 或自定义 [fallback]，不闪白不留空。
 */
@Composable
internal fun FlowerVariantBadgeIcon(
    familyId: FlowerFamilyId,
    colorId: FlowerColorId,
    size: Dp,
    modifier: Modifier = Modifier,
    locked: Boolean = false,
    dimmed: Boolean = false,
    quality: String? = null,
    details: Map<String, FlowerDetailEntry> = emptyMap(),
    shape: Shape = RoundedCornerShape((size * 0.26f).coerceIn(5.dp, 12.dp)),
    contentDescription: String? = null,
    fallback: (@Composable () -> Unit)? = null,
) {
    val colorNameZh = remember(familyId, colorId) {
        FlowerCatalog.getFlowerZhColorName(familyId, colorId)
    }
    val swatch = remember(colorId) { FlowerCatalog.getSwatch(colorId) }
    val qualityTier = remember(familyId, colorId, details, quality) {
        resolveFlowerQualityTier(
            familyId = familyId,
            colorId = colorId,
            details = details,
            qualityHint = quality,
        )
    }
    val borderColor = flowerQualityBorderColor(tier = qualityTier, locked = locked, dimmed = dimmed)
    val borderWidth = when {
        size <= 24.dp -> 1.dp
        qualityTier == FlowerQualityTier.GOLD && !locked -> 1.8.dp
        else -> 1.5.dp
    }
    val bgAlpha = when {
        locked -> 0.11f
        dimmed -> 0.14f
        else -> 0.24f
    }
    val bgBrush = remember(swatch, bgAlpha, locked) {
        flowerSwatchBrush(swatch = swatch, alpha = bgAlpha, desaturated = locked)
    }
    val innerIconSize = remember(size) {
        val inset = if (size >= 32.dp) 6.dp else 4.dp
        (size - inset).coerceAtLeast(14.dp)
    }
    val iconModifier = if (dimmed && !locked) {
        Modifier.alpha(DIMMED_ICON_ALPHA)
    } else {
        Modifier
    }

    Box(
        modifier = modifier
            .size(size)
            .clip(shape)
            .background(bgBrush)
            .border(width = borderWidth, color = borderColor, shape = shape),
        contentAlignment = Alignment.Center,
    ) {
        HandbookFlowerIcon(
            familyId = familyId.id,
            familyNameZh = familyId.zhName,
            colorId = colorId.id,
            colorNameZh = colorNameZh,
            size = innerIconSize,
            modifier = iconModifier,
            locked = locked,
            contentDescription = contentDescription,
            fallback = {
                if (fallback != null) {
                    fallback()
                } else {
                    FlowerColorDot(
                        swatch = swatch,
                        size = (innerIconSize * 0.68f).coerceAtLeast(10.dp),
                        locked = locked,
                        dimmed = dimmed,
                    )
                }
            },
        )
    }
}

/** 离线或加载中回退色点，支持双色渐变与锁定灰化。 */
@Composable
internal fun FlowerColorDot(
    swatch: FlowerColorSwatch,
    size: Dp,
    modifier: Modifier = Modifier,
    locked: Boolean = false,
    dimmed: Boolean = false,
) {
    val dotAlpha = when {
        locked -> LOCKED_FALLBACK_ALPHA
        dimmed -> DIMMED_ICON_ALPHA
        else -> 1f
    }
    val brush = remember(swatch, dotAlpha, locked) {
        flowerSwatchBrush(swatch = swatch, alpha = dotAlpha, desaturated = locked)
    }
    Box(
        modifier = modifier
            .size(size)
            .clip(CircleShape)
            .background(brush)
            .border(0.75.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.65f), CircleShape),
    )
}

/** 带花系代表花朵图标的统一花系选择器（可选显示 `已收集/总数` 纯数字计数）。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun FlowerFamilySelectorChips(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    details: Map<String, FlowerDetailEntry>,
    collected: Set<String>? = null,
    modifier: Modifier = Modifier,
) {
    FlowRow(
        modifier = modifier,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        FlowerCatalog.FAMILIES.forEach { family ->
            val repColor = remember(family) { resolveFamilyRepresentativeColor(family) }
            val progressSuffix = remember(family, collected) {
                if (collected == null) {
                    null
                } else {
                    val tiers = FlowerCatalog.getFamilyColorTiers(family)
                    val ownedCount = tiers.count { (color, _) ->
                        FlowerCatalog.flowerKey(family, color) in collected
                    }
                    "$ownedCount/${tiers.size}"
                }
            }
            FilterChip(
                selected = family == selectedFamily,
                onClick = { onSelectFamily(family) },
                leadingIcon = {
                    FlowerVariantBadgeIcon(
                        familyId = family,
                        colorId = repColor,
                        size = 22.dp,
                        details = details,
                    )
                },
                label = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(family.zhName, maxLines = 1, overflow = TextOverflow.Ellipsis)
                        if (progressSuffix != null) {
                            Text(
                                text = progressSuffix,
                                style = MaterialTheme.typography.labelSmall,
                                color = if (family == selectedFamily) {
                                    MaterialTheme.colorScheme.onSecondaryContainer
                                } else {
                                    MaterialTheme.colorScheme.onSurfaceVariant
                                },
                            )
                        }
                    }
                },
            )
        }
    }
}

/** 杂交配方「亲本 A × 亲本 B → 子代」真实花朵图标选择芯片（支持 Wave 4C 路线图高亮边框）。 */
@Composable
internal fun FlowerRecipeFormulaChip(
    recipe: FlowerRecipe,
    selected: Boolean,
    details: Map<String, FlowerDetailEntry>,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    highlightKind: FlowerRecipeHighlightKind = FlowerRecipeHighlightKind.NONE,
) {
    val parentAName = remember(recipe) { FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.parentA) }
    val parentBName = remember(recipe) { FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.parentB) }
    val targetName = remember(recipe) { FlowerCatalog.getFlowerZhColorName(recipe.family, recipe.result) }
    val containerColor = when {
        selected -> MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.72f)
        highlightKind == FlowerRecipeHighlightKind.DIRECT_MATCH ->
            MaterialTheme.colorScheme.tertiaryContainer.copy(alpha = 0.52f)
        highlightKind == FlowerRecipeHighlightKind.ANCESTOR_PATH ->
            MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.42f)
        else -> MaterialTheme.colorScheme.surface
    }
    val borderColor = when {
        selected -> MaterialTheme.colorScheme.primary
        highlightKind == FlowerRecipeHighlightKind.DIRECT_MATCH -> MaterialTheme.colorScheme.tertiary
        highlightKind == FlowerRecipeHighlightKind.ANCESTOR_PATH -> MaterialTheme.colorScheme.secondary
        else -> MaterialTheme.colorScheme.outlineVariant
    }
    val borderWidth = when {
        selected || highlightKind == FlowerRecipeHighlightKind.DIRECT_MATCH -> 1.5.dp
        highlightKind == FlowerRecipeHighlightKind.ANCESTOR_PATH -> 1.25.dp
        else -> 1.dp
    }
    val contentColor = if (selected) {
        MaterialTheme.colorScheme.onPrimaryContainer
    } else {
        MaterialTheme.colorScheme.onSurface
    }
    val operatorColor = contentColor.copy(alpha = 0.72f)

    val chipShape = RoundedCornerShape(12.dp)

    Surface(
        modifier = modifier
            .clip(chipShape)
            .clickable(onClick = onClick),
        shape = chipShape,
        color = containerColor,
        border = BorderStroke(borderWidth, borderColor),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            FlowerVariantBadgeIcon(
                familyId = recipe.family,
                colorId = recipe.parentA,
                size = 24.dp,
                details = details,
            )
            Text(
                text = parentAName,
                style = MaterialTheme.typography.labelMedium,
                color = contentColor,
                maxLines = 1,
            )
            Text(
                text = "×",
                style = MaterialTheme.typography.labelMedium,
                color = operatorColor,
            )
            FlowerVariantBadgeIcon(
                familyId = recipe.family,
                colorId = recipe.parentB,
                size = 24.dp,
                details = details,
            )
            Text(
                text = parentBName,
                style = MaterialTheme.typography.labelMedium,
                color = contentColor,
                maxLines = 1,
            )
            Text(
                text = "→",
                style = MaterialTheme.typography.labelMedium,
                color = operatorColor,
            )
            FlowerVariantBadgeIcon(
                familyId = recipe.family,
                colorId = recipe.result,
                size = 26.dp,
                details = details,
            )
            Text(
                text = targetName,
                style = MaterialTheme.typography.labelLarge,
                fontWeight = FontWeight.SemiBold,
                color = contentColor,
                maxLines = 1,
            )
        }
    }
}
