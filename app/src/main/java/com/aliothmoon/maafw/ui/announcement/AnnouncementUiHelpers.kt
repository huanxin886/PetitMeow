package com.aliothmoon.maafw.ui.announcement

import android.content.Context
import android.content.Intent
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.OpenInBrowser
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.res.stringResource
import androidx.core.net.toUri
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.announcement.AnnouncementRules
import com.aliothmoon.maafw.announcement.AnnouncementSeverity
import com.aliothmoon.maafw.announcement.AnnouncementSyncError
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.stripNoticeInlineMarkup
import timber.log.Timber
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale

private val ANNOUNCEMENT_TIME_FORMATTER: DateTimeFormatter =
    DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm", Locale.US)

private val MARKDOWN_STRIP_RE = Regex("""[#>*_`~\[\]()]+""")

@Composable
internal fun announcementSeverityLabel(severity: AnnouncementSeverity): String = stringResource(
    when (severity) {
        AnnouncementSeverity.CRITICAL -> R.string.announcement_severity_critical
        AnnouncementSeverity.WARNING -> R.string.announcement_severity_warning
        AnnouncementSeverity.INFO -> R.string.announcement_severity_info
    },
)

@Composable
internal fun announcementSeverityTone(severity: AnnouncementSeverity): MaaTone = when (severity) {
    AnnouncementSeverity.CRITICAL -> MaaTone(
        content = MaterialTheme.colorScheme.error,
        container = MaterialTheme.colorScheme.errorContainer,
    )
    AnnouncementSeverity.WARNING -> MaaTheme.palette.warning
    AnnouncementSeverity.INFO -> MaaTheme.palette.neutral
}

@Composable
internal fun announcementSyncErrorText(error: AnnouncementSyncError?): String = stringResource(
    when (error) {
        AnnouncementSyncError.RESPONSE_TOO_LARGE -> R.string.announcement_error_too_large
        AnnouncementSyncError.INVALID_SCHEMA -> R.string.announcement_error_schema
        AnnouncementSyncError.UNTRUSTED_ENDPOINT -> R.string.announcement_error_untrusted
        AnnouncementSyncError.HTTP_ERROR -> R.string.announcement_error_http
        AnnouncementSyncError.NETWORK, null -> R.string.announcement_error_network
    },
)

/** 将公告毫秒时间戳或 ISO-8601 字符串格式化为本机时区的紧凑日期时间。 */
internal fun formatAnnouncementTimestamp(epochMs: Long?, fallbackIso: String = ""): String {
    val resolvedMs = epochMs ?: AnnouncementRules.parseIsoEpochMs(fallbackIso)
    if (resolvedMs == null) return fallbackIso.take(16)
    return runCatching {
        Instant.ofEpochMilli(resolvedMs)
            .atZone(ZoneId.systemDefault())
            .format(ANNOUNCEMENT_TIME_FORMATTER)
    }.getOrDefault(fallbackIso.take(16))
}

/** 从 Markdown 正文生成卡片摘要兜底文本（自动剥离颜色/炫彩/下划线/高亮及常见 Markdown 标记）。 */
internal fun excerptFromMarkdown(markdown: String, maxChars: Int = 120): String {
    val flattened = markdown
        .lineSequence()
        .map { stripNoticeInlineMarkup(it.trim()) }
        .filter { it.isNotEmpty() }
        .joinToString(" ")
        .replace(MARKDOWN_STRIP_RE, "")
        .replace(Regex("""\s+"""), " ")
        .trim()
    return if (flattened.length <= maxChars) flattened else "${flattened.take(maxChars - 1)}…"
}

/** 仅允许经严格规整后的合法 HTTPS URL 触发跳转；受信域名直跳，外部域名回传给二次确认弹窗。 */
internal fun dispatchAnnouncementUrl(
    context: Context,
    rawUrl: String,
    onRequireConfirmation: (PendingExternalUrl) -> Unit,
) {
    val canonical = AnnouncementRules.canonicalizeHttpsUrl(rawUrl) ?: return
    if (AnnouncementRules.isTrustedActionDomain(canonical)) {
        openAnnouncementBrowserUrl(context, canonical)
        return
    }
    val host = AnnouncementRules.extractHttpsHost(canonical) ?: return
    onRequireConfirmation(PendingExternalUrl(host = host, url = canonical))
}

internal fun openAnnouncementBrowserUrl(context: Context, url: String) {
    val canonical = AnnouncementRules.canonicalizeHttpsUrl(url) ?: return
    val intent = Intent(Intent.ACTION_VIEW, canonical.toUri()).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { context.startActivity(intent) }
        .onFailure { Timber.w(it, "No activity handles announcement link %s", canonical) }
}

internal data class PendingExternalUrl(
    val host: String,
    val url: String,
)

/** 外部非受信域名跳转前的显式主机名确认弹窗，防止钓鱼或意外外跳。 */
@Composable
internal fun AnnouncementExternalUrlConfirmDialog(
    pending: PendingExternalUrl,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    MaaPromptDialog(
        title = stringResource(R.string.announcement_external_link_title),
        message = stringResource(R.string.announcement_external_link_message_fmt, pending.host, pending.url),
        icon = Icons.Outlined.OpenInBrowser,
        confirmText = stringResource(R.string.announcement_external_link_continue),
        onConfirm = onConfirm,
        dismissText = stringResource(R.string.dialog_cancel),
        onDismissRequest = onDismiss,
        dismissOnOutsideClick = true,
    )
}
