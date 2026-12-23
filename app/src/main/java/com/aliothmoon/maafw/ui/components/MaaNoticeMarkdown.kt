package com.aliothmoon.maafw.ui.components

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
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.runtime.remember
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
    val bodyStyle = MaterialTheme.typography.bodyMedium.copy(
        fontSize = 15.sp,
        lineHeight = 24.sp,
    )
    val bodyColor = MaterialTheme.colorScheme.onSurface.copy(alpha = 0.90f)
    val urlHandler: (String) -> Unit = onExternalUrl ?: { url ->
        com.aliothmoon.maafw.announcement.AnnouncementRules.canonicalizeHttpsUrl(url)?.let { safeUrl ->
            context.openExternalUrlSafe(safeUrl)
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
) {
    val colorScheme = MaterialTheme.colorScheme
    val primaryColor = colorScheme.primary
    val codeBg = colorScheme.surfaceContainerHighest
    val dividerColor = noticeSubtleDividerColor()

    when (block) {
        is NoticeBlock.Heading -> SelectionContainer {
            val (fontSize, lineHeight, topPad) = when (block.level) {
                1 -> Triple(19.sp, 26.sp, 2.dp)
                2 -> Triple(17.sp, 24.sp, 6.dp)
                else -> Triple(15.sp, 22.sp, 4.dp)
            }
            Text(
                text = buildNoticeInlineText(
                    text = block.text,
                    primaryColor = primaryColor,
                    codeBgColor = codeBg,
                    boldColor = colorScheme.onSurface,
                    highlightDates = false,
                    onExternalUrl = onExternalUrl,
                    onInternalLink = onInternalLink,
                ),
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
            Text(
                text = buildNoticeInlineText(
                    text = block.text,
                    primaryColor = primaryColor,
                    codeBgColor = codeBg,
                    boldColor = colorScheme.onSurface,
                    highlightDates = highlightDates,
                    onExternalUrl = onExternalUrl,
                    onInternalLink = onInternalLink,
                ),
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
                Text(
                    text = buildNoticeInlineText(
                        text = block.text,
                        primaryColor = primaryColor,
                        codeBgColor = codeBg,
                        boldColor = colorScheme.onSurface,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                    ),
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
                Text(
                    text = buildNoticeInlineText(
                        text = block.text,
                        primaryColor = primaryColor,
                        codeBgColor = codeBg,
                        boldColor = colorScheme.onSurface,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                    ),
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
                Text(
                    text = buildNoticeInlineText(
                        text = block.markdown,
                        primaryColor = primaryColor,
                        codeBgColor = codeBg,
                        boldColor = colorScheme.onSurface,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                    ),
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
                        Text(
                            text = buildNoticeInlineText(
                                text = header,
                                primaryColor = colorScheme.primary,
                                codeBgColor = colorScheme.surfaceContainerHighest,
                                boldColor = colorScheme.onSurface,
                                highlightDates = false,
                                onExternalUrl = onExternalUrl,
                                onInternalLink = onInternalLink,
                            ),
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
                            Text(
                                text = buildNoticeInlineText(
                                    text = cell,
                                    primaryColor = colorScheme.primary,
                                    codeBgColor = colorScheme.surfaceContainerHighest,
                                    boldColor = colorScheme.onSurface,
                                    highlightDates = false,
                                    onExternalUrl = onExternalUrl,
                                    onInternalLink = onInternalLink,
                                ),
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
    """(`[^`\n]+`)|(\[[^\]\n]+]\([^)\s]+\))|(\*\*[^*\n]+\*\*)|(__[^_\n]+__)|(~~[^~\n]+~~)|(\*[^*\n]+\*)|(https?://[^\s<>\])"']+)|((?<![\d.])(?:19|20)\d{2}[.\-/](?:0?[1-9]|1[0-2])[.\-/](?:0?[1-9]|[12]\d|3[01])(?![\d.]))""",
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
): AnnotatedString = buildAnnotatedString {
    appendNoticeInline(
        text = text,
        primaryColor = primaryColor,
        codeBgColor = codeBgColor,
        boldColor = boldColor,
        highlightDates = highlightDates,
        onExternalUrl = onExternalUrl,
        onInternalLink = onInternalLink,
        depth = 0,
    )
}

private fun AnnotatedString.Builder.appendNoticeInline(
    text: String,
    primaryColor: Color,
    codeBgColor: Color,
    boldColor: Color,
    highlightDates: Boolean,
    onExternalUrl: (String) -> Unit,
    onInternalLink: ((String) -> Unit)?,
    depth: Int,
) {
    if (depth >= 3) {
        append(text)
        return
    }
    var cursor = 0
    for (match in INLINE_TOKEN_RE.findAll(text)) {
        if (match.range.first > cursor) append(text.substring(cursor, match.range.first))
        val token = match.value
        when {
            match.groups[1] != null -> {
                withStyle(
                    SpanStyle(
                        fontFamily = FontFamily.Monospace,
                        background = codeBgColor.copy(alpha = 0.72f),
                        fontSize = 12.5.sp,
                    ),
                ) {
                    append(token.substring(1, token.length - 1))
                }
            }

            match.groups[2] != null -> {
                val sep = token.indexOf("](")
                val label = token.substring(1, sep)
                val target = token.substring(sep + 2, token.length - 1)
                val isHttp = target.startsWith("https://", ignoreCase = true) ||
                    target.startsWith("http://", ignoreCase = true)
                when {
                    isHttp -> {
                        val linkStyle = TextLinkStyles(
                            style = SpanStyle(color = primaryColor, textDecoration = TextDecoration.Underline),
                        )
                        withLink(LinkAnnotation.Clickable("url", linkStyle) { onExternalUrl(target) }) {
                            append(label)
                        }
                    }

                    onInternalLink != null &&
                        (target.equals(FILE_LICENSE, ignoreCase = true) || target == "./$FILE_LICENSE") -> {
                        val linkStyle = TextLinkStyles(
                            style = SpanStyle(color = primaryColor, textDecoration = TextDecoration.Underline),
                        )
                        withLink(LinkAnnotation.Clickable("internal", linkStyle) { onInternalLink(target) }) {
                            append(label)
                        }
                    }

                    else -> append(label)
                }
            }

            match.groups[3] != null || match.groups[4] != null -> {
                withStyle(SpanStyle(fontWeight = FontWeight.Bold, color = boldColor)) {
                    appendNoticeInline(
                        text = token.substring(2, token.length - 2),
                        primaryColor = primaryColor,
                        codeBgColor = codeBgColor,
                        boldColor = boldColor,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        depth = depth + 1,
                    )
                }
            }

            match.groups[5] != null -> {
                withStyle(SpanStyle(textDecoration = TextDecoration.LineThrough)) {
                    appendNoticeInline(
                        text = token.substring(2, token.length - 2),
                        primaryColor = primaryColor,
                        codeBgColor = codeBgColor,
                        boldColor = boldColor,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        depth = depth + 1,
                    )
                }
            }

            match.groups[6] != null -> {
                withStyle(SpanStyle(fontStyle = FontStyle.Italic)) {
                    appendNoticeInline(
                        text = token.substring(1, token.length - 1),
                        primaryColor = primaryColor,
                        codeBgColor = codeBgColor,
                        boldColor = boldColor,
                        highlightDates = highlightDates,
                        onExternalUrl = onExternalUrl,
                        onInternalLink = onInternalLink,
                        depth = depth + 1,
                    )
                }
            }

            match.groups[7] != null -> {
                val trimmedUrl = token.trimEnd('.', ',', ';', ':', ')')
                val linkStyle = TextLinkStyles(
                    style = SpanStyle(color = primaryColor, textDecoration = TextDecoration.Underline),
                )
                withLink(LinkAnnotation.Clickable("url", linkStyle) { onExternalUrl(trimmedUrl) }) {
                    append(trimmedUrl)
                }
                if (trimmedUrl.length < token.length) append(token.substring(trimmedUrl.length))
            }

            match.groups[8] != null -> {
                if (highlightDates) {
                    withStyle(SpanStyle(color = primaryColor, textDecoration = TextDecoration.Underline)) {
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
