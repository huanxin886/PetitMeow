package com.aliothmoon.maafw.ui.settings

import android.content.Context
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.layout.Column
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.dataset.DatasetExport
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.CardCollapse
import com.aliothmoon.maafw.ui.components.CardExpand
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import java.util.Locale
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

private fun datasetRoot(context: Context) = context.filesDir.resolve("datasets")

private fun formatBytes(bytes: Long): String = when {
    bytes >= 1024L * 1024L * 1024L -> String.format(Locale.US, "%.1f GB", bytes / 1024.0 / 1024.0 / 1024.0)
    bytes >= 1024L * 1024L -> String.format(Locale.US, "%.1f MB", bytes / 1024.0 / 1024.0)
    bytes >= 1024L -> String.format(Locale.US, "%.0f KB", bytes / 1024.0)
    else -> "$bytes B"
}

/**
 * 遥测二级优化开关（「帮助我们优化……」）展开区域内的透明缓存管理入口：
 * 不再设立独立采集开关，仅提供「本地已采集样本数 / 一键导出 ZIP / 清空本地缓存」可见可控管理。
 * 所有截帧先在私有 `.staging/` 完成 UID 涂黑与压缩后再原子移入 `pending/`。
 */
@Composable
fun RuntimeCaptureCacheControls(
    expanded: Boolean,
    refreshKey: Any?,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val rootDir = remember(context) { datasetRoot(context) }
    var summary by remember { mutableStateOf(DatasetSummary(files = 0, bytes = 0L, runs = 0)) }
    var clearConfirm by remember { mutableStateOf(false) }
    var message by remember { mutableStateOf<String?>(null) }

    suspend fun refresh() {
        summary = withContext(MaaDispatchers.IO) {
            val store = DatasetCaptureStore(rootDir)
            val runs = store.pendingRuns()
            DatasetSummary(
                files = runs.sumOf { it.files },
                bytes = runs.sumOf { it.bytes },
                runs = runs.size,
            )
        }
    }

    LaunchedEffect(expanded, refreshKey) { refresh() }

    val exportLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.CreateDocument("application/zip"),
    ) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        scope.launch {
            val result = runCatching { DatasetExport.export(context, rootDir, uri) }.getOrNull()
            message = if (result == null) {
                context.getString(R.string.settings_dataset_export_failed)
            } else {
                context.getString(R.string.settings_dataset_exported, result.files, formatBytes(result.bytes))
            }
            refresh()
        }
    }

    val showPanel = expanded || summary.files > 0
    AnimatedVisibility(
        visible = showPanel,
        enter = CardExpand,
        exit = CardCollapse,
    ) {
        Column(modifier = modifier) {
            MaaSettingNavRow(
                title = stringResource(R.string.settings_dataset_export),
                icon = MaaIcons.Download,
                description = if (summary.files > 0) {
                    stringResource(
                        R.string.settings_dataset_usage,
                        summary.files,
                        formatBytes(summary.bytes),
                    )
                } else {
                    stringResource(R.string.settings_dataset_empty)
                },
                enabled = summary.files > 0,
                onClick = { exportLauncher.launch("petitmeow-runtime-capture.zip") },
            )
            if (summary.files > 0) {
                MaaSettingNavRow(
                    title = stringResource(R.string.settings_dataset_clear),
                    icon = MaaIcons.Delete,
                    description = stringResource(R.string.settings_dataset_clear_desc),
                    onClick = { clearConfirm = true },
                )
            }
        }
    }

    message?.let { text ->
        MaaPromptDialog(
            title = stringResource(R.string.settings_dataset_export),
            message = text,
            icon = MaaIcons.Download,
            confirmText = stringResource(R.string.dialog_ok),
            onConfirm = { message = null },
            onDismissRequest = { message = null },
        )
    }

    if (clearConfirm) {
        MaaPromptDialog(
            title = stringResource(R.string.settings_dataset_clear),
            message = stringResource(R.string.settings_dataset_clear_confirm),
            icon = MaaIcons.Delete,
            confirmText = stringResource(R.string.dialog_confirm),
            dismissText = stringResource(R.string.dialog_cancel),
            onConfirm = {
                clearConfirm = false
                scope.launch {
                    runCatching { DatasetExport.clearAll(rootDir) }
                        .onFailure { Timber.w(it, "DatasetCapture: clear failed") }
                    refresh()
                }
            },
            onDismissRequest = { clearConfirm = false },
        )
    }
}

private data class DatasetSummary(val files: Int, val bytes: Long, val runs: Int)
