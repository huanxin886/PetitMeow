package com.aliothmoon.maafw.ui.settings

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.dataset.DatasetExport
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import timber.log.Timber

private fun datasetRoot(context: android.content.Context) = context.filesDir.resolve("datasets")

private fun formatBytes(bytes: Long): String = when {
    bytes >= 1024L * 1024L * 1024L -> String.format("%.1f GB", bytes / 1024.0 / 1024.0 / 1024.0)
    bytes >= 1024L * 1024L -> String.format("%.1f MB", bytes / 1024.0 / 1024.0)
    bytes >= 1024L -> String.format("%.0f KB", bytes / 1024.0)
    else -> "$bytes B"
}

/**
 * 训练数据采集开关与本地样本管理
 *
 * 与遥测区分开：这里只写本机，不上报、不进云备份；样本在导出成功后才允许在下一轮开始前清理。
 */
@Composable
fun DatasetCaptureSection(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    modifier: androidx.compose.ui.Modifier = androidx.compose.ui.Modifier,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val rootDir = remember(context) { datasetRoot(context) }
    var summary by remember { mutableStateOf<DatasetSummary?>(null) }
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

    LaunchedEffect(state.datasetCaptureEnabled) { refresh() }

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

    MaaSettingSwitchRow(
        title = stringResource(R.string.settings_dataset_capture),
        icon = MaaIcons.DebugImage,
        description = stringResource(R.string.settings_dataset_capture_desc),
        checked = state.datasetCaptureEnabled,
        onCheckedChange = { onIntent(SessionIntent.SetDatasetCaptureEnabled(it)) },
        modifier = modifier,
    )
    if (summary?.let { it.files > 0 } == true) {
        val current = summary!!
        MaaSettingNavRow(
            title = stringResource(R.string.settings_dataset_export),
            icon = MaaIcons.Download,
            description = stringResource(
                R.string.settings_dataset_usage,
                current.files,
                formatBytes(current.bytes),
            ),
            onClick = { exportLauncher.launch("petitmeow-dataset.zip") },
            modifier = modifier,
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_dataset_clear),
            icon = MaaIcons.Delete,
            description = stringResource(R.string.settings_dataset_clear_desc),
            onClick = { clearConfirm = true },
            modifier = modifier,
        )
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
