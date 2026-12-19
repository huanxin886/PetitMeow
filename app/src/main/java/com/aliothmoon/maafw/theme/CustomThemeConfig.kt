package com.aliothmoon.maafw.theme

import androidx.compose.material3.ColorScheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.lerp
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.unit.dp

/**
 * 用户自定义主题配置（[ThemeStyle.CUSTOM] 时生效）：
 * 支持修改主题色、强调色、亮/暗背景色、卡片圆角、表面风格（描边卡片 / 平铺色阶）、边框透明度与等宽数字。
 */
data class CustomThemeConfig(
    val primaryHex: String = DEFAULT_PRIMARY_HEX,
    val accentHex: String = DEFAULT_ACCENT_HEX,
    val lightBackgroundHex: String = DEFAULT_LIGHT_BG_HEX,
    val darkBackgroundHex: String = DEFAULT_DARK_BG_HEX,
    val cardCornerRadiusDp: Int = DEFAULT_CARD_CORNER_DP,
    val flatLedgerSurface: Boolean = false,
    val cardBorderAlphaPct: Int = DEFAULT_BORDER_ALPHA_PCT,
    val tabularNumbers: Boolean = true,
) {
    fun normalized(): CustomThemeConfig = copy(
        primaryHex = normalizeHex(primaryHex) ?: DEFAULT_PRIMARY_HEX,
        accentHex = normalizeHex(accentHex) ?: DEFAULT_ACCENT_HEX,
        lightBackgroundHex = normalizeHex(lightBackgroundHex) ?: DEFAULT_LIGHT_BG_HEX,
        darkBackgroundHex = normalizeHex(darkBackgroundHex) ?: DEFAULT_DARK_BG_HEX,
        cardCornerRadiusDp = cardCornerRadiusDp.coerceIn(MIN_CORNER_DP, MAX_CORNER_DP),
        cardBorderAlphaPct = cardBorderAlphaPct.coerceIn(0, 100),
    )

    fun encode(): String {
        val c = normalized()
        return listOf(
            "primary=${c.primaryHex}",
            "accent=${c.accentHex}",
            "lightBg=${c.lightBackgroundHex}",
            "darkBg=${c.darkBackgroundHex}",
            "radius=${c.cardCornerRadiusDp}",
            "flat=${if (c.flatLedgerSurface) 1 else 0}",
            "border=${c.cardBorderAlphaPct}",
            "tnum=${if (c.tabularNumbers) 1 else 0}",
        ).joinToString(";")
    }

    companion object {
        const val DEFAULT_PRIMARY_HEX = "#7C3AED"
        const val DEFAULT_ACCENT_HEX = "#EC4899"
        const val DEFAULT_LIGHT_BG_HEX = "#FAF8FF"
        const val DEFAULT_DARK_BG_HEX = "#121118"
        const val DEFAULT_CARD_CORNER_DP = 14
        const val DEFAULT_BORDER_ALPHA_PCT = 65
        const val MIN_CORNER_DP = 6
        const val MAX_CORNER_DP = 24

        val Default = CustomThemeConfig()

        val PrimarySwatches: List<String> = listOf(
            "#7C3AED", // 紫罗兰
            "#2563EB", // 钴蓝
            "#0F766E", // 露卡青
            "#E11D48", // 玫瑰红
            "#EA580C", // 琥珀橙
            "#16A34A", // 森林绿
            "#0284C7", // 天空蓝
            "#D97706", // 鎏金黄
        )

        val AccentSwatches: List<String> = listOf(
            "#EC4899", // 樱花粉
            "#F59E0B", // 暖琥珀
            "#06B6D4", // 冰川青
            "#8B5CF6", // 星云紫
            "#10B981", // 翡翠绿
            "#EF4444", // 珊瑚红
            "#6366F1", // 靛蓝
            "#14B8A6", // 薄荷绿
        )

        val LightBackgroundSwatches: List<String> = listOf(
            "#FAF8FF", // 柔雾紫白
            "#FAF9F6", // 暖石米白
            "#F4F7FB", // 晴空浅灰蓝
            "#F2FAF7", // 薄荷浅绿白
            "#FFF7F5", // 樱花暖白
            "#FFFFFF", // 纯白
        )

        val DarkBackgroundSwatches: List<String> = listOf(
            "#121118", // 曜石深紫
            "#121212", // 经典深灰
            "#0F141D", // 深夜蓝灰
            "#0E1715", // 墨绿深灰
            "#181214", // 暗红木炭
            "#18181B", // 石墨黑
        )

        fun normalizeHex(raw: String): String? {
            val cleaned = raw.trim().removePrefix("#").uppercase()
            if (cleaned.length != 6 || cleaned.any { it !in '0'..'9' && it !in 'A'..'F' }) {
                return null
            }
            return "#$cleaned"
        }

        fun parseColorOrDefault(hex: String, fallback: Color): Color {
            val norm = normalizeHex(hex) ?: return fallback
            val rgb = norm.substring(1).toLongOrNull(16) ?: return fallback
            return Color((0xFF000000L or rgb).toInt())
        }

        fun decode(raw: String?): CustomThemeConfig {
            if (raw.isNullOrBlank()) return Default
            val map = raw.split(';')
                .mapNotNull { part ->
                    val idx = part.indexOf('=')
                    if (idx <= 0) null else part.substring(0, idx).trim() to part.substring(idx + 1).trim()
                }
                .toMap()
            return CustomThemeConfig(
                primaryHex = map["primary"] ?: DEFAULT_PRIMARY_HEX,
                accentHex = map["accent"] ?: DEFAULT_ACCENT_HEX,
                lightBackgroundHex = map["lightBg"] ?: DEFAULT_LIGHT_BG_HEX,
                darkBackgroundHex = map["darkBg"] ?: DEFAULT_DARK_BG_HEX,
                cardCornerRadiusDp = map["radius"]?.toIntOrNull() ?: DEFAULT_CARD_CORNER_DP,
                flatLedgerSurface = map["flat"] == "1" || map["flat"].equals("true", ignoreCase = true),
                cardBorderAlphaPct = map["border"]?.toIntOrNull() ?: DEFAULT_BORDER_ALPHA_PCT,
                tabularNumbers = map["tnum"]?.let { it != "0" && !it.equals("false", ignoreCase = true) } ?: true,
            ).normalized()
        }
    }
}

private data class CustomSchemeCacheKey(
    val config: CustomThemeConfig,
    val dark: Boolean,
    val pureBlack: Boolean,
)

private val customSchemeCache = java.util.concurrent.ConcurrentHashMap<CustomSchemeCacheKey, ColorScheme>()

private fun contrastingOnColor(bg: Color): Color =
    if (bg.luminance() > 0.42f) Color(0xFF141318) else Color(0xFFFFFFFF)

internal fun customColorSchemeOf(
    config: CustomThemeConfig,
    dark: Boolean,
    pureBlack: Boolean = false,
): ColorScheme {
    val norm = config.normalized()
    val effectivePureBlack = dark && pureBlack
    val cacheKey = CustomSchemeCacheKey(norm, dark, effectivePureBlack)
    customSchemeCache[cacheKey]?.let { return it }
    if (customSchemeCache.size > 16) customSchemeCache.clear()
    val computed = buildCustomColorScheme(norm, dark = dark, pureBlack = effectivePureBlack)
    customSchemeCache[cacheKey] = computed
    return computed
}

private fun buildCustomColorScheme(
    norm: CustomThemeConfig,
    dark: Boolean,
    pureBlack: Boolean,
): ColorScheme {
    val rawPrimary = CustomThemeConfig.parseColorOrDefault(norm.primaryHex, Color(0xFF7C3AED))
    val rawAccent = CustomThemeConfig.parseColorOrDefault(norm.accentHex, Color(0xFFEC4899))

    if (!dark) {
        val bg = CustomThemeConfig.parseColorOrDefault(norm.lightBackgroundHex, Color(0xFFFAF8FF))
        // 若用户选了过暗的背景色，在亮色模式下轻度提亮保证文字可读
        val safeBg = if (bg.luminance() < 0.55f) lerp(bg, Color.White, 0.72f) else bg
        val primary = if (rawPrimary.luminance() > 0.65f) lerp(rawPrimary, Color.Black, 0.35f) else rawPrimary
        val accent = if (rawAccent.luminance() > 0.65f) lerp(rawAccent, Color.Black, 0.35f) else rawAccent
        val primaryContainer = lerp(primary, Color.White, 0.84f)
        val onPrimaryContainer = lerp(primary, Color.Black, 0.48f)
        val accentContainer = lerp(accent, Color.White, 0.85f)
        val onAccentContainer = lerp(accent, Color.Black, 0.48f)
        val surface = lerp(safeBg, Color.White, 0.65f)
        val surfaceContainer = lerp(safeBg, Color(0xFF1C1917), 0.045f)
        val surfaceContainerHigh = lerp(safeBg, Color(0xFF1C1917), 0.075f)
        val surfaceContainerHighest = lerp(safeBg, Color(0xFF1C1917), 0.11f)
        val outline = lerp(safeBg, Color(0xFF1C1917), 0.16f)
        val outlineVariant = lerp(safeBg, Color(0xFF1C1917), 0.09f)
        return lightColorScheme(
            primary = primary,
            onPrimary = contrastingOnColor(primary),
            primaryContainer = primaryContainer,
            onPrimaryContainer = onPrimaryContainer,
            secondary = accent,
            onSecondary = contrastingOnColor(accent),
            secondaryContainer = accentContainer,
            onSecondaryContainer = onAccentContainer,
            tertiary = accent,
            onTertiary = contrastingOnColor(accent),
            tertiaryContainer = accentContainer,
            onTertiaryContainer = onAccentContainer,
            background = safeBg,
            onBackground = Color(0xFF18171C),
            surface = surface,
            onSurface = Color(0xFF18171C),
            surfaceVariant = surfaceContainerHigh,
            onSurfaceVariant = Color(0xFF575361),
            surfaceContainerLowest = Color.White,
            surfaceContainerLow = safeBg,
            surfaceContainer = surfaceContainer,
            surfaceContainerHigh = surfaceContainerHigh,
            surfaceContainerHighest = surfaceContainerHighest,
            outline = outline,
            outlineVariant = outlineVariant,
            error = Color(0xFFDC2626),
            onError = Color.White,
            errorContainer = Color(0xFFFFE2E2),
            onErrorContainer = Color(0xFF7F1D1D),
        )
    }

    val rawBg = CustomThemeConfig.parseColorOrDefault(norm.darkBackgroundHex, Color(0xFF121118))
    // 若用户选了过亮的背景色，在暗色模式下压暗保证深色对比度
    val safeBg = if (rawBg.luminance() > 0.18f) lerp(rawBg, Color(0xFF0E0E12), 0.78f) else rawBg
    val bg = if (pureBlack) Color(0xFF000000) else safeBg
    val primary = if (rawPrimary.luminance() < 0.22f) lerp(rawPrimary, Color.White, 0.36f) else rawPrimary
    val accent = if (rawAccent.luminance() < 0.22f) lerp(rawAccent, Color.White, 0.36f) else rawAccent
    val primaryContainer = lerp(primary, Color.Black, 0.62f)
    val onPrimaryContainer = lerp(primary, Color.White, 0.80f)
    val accentContainer = lerp(accent, Color.Black, 0.62f)
    val onAccentContainer = lerp(accent, Color.White, 0.80f)
    val surface = if (pureBlack) Color(0xFF000000) else lerp(safeBg, Color.White, 0.055f)
    val surfaceContainer = if (pureBlack) Color(0xFF16161C) else lerp(safeBg, Color.White, 0.085f)
    val surfaceContainerHigh = if (pureBlack) Color(0xFF202028) else lerp(safeBg, Color.White, 0.125f)
    val surfaceContainerHighest = if (pureBlack) Color(0xFF2B2B35) else lerp(safeBg, Color.White, 0.17f)
    val outline = if (pureBlack) Color(0xFF3A3A44) else lerp(safeBg, Color.White, 0.22f)
    val outlineVariant = if (pureBlack) Color(0xFF26262E) else lerp(safeBg, Color.White, 0.13f)

    return darkColorScheme(
        primary = primary,
        onPrimary = contrastingOnColor(primary),
        primaryContainer = primaryContainer,
        onPrimaryContainer = onPrimaryContainer,
        secondary = accent,
        onSecondary = contrastingOnColor(accent),
        secondaryContainer = accentContainer,
        onSecondaryContainer = onAccentContainer,
        tertiary = accent,
        onTertiary = contrastingOnColor(accent),
        tertiaryContainer = accentContainer,
        onTertiaryContainer = onAccentContainer,
        background = bg,
        onBackground = Color(0xFFF3F2F7),
        surface = surface,
        onSurface = Color(0xFFF3F2F7),
        surfaceVariant = surfaceContainerHigh,
        onSurfaceVariant = Color(0xFFA7A3B2),
        surfaceContainerLowest = if (pureBlack) Color(0xFF000000) else lerp(safeBg, Color.Black, 0.25f),
        surfaceContainerLow = bg,
        surfaceContainer = surfaceContainer,
        surfaceContainerHigh = surfaceContainerHigh,
        surfaceContainerHighest = surfaceContainerHighest,
        outline = outline,
        outlineVariant = outlineVariant,
        error = Color(0xFFF87171),
        onError = Color(0xFF450A0A),
        errorContainer = Color(0xFF7F1D1D),
        onErrorContainer = Color(0xFFFEE2E2),
    )
}

internal fun customStyleTokensOf(config: CustomThemeConfig): MaaStyleTokens {
    val norm = config.normalized()
    val cardR = norm.cardCornerRadiusDp.dp
    val btnR = (norm.cardCornerRadiusDp - 4).coerceAtLeast(4).dp
    val innerR = (norm.cardCornerRadiusDp - 6).coerceAtLeast(4).dp
    val segR = (norm.cardCornerRadiusDp - 7).coerceAtLeast(4).dp
    val largeR = (norm.cardCornerRadiusDp + 4).coerceAtMost(28).dp
    val borderAlpha = norm.cardBorderAlphaPct / 100f

    return if (norm.flatLedgerSurface) {
        ArcStyleTokens.copy(
            radii = MaaRadii(
                card = cardR,
                button = btnR,
                inner = innerR,
                segment = segR,
                large = largeR,
                navPill = btnR,
            ),
            useTabularFigures = norm.tabularNumbers,
        )
    } else {
        DefaultStyleTokens.copy(
            radii = MaaRadii(
                card = cardR,
                button = btnR,
                inner = innerR,
                segment = segR,
                large = largeR,
                navPill = 999.dp,
            ),
            cardBorderWidth = if (borderAlpha <= 0.01f) 0.dp else 0.75.dp,
            cardBorderAlpha = borderAlpha,
            useTonalElevationOnly = borderAlpha <= 0.01f,
            useTabularFigures = norm.tabularNumbers,
            showSheetHandle = true,
        )
    }
}

internal fun customPaletteOf(config: CustomThemeConfig, dark: Boolean): MaaPalette {
    val norm = config.normalized()
    val accent = CustomThemeConfig.parseColorOrDefault(norm.accentHex, Color(0xFFEC4899))
    val base = if (dark) DarkMaaPalette else LightMaaPalette
    val accentTone = if (dark) {
        val fg = if (accent.luminance() < 0.25f) lerp(accent, Color.White, 0.35f) else accent
        MaaTone(fg, lerp(fg, Color.Black, 0.65f))
    } else {
        val fg = if (accent.luminance() > 0.60f) lerp(accent, Color.Black, 0.35f) else accent
        MaaTone(fg, lerp(fg, Color.White, 0.85f))
    }
    return base.copy(violet = accentTone)
}
