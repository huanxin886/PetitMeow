package com.aliothmoon.maafw.ui.settings

import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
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
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.domain.ResolvedResource
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ResourceFileManager
import com.aliothmoon.maafw.project.ResourceInspectionReport
import com.aliothmoon.maafw.project.ResourcePackManager
import com.aliothmoon.maafw.project.ResourceSource
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

private const val DIALOG_SAMPLE_LIMIT = 5

/**
 * 资源文件管理中心弹窗：
 * - 展示当前来源、内置/磁盘文件数、占用空间、缺失/差异/待清理旧文件/临时残留统计；
 * - 在 `custom` 模式检测到新版内置资源时显示更新提示；
 * - 提供重新检索、同步内置、仅补齐缺失（custom 可见）、清理旧资源、导入自定义包与恢复完整内置。
 */
@Composable
internal fun ResourceManagerDialog(
    locked: Boolean,
    onRestoreFullBundled: () -> Unit,
    onReportChanged: (ResourceInspectionReport) -> Unit = {},
    resources: List<ResolvedResource> = emptyList(),
    selectedResourceName: String? = null,
    onSelectResource: ((String) -> Unit)? = null,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val resourceManager: ResourceFileManager = koinInject()
    val piCoordinator: PiInstallCoordinator = koinInject()
    val projectRepository: ProjectRepository = koinInject()
    val ocrEngine: OfflineOcrEngine = koinInject()
    val runLauncher: RunLauncher = koinInject()

    var report by remember { mutableStateOf<ResourceInspectionReport?>(null) }
    var scanning by remember { mutableStateOf(false) }
    var working by remember { mutableStateOf(false) }
    var hotfixRefreshSignal by remember { mutableStateOf(0) }
    // 单一原子写锁：防止同一帧双点或跨子区并发重入磁盘写入，由本弹窗与两个热更子区共享
    val writeLock = remember { AtomicBoolean(false) }
    val busy = scanning || working
    val writeEnabled = !busy && !locked

    fun tryAcquireWrite(): Boolean {
        if (!writeEnabled || !writeLock.compareAndSet(false, true)) return false
        working = true
        return true
    }

    fun releaseWrite() {
        working = false
        writeLock.set(false)
    }

    fun runInspect() {
        if (busy) return
        scanning = true
        scope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching { resourceManager.inspect(verifyHashes = true) }
            }
            result.fold(
                onSuccess = { next ->
                    report = next
                    onReportChanged(next)
                },
                onFailure = { err ->
                    Toast.makeText(
                        context,
                        context.getString(R.string.resmgr_toast_action_failed, err.message.orEmpty()),
                        Toast.LENGTH_LONG,
                    ).show()
                },
            )
            scanning = false
        }
    }

    suspend fun refreshAfterMutation() {
        piCoordinator.notifyResourcesUpdated()
        projectRepository.reload()
        ocrEngine.invalidate()
        val next = withContext(Dispatchers.IO) {
            runCatching { resourceManager.inspect(verifyHashes = true) }.getOrNull()
        }
        if (next != null) {
            report = next
            onReportChanged(next)
        }
        hotfixRefreshSignal++
    }

    LaunchedEffect(Unit) {
        scanning = true
        val initial = withContext(Dispatchers.IO) {
            runCatching { resourceManager.inspect(verifyHashes = true) }
        }
        initial.fold(
            onSuccess = { next ->
                report = next
                onReportChanged(next)
            },
            onFailure = { err ->
                Toast.makeText(
                    context,
                    context.getString(R.string.resmgr_toast_action_failed, err.message.orEmpty()),
                    Toast.LENGTH_LONG,
                ).show()
            },
        )
        scanning = false
    }

    val importPackLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri == null || !tryAcquireWrite()) return@rememberLauncherForActivityResult
        scope.launch {
            try {
                // 持 RunLauncher.whenIdle 投递闸门完成资源替换与重载，防止并发起跑读到半替换目录
                val result = runLauncher.whenIdle {
                    withContext(Dispatchers.IO) {
                        runCatching {
                            val baseSha = resourceManager.bundledManifestSha256OrNull()
                            ResourcePackManager.importFromUri(
                                context = context,
                                uri = uri,
                                versionCode = BuildConfig.VERSION_CODE,
                                bundledManifestSha256 = baseSha,
                            )
                        }
                    }.also { outcome ->
                        if (outcome.isSuccess) {
                            piCoordinator.notifyCustomImported()
                            projectRepository.reload()
                            ocrEngine.invalidate()
                        }
                    }
                }
                result.fold(
                    onSuccess = { info ->
                        val next = withContext(Dispatchers.IO) {
                            runCatching { resourceManager.inspect(verifyHashes = true) }.getOrNull()
                        }
                        if (next != null) {
                            report = next
                            onReportChanged(next)
                        }
                        hotfixRefreshSignal++
                        val toastText = if (info.installedAsHotfix) {
                            context.getString(
                                R.string.hotfix_toast_install_success_fmt,
                                info.hotfixVersion.orEmpty(),
                                info.fileCount,
                            )
                        } else {
                            context.getString(R.string.settings_respack_import_success, info.fileCount)
                        }
                        Toast.makeText(
                            context,
                            toastText,
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                    onFailure = { err ->
                        Toast.makeText(
                            context,
                            context.getString(R.string.settings_respack_import_failed, err.message.orEmpty()),
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                )
            } finally {
                releaseWrite()
            }
        }
    }

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = { if (!working) onDismiss() },
            title = { Text(stringResource(R.string.home_builtin_resources)) },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(max = 480.dp)
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    if (busy) {
                        LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                        Text(
                            text = stringResource(if (working) R.string.resmgr_working else R.string.resmgr_scanning),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }

                    if (locked) {
                        Surface(
                            color = MaterialTheme.colorScheme.surfaceVariant,
                            shape = MaterialTheme.shapes.small,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = stringResource(R.string.resmgr_locked_hint),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                            )
                        }
                    }

                    // 多服务器/资源预设时收口到统一内置资源弹窗内切换，保持首页概览卡单入口精简
                    if (resources.size > 1 && onSelectResource != null) {
                        Column(
                            modifier = Modifier.fillMaxWidth(),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Text(
                                text = stringResource(R.string.settings_resource),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.Medium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            MaaSingleChoiceFlow(
                                options = resources.map { it.name to it.label },
                                selected = selectedResourceName.orEmpty(),
                                enabled = writeEnabled,
                                onSelect = onSelectResource,
                            )
                        }
                        HorizontalDivider()
                    }

                    report?.let { snap ->
                        ResourceOverviewCard(snap)

                        if (snap.hasBundledUpdateForCustom) {
                            Surface(
                                color = MaterialTheme.colorScheme.tertiaryContainer,
                                shape = MaterialTheme.shapes.small,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Text(
                                    text = stringResource(
                                        R.string.resmgr_custom_update_banner,
                                        snap.missingFiles.size,
                                        snap.outdatedOrModifiedFiles.size,
                                    ),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onTertiaryContainer,
                                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                                )
                            }
                        } else if (snap.isHealthyBundled) {
                            Surface(
                                color = MaterialTheme.colorScheme.primaryContainer,
                                shape = MaterialTheme.shapes.small,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Text(
                                    text = stringResource(R.string.resmgr_status_healthy),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onPrimaryContainer,
                                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                                )
                            }
                        }

                        ResourceStatsGrid(snap)
                        ResourceSamplesBlock(snap)
                    }

                    Text(
                        text = stringResource(R.string.resmgr_protected_notice),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )

                    HorizontalDivider()

                    HotfixUpdateSection(
                        busy = busy,
                        writeEnabled = writeEnabled,
                        writeLock = writeLock,
                        refreshSignal = hotfixRefreshSignal,
                        onWorkingChange = { working = it },
                        onRefreshAfterMutation = { refreshAfterMutation() },
                    )

                    HorizontalDivider()

                    ModelHotfixSection(
                        busy = busy,
                        writeEnabled = writeEnabled,
                        writeLock = writeLock,
                        refreshSignal = hotfixRefreshSignal,
                        onWorkingChange = { working = it },
                        onRefreshAfterMutation = { refreshAfterMutation() },
                    )

                    HorizontalDivider()

                    // 操作按钮区
                    Column(
                        modifier = Modifier.fillMaxWidth(),
                        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        MaaOutlinedButton(
                            onClick = { runInspect() },
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(stringResource(R.string.resmgr_btn_rescan))
                        }

                        MaaButton(
                            onClick = {
                                if (!tryAcquireWrite()) return@MaaButton
                                scope.launch {
                                    try {
                                        val result = runLauncher.whenIdle {
                                            withContext(Dispatchers.IO) {
                                                runCatching { resourceManager.syncBundled(forceAll = false) }
                                            }.also { if (it.isSuccess) refreshAfterMutation() }
                                        }
                                        result.fold(
                                            onSuccess = { op ->
                                                Toast.makeText(
                                                    context,
                                                    context.getString(
                                                        R.string.resmgr_toast_sync_done,
                                                        op.writtenFiles,
                                                        op.skippedUnchangedFiles,
                                                        op.deletedObsoleteFiles,
                                                        op.deletedTempEntries,
                                                    ),
                                                    Toast.LENGTH_LONG,
                                                ).show()
                                            },
                                            onFailure = { err ->
                                                Toast.makeText(
                                                    context,
                                                    context.getString(R.string.resmgr_toast_action_failed, err.message.orEmpty()),
                                                    Toast.LENGTH_LONG,
                                                ).show()
                                            },
                                        )
                                    } finally {
                                        releaseWrite()
                                    }
                                }
                            },
                            enabled = writeEnabled,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(stringResource(R.string.resmgr_btn_sync_bundled))
                        }

                        if (report?.source == ResourceSource.CUSTOM) {
                            MaaOutlinedButton(
                                onClick = {
                                    if (!tryAcquireWrite()) return@MaaOutlinedButton
                                    scope.launch {
                                        try {
                                            val result = runLauncher.whenIdle {
                                                withContext(Dispatchers.IO) {
                                                    runCatching { resourceManager.mergeBundledMissing() }
                                                }.also { if (it.isSuccess) refreshAfterMutation() }
                                            }
                                            result.fold(
                                                onSuccess = { op ->
                                                    Toast.makeText(
                                                        context,
                                                        context.getString(
                                                            R.string.resmgr_toast_merge_done,
                                                            op.writtenFiles,
                                                            op.deletedTempEntries,
                                                        ),
                                                        Toast.LENGTH_LONG,
                                                    ).show()
                                                },
                                                onFailure = { err ->
                                                    Toast.makeText(
                                                        context,
                                                        context.getString(
                                                            R.string.resmgr_toast_action_failed,
                                                            err.message.orEmpty(),
                                                        ),
                                                        Toast.LENGTH_LONG,
                                                    ).show()
                                                },
                                            )
                                        } finally {
                                            releaseWrite()
                                        }
                                    }
                                },
                                enabled = writeEnabled,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Text(stringResource(R.string.resmgr_btn_merge_missing))
                            }
                        }

                        MaaOutlinedButton(
                            onClick = {
                                if (!tryAcquireWrite()) return@MaaOutlinedButton
                                scope.launch {
                                    try {
                                        val result = runLauncher.whenIdle {
                                            withContext(Dispatchers.IO) {
                                                runCatching { resourceManager.cleanupObsolete() }
                                            }.also { if (it.isSuccess) refreshAfterMutation() }
                                        }
                                        result.fold(
                                            onSuccess = { op ->
                                                Toast.makeText(
                                                    context,
                                                    context.getString(
                                                        R.string.resmgr_toast_cleanup_done,
                                                        op.deletedObsoleteFiles,
                                                        op.deletedTempEntries,
                                                        op.prunedEmptyDirs,
                                                        formatResourceBytes(op.freedBytes),
                                                    ),
                                                    Toast.LENGTH_LONG,
                                                ).show()
                                            },
                                            onFailure = { err ->
                                                Toast.makeText(
                                                    context,
                                                    context.getString(R.string.resmgr_toast_action_failed, err.message.orEmpty()),
                                                    Toast.LENGTH_LONG,
                                                ).show()
                                            },
                                        )
                                    } finally {
                                        releaseWrite()
                                    }
                                }
                            },
                            enabled = writeEnabled,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(stringResource(R.string.resmgr_btn_cleanup_obsolete))
                        }

                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            MaaOutlinedButton(
                                onClick = {
                                    importPackLauncher.launch(arrayOf("application/zip", "application/octet-stream"))
                                },
                                enabled = writeEnabled,
                                modifier = Modifier.weight(1f),
                            ) {
                                Text(
                                    text = stringResource(R.string.resmgr_btn_import_custom),
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                            MaaOutlinedButton(
                                onClick = {
                                    onDismiss()
                                    onRestoreFullBundled()
                                },
                                enabled = writeEnabled,
                                modifier = Modifier.weight(1f),
                            ) {
                                Text(
                                    text = stringResource(R.string.resmgr_btn_restore_full),
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(
                    onClick = onDismiss,
                    enabled = !working,
                ) {
                    Text(stringResource(R.string.resmgr_btn_close))
                }
            },
        )
    }
}

@Composable
private fun ResourceOverviewCard(report: ResourceInspectionReport) {
    val sourceText = stringResource(
        when (report.source) {
            ResourceSource.BUNDLED -> R.string.resmgr_source_bundled
            ResourceSource.CUSTOM -> R.string.resmgr_source_custom
            ResourceSource.NOT_INSTALLED -> R.string.resmgr_source_not_installed
        },
    )
    Surface(
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        shape = MaterialTheme.shapes.small,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = stringResource(R.string.resmgr_source_label),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Text(
                    text = sourceText,
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
            }
            Text(
                text = stringResource(
                    R.string.resmgr_files_summary,
                    report.bundledFileCount,
                    report.diskManagedFileCount,
                    report.matchedFileCount,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurface,
            )
            Text(
                text = stringResource(
                    R.string.resmgr_storage_summary,
                    formatResourceBytes(report.diskManagedTotalBytes),
                    formatResourceBytes(report.bundledTotalBytes),
                ),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun ResourceStatsGrid(report: ResourceInspectionReport) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ResourceMetricTile(
                label = stringResource(R.string.resmgr_stat_missing),
                count = report.missingFiles.size,
                modifier = Modifier.weight(1f),
            )
            ResourceMetricTile(
                label = stringResource(R.string.resmgr_stat_outdated),
                count = report.outdatedOrModifiedFiles.size,
                modifier = Modifier.weight(1f),
            )
        }
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ResourceMetricTile(
                label = stringResource(R.string.resmgr_stat_obsolete),
                count = report.obsoleteFiles.size,
                modifier = Modifier.weight(1f),
            )
            ResourceMetricTile(
                label = stringResource(R.string.resmgr_stat_stale_temp),
                count = report.staleTempEntries.size,
                modifier = Modifier.weight(1f),
            )
        }
    }
}

@Composable
private fun ResourceMetricTile(
    label: String,
    count: Int,
    modifier: Modifier = Modifier,
) {
    val highlight = count > 0
    Surface(
        color = if (highlight) {
            MaterialTheme.colorScheme.errorContainer.copy(alpha = 0.55f)
        } else {
            MaterialTheme.colorScheme.surfaceContainerLow
        },
        shape = MaterialTheme.shapes.small,
        modifier = modifier,
    ) {
        Column(
            modifier = Modifier.padding(
                horizontal = MaaDesignTokens.Spacing.sm,
                vertical = MaaDesignTokens.Spacing.xs,
            ),
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = count.toString(),
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
                color = if (highlight) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurface,
            )
        }
    }
}

@Composable
private fun ResourceSamplesBlock(report: ResourceInspectionReport) {
    val sections = listOf(
        R.string.resmgr_sample_section_missing to report.missingFiles,
        R.string.resmgr_sample_section_outdated to report.outdatedOrModifiedFiles,
        R.string.resmgr_sample_section_obsolete to report.obsoleteFiles,
        R.string.resmgr_sample_section_temp to report.staleTempEntries,
    ).filter { it.second.isNotEmpty() }

    if (sections.isEmpty()) return

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        for ((titleRes, paths) in sections) {
            val preview = paths.take(DIALOG_SAMPLE_LIMIT)
            Text(
                text = stringResource(titleRes, preview.size),
                style = MaterialTheme.typography.labelSmall,
                fontWeight = FontWeight.Medium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            for (path in preview) {
                Text(
                    text = path,
                    style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                    color = MaterialTheme.colorScheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

private fun formatResourceBytes(bytes: Long): String {
    if (bytes < 1024L) return "${bytes.coerceAtLeast(0L)} B"
    val kb = bytes / 1024.0
    if (kb < 1024.0) return String.format(Locale.US, "%.1f KB", kb)
    val mb = kb / 1024.0
    if (mb < 1024.0) return String.format(Locale.US, "%.1f MB", mb)
    return String.format(Locale.US, "%.2f GB", mb / 1024.0)
}
