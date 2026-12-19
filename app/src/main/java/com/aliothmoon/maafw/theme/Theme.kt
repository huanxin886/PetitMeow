package com.aliothmoon.maafw.theme

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.LocalIndication
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.ColorScheme
import androidx.compose.material3.LocalContentColor
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.ReadOnlyComposable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.ui.components.MaaPressIndication

// 暖石色（stone）中性系，对齐早期原型 UI 观感
private val LightBackground = Color(0xFFFAF9F6)
private val LightSurface = Color(0xFFFFFFFF)
private val LightSurfaceVariant = Color(0xFFF5F5F4)
private val LightOnSurface = Color(0xFF1C1917)
private val LightOnSurfaceVariant = Color(0xFF78716C)
private val LightOutline = Color(0xFFE7E5E4)

private val DarkBackground = Color(0xFF121212)
private val DarkSurface = Color(0xFF1C1C1E)
private val DarkSurfaceVariant = Color(0xFF2C2C2E)
private val DarkOnSurface = Color(0xFFFFFFFF)
private val DarkOnSurfaceVariant = Color(0xFF98989D)
private val DarkOutline = Color(0xFF3A3A3C)

private fun createLightColorScheme(
    primary: Color,
    primaryContainer: Color,
    onPrimaryContainer: Color
): ColorScheme = lightColorScheme(
    primary = primary,
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = primaryContainer,
    onPrimaryContainer = onPrimaryContainer,
    secondary = Color(0xFFA8A29E),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFFF5F5F4),
    onSecondaryContainer = Color(0xFF1C1917),
    tertiary = primary.copy(alpha = 0.8f),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = primaryContainer.copy(alpha = 0.5f),
    onTertiaryContainer = onPrimaryContainer,
    background = LightBackground,
    onBackground = LightOnSurface,
    surface = LightSurface,
    onSurface = LightOnSurface,
    surfaceVariant = LightSurfaceVariant,
    onSurfaceVariant = LightOnSurfaceVariant,
    // M3 baseline 的 surfaceContainer* 带紫调，会与暖石色盘冲突（sheet/menu 底色）；
    // sheet 底（surfaceContainerLow）取 background 同源暖灰，衬白卡片建立层级
    surfaceContainerLowest = Color(0xFFFFFFFF),
    surfaceContainerLow = LightBackground,
    surfaceContainer = Color(0xFFFAF9F6),
    surfaceContainerHigh = Color(0xFFF5F5F4),
    surfaceContainerHighest = Color(0xFFE7E5E4),
    outline = LightOutline,
    outlineVariant = LightSurfaceVariant,
    error = Color(0xfff53f3f),
    onError = Color.White,
    errorContainer = Color(0xFFFFD8D6),
    onErrorContainer = Color(0xFF690005)
)

private fun createDarkColorScheme(
    primary: Color,
    primaryContainer: Color,
    onPrimaryContainer: Color
): ColorScheme = darkColorScheme(
    primary = primary,
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = primaryContainer,
    onPrimaryContainer = onPrimaryContainer,
    secondary = Color(0xFF98989D),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFF2C2C2E),
    onSecondaryContainer = Color(0xFFE5E5EA),
    tertiary = primary.copy(alpha = 0.8f),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = primaryContainer.copy(alpha = 0.5f),
    onTertiaryContainer = onPrimaryContainer,
    background = DarkBackground,
    onBackground = DarkOnSurface,
    surface = DarkSurface,
    onSurface = DarkOnSurface,
    surfaceVariant = DarkSurfaceVariant,
    onSurfaceVariant = DarkOnSurfaceVariant,
    surfaceContainerLowest = Color(0xFF0F0F0F),
    surfaceContainerLow = DarkBackground,
    surfaceContainer = Color(0xFF232325),
    surfaceContainerHigh = Color(0xFF2C2C2E),
    surfaceContainerHighest = Color(0xFF3A3A3C),
    outline = DarkOutline,
    outlineVariant = DarkSurfaceVariant,
    error = Color(0xFFFF453A),
    onError = Color(0xFF690005),
    errorContainer = Color(0xFF93000A),
    onErrorContainer = Color(0xFFFFDAD6)
)

private val BlueLight = createLightColorScheme(
    primary = Color(0xFF2563EB),
    primaryContainer = Color(0xFFDBEAFE),
    onPrimaryContainer = Color(0xFF1E3A8A)
)

private val BlueDark = createDarkColorScheme(
    primary = Color(0xFF3B82F6),
    primaryContainer = Color(0xFF1E3A8A),
    onPrimaryContainer = Color(0xFFDBEAFE)
)

/**
 * 可选主题风格
 * - DEFAULT：暖石色 + 钴蓝经典卡片布局
 * - ARC：Arc 精密视界（深色优先 / 浅色同等完整、克制单蓝、平铺账本与零弹动效）
 * - WARM_PAPER：星屿暖纸三层微立体 + 露卡青 / 暖琥珀克制点缀 + 等宽数字
 * - CUSTOM：自定义主题（自由配置主题色、强调色、背景色与卡片外观）
 */
enum class ThemeStyle {
    DEFAULT,
    ARC,
    WARM_PAPER,
    CUSTOM,
}

/** 盘上是已下线或非法值时无异常回落 [ThemeStyle.DEFAULT] */
fun parseThemeStyle(raw: String): ThemeStyle {
    val normalized = raw.trim()
    return ThemeStyle.entries.firstOrNull { it.name == normalized } ?: ThemeStyle.DEFAULT
}

// Arc 精密视界配色（对齐 Arc-DESIGN §5）：全应用只有一种彩色「蓝」，语义色仅限成功/警告/错误及图表
// ArcLight 浅色同等完整：纯净白底 #FFFFFF + #F5F5F7/#F0F0F2 微差次表面 + #304CF0 唯一主蓝
private val ArcLight = lightColorScheme(
    primary = Color(0xFF304CF0),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFFEBF0FF),
    onPrimaryContainer = Color(0xFF304CF0),
    secondary = Color(0xFF8D9195),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFFF0F0F2),
    onSecondaryContainer = Color(0xFF111214),
    tertiary = Color(0xFF3B82F6),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = Color(0xFFEBF0FF),
    onTertiaryContainer = Color(0xFF304CF0),
    background = Color(0xFFFFFFFF),
    onBackground = Color(0xFF111214),
    surface = Color(0xFFFFFFFF),
    onSurface = Color(0xFF111214),
    surfaceVariant = Color(0xFFF0F0F2),
    onSurfaceVariant = Color(0xFF5D5E63),
    surfaceContainerLowest = Color(0xFFFFFFFF),
    surfaceContainerLow = Color(0xFFFAFAFA),
    surfaceContainer = Color(0xFFF5F5F7),
    surfaceContainerHigh = Color(0xFFF0F0F2),
    surfaceContainerHighest = Color(0xFFE4E4E7),
    outline = Color(0xFFE4E4E7),
    outlineVariant = Color(0xFFEFEFF2),
    error = Color(0xFFDC2626),
    onError = Color(0xFFFFFFFF),
    errorContainer = Color(0xFFFEE2E2),
    onErrorContainer = Color(0xFF7F1D1D),
)

// ArcDark 深色优先：黑曜底 #050608 + #191919/#232323/#2C2C2C 阶梯表面 + #075BFF 主蓝 + #A6C9F5 高亮字
private val ArcDark = darkColorScheme(
    primary = Color(0xFF075BFF),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFF253143),
    onPrimaryContainer = Color(0xFFA6C9F5),
    secondary = Color(0xFF6C717D),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFF232323),
    onSecondaryContainer = Color(0xFFF0F0F0),
    tertiary = Color(0xFF3B82F6),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = Color(0xFF253143),
    onTertiaryContainer = Color(0xFFA6C9F5),
    background = Color(0xFF050608),
    onBackground = Color(0xFFF0F0F0),
    surface = Color(0xFF232323),
    onSurface = Color(0xFFF0F0F0),
    surfaceVariant = Color(0xFF2C2C2C),
    onSurfaceVariant = Color(0xFF9F9F9F),
    surfaceContainerLowest = Color(0xFF050608),
    surfaceContainerLow = Color(0xFF191919),
    surfaceContainer = Color(0xFF232323),
    surfaceContainerHigh = Color(0xFF2C2C2C),
    surfaceContainerHighest = Color(0xFF34363A),
    outline = Color(0xFF2C2C2C),
    outlineVariant = Color(0xFF222428),
    error = Color(0xFFEF4444),
    onError = Color(0xFFFFFFFF),
    errorContainer = Color(0xFF3F1518),
    onErrorContainer = Color(0xFFFECACA),
)

// Warm Paper 星屿暖纸：三层暖纸微立体（暖纸底 #F6F2EA / 内凹暖麻槽 #ECE6DA / 微浮白瓷卡 #FFFDF9）
// 露卡青 #2D8A80 做运行与主操作强调，暖琥珀 #D99B26 做克制星光点缀
private val WarmPaperLight = lightColorScheme(
    primary = Color(0xFF2D8A80),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFFD8F0EC),
    onPrimaryContainer = Color(0xFF124640),
    secondary = Color(0xFF7A6E5F),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFFECE6DA),
    onSecondaryContainer = Color(0xFF231F1A),
    tertiary = Color(0xFFD99B26),
    onTertiary = Color(0xFF231F1A),
    tertiaryContainer = Color(0xFFFAF0D4),
    onTertiaryContainer = Color(0xFF6E4B07),
    background = Color(0xFFF6F2EA),
    onBackground = Color(0xFF231F1A),
    surface = Color(0xFFFFFDF9),
    onSurface = Color(0xFF231F1A),
    surfaceVariant = Color(0xFFECE6DA),
    onSurfaceVariant = Color(0xFF6F665B),
    surfaceContainerLowest = Color(0xFFFFFDF9),
    surfaceContainerLow = Color(0xFFF2ECE1),
    surfaceContainer = Color(0xFFF6F2EA),
    surfaceContainerHigh = Color(0xFFECE6DA),
    surfaceContainerHighest = Color(0xFFE2DACB),
    outline = Color(0xFFDDD5C6),
    outlineVariant = Color(0xFFE9E2D4),
    error = Color(0xFFC83A32),
    onError = Color(0xFFFFFFFF),
    errorContainer = Color(0xFFFCE2DF),
    onErrorContainer = Color(0xFF68120D),
)

private val WarmPaperDark = darkColorScheme(
    primary = Color(0xFF45B8AA),
    onPrimary = Color(0xFF0A2421),
    primaryContainer = Color(0xFF173D38),
    onPrimaryContainer = Color(0xFFC9F2EC),
    secondary = Color(0xFFA89E91),
    onSecondary = Color(0xFF181613),
    secondaryContainer = Color(0xFF262A33),
    onSecondaryContainer = Color(0xFFF2EDE4),
    tertiary = Color(0xFFE5B54A),
    onTertiary = Color(0xFF231A06),
    tertiaryContainer = Color(0xFF47350E),
    onTertiaryContainer = Color(0xFFFCE8B2),
    background = Color(0xFF14161B),
    onBackground = Color(0xFFF2EDE4),
    surface = Color(0xFF1C1F26),
    onSurface = Color(0xFFF2EDE4),
    surfaceVariant = Color(0xFF262A33),
    onSurfaceVariant = Color(0xFFA29B90),
    surfaceContainerLowest = Color(0xFF101216),
    surfaceContainerLow = Color(0xFF181B21),
    surfaceContainer = Color(0xFF1F232B),
    surfaceContainerHigh = Color(0xFF282C36),
    surfaceContainerHighest = Color(0xFF333844),
    outline = Color(0xFF343945),
    outlineVariant = Color(0xFF272B34),
    error = Color(0xFFF27970),
    onError = Color(0xFF440B07),
    errorContainer = Color(0xFF611914),
    onErrorContainer = Color(0xFFFDE0DD),
)

/** 徽章/状态用的语义配色对：content + container */
data class MaaTone(val content: Color, val container: Color)

/** M3 colorScheme 之外的语义扩展色（成功/警示/信息/强调），随风格 × 明暗切换 */
data class MaaPalette(
    val success: MaaTone,
    val warning: MaaTone,
    val info: MaaTone,
    val violet: MaaTone,
    val neutral: MaaTone,
    /**
     * 未选中开关的滑块与描边
     *
     * 单开一档是因为四套 scheme 里没有现成角色能接：`outline` 在暖石亮色下与
     * `surfaceContainerHighest`（未选中轨道）同为 `#E7E5E4`，滑块会整个糊进轨道；
     * 退回 `onSurfaceVariant` 又是中性色里最重的一档，整圈描边压得慌。
     * 取值落在两者中间——亮色比轨道深一档可辨即可，暗色维持原亮度
     */
    val switchOff: Color,
) {
    /** 按稳定顺序取一组强调色，用于分组徽章、任务色条等 */
    val accents: List<MaaTone> get() = listOf(info, violet, warning, success)
}

internal val LightMaaPalette = MaaPalette(
    success = MaaTone(Color(0xFF059669), Color(0xFFD1FAE5)),
    warning = MaaTone(Color(0xFFB45309), Color(0xFFFEF3C7)),
    info = MaaTone(Color(0xFF0284C7), Color(0xFFE0F2FE)),
    violet = MaaTone(Color(0xFF7C3AED), Color(0xFFEDE9FE)),
    neutral = MaaTone(Color(0xFF78716C), Color(0xFFF5F5F4)),
    // stone-400：比轨道 stone-200 深一档，比 onSurfaceVariant（stone-500）轻
    switchOff = Color(0xFFA8A29E),
)

internal val DarkMaaPalette = MaaPalette(
    success = MaaTone(Color(0xFF34D399), Color(0xFF064E3B)),
    warning = MaaTone(Color(0xFFFBBF24), Color(0xFF78350F)),
    info = MaaTone(Color(0xFF38BDF8), Color(0xFF0C4A6E)),
    violet = MaaTone(Color(0xFFA78BFA), Color(0xFF4C1D95)),
    neutral = MaaTone(Color(0xFF98989D), Color(0xFF2C2C2E)),
    // 暗色下轨道本就深，滑块再压就看不见了；维持 onSurfaceVariant 的亮度
    switchOff = Color(0xFF98989D),
)

// Arc 语义色：严格守住「只有蓝色 + 语义成功/警告/错误」铁律，violet 收敛为中性石板灰/浅蓝灰避免杂色轰炸
private val ArcLightMaaPalette = MaaPalette(
    success = MaaTone(Color(0xFF15803D), Color(0xFFDCFCE7)),
    warning = MaaTone(Color(0xFFB45309), Color(0xFFFEF3C7)),
    info = MaaTone(Color(0xFF304CF0), Color(0xFFEBF0FF)),
    violet = MaaTone(Color(0xFF475569), Color(0xFFE2E8F0)),
    neutral = MaaTone(Color(0xFF5D5E63), Color(0xFFF0F0F2)),
    switchOff = Color(0xFFC9CACE),
)

private val ArcDarkMaaPalette = MaaPalette(
    success = MaaTone(Color(0xFF22C55E), Color(0xFF102E1C)),
    warning = MaaTone(Color(0xFFF59E0B), Color(0xFF36250B)),
    info = MaaTone(Color(0xFF60A5FA), Color(0xFF162640)),
    violet = MaaTone(Color(0xFFA6C9F5), Color(0xFF253143)),
    neutral = MaaTone(Color(0xFF9F9F9F), Color(0xFF2C2C2C)),
    switchOff = Color(0xFF6C717D),
)

private val WarmPaperLightMaaPalette = MaaPalette(
    success = MaaTone(Color(0xFF2D8A80), Color(0xFFD8F0EC)),
    warning = MaaTone(Color(0xFFB87C14), Color(0xFFFAF0D4)),
    info = MaaTone(Color(0xFF3D6FA8), Color(0xFFE0ECF8)),
    violet = MaaTone(Color(0xFF8C5A7C), Color(0xFFF3E6EE)),
    neutral = MaaTone(Color(0xFF6F665B), Color(0xFFECE6DA)),
    switchOff = Color(0xFFB5AC9E),
)

private val WarmPaperDarkMaaPalette = MaaPalette(
    success = MaaTone(Color(0xFF45B8AA), Color(0xFF173D38)),
    warning = MaaTone(Color(0xFFE5B54A), Color(0xFF47350E)),
    info = MaaTone(Color(0xFF74A8DF), Color(0xFF1A314C)),
    violet = MaaTone(Color(0xFFC892B5), Color(0xFF3C2334)),
    neutral = MaaTone(Color(0xFFA29B90), Color(0xFF262A33)),
    switchOff = Color(0xFF7B756B),
)

val LocalMaaPalette = staticCompositionLocalOf { LightMaaPalette }

val LocalMaaStyleTokens = staticCompositionLocalOf { DefaultStyleTokens }

val LocalThemeStyle = staticCompositionLocalOf { ThemeStyle.DEFAULT }

/**
 * 套玻璃配色之前的不透明配色，供 [OpaqueTheme] 在弹窗里恢复；由 [MaaFwTheme] 下发
 */
val LocalOpaqueColorScheme = staticCompositionLocalOf<ColorScheme?> { null }

/** 主题扩展读取入口；Screen 不直接碰 DataStore / ThemeStyle 分支 */
object MaaTheme {
    val palette: MaaPalette
        @Composable
        @ReadOnlyComposable
        get() = LocalMaaPalette.current

    val style: MaaStyleTokens
        @Composable
        @ReadOnlyComposable
        get() = LocalMaaStyleTokens.current

    val themeStyle: ThemeStyle
        @Composable
        @ReadOnlyComposable
        get() = LocalThemeStyle.current
}

/**
 * M3 的 [Shapes] 五档全是**容器**圆角，没有一档表示胶囊——胶囊在 M3 里走 `CornerFull`，
 * 直接解析成 `CircleShape`，不经过这个对象
 *
 * 所以 extraLarge 只能给大容器档：它是 DatePickerDialog / TimePickerDialog / ModalBottomSheet
 * 的默认容器形状，喂胶囊半径进去，对话框会缩成椭圆并把自己的标题与按钮裁掉
 */
private fun shapesOf(tokens: MaaStyleTokens): Shapes = Shapes(
    extraSmall = RoundedCornerShape(tokens.radii.inner),
    small = RoundedCornerShape(tokens.radii.button),
    medium = RoundedCornerShape(tokens.radii.card),
    large = RoundedCornerShape(tokens.radii.large),
    extraLarge = RoundedCornerShape(tokens.radii.large),
)

internal fun colorSchemeOf(
    style: ThemeStyle,
    dark: Boolean,
    pureBlack: Boolean = false,
    customConfig: CustomThemeConfig = CustomThemeConfig.Default,
): ColorScheme {
    if (style == ThemeStyle.CUSTOM) {
        return customColorSchemeOf(customConfig, dark = dark, pureBlack = pureBlack)
    }
    val scheme = when (style) {
        ThemeStyle.DEFAULT -> if (dark) BlueDark else BlueLight
        ThemeStyle.ARC -> if (dark) ArcDark else ArcLight
        ThemeStyle.WARM_PAPER -> if (dark) WarmPaperDark else WarmPaperLight
        ThemeStyle.CUSTOM -> error("Handled above")
    }
    return if (dark && pureBlack) scheme.toPureBlack(style) else scheme
}

private val PureBlack = Color(0xFF000000)
private val PureBlackRaised = Color(0xFF121212)

/**
 * 纯黑（OLED）：页面底、surface、sheet 底压成纯黑以兼容 [PureBlackSchemeTest] 与既有 OLED 约定；
 * `surfaceContainer` / `surfaceVariant` 保留带风格微调的深色抬升层（!= #000000），
 * 配合 `outline` 与 [cardContainerColorOf] / [cardBorderOf] 确保卡片不会糊进纯黑
 */
private fun ColorScheme.toPureBlack(style: ThemeStyle): ColorScheme = when (style) {
    ThemeStyle.DEFAULT -> copy(
        background = PureBlack,
        surface = PureBlack,
        surfaceDim = PureBlack,
        surfaceContainerLowest = PureBlack,
        surfaceContainerLow = PureBlack,
        surfaceVariant = PureBlackRaised,
        surfaceContainer = PureBlackRaised,
    )
    ThemeStyle.ARC -> copy(
        background = PureBlack,
        surface = PureBlack,
        surfaceDim = PureBlack,
        surfaceContainerLowest = PureBlack,
        surfaceContainerLow = PureBlack,
        surfaceVariant = Color(0xFF14161A),
        surfaceContainer = Color(0xFF191B20),
        surfaceContainerHigh = Color(0xFF21242A),
        primaryContainer = Color(0xFF1E293B),
        outline = Color(0xFF3B3C3E),
        outlineVariant = Color(0xFF2C2C2C),
    )
    ThemeStyle.WARM_PAPER -> copy(
        background = PureBlack,
        surface = PureBlack,
        surfaceDim = PureBlack,
        surfaceContainerLowest = PureBlack,
        surfaceContainerLow = PureBlack,
        surfaceVariant = Color(0xFF15171C),
        surfaceContainer = Color(0xFF181B21),
        surfaceContainerHigh = Color(0xFF22262E),
        outline = Color(0xFF3A3F4B),
        outlineVariant = Color(0xFF272B34),
    )
    ThemeStyle.CUSTOM -> this
}

/** 当前配色是否处于 OLED 纯黑态（区别于普通暗色与壁纸玻璃态） */
internal fun ColorScheme.isPureBlackSurface(): Boolean =
    background == PureBlack && surface == PureBlack

/**
 * 卡片容器底色单一事实来源：
 * - [MaaSurfacePhilosophy.ARC_FLAT_LEDGER]：亮色下用 `surfaceContainer`（#F5F5F7）自然区分 `#FFFFFF` 底色，
 *   暗色下用 `surfaceContainer`（#232323）区分 `#050608` 底色，OLED 纯黑下抬升至 `#191B20`
 * - 经典样式保持 `scheme.surface` 不变
 */
internal fun cardContainerColorOf(scheme: ColorScheme, tokens: MaaStyleTokens): Color =
    if (tokens.isArcFlatLedger || (tokens.useTonalElevationOnly && scheme.isPureBlackSurface())) {
        scheme.surfaceContainer
    } else {
        scheme.surface
    }

/**
 * 卡片描边单一事实来源：
 * - 普通无框色阶风格返回 null，纯靠 tonal surface 分层
 * - OLED 纯黑或壁纸玻璃态下补细描边 / 抬高最低透明度，保证卡片边缘清晰可辨
 */
internal fun cardBorderOf(scheme: ColorScheme, tokens: MaaStyleTokens): BorderStroke? {
    val isPureBlack = scheme.isPureBlackSurface()
    val isGlass = scheme.background == Color.Transparent
    if (tokens.useTonalElevationOnly || tokens.cardBorderWidth <= 0.dp) {
        return when {
            isPureBlack -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.6f))
            isGlass -> BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outline.copy(alpha = 0.45f))
            else -> null
        }
    }
    val alpha = if (isPureBlack) tokens.cardBorderAlpha.coerceAtLeast(0.8f) else tokens.cardBorderAlpha
    return BorderStroke(tokens.cardBorderWidth, scheme.outline.copy(alpha = alpha))
}

internal fun paletteOf(
    style: ThemeStyle,
    dark: Boolean,
    customConfig: CustomThemeConfig = CustomThemeConfig.Default,
): MaaPalette = when (style) {
    ThemeStyle.DEFAULT -> if (dark) DarkMaaPalette else LightMaaPalette
    ThemeStyle.ARC -> if (dark) ArcDarkMaaPalette else ArcLightMaaPalette
    ThemeStyle.WARM_PAPER -> if (dark) WarmPaperDarkMaaPalette else WarmPaperLightMaaPalette
    ThemeStyle.CUSTOM -> customPaletteOf(customConfig, dark = dark)
}

@Composable
fun MaaFwTheme(
    themeStyle: ThemeStyle = ThemeStyle.DEFAULT,
    darkTheme: Boolean = isSystemInDarkTheme(),
    /** 只在 [darkTheme] 时生效 */
    pureBlack: Boolean = false,
    customThemeConfig: CustomThemeConfig = CustomThemeConfig.Default,
    content: @Composable () -> Unit
) {
    val styleTokens = styleTokensOf(themeStyle, customThemeConfig)
    val colorScheme = colorSchemeOf(themeStyle, darkTheme, pureBlack, customThemeConfig)
    val palette = paletteOf(themeStyle, darkTheme, customThemeConfig)
    val typography = typographyOf(themeStyle, customThemeConfig)
    val reduceMotion = rememberReduceMotion()

    CompositionLocalProvider(
        LocalMaaPalette provides palette,
        LocalMaaStyleTokens provides styleTokens,
        LocalThemeStyle provides themeStyle,
        LocalOpaqueColorScheme provides colorScheme,
        LocalReduceMotion provides reduceMotion,
    ) {
        MaterialTheme(
            colorScheme = colorScheme,
            typography = typography,
            shapes = shapesOf(styleTokens),
        ) {
            // 必须放在 MaterialTheme 里面：它会把 LocalIndication 换成 ripple()，放外层等于没设。
            // foundation 层 clickable / selectable / toggleable 由此统一用 MaaPressIndication，
            // 不再借原生 ripple 的宿主视图池（按下反馈会串到别的组件上，见 MaaPressIndication）
            CompositionLocalProvider(LocalIndication provides MaaPressIndication(), content = content)
        }
    }
}

/** 有自定义背景时卡片与各级 surface 的不透明度 */
const val GLASS_SURFACE_ALPHA = 0.82f

/**
 * 玻璃配色（移植自 MaaMeow）：页面底透明露出背景图，各级 surface 半透，前景 on* 色保持不透明
 */
fun ColorScheme.toGlass(surfaceAlpha: Float = GLASS_SURFACE_ALPHA): ColorScheme = copy(
    background = Color.Transparent,
    surface = surface.copy(alpha = surfaceAlpha),
    surfaceVariant = surfaceVariant.copy(alpha = surfaceAlpha),
    surfaceBright = surfaceBright.copy(alpha = surfaceAlpha),
    surfaceDim = surfaceDim.copy(alpha = surfaceAlpha),
    surfaceContainer = surfaceContainer.copy(alpha = surfaceAlpha),
    surfaceContainerLowest = surfaceContainerLowest.copy(alpha = surfaceAlpha),
    surfaceContainerLow = surfaceContainerLow.copy(alpha = surfaceAlpha),
    surfaceContainerHigh = surfaceContainerHigh.copy(alpha = surfaceAlpha),
    surfaceContainerHighest = surfaceContainerHighest.copy(alpha = surfaceAlpha),
)

/**
 * 在玻璃作用域里恢复不透明配色
 *
 * 弹窗与 sheet 另开窗口，底下是别的页面而不是背景图，半透只会把下层文字透出来。
 * 不在玻璃作用域里时是无副作用的透传
 */
@Composable
fun OpaqueTheme(content: @Composable () -> Unit) {
    val opaque = LocalOpaqueColorScheme.current
    if (opaque == null || opaque === MaterialTheme.colorScheme) {
        content()
    } else {
        ProvideColorScheme(opaque, content)
    }
}

/**
 * 换一套配色重新套 MaterialTheme，排版与形状照旧
 *
 * MaterialTheme 会把 LocalIndication 换回 ripple，这里要再压回 [MaaPressIndication]；
 * 内容色同步成新配色的 onSurface
 */
@Composable
fun ProvideColorScheme(scheme: ColorScheme, content: @Composable () -> Unit) {
    MaterialTheme(colorScheme = scheme, typography = MaterialTheme.typography, shapes = MaterialTheme.shapes) {
        CompositionLocalProvider(
            LocalIndication provides MaaPressIndication(),
            LocalContentColor provides scheme.onSurface,
            content = content,
        )
    }
}
