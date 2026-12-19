package com.aliothmoon.maafw.theme

import androidx.compose.runtime.Immutable
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp

/**
 * 与 [ThemeStyle] 无关的静态尺寸：间距、图标、描边、透明度
 * 圆角与卡片 elevation 随风格变，见 [MaaStyleTokens] / [MaaTheme.style]
 */
object MaaDesignTokens {

    object Spacing {
        val xxs: Dp = 2.dp

        /** 介于 [xxs] 与 [xs]：紧凑行竖直内边距等「再收一档又不贴死」 */
        val xxsLg: Dp = 3.dp

        val xs: Dp = 4.dp
        val sm: Dp = 8.dp
        val md: Dp = 12.dp
        val lg: Dp = 16.dp
        val xl: Dp = 20.dp

        /** 自绘对话框的内边距：比 [xl] 再松一档，与 M3 弹窗的 24dp 对齐 */
        val xxl: Dp = 24.dp
    }

    /**
     * DEFAULT 风格的圆角档；Composable 内优先 [MaaTheme.style].radii，
     * 仅非组合上下文或默认参数回落时用这里
     */
    object CornerRadius {
        val card: Dp = DefaultStyleTokens.radii.card
        val button: Dp = DefaultStyleTokens.radii.button
        val inner: Dp = DefaultStyleTokens.radii.inner
        val segment: Dp = DefaultStyleTokens.radii.segment
    }

    object Separator {
        val thickness: Dp = 0.5.dp
    }

    /** 描边宽度；分隔线用 [Separator] */
    object Border {
        /** 选中态卡片 */
        val selected: Dp = 1.dp

        /** 单选标记的圈 */
        val marker: Dp = 2.dp

        /** 与 [IconSize.sm] 同大的行内转圈；M3 默认 4dp 在这个尺寸下糊成一团 */
        val spinner: Dp = 2.dp
    }

    /**
     * 图标绘制尺寸；不要在 `Modifier.size(N.dp)` 上拍裸数
     * 新场景对不上现有档时，先在这里加档并写清用途
     */
    object IconSize {
        /** badge 与选中标记里的图标 */
        val xs: Dp = 12.dp

        /** 行内装饰图标，与 bodyLarge / labelLarge 并排 */
        val sm: Dp = 16.dp

        /** IconButton 与按钮前置图标的标准档 */
        val md: Dp = 20.dp

        /** 顶替勾选框的圆形标记：圆要比 18dp 的方框大一圈，看着才一样大 */
        val checkboxMark: Dp = 24.dp

        /** 设置列表行首的单色图标（对齐 MaaMeow 的 SettingIcon）：比按钮图标大一圈，单独一列时才压得住标题 */
        val rowLeading: Dp = 22.dp

        /** 卡片内的占位插画 */
        val lg: Dp = 32.dp

        /** 整屏空状态与错误态插画 */
        val xl: Dp = 44.dp

        /** 分组色点：chip 内 */
        val dotSm: Dp = 6.dp

        /** 分组色点：列表分组头 */
        val dotMd: Dp = 8.dp
    }

    /**
     * 行的固定高度；只在「同一列表里各行尾控件高矮不一」时用来压平
     * 尾控件本身也要跟着定高，否则行定住了、控件内部仍按自己的最小高撑
     */
    object RowHeight {
        /** 尾部挂 TextButton 的紧凑信息行：M3 按钮最小高 40dp，连着摞几行太散 */
        val compact: Dp = 32.dp

        /** 设置列表的一行：标准行档（§2），开关、箭头、纯文字几种行尾放在一起高度齐 */
        val setting: Dp = 56.dp
    }

    /** 按钮高度；首页服务操作那排主按钮的大号档，对齐 MaaMeow 的 52dp */
    object ButtonHeight {
        val prominent: Dp = 52.dp
    }

    /** 图标外面那层圆或圆角方容器；内部图标仍取 [IconSize] */
    object IconContainer {
        /** 单选标记的圈 */
        val xs: Dp = 20.dp

        /** 行尾的展开/收起圆钮 */
        val sm: Dp = 28.dp

        /** 行首的主图标底 */
        val md: Dp = 32.dp

        /** 行内图标按钮的可视区，与 M3 IconButton 一致 */
        val lg: Dp = 40.dp
    }

    /**
     * DEFAULT 卡片度量；elevation 随风格变时用 [MaaTheme.style]
     * innerPadding / dragElevation 两风格共用
     */
    object Card {
        val elevation: Dp = DefaultStyleTokens.cardElevation
        val dragElevation: Dp = DefaultStyleTokens.dragElevation
        val innerPadding: Dp = DefaultStyleTokens.cardInnerPadding
    }

    object Alpha {
        /** 不可交互的卡片整体压暗 */
        const val disabled = 0.5f

        /** 锁定时的文字与图标 */
        const val disabledContent = 0.4f

        /** 次要说明文字 */
        const val secondary = 0.7f
    }

    object Sheet {
        /** 全部 modal sheet 统一固定高度：屏幕的 3/4 */
        const val heightFraction = 0.75f
    }

    /**
     * 前台悬浮窗专用密度；对齐 MaaMeow ExpandedControlPanel（12 外框、4/6 行垫、36 底栏）
     * 再收一档：窗是屏宽 85% × 屏高 60%，任务页那套 40dp 按钮和内容卡会把左栏撑满
     */
    object Overlay {
        val pad: Dp = 8.dp
        val gap: Dp = 6.dp
        val row: Dp = 28.dp
        val bar: Dp = 32.dp
        val iconHit: Dp = 24.dp

        /**
         * M3 Checkbox 画布 20 + 两侧 2 padding；再小会溢出贴上同行文字
         */
        val checkbox: Dp = 24.dp

        val field: Dp = 32.dp
        val leftMax: Dp = 156.dp

        /** 相对 M3 Switch 轨道 52×32，压进 overlay 行高 */
        const val switchScale = 0.7f

        val switchTrackWidth: Dp = 52.dp
        val switchTrackHeight: Dp = 32.dp
    }
}

/** 主页底部导航栏形态，随 [ThemeStyle] 切换 */
enum class MaaNavBarStyle {
    /** 经典通栏平铺 + 顶部分隔线（DEFAULT） */
    CLASSIC_FLAT,
    /** Arc 精密底栏：0.5dp 极细顶线 + 激活项顶部 2dp 蓝条指示，无浮层投影 */
    ARC_RAIL,
}

/** 布局与表面分层哲学：决定主信息区是经典包卡还是平铺账本 */
enum class MaaSurfacePhilosophy {
    /** 经典默认风格：各区块统一用带 0.5dp 描边 + 1dp 投影的卡片包裹 */
    CLASSIC_CARDS,
    /** Arc 风格：主数据与列表直接平铺于底色，靠明度差与 0.5dp 横线分层；次级卡片用底色区分不叠描边 */
    ARC_FLAT_LEDGER,
}

/** 随 [ThemeStyle] 变化的信息密度与排版节奏 */
@Immutable
data class MaaLayoutMetrics(
    val pageHorizontalPadding: Dp,
    val sectionSpacing: Dp,
    val itemSpacing: Dp,
    val cardPaddingHorizontal: Dp,
    val cardPaddingVertical: Dp,
    val hairlineThickness: Dp,
    val minInlineLabelSp: Float,
)

/** 随 [ThemeStyle] 变化的克制动效 Token（受控时序 + 临界阻尼零回弹） */
@Immutable
data class MaaMotionTokens(
    val pressScale: Float,
    val pressDurationMs: Int,
    val enterDurationMs: Int,
    val exitDurationMs: Int,
    val sheetDurationMs: Int,
    val springDamping: Float,
    val springStiffness: Float,
    val gestureSpringDamping: Float,
    val gestureSpringStiffness: Float,
    val enableStaggerEntrance: Boolean,
)

val DefaultLayoutMetrics = MaaLayoutMetrics(
    pageHorizontalPadding = 16.dp,
    sectionSpacing = 12.dp,
    itemSpacing = 8.dp,
    cardPaddingHorizontal = 16.dp,
    cardPaddingVertical = 16.dp,
    hairlineThickness = MaaDesignTokens.Separator.thickness,
    minInlineLabelSp = 10.5f,
)

val ArcLayoutMetrics = MaaLayoutMetrics(
    pageHorizontalPadding = 20.dp,
    sectionSpacing = 20.dp,
    itemSpacing = 10.dp,
    cardPaddingHorizontal = 16.dp,
    cardPaddingVertical = 14.dp,
    hairlineThickness = MaaDesignTokens.Separator.thickness,
    minInlineLabelSp = 12f,
)

val DefaultMotionTokens = MaaMotionTokens(
    pressScale = 0.97f,
    pressDurationMs = 110,
    enterDurationMs = 300,
    exitDurationMs = 150,
    sheetDurationMs = 220,
    springDamping = 1.0f,
    springStiffness = 460f,
    gestureSpringDamping = 1.0f,
    gestureSpringStiffness = 460f,
    enableStaggerEntrance = false,
)

val ArcMotionTokens = MaaMotionTokens(
    pressScale = 0.975f,
    pressDurationMs = 100,
    enterDurationMs = 200,
    exitDurationMs = 140,
    sheetDurationMs = 220,
    springDamping = 1.0f,
    springStiffness = 460f,
    gestureSpringDamping = 0.85f,
    gestureSpringStiffness = 400f,
    enableStaggerEntrance = false,
)

/**
 * 随 [ThemeStyle] 变化的圆角档；间距/触控节奏按风格度量放在 [MaaStyleTokens]
 *
 * [navPill] 独立于 M3 `Shapes`：避免把大胶囊半径经 `Shapes.extraLarge` 漏进对话框把它压成椭圆
 */
@Immutable
data class MaaRadii(
    val card: Dp,
    val button: Dp,
    val inner: Dp,
    /** 分段按钮相邻侧；比 [inner] 更收 */
    val segment: Dp,
    /** 大容器（sheet / 对话框 / 大面板） */
    val large: Dp = card,
    /** 底栏指示胶囊 / 悬浮 dock 圆角 */
    val navPill: Dp = button,
)

/**
 * 随 [ThemeStyle] 变化的表面、间距与物理动效度量
 *
 * - DEFAULT：暖石蓝 + 略圆 + 卡片 1dp 轻投影
 * - ARC：Arc 精密视界（平铺账本 + 0 投影无描边底色分层 + 8/12dp 圆角 + 等宽数字 + 临界阻尼零弹动效）
 */
@Immutable
data class MaaStyleTokens(
    val radii: MaaRadii,
    val cardElevation: Dp,
    val dragElevation: Dp = 6.dp,
    val cardInnerPadding: Dp = 16.dp,
    val navBarStyle: MaaNavBarStyle = MaaNavBarStyle.CLASSIC_FLAT,
    val surfacePhilosophy: MaaSurfacePhilosophy = MaaSurfacePhilosophy.CLASSIC_CARDS,
    val layout: MaaLayoutMetrics = DefaultLayoutMetrics,
    val motion: MaaMotionTokens = DefaultMotionTokens,
    val cardBorderWidth: Dp = MaaDesignTokens.Separator.thickness,
    val cardBorderAlpha: Float = 1f,
    val useTonalElevationOnly: Boolean = false,
    val cardPaddingHorizontal: Dp = layout.cardPaddingHorizontal,
    val cardPaddingVertical: Dp = layout.cardPaddingVertical,
    val sectionSpacing: Dp = layout.sectionSpacing,
    val pressScale: Float = motion.pressScale,
    val springDamping: Float = motion.springDamping,
    val springStiffness: Float = motion.springStiffness,
    val useTabularFigures: Boolean = false,
    val showSheetHandle: Boolean = false,
) {
    val isArcFlatLedger: Boolean
        get() = surfacePhilosophy == MaaSurfacePhilosophy.ARC_FLAT_LEDGER
}

val DefaultStyleTokens = MaaStyleTokens(
    radii = MaaRadii(
        card = 12.dp,
        button = 10.dp,
        inner = 8.dp,
        segment = 4.dp,
        large = 12.dp,
        navPill = 10.dp,
    ),
    cardElevation = 1.dp,
    navBarStyle = MaaNavBarStyle.CLASSIC_FLAT,
    surfacePhilosophy = MaaSurfacePhilosophy.CLASSIC_CARDS,
    layout = DefaultLayoutMetrics,
    motion = DefaultMotionTokens,
    cardBorderWidth = MaaDesignTokens.Separator.thickness,
    cardBorderAlpha = 1f,
    useTonalElevationOnly = false,
    useTabularFigures = false,
    showSheetHandle = false,
)

/** Arc 精密视界风格：工具场景 8/12dp 圆角、0 阴影纯底色分层、20dp 宽松留白、tnum 等宽数字与零回弹物理阻尼 */
val ArcStyleTokens = MaaStyleTokens(
    radii = MaaRadii(
        card = 12.dp,
        button = 8.dp,
        inner = 8.dp,
        segment = 6.dp,
        large = 12.dp,
        navPill = 8.dp,
    ),
    cardElevation = 0.dp,
    dragElevation = 4.dp,
    cardInnerPadding = 16.dp,
    navBarStyle = MaaNavBarStyle.ARC_RAIL,
    surfacePhilosophy = MaaSurfacePhilosophy.ARC_FLAT_LEDGER,
    layout = ArcLayoutMetrics,
    motion = ArcMotionTokens,
    cardBorderWidth = 0.dp,
    cardBorderAlpha = 0f,
    useTonalElevationOnly = true,
    useTabularFigures = true,
    showSheetHandle = true,
)

/** Warm Paper 星屿暖纸风：三层暖纸微立体层级、0.75dp 细腻描边与等宽数字 */
val WarmPaperStyleTokens = MaaStyleTokens(
    radii = MaaRadii(
        card = 16.dp,
        button = 12.dp,
        inner = 10.dp,
        segment = 8.dp,
        large = 20.dp,
        navPill = 999.dp,
    ),
    cardElevation = 0.5.dp,
    dragElevation = 6.dp,
    cardInnerPadding = 16.dp,
    navBarStyle = MaaNavBarStyle.CLASSIC_FLAT,
    surfacePhilosophy = MaaSurfacePhilosophy.CLASSIC_CARDS,
    layout = DefaultLayoutMetrics,
    motion = DefaultMotionTokens,
    cardBorderWidth = 0.75.dp,
    cardBorderAlpha = 0.78f,
    useTonalElevationOnly = false,
    cardPaddingHorizontal = 16.dp,
    cardPaddingVertical = 14.dp,
    sectionSpacing = 12.dp,
    pressScale = 0.976f,
    springDamping = 1.0f,
    springStiffness = 460f,
    useTabularFigures = true,
    showSheetHandle = true,
)

fun styleTokensOf(
    style: ThemeStyle,
    customConfig: CustomThemeConfig = CustomThemeConfig.Default,
): MaaStyleTokens = when (style) {
    ThemeStyle.DEFAULT -> DefaultStyleTokens
    ThemeStyle.ARC -> ArcStyleTokens
    ThemeStyle.WARM_PAPER -> WarmPaperStyleTokens
    ThemeStyle.CUSTOM -> customStyleTokensOf(customConfig)
}
