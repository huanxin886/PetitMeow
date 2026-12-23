package com.aliothmoon.maafw.ui.components

import android.provider.Settings
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.TileMode
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.LinkAnnotation
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.TextLinkStyles
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.text.withLink
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.theme.MaaTheme

private const val RAINBOW_BASE_CYCLE_SECONDS = 3.0f
private const val RAINBOW_CYCLE_WIDTH_DP = 240f
private const val MAX_INLINE_NESTING_DEPTH = 5

/** 公告行内富文本配色表（随明暗主题与风格自动切换，保障语义色与炫彩流光均高对比可读）。 */
internal data class NoticeInlinePalette(
    val primary: Color,
    val codeBg: Color,
    val bold: Color,
    val red: Color,
    val orange: Color,
    val green: Color,
    val purple: Color,
    val gold: Color,
    val highlightBg: Color,
    val rainbowStops: List<Color>,
    val auroraStops: List<Color>,
    val goldflowStops: List<Color>,
    val rainbowCyclePx: Float = 640f,
) {
    companion object {
        fun fallback(
            primaryColor: Color,
            codeBgColor: Color,
            boldColor: Color,
            isDark: Boolean = false,
            rainbowCyclePx: Float = 640f,
        ): NoticeInlinePalette = NoticeInlinePalette(
            primary = primaryColor,
            codeBg = codeBgColor,
            bold = boldColor,
            red = if (isDark) Color(0xFFF87171) else Color(0xFFDC2626),
            orange = if (isDark) Color(0xFFFB923C) else Color(0xFFD97706),
            green = if (isDark) Color(0xFF34D399) else Color(0xFF059669),
            purple = if (isDark) Color(0xFFC084FC) else Color(0xFF7C3AED),
            gold = if (isDark) Color(0xFFFACC15) else Color(0xFFB45309),
            highlightBg = if (isDark) Color(0x55F59E0B) else Color(0x99FDE68A),
            rainbowStops = if (isDark) DARK_RAINBOW_STOPS else LIGHT_RAINBOW_STOPS,
            auroraStops = if (isDark) DARK_AURORA_STOPS else LIGHT_AURORA_STOPS,
            goldflowStops = if (isDark) DARK_GOLDFLOW_STOPS else LIGHT_GOLDFLOW_STOPS,
            rainbowCyclePx = rainbowCyclePx,
        )
    }
}

private val LIGHT_RAINBOW_STOPS = listOf(
    Color(0xFFDC2626),
    Color(0xFFEA580C),
    Color(0xFFCA8A04),
    Color(0xFF16A34A),
    Color(0xFF0284C7),
    Color(0xFF4F46E5),
    Color(0xFF9333EA),
    Color(0xFFDC2626),
)

private val DARK_RAINBOW_STOPS = listOf(
    Color(0xFFFF6B6B),
    Color(0xFFFFA94D),
    Color(0xFFFFD43B),
    Color(0xFF51CF66),
    Color(0xFF38BDF8),
    Color(0xFF818CF8),
    Color(0xFFE879F9),
    Color(0xFFFF6B6B),
)

private val LIGHT_AURORA_STOPS = listOf(
    Color(0xFF0891B2),
    Color(0xFF2563EB),
    Color(0xFF7C3AED),
    Color(0xFFDB2777),
    Color(0xFF0891B2),
)

private val DARK_AURORA_STOPS = listOf(
    Color(0xFF22D3EE),
    Color(0xFF60A5FA),
    Color(0xFFA78BFA),
    Color(0xFFF472B6),
    Color(0xFF22D3EE),
)

private val LIGHT_GOLDFLOW_STOPS = listOf(
    Color(0xFFB45309),
    Color(0xFFD97706),
    Color(0xFFEAB308),
    Color(0xFFF59E0B),
    Color(0xFFB45309),
)

private val DARK_GOLDFLOW_STOPS = listOf(
    Color(0xFFF59E0B),
    Color(0xFFFACC15),
    Color(0xFFFEF08A),
    Color(0xFFFB923C),
    Color(0xFFF59E0B),
)

@Composable
internal fun rememberNoticeInlinePalette(): NoticeInlinePalette {
    val scheme = MaterialTheme.colorScheme
    val maaPalette = MaaTheme.palette
    val density = LocalDensity.current
    val isDark = scheme.background.luminance() < 0.5f
    val cyclePx = with(density) { RAINBOW_CYCLE_WIDTH_DP.dp.toPx() }.coerceAtLeast(240f)
    return remember(scheme, maaPalette, isDark, cyclePx) {
        NoticeInlinePalette(
            primary = scheme.primary,
            codeBg = scheme.surfaceContainerHighest,
            bold = scheme.onSurface,
            red = scheme.error,
            orange = maaPalette.warning.content,
            green = maaPalette.success.content,
            purple = maaPalette.violet.content,
            gold = if (isDark) Color(0xFFFACC15) else Color(0xFFB45309),
            highlightBg = maaPalette.warning.container.copy(alpha = if (isDark) 0.58f else 0.80f),
            rainbowStops = if (isDark) DARK_RAINBOW_STOPS else LIGHT_RAINBOW_STOPS,
            auroraStops = if (isDark) DARK_AURORA_STOPS else LIGHT_AURORA_STOPS,
            goldflowStops = if (isDark) DARK_GOLDFLOW_STOPS else LIGHT_GOLDFLOW_STOPS,
            rainbowCyclePx = cyclePx,
        )
    }
}

/**
 * 仅当存在炫彩渐变标签且系统未关闭动画时按帧推进统一时钟 `State<Float>`（秒）；
 * 以 `State` 向下透传并仅在真正含炫彩标签的叶子文本内读取 `.value`，避免触发整个弹窗或静态块重组。
 */
@Composable
internal fun rememberNoticeRainbowTimeState(active: Boolean): State<Float> {
    val context = LocalContext.current
    val elapsedSecState = remember(active) { mutableFloatStateOf(0f) }
    LaunchedEffect(active) {
        if (!active) {
            elapsedSecState.floatValue = 0f
            return@LaunchedEffect
        }
        val scale = runCatching {
            Settings.Global.getFloat(context.contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f)
        }.getOrDefault(1f)
        if (scale <= 0f) {
            elapsedSecState.floatValue = 0f
            return@LaunchedEffect
        }
        var startNanos = -1L
        while (true) {
            withFrameNanos { frameNanos ->
                if (startNanos < 0L) startNanos = frameNanos
                elapsedSecState.floatValue = ((frameNanos - startNanos) / 1_000_000_000.0).toFloat()
            }
        }
    }
    return elapsedSecState
}

internal fun blockHasAnimatedColor(block: NoticeBlock): Boolean = when (block) {
    is NoticeBlock.Heading -> hasAnimatedNoticeColor(block.text)
    is NoticeBlock.Paragraph -> hasAnimatedNoticeColor(block.text)
    is NoticeBlock.BulletItem -> hasAnimatedNoticeColor(block.text)
    is NoticeBlock.Quote -> hasAnimatedNoticeColor(block.text)
    is NoticeBlock.RichFallback -> hasAnimatedNoticeColor(block.markdown)
    is NoticeBlock.Table -> block.headers.any(::hasAnimatedNoticeColor) ||
        block.rows.any { row -> row.any(::hasAnimatedNoticeColor) }
    is NoticeBlock.CodeBlock, NoticeBlock.Divider -> false
}

/**
 * 叶子级富文本节点：静态文本直接记忆 `AnnotatedString` 且不订阅时钟；仅含炫彩标签的文本节点按帧读取 `animTimeState.value`。
 */
@Composable
internal fun NoticeRichText(
    text: String,
    palette: NoticeInlinePalette,
    highlightDates: Boolean,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)? = null,
    animTimeState: State<Float>? = null,
    style: TextStyle,
    color: Color,
    modifier: Modifier = Modifier,
) {
    val isAnimated = remember(text) { hasAnimatedNoticeColor(text) }
    val styled = if (isAnimated) {
        val currentTime = animTimeState?.value ?: 0f
        buildNoticeInlineText(
            text = text,
            palette = palette,
            highlightDates = highlightDates,
            onExternalUrl = onExternalUrl,
            onInternalLink = onInternalLink,
            animTimeSec = currentTime,
        )
    } else {
        remember(text, palette, highlightDates, onExternalUrl, onInternalLink) {
            buildNoticeInlineText(
                text = text,
                palette = palette,
                highlightDates = highlightDates,
                onExternalUrl = onExternalUrl,
                onInternalLink = onInternalLink,
                animTimeSec = 0f,
            )
        }
    }
    Text(
        text = styled,
        style = style,
        color = color,
        modifier = modifier,
    )
}

/**
 * 可复用的在线公告 Markdown 正文渲染器：直接复用 [parseNoticeMarkdownBlocks] 与 [NoticeMarkdownBlockView]，
 * 强制关闭 `RichFallback`（绝不将远端不可信 Markdown 交给 `MaaMarkdown` / `HtmlPlugin` / `FileSchemeHandler`），
 * 确保 100% 外链均经受控的 [onExternalUrl] 回调校验。
 */
@Composable
fun AnnouncementMarkdownContent(
    markdown: String,
    modifier: Modifier = Modifier,
    onExternalUrl: ((String) -> Unit)? = null,
) {
    val context = LocalContext.current
    val blocks = remember(markdown) { parseNoticeMarkdownBlocks(markdown, allowRichFallback = false) }
    val hasAnimated = remember(blocks) { blocks.any(::blockHasAnimatedColor) }
    val inlinePalette = rememberNoticeInlinePalette()
    val animTimeState = rememberNoticeRainbowTimeState(hasAnimated)
    val bodyStyle = MaterialTheme.typography.bodyMedium.copy(
        fontSize = 15.sp,
        lineHeight = 24.sp,
    )
    val bodyColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.90f)
    val urlHandler: (String) -> Unit = remember(onExternalUrl, context) {
        onExternalUrl ?: { url: String ->
            com.aliothmoon.maafw.announcement.AnnouncementRules.canonicalizeHttpsUrl(url)?.let { safeUrl ->
                context.openExternalUrlSafe(safeUrl)
            }
            Unit
        }
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        blocks.forEach { block ->
            NoticeMarkdownBlockView(
                block = block,
                bodyStyle = bodyStyle,
                bodyColor = bodyColor,
                highlightDates = true,
                onExternalUrl = urlHandler,
                allowRichFallback = false,
                inlinePalette = inlinePalette,
                animTimeState = animTimeState,
            )
        }
    }
}

@Composable
internal fun NoticeMarkdownBlockView(
    block: NoticeBlock,
    bodyStyle: TextStyle,
    bodyColor: Color,
    highlightDates: Boolean,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)? = null,
    allowRichFallback: Boolean = true,
    inlinePalette: NoticeInlinePalette = rememberNoticeInlinePalette(),
    animTimeState: State<Float>? = null,
) {
    val colorScheme = MaterialTheme.colorScheme
    val primaryColor = inlinePalette.primary
    val codeBg = inlinePalette.codeBg
    val dividerColor = noticeSubtleDividerColor()
    val needsOwnClock = remember(block, animTimeState) { animTimeState == null && blockHasAnimatedColor(block) }
    // 无条件调用 @Composable，遵循 Compose slot table 位置记忆契约
    val ownAnimTimeState = rememberNoticeRainbowTimeState(needsOwnClock)
    val resolvedAnimTimeState = animTimeState ?: ownAnimTimeState

    when (block) {
        is NoticeBlock.Heading -> SelectionContainer {
            val (fontSize, lineHeight, topPad) = when (block.level) {
                1 -> Triple(19.sp, 26.sp, 2.dp)
                2 -> Triple(17.sp, 24.sp, 6.dp)
                else -> Triple(15.sp, 22.sp, 4.dp)
            }
            NoticeRichText(
                text = block.text,
                palette = inlinePalette,
                highlightDates = false,
                onExternalUrl = onExternalUrl,
                onInternalLink = onInternalLink,
                animTimeState = resolvedAnimTimeState,
                style = bodyStyle.copy(
                    fontSize = fontSize,
                    lineHeight = lineHeight,
                    fontWeight = FontWeight.Bold,
                ),
                color = colorScheme.onSurface,
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = topPad),
            )
        }

        is NoticeBlock.Paragraph -> SelectionContainer {
            NoticeRichText(
                text = block.text,
                palette = inlinePalette,
                highlightDates = highlightDates,
                onExternalUrl = onExternalUrl,
                onInternalLink = onInternalLink,
                animTimeState = resolvedAnimTimeState,
                style = bodyStyle,
                color = bodyColor,
                modifier = Modifier.fillMaxWidth(),
            )
        }

        is NoticeBlock.BulletItem -> SelectionContainer {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.Top,
            ) {
                Text(
                    text = block.marker,
                    style = bodyStyle.copy(fontWeight = FontWeight.SemiBold),
                    color = colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(start = 2.dp),
                )
                NoticeRichText(
                    text = block.text,
                    palette = inlinePalette,
                    highlightDates = highlightDates,
                    onExternalUrl = onExternalUrl,
                    onInternalLink = onInternalLink,
                    animTimeState = resolvedAnimTimeState,
                    style = bodyStyle,
                    color = bodyColor,
                    modifier = Modifier.weight(1f),
                )
            }
        }

        is NoticeBlock.Quote -> SelectionContainer {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(IntrinsicSize.Min),
            ) {
                Box(
                    modifier = Modifier
                        .width(3.dp)
                        .fillMaxHeight()
                        .heightIn(min = 18.dp)
                        .clip(RoundedCornerShape(2.dp))
                        .background(primaryColor.copy(alpha = 0.45f)),
                )
                Spacer(Modifier.width(10.dp))
                NoticeRichText(
                    text = block.text,
                    palette = inlinePalette,
                    highlightDates = highlightDates,
                    onExternalUrl = onExternalUrl,
                    onInternalLink = onInternalLink,
                    animTimeState = resolvedAnimTimeState,
                    style = bodyStyle.copy(fontSize = (bodyStyle.fontSize.value - 1f).sp),
                    color = colorScheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
            }
        }

        is NoticeBlock.CodeBlock -> SelectionContainer {
            Surface(
                shape = RoundedCornerShape(10.dp),
                color = codeBg.copy(alpha = 0.6f),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = block.code,
                    style = MaterialTheme.typography.bodySmall.copy(
                        fontFamily = FontFamily.Monospace,
                        fontSize = 12.sp,
                        lineHeight = 18.sp,
                    ),
                    color = bodyColor,
                    modifier = Modifier
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 12.dp, vertical = 10.dp),
                )
            }
        }

        is NoticeBlock.Table -> NoticeMarkdownTable(
            table = block,
            inlinePalette = inlinePalette,
            animTimeState = resolvedAnimTimeState,
            onExternalUrl = onExternalUrl,
            onInternalLink = onInternalLink,
        )

        NoticeBlock.Divider -> Box(
            modifier = Modifier
                .fillMaxWidth()
                .padding(vertical = 2.dp)
                .height(1.dp)
                .background(dividerColor),
        )

        is NoticeBlock.RichFallback -> if (allowRichFallback) {
            MaaMarkdown(
                text = block.markdown,
                style = bodyStyle,
                color = bodyColor,
            )
        } else {
            SelectionContainer {
                NoticeRichText(
                    text = block.markdown,
                    palette = inlinePalette,
                    highlightDates = highlightDates,
                    onExternalUrl = onExternalUrl,
                    onInternalLink = onInternalLink,
                    animTimeState = resolvedAnimTimeState,
                    style = bodyStyle,
                    color = bodyColor,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        }
    }
}

@Composable
private fun NoticeMarkdownTable(
    table: NoticeBlock.Table,
    inlinePalette: NoticeInlinePalette,
    animTimeState: State<Float>,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)?,
) {
    val colorScheme = MaterialTheme.colorScheme
    val borderColor = noticeSubtleDividerColor()
    val cellWidth: Dp = 156.dp
    val cellStyle = MaterialTheme.typography.bodySmall.copy(
        fontSize = 12.sp,
        lineHeight = 17.5.sp,
    )

    SelectionContainer {
        Surface(
            shape = RoundedCornerShape(10.dp),
            color = Color.Transparent,
            border = BorderStroke(1.dp, borderColor),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(
                modifier = Modifier.horizontalScroll(rememberScrollState()),
            ) {
                Row(
                    modifier = Modifier
                        .background(colorScheme.surfaceContainerHighest.copy(alpha = 0.72f))
                        .padding(vertical = 8.dp),
                ) {
                    table.headers.forEach { header ->
                        NoticeRichText(
                            text = header,
                            palette = inlinePalette,
                            highlightDates = false,
                            onExternalUrl = onExternalUrl,
                            onInternalLink = onInternalLink,
                            animTimeState = animTimeState,
                            style = cellStyle.copy(fontWeight = FontWeight.SemiBold),
                            color = colorScheme.onSurface,
                            modifier = Modifier
                                .width(cellWidth)
                                .padding(horizontal = 10.dp),
                        )
                    }
                }
                table.rows.forEach { row ->
                    Box(
                        modifier = Modifier
                            .width(cellWidth * table.headers.size)
                            .height(1.dp)
                            .background(borderColor),
                    )
                    Row(modifier = Modifier.padding(vertical = 8.dp)) {
                        row.forEach { cell ->
                            NoticeRichText(
                                text = cell,
                                palette = inlinePalette,
                                highlightDates = false,
                                onExternalUrl = onExternalUrl,
                                onInternalLink = onInternalLink,
                                animTimeState = animTimeState,
                                style = cellStyle,
                                color = colorScheme.onSurface.copy(alpha = 0.88f),
                                modifier = Modifier
                                    .width(cellWidth)
                                    .padding(horizontal = 10.dp),
                            )
                        }
                    }
                }
            }
        }
    }
}

private val INLINE_TOKEN_RE = Regex(
    """(`[^`\n]+`)|(\[[^\]\n]+]\([^)\s]+\))|($NOTICE_COLOR_TOKEN_PATTERN)|(\*\*[^*\n]+\*\*)|(__[^_\n]+__)|(\+\+[^\s+\n](?:[^+\n]*[^\s+\n])?\+\+)|(==[^\s=\n](?:[^=\n]*[^\s=\n])?==)|(~~[^~\n]+~~)|(\*[^*\n]+\*)|(https?://[^\s<>\])"']+)|((?<![\d.])(?:19|20)\d{2}[.\-/](?:0?[1-9]|1[0-2])[.\-/](?:0?[1-9]|[12]\d|3[01])(?![\d.]))""",
)

private val BARE_URL_RE = Regex("""https?://[^\s<>\])"']+""")

internal fun buildBareUrlText(
    text: String,
    primaryColor: Color,
    onExternalUrl: (String) -> Unit,
): AnnotatedString = buildAnnotatedString {
    var cursor = 0
    for (match in BARE_URL_RE.findAll(text)) {
        if (match.range.first > cursor) append(text.substring(cursor, match.range.first))
        val rawUrl = match.value
        val trimmedUrl = rawUrl.trimEnd('.', ',', ';', ':', ')')
        val linkStyle = TextLinkStyles(
            style = SpanStyle(color = primaryColor, textDecoration = TextDecoration.Underline),
        )
        withLink(LinkAnnotation.Clickable(tag = "url", styles = linkStyle) { onExternalUrl(trimmedUrl) }) {
            append(trimmedUrl)
        }
        if (trimmedUrl.length < rawUrl.length) {
            append(rawUrl.substring(trimmedUrl.length))
        }
        cursor = match.range.last + 1
    }
    if (cursor < text.length) append(text.substring(cursor))
}

internal fun buildNoticeInlineText(
    text: String,
    primaryColor: Color,
    codeBgColor: Color,
    boldColor: Color,
    highlightDates: Boolean,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)? = null,
    animTimeSec: Float = 0f,
): AnnotatedString = buildNoticeInlineText(
    text = text,
    palette = NoticeInlinePalette.fallback(
        primaryColor = primaryColor,
        codeBgColor = codeBgColor,
        boldColor = boldColor,
    ),
    highlightDates = highlightDates,
    onExternalUrl = onExternalUrl,
    onInternalLink = onInternalLink,
    animTimeSec = animTimeSec,
)

internal fun buildNoticeInlineText(
    text: String,
    palette: NoticeInlinePalette,
    highlightDates: Boolean,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)? = null,
    animTimeSec: Float = 0f,
): AnnotatedString = buildAnnotatedString {
    appendNoticeInline(
        text = text,
        palette = palette,
        highlightDates = highlightDates,
        onExternalUrl = onExternalUrl,
        onInternalLink = onInternalLink,
        animTimeSec = animTimeSec,
        inColoredSpan = false,
        depth = 0,
    )
}

private fun resolveColorSpanStyle(
    spec: NoticeColorSpec,
    palette: NoticeInlinePalette,
    animTimeSec: Float,
): SpanStyle = when (spec) {
    is NoticeColorSpec.Semantic -> {
        val color = when (spec.key) {
            "red" -> palette.red
            "orange", "amber", "warn" -> palette.orange
            "blue", "accent", "info" -> palette.primary
            "green", "ok" -> palette.green
            "purple" -> palette.purple
            "gold" -> palette.gold
            else -> palette.primary
        }
        SpanStyle(color = color)
    }

    is NoticeColorSpec.HexRgb -> SpanStyle(color = Color(0xFF000000L or spec.rgb24.toLong()))

    is NoticeColorSpec.Animated -> {
        val stops = when (spec.palette) {
            NoticeAnimatedPalette.RAINBOW -> palette.rainbowStops
            NoticeAnimatedPalette.AURORA -> palette.auroraStops
            NoticeAnimatedPalette.GOLDFLOW -> palette.goldflowStops
        }
        val cyclePx = palette.rainbowCyclePx.coerceAtLeast(240f)
        val rawPhase = ((animTimeSec * spec.speed) / RAINBOW_BASE_CYCLE_SECONDS) % 1f
        val phase = if (rawPhase < 0f) rawPhase + 1f else rawPhase
        // 负向平移起点配合 TileMode.Repeated，让渐变色带从左向右平滑无缝流动
        val shiftPx = -phase * cyclePx
        val brush = Brush.linearGradient(
            colors = stops,
            start = Offset(shiftPx, 0f),
            end = Offset(shiftPx + cyclePx, 0f),
            tileMode = TileMode.Repeated,
        )
        SpanStyle(brush = brush)
    }
}

private fun AnnotatedString.Builder.appendNoticeInline(
    text: String,
    palette: NoticeInlinePalette,
    highlightDates: Boolean,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)?,
    animTimeSec: Float,
    inColoredSpan: Boolean,
    depth: Int,
) {
    if (depth >= MAX_INLINE_NESTING_DEPTH) {
        append(text)
        return
    }
    var cursor = 0
    for (match in INLINE_TOKEN_RE.findAll(text)) {
        if (match.range.first > cursor) append(text.substring(cursor, match.range.first))
        val token = match.value
        when {
            // 1. 行内代码
            match.groups[1] != null -> {
                withStyle(
                    SpanStyle(
                        fontFamily = FontFamily.Monospace,
                        background = palette.codeBg.copy(alpha = 0.72f),
                        fontSize = 12.5.sp,
                    ),
                ) {
                    append(token.substring(1, token.length - 1))
                }
            }

            // 2. Markdown 链接
            match.groups[2] != null -> {
                val sep = token.indexOf("](")
                val label = token.substring(1, sep)
                val target = token.substring(sep + 2, token.length - 1)
                val isHttp = target.startsWith("https://", ignoreCase = true) ||
                    target.startsWith("http://", ignoreCase = true)
                when {
                    isHttp -> {
                        val linkStyle = TextLinkStyles(
                            style = SpanStyle(color = palette.primary, textDecoration = TextDecoration.Underline),
                        )
                        withLink(LinkAnnotation.Clickable("url", linkStyle) { onExternalUrl(target) }) {
                            append(label)
                        }
                    }

                    onInternalLink != null &&
                        (target.equals(FILE_LICENSE, ignoreCase = true) || target == "./$FILE_LICENSE") -> {
                        val linkStyle = TextLinkStyles(
                            style = SpanStyle(color = palette.primary, textDecoration = TextDecoration.Underline),
                        )
                        withLink(LinkAnnotation.Clickable("internal", linkStyle) { onInternalLink(target) }) {
                            append(label)
                        }
                    }

                    else -> append(label)
                }
            }

            // 3. 安全颜色 / 十六进制色值 / 炫彩流光标签 `{color:inner}`
            match.groups[3] != null -> {
                val parsed = NOTICE_COLOR_TAG_RE.matchEntire(token)
                val spec = parsed?.groupValues?.get(1)?.let(::parseNoticeColorSpec)
                val inner = parsed?.groupValues?.get(2)
                if (spec != null && inner != null) {
                    withStyle(resolveColorSpanStyle(spec, palette, animTimeSec)) {
                        appendNoticeInline(
                            text = inner,
                            palette = palette,
                            highlightDates = highlightDates,
                            onExternalUrl = onExternalUrl,
                            onInternalLink = onInternalLink,
                            animTimeSec = animTimeSec,
                            inColoredSpan = true,
                            depth = depth + 1,
                        )
                    }
                } else {
                    append(token)
                }
            }

            // 4 & 5. 加粗 `**...**` / `__...__`（位于彩色/炫彩包裹内时保留外层色值或流光 Brush）
            match.groups[4] != null || match.groups[5] != null -> {
                val boldStyle = if (inColoredSpan) {
                    SpanStyle(fontWeight = FontWeight.Bold)
                } else {
                    SpanStyle(fontWeight = FontWeight.Bold, color = palette.bold)
                }
                withStyle(boldStyle) {
                    appendNoticeInline(
                        text = token.substring(2, token.length - 2),
                        palette = palette,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        animTimeSec = animTimeSec,
                        inColoredSpan = inColoredSpan,
                        depth = depth + 1,
                    )
                }
            }

            // 6. 下划线 `++...++`
            match.groups[6] != null -> {
                withStyle(SpanStyle(textDecoration = TextDecoration.Underline)) {
                    appendNoticeInline(
                        text = token.substring(2, token.length - 2),
                        palette = palette,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        animTimeSec = animTimeSec,
                        inColoredSpan = inColoredSpan,
                        depth = depth + 1,
                    )
                }
            }

            // 7. 荧光高亮底纹 `==...==`
            match.groups[7] != null -> {
                withStyle(SpanStyle(background = palette.highlightBg, fontWeight = FontWeight.Medium)) {
                    appendNoticeInline(
                        text = token.substring(2, token.length - 2),
                        palette = palette,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        animTimeSec = animTimeSec,
                        inColoredSpan = inColoredSpan,
                        depth = depth + 1,
                    )
                }
            }

            // 8. 删除线 `~~...~~`
            match.groups[8] != null -> {
                withStyle(SpanStyle(textDecoration = TextDecoration.LineThrough)) {
                    appendNoticeInline(
                        text = token.substring(2, token.length - 2),
                        palette = palette,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        animTimeSec = animTimeSec,
                        inColoredSpan = inColoredSpan,
                        depth = depth + 1,
                    )
                }
            }

            // 9. 斜体 `*...*`
            match.groups[9] != null -> {
                withStyle(SpanStyle(fontStyle = FontStyle.Italic)) {
                    appendNoticeInline(
                        text = token.substring(1, token.length - 1),
                        palette = palette,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        animTimeSec = animTimeSec,
                        inColoredSpan = inColoredSpan,
                        depth = depth + 1,
                    )
                }
            }

            // 10. 裸 HTTPS/HTTP 链接
            match.groups[10] != null -> {
                val trimmedUrl = token.trimEnd('.', ',', ';', ':', ')')
                val linkStyle = TextLinkStyles(
                    style = SpanStyle(color = palette.primary, textDecoration = TextDecoration.Underline),
                )
                withLink(LinkAnnotation.Clickable("url", linkStyle) { onExternalUrl(trimmedUrl) }) {
                    append(trimmedUrl)
                }
                if (trimmedUrl.length < token.length) append(token.substring(trimmedUrl.length))
            }

            // 11. 日期自动高亮
            match.groups[11] != null -> {
                if (highlightDates && !inColoredSpan) {
                    withStyle(SpanStyle(color = palette.primary, textDecoration = TextDecoration.Underline)) {
                        append(token)
                    }
                } else {
                    append(token)
                }
            }

            else -> append(token)
        }
        cursor = match.range.last + 1
    }
    if (cursor < text.length) append(text.substring(cursor))
}
