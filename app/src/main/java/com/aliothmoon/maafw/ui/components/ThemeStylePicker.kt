package com.aliothmoon.maafw.ui.components

import androidx.annotation.StringRes
import androidx.compose.animation.animateColorAsState
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.ColorScheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.Typography
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.ThemeMode
import com.aliothmoon.maafw.theme.LocalReduceMotion
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaMotion
import com.aliothmoon.maafw.theme.MaaNavBarStyle
import com.aliothmoon.maafw.theme.MaaPalette
import com.aliothmoon.maafw.theme.MaaStyleTokens
import com.aliothmoon.maafw.theme.MaaSurfacePhilosophy
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.theme.cardContainerColorOf
import com.aliothmoon.maafw.theme.colorSchemeOf
import com.aliothmoon.maafw.theme.isPureBlackSurface
import com.aliothmoon.maafw.theme.paletteOf
import com.aliothmoon.maafw.theme.styleTokensOf
import com.aliothmoon.maafw.theme.typographyOf

/** 360dp 手机在设置卡内可用宽约 296dp，阈值取 280dp 确保主流手机均直展双栏对比 */
private val TwoColumnCutoff = 280.dp
private val StyleCardGap = 10.dp
private val SpecimenHeight = 132.dp
private const val SpecimenBrandTitle = "PetitMeow"
private const val SpecimenMetricValue = "128"

@StringRes
fun themeStyleNameRes(style: ThemeStyle): Int = when (style) {
    ThemeStyle.DEFAULT -> R.string.ui_style_default_name
    ThemeStyle.ARC -> R.string.ui_style_arc_name
    ThemeStyle.WARM_PAPER -> R.string.warm_paper_style_name
    ThemeStyle.CUSTOM -> R.string.ui_style_custom_name
}

@StringRes
fun themeStyleDescRes(style: ThemeStyle): Int = when (style) {
    ThemeStyle.DEFAULT -> R.string.ui_style_default_desc
    ThemeStyle.ARC -> R.string.ui_style_arc_desc
    ThemeStyle.WARM_PAPER -> R.string.warm_paper_style_desc
    ThemeStyle.CUSTOM -> R.string.ui_style_custom_desc
}

/**
 * 直展自适应双栏真实标本对比样式卡（DEFAULT / ARC / WARM_PAPER / CUSTOM）：
 * 每张卡片直接读取对应风格的真实 [colorSchemeOf]、[paletteOf]、[styleTokensOf] 与 [typographyOf]，
 * 同步联动亮/暗/纯黑 OLED 主题实时预览，呈现不同风格的结构性差异
 */
@Composable
fun ThemeStylePicker(
    selected: ThemeStyle,
    themeMode: ThemeMode,
    onSelect: (ThemeStyle) -> Unit,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
    customThemeConfig: com.aliothmoon.maafw.theme.CustomThemeConfig =
        com.aliothmoon.maafw.theme.CustomThemeConfig.Default,
) {
    val systemDark = isSystemInDarkTheme()
    val isDark = when (themeMode) {
        ThemeMode.System -> systemDark
        ThemeMode.Light -> false
        ThemeMode.Dark, ThemeMode.PureDark -> true
    }
    val pureBlack = themeMode == ThemeMode.PureDark
    val presets = ThemeStyle.entries

    BoxWithConstraints(
        modifier = modifier
            .fillMaxWidth()
            .selectableGroup(),
    ) {
        val sideBySide = maxWidth >= TwoColumnCutoff && presets.size >= 2
        if (sideBySide) {
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(StyleCardGap),
            ) {
                presets.chunked(2).forEach { rowPresets ->
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(IntrinsicSize.Max),
                        horizontalArrangement = Arrangement.spacedBy(StyleCardGap),
                    ) {
                        rowPresets.forEach { preset ->
                            ArchitecturalStyleCard(
                                preset = preset,
                                selected = preset == selected,
                                isDark = isDark,
                                pureBlack = pureBlack,
                                enabled = enabled,
                                customThemeConfig = customThemeConfig,
                                onClick = { onSelect(preset) },
                                modifier = Modifier
                                    .weight(1f)
                                    .fillMaxHeight(),
                            )
                        }
                        if (rowPresets.size == 1) {
                            Spacer(Modifier.weight(1f))
                        }
                    }
                }
            }
        } else {
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(StyleCardGap),
            ) {
                presets.forEach { preset ->
                    ArchitecturalStyleCard(
                        preset = preset,
                        selected = preset == selected,
                        isDark = isDark,
                        pureBlack = pureBlack,
                        enabled = enabled,
                        customThemeConfig = customThemeConfig,
                        onClick = { onSelect(preset) },
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }
        }
    }
}

@Composable
private fun ArchitecturalStyleCard(
    preset: ThemeStyle,
    selected: Boolean,
    isDark: Boolean,
    pureBlack: Boolean,
    enabled: Boolean,
    customThemeConfig: com.aliothmoon.maafw.theme.CustomThemeConfig,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val activeStyle = MaaTheme.style
    val hostScheme = MaterialTheme.colorScheme
    val reduceMotion = LocalReduceMotion.current
    val previewTokens = remember(preset, customThemeConfig) { styleTokensOf(preset, customThemeConfig) }
    val previewScheme = remember(preset, isDark, pureBlack, customThemeConfig) {
        colorSchemeOf(preset, dark = isDark, pureBlack = pureBlack, customConfig = customThemeConfig)
    }
    val previewPalette = remember(preset, isDark, customThemeConfig) {
        paletteOf(preset, dark = isDark, customConfig = customThemeConfig)
    }
    val previewTypography = remember(preset, customThemeConfig) { typographyOf(preset, customThemeConfig) }

    val cardShape = RoundedCornerShape(previewTokens.radii.card)
    val specimenShape = RoundedCornerShape((previewTokens.radii.card - 4.dp).coerceAtLeast(6.dp))
    val interactionSource = remember { MutableInteractionSource() }
    val colorSpec = if (reduceMotion) {
        MaaMotion.reduceMotionFade<Color>()
    } else {
        MaaMotion.stylePress<Color>(activeStyle)
    }

    val borderColor by animateColorAsState(
        targetValue = when {
            selected -> hostScheme.primary
            hostScheme.isPureBlackSurface() -> hostScheme.outline.copy(alpha = 0.78f)
            else -> hostScheme.outline.copy(alpha = 0.6f)
        },
        animationSpec = colorSpec,
        label = "styleCardBorderColor",
    )
    val containerColor by animateColorAsState(
        targetValue = when {
            selected -> hostScheme.primaryContainer.copy(alpha = if (isDark) 0.42f else 0.45f)
            hostScheme.isPureBlackSurface() -> hostScheme.surfaceContainer
            activeStyle.isArcFlatLedger -> hostScheme.surfaceContainerLow
            else -> hostScheme.surface
        },
        animationSpec = colorSpec,
        label = "styleCardBg",
    )

    Surface(
        shape = cardShape,
        color = containerColor,
        border = BorderStroke(if (selected) 1.5.dp else MaaDesignTokens.Separator.thickness, borderColor),
        modifier = modifier
            .alpha(if (enabled) 1f else MaaDesignTokens.Alpha.disabled)
            .maaPressScale(interactionSource, enabled = enabled)
            .selectable(
                selected = selected,
                enabled = enabled,
                role = Role.RadioButton,
                interactionSource = interactionSource,
                indication = MaaPressIndication(cardShape),
                onClick = onClick,
            ),
    ) {
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            LiveStyleSpecimen(
                scheme = previewScheme,
                palette = previewPalette,
                tokens = previewTokens,
                typography = previewTypography,
                shape = specimenShape,
                modifier = Modifier
                    .fillMaxWidth()
                    .height(SpecimenHeight),
            )

            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = MaaDesignTokens.Spacing.xxs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(themeStyleNameRes(preset)),
                        style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.SemiBold),
                        color = if (selected) hostScheme.onPrimaryContainer else hostScheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    if (selected) {
                        Text(
                            text = stringResource(R.string.ui_style_active_badge),
                            style = MaterialTheme.typography.labelSmall,
                            color = hostScheme.onPrimaryContainer,
                            maxLines = 1,
                            softWrap = false,
                        )
                    }
                }
                Text(
                    text = stringResource(themeStyleDescRes(preset)),
                    style = MaterialTheme.typography.bodySmall,
                    color = if (selected) {
                        hostScheme.onPrimaryContainer.copy(alpha = 0.82f)
                    } else {
                        hostScheme.onSurfaceVariant
                    },
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

/**
 * 真实微缩标本：直接用目标风格的配色、表面哲学、字阶、圆角与底栏渲染真实文字与数据行，
 * 让用户在切换前即可直观看懂「暖石包卡」与「Arc 平铺账本」的层级差异
 */
@Composable
private fun LiveStyleSpecimen(
    scheme: ColorScheme,
    palette: MaaPalette,
    tokens: MaaStyleTokens,
    typography: Typography,
    shape: RoundedCornerShape,
    modifier: Modifier = Modifier,
) {
    val frameBorderColor = scheme.outline.copy(alpha = if (scheme.isPureBlackSurface()) 0.8f else 0.6f)
    val metricLabel = stringResource(R.string.ui_style_preview_metric_label)
    val ctaLabel = stringResource(R.string.ui_style_preview_cta)

    Column(
        modifier = modifier
            .clip(shape)
            .background(scheme.background)
            .border(MaaDesignTokens.Separator.thickness, frameBorderColor, shape),
    ) {
        // 顶栏标本：展示字重气质差异（Classic SemiBold vs Arc Light/Normal 紧字距）与真实状态点
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 8.dp, vertical = 6.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = SpecimenBrandTitle,
                style = typography.labelMedium.copy(
                    fontSize = 10.sp,
                    lineHeight = 12.sp,
                    fontWeight = if (tokens.isArcFlatLedger) FontWeight.Normal else FontWeight.SemiBold,
                    letterSpacing = if (tokens.isArcFlatLedger) (-0.3).sp else 0.sp,
                ),
                color = scheme.onBackground,
                maxLines = 1,
                softWrap = false,
            )
            Box(
                modifier = Modifier
                    .size(5.dp)
                    .clip(CircleShape)
                    .background(palette.success.content),
            )
        }

        // 主体标本：直观对比「经典包卡」vs「Arc 0.5dp 横线平铺账本 + 右对齐 tnum」
        Box(
            modifier = Modifier
                .weight(1f)
                .fillMaxWidth(),
        ) {
            when (tokens.surfacePhilosophy) {
                MaaSurfacePhilosophy.CLASSIC_CARDS -> ClassicSpecimenBody(
                    scheme = scheme,
                    tokens = tokens,
                    typography = typography,
                    metricLabel = metricLabel,
                    ctaLabel = ctaLabel,
                )

                MaaSurfacePhilosophy.ARC_FLAT_LEDGER -> ArcSpecimenBody(
                    scheme = scheme,
                    tokens = tokens,
                    typography = typography,
                    metricLabel = metricLabel,
                    ctaLabel = ctaLabel,
                )
            }
        }

        // 底栏标本：CLASSIC_FLAT vs ARC_RAIL（顶部 2dp 蓝条）
        SpecimenNavBar(scheme = scheme, tokens = tokens)
    }
}

@Composable
private fun ClassicSpecimenBody(
    scheme: ColorScheme,
    tokens: MaaStyleTokens,
    typography: Typography,
    metricLabel: String,
    ctaLabel: String,
) {
    val cardShape = RoundedCornerShape(6.dp)
    val cardBg = cardContainerColorOf(scheme, tokens)
    val cardBorder = cardBorderOf(scheme, tokens)
    val ctaShape = RoundedCornerShape((tokens.radii.button * 0.6f).coerceIn(4.dp, 8.dp))

    Column(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 7.dp, vertical = 2.dp),
        verticalArrangement = Arrangement.SpaceBetween,
    ) {
        // 经典有边框卡片
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clip(cardShape)
                .background(cardBg)
                .then(if (cardBorder != null) Modifier.border(cardBorder, cardShape) else Modifier)
                .padding(horizontal = 7.dp, vertical = 7.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = metricLabel,
                style = typography.labelSmall.copy(fontSize = 9.sp, lineHeight = 11.sp),
                color = scheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = SpecimenMetricValue,
                style = typography.labelMedium.copy(
                    fontSize = 11.sp,
                    lineHeight = 13.sp,
                    fontWeight = FontWeight.Bold,
                ),
                color = scheme.onSurface,
                maxLines = 1,
            )
        }

        // 经典圆角主按钮
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = 5.dp)
                .height(20.dp)
                .clip(ctaShape)
                .background(scheme.primary),
        ) {
            Text(
                text = ctaLabel,
                style = typography.labelSmall.copy(
                    fontSize = 9.sp,
                    lineHeight = 11.sp,
                    fontWeight = FontWeight.Medium,
                ),
                color = scheme.onPrimary,
                maxLines = 1,
            )
        }
    }
}

@Composable
private fun ArcSpecimenBody(
    scheme: ColorScheme,
    tokens: MaaStyleTokens,
    typography: Typography,
    metricLabel: String,
    ctaLabel: String,
) {
    val hairline = scheme.outline
    val ctaShape = RoundedCornerShape((tokens.radii.button * 0.65f).coerceIn(4.dp, 6.dp))

    Column(
        modifier = Modifier
            .fillMaxSize()
            .padding(horizontal = 8.dp, vertical = 2.dp),
        verticalArrangement = Arrangement.SpaceBetween,
    ) {
        // Arc 平铺账本区：无卡片边框，0.5dp 横线 + 左对齐标签 + 右对齐 tnum 轻字重数字
        Column(modifier = Modifier.fillMaxWidth()) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(MaaDesignTokens.Separator.thickness)
                    .background(hairline),
            )
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(vertical = 8.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = metricLabel,
                    style = typography.labelSmall.copy(
                        fontSize = 9.sp,
                        lineHeight = 11.sp,
                        fontWeight = FontWeight.Normal,
                    ),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = SpecimenMetricValue,
                    style = typography.titleSmall.copy(
                        fontSize = 12.sp,
                        lineHeight = 14.sp,
                        fontWeight = FontWeight.Light,
                        fontFeatureSettings = "tnum",
                    ),
                    color = scheme.onBackground,
                    maxLines = 1,
                )
            }
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(MaaDesignTokens.Separator.thickness)
                    .background(hairline),
            )
        }

        // Arc 唯一实心蓝主按钮（右侧对齐或紧凑实心 8dp 几何感）
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = 5.dp)
                .height(20.dp)
                .clip(ctaShape)
                .background(scheme.primary),
        ) {
            Text(
                text = ctaLabel,
                style = typography.labelSmall.copy(
                    fontSize = 9.sp,
                    lineHeight = 11.sp,
                    fontWeight = FontWeight.Medium,
                ),
                color = scheme.onPrimary,
                maxLines = 1,
            )
        }
    }
}

@Composable
private fun SpecimenNavBar(
    scheme: ColorScheme,
    tokens: MaaStyleTokens,
) {
    val isPureBlack = scheme.isPureBlackSurface()
    when (tokens.navBarStyle) {
        MaaNavBarStyle.CLASSIC_FLAT -> {
            Column(modifier = Modifier.fillMaxWidth()) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(MaaDesignTokens.Separator.thickness)
                        .background(scheme.outline.copy(alpha = 0.8f)),
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(18.dp)
                        .background(scheme.surface)
                        .padding(horizontal = 8.dp),
                    horizontalArrangement = Arrangement.SpaceEvenly,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    repeat(4) { idx ->
                        val active = idx == 0
                        Box(
                            modifier = Modifier
                                .size(if (active) 5.5.dp else 4.dp)
                                .clip(RoundedCornerShape(1.5.dp))
                                .background(
                                    if (active) scheme.primary else scheme.onSurfaceVariant.copy(alpha = 0.35f),
                                ),
                        )
                    }
                }
            }
        }

        MaaNavBarStyle.ARC_RAIL -> {
            Column(modifier = Modifier.fillMaxWidth()) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(MaaDesignTokens.Separator.thickness)
                        .background(scheme.outline),
                )
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(18.dp)
                        .background(if (isPureBlack) Color.Black else scheme.background)
                        .padding(horizontal = 6.dp),
                    horizontalArrangement = Arrangement.SpaceEvenly,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    repeat(4) { idx ->
                        val active = idx == 0
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxHeight(),
                            contentAlignment = Alignment.Center,
                        ) {
                            if (active) {
                                Box(
                                    modifier = Modifier
                                        .align(Alignment.TopCenter)
                                        .width(14.dp)
                                        .height(2.dp)
                                        .background(scheme.primary),
                                )
                            }
                            Box(
                                modifier = Modifier
                                    .size(if (active) 5.dp else 3.5.dp)
                                    .clip(RoundedCornerShape(1.dp))
                                    .background(
                                        if (active) scheme.onPrimaryContainer else scheme.onSurfaceVariant.copy(alpha = 0.38f),
                                    ),
                            )
                        }
                    }
                }
            }
        }
    }
}
