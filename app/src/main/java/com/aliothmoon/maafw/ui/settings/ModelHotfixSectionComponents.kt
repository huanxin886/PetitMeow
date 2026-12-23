package com.aliothmoon.maafw.ui.settings

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Checkbox
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.project.BuiltInModelCatalog
import com.aliothmoon.maafw.project.InstalledHotfixModelEntry
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.update.ModelBatchProgress
import com.aliothmoon.maafw.update.ModelUpdateCheckReport
import com.aliothmoon.maafw.update.ModelUpdateStatus
import com.aliothmoon.maafw.update.RemoteModelUpdateItem
import java.util.Locale

internal data class ModelRowUiItem(
    val id: String,
    val group: ModelHotfixGroup,
    val precision: String,
    val sizeBytes: Long,
    val installed: InstalledHotfixModelEntry?,
    val remote: RemoteModelUpdateItem?,
)

@Composable
internal fun ModelHotfixSummaryCard(installed: Map<String, InstalledHotfixModelEntry>) {
    val totalBytes = installed.values.sumOf { it.sizeBytes }
    Surface(
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        shape = MaterialTheme.shapes.small,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Text(
            text = if (installed.isEmpty()) {
                stringResource(R.string.model_hotfix_summary_bundled)
            } else {
                stringResource(
                    R.string.model_hotfix_summary_installed_fmt,
                    installed.size,
                    formatTransferBytes(totalBytes),
                )
            },
            style = MaterialTheme.typography.bodySmall,
            fontWeight = if (installed.isNotEmpty()) FontWeight.SemiBold else FontWeight.Normal,
            color = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
        )
    }
}

@Composable
internal fun ModelBatchProgressCard(progress: ModelBatchProgress) {
    Surface(
        color = MaterialTheme.colorScheme.tertiaryContainer,
        shape = MaterialTheme.shapes.small,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            LinearProgressIndicator(
                progress = {
                    if (progress.total > 0) (progress.done.toFloat() / progress.total.toFloat()).coerceIn(0f, 1f) else 0f
                },
                modifier = Modifier.fillMaxWidth(),
            )
            Text(
                text = stringResource(
                    R.string.model_hotfix_batch_progress_fmt,
                    progress.done,
                    progress.total,
                    progress.modelId,
                ),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onTertiaryContainer,
            )
        }
    }
}

@Composable
internal fun ModelHotfixItemRow(
    row: ModelRowUiItem,
    checked: Boolean,
    writeEnabled: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    onUpdateSingle: (RemoteModelUpdateItem) -> Unit,
    onRollbackSingle: (String) -> Unit,
) {
    val canSelect = row.remote?.isDownloadable == true
    val badgeRes = when {
        row.remote?.status == ModelUpdateStatus.INCOMPATIBLE_ABI -> R.string.model_hotfix_badge_incompatible_abi
        row.remote?.status == ModelUpdateStatus.UPDATE_AVAILABLE -> R.string.model_hotfix_badge_update_available
        row.installed != null -> R.string.model_hotfix_badge_hotfixed
        row.remote?.status == ModelUpdateStatus.UP_TO_DATE -> R.string.model_hotfix_badge_up_to_date
        else -> R.string.model_hotfix_badge_bundled
    }

    Surface(
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        shape = MaterialTheme.shapes.small,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = MaaDesignTokens.Spacing.xxs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Checkbox(
                checked = checked && canSelect,
                onCheckedChange = onCheckedChange,
                enabled = writeEnabled && canSelect,
            )
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = row.id,
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.Medium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                val sizeLabel = if (row.sizeBytes > 0L) " · ${formatTransferBytes(row.sizeBytes)}" else ""
                Text(
                    text = "${stringResource(groupLabelRes(row.group))} · ${row.precision.uppercase(Locale.US)}$sizeLabel · ${stringResource(badgeRes)}",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            if (row.remote != null && row.remote.isDownloadable) {
                TextButton(
                    onClick = { onUpdateSingle(row.remote) },
                    enabled = writeEnabled,
                ) {
                    Text(
                        text = stringResource(R.string.model_hotfix_btn_update_single),
                        style = MaterialTheme.typography.labelSmall,
                    )
                }
            }
            if (row.installed != null) {
                TextButton(
                    onClick = { onRollbackSingle(row.id) },
                    enabled = writeEnabled,
                ) {
                    Text(
                        text = stringResource(R.string.model_hotfix_btn_rollback_single),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
            }
        }
    }
}

internal fun buildModelRows(
    installed: Map<String, InstalledHotfixModelEntry>,
    report: ModelUpdateCheckReport?,
): List<ModelRowUiItem> {
    val rows = LinkedHashMap<String, ModelRowUiItem>()
    if (report != null) {
        for (item in report.items) {
            val inst = installed[item.id]
            rows[item.id] = ModelRowUiItem(
                id = item.id,
                group = item.group,
                precision = item.precision,
                sizeBytes = inst?.sizeBytes ?: item.sizeBytes,
                installed = inst,
                remote = item,
            )
        }
    } else {
        for (entry in BuiltInModelCatalog.STANDARD_ENTRIES) {
            val inst = installed[entry.id]
            rows[entry.id] = ModelRowUiItem(
                id = entry.id,
                group = entry.group,
                precision = entry.precision,
                sizeBytes = inst?.sizeBytes ?: 0L,
                installed = inst,
                remote = null,
            )
        }
    }
    for ((id, inst) in installed) {
        if (id !in rows) {
            rows[id] = ModelRowUiItem(
                id = inst.id,
                group = inst.parsedGroup,
                precision = inst.precision,
                sizeBytes = inst.sizeBytes,
                installed = inst,
                remote = null,
            )
        }
    }
    return rows.values.toList()
}

internal fun groupLabelRes(group: ModelHotfixGroup): Int = when (group) {
    ModelHotfixGroup.FISHING -> R.string.model_hotfix_group_fishing
    ModelHotfixGroup.WOODCUTTING -> R.string.model_hotfix_group_woodcutting
    ModelHotfixGroup.EXPLORE -> R.string.model_hotfix_group_explore
    ModelHotfixGroup.OCR -> R.string.model_hotfix_group_ocr
}

internal fun queryUriDisplayName(context: Context, uri: Uri): String {
    runCatching {
        context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
            if (cursor.moveToFirst()) {
                val idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                if (idx >= 0) {
                    val name = cursor.getString(idx)
                    if (!name.isNullOrBlank()) return name
                }
            }
        }
    }
    return uri.lastPathSegment?.substringAfterLast('/') ?: "model_pack.zip"
}
