package com.aliothmoon.maafw.ui.settings

import android.content.Context
import androidx.annotation.StringRes
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.update.UpdateCheckFailure
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

/** 统一字节大小格式化（B / KB / MB / GB），供热更进度、模型体积与资源清理复用。 */
internal fun formatTransferBytes(bytes: Long): String {
    val safe = bytes.coerceAtLeast(0L)
    if (safe < 1024L) return "$safe B"
    val kb = safe / 1024.0
    if (kb < 1024.0) return String.format(Locale.US, "%.1f KB", kb)
    val mb = kb / 1024.0
    if (mb < 1024.0) return String.format(Locale.US, "%.1f MB", mb)
    return String.format(Locale.US, "%.2f GB", mb / 1024.0)
}

/** 格式化下载进度（已知总大小时输出 `done / total`，否则仅输出已下载量）。 */
internal fun formatTransferProgress(done: Long, total: Long): String =
    if (total > 0L) "${formatTransferBytes(done)} / ${formatTransferBytes(total)}" else formatTransferBytes(done)

/** 统一获取资源管理中心弹窗与两个热更子区共享的原子写锁，防止同帧双点或跨区并发写入。 */
internal fun tryAcquireWriteLock(writeEnabled: Boolean, writeLock: AtomicBoolean, onWorkingChange: (Boolean) -> Unit): Boolean {
    if (!writeEnabled || !writeLock.compareAndSet(false, true)) return false
    onWorkingChange(true)
    return true
}

/** 释放共享原子写锁并复位弹窗忙碌态。 */
internal fun releaseWriteLock(writeLock: AtomicBoolean, onWorkingChange: (Boolean) -> Unit) {
    onWorkingChange(false)
    writeLock.set(false)
}

/** 统一拼接热更新/模型检查失败原因与动态细节文案（位于 `ui/` 渲染层）。 */
internal fun formatHotfixCheckFailure(context: Context, reason: UiText, detail: UiText?): String {
    val base = reason.resolve(context)
    val detailText = detail?.resolve(context)?.takeIf(String::isNotBlank)
    return if (detailText != null) context.getString(R.string.update_fail_with_detail, base, detailText) else base
}

internal fun formatHotfixCheckFailure(context: Context, reason: UpdateCheckFailure, detail: UiText?): String =
    formatHotfixCheckFailure(context, reason.message, detail)

/** 配置热更与 AI 模型热更共用的 Mirror酱 RID 输入保存行。 */
@Composable
internal fun MirrorChyanRidInputRow(
    ridInput: String,
    storedRid: String,
    enabled: Boolean,
    @StringRes labelRes: Int,
    @StringRes hintRes: Int,
    onValueChange: (String) -> Unit,
    onSave: () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        OutlinedTextField(
            value = ridInput,
            onValueChange = onValueChange,
            enabled = enabled,
            singleLine = true,
            label = { Text(stringResource(labelRes)) },
            placeholder = { Text(stringResource(hintRes)) },
            textStyle = MaterialTheme.typography.bodySmall,
            modifier = Modifier.weight(1f),
        )
        MaaOutlinedButton(
            onClick = onSave,
            enabled = enabled && ridInput.trim() != storedRid,
        ) {
            Text(stringResource(R.string.hotfix_btn_save_rid))
        }
    }
}

/** 配置热更包与 Mirror酱 模型合集包共用的候选提示与下载进度横幅。 */
@Composable
internal fun HotfixArchiveCandidateBanner(
    titleText: String,
    digestMissing: Boolean,
    @StringRes digestMissingRes: Int,
    @StringRes downloadingFmtRes: Int,
    downloadProgress: Pair<Long, Long>?,
) {
    val containerColor = if (digestMissing) MaterialTheme.colorScheme.errorContainer else MaterialTheme.colorScheme.tertiaryContainer
    val contentColor = if (digestMissing) MaterialTheme.colorScheme.onErrorContainer else MaterialTheme.colorScheme.onTertiaryContainer
    Surface(color = containerColor, shape = MaterialTheme.shapes.small, modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Text(text = titleText, style = MaterialTheme.typography.bodySmall, fontWeight = FontWeight.Medium, color = contentColor)
            if (digestMissing) {
                Text(
                    text = stringResource(digestMissingRes),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onErrorContainer,
                )
            }
            if (downloadProgress != null) {
                val (done, total) = downloadProgress
                if (total > 0L) {
                    LinearProgressIndicator(
                        progress = { (done.toFloat() / total.toFloat()).coerceIn(0f, 1f) },
                        modifier = Modifier.fillMaxWidth(),
                    )
                } else {
                    LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                }
                Text(
                    text = stringResource(downloadingFmtRes, formatTransferProgress(done, total)),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onTertiaryContainer,
                )
            }
        }
    }
}
