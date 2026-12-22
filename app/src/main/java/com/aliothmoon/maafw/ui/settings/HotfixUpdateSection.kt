package com.aliothmoon.maafw.ui.settings

import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.project.HotfixInstalledMeta
import com.aliothmoon.maafw.project.HotfixOverlayManager
import com.aliothmoon.maafw.project.HotfixSource
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.ResourceFileManager
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.update.HotfixCheckRequest
import com.aliothmoon.maafw.update.HotfixCheckResult
import com.aliothmoon.maafw.update.HotfixInstallOutcome
import com.aliothmoon.maafw.update.HotfixUpdateCandidate
import com.aliothmoon.maafw.update.HotfixUpdateService
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.update.UpdateSource
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

private data class CheckedHotfixSnapshot(
    val candidate: HotfixUpdateCandidate,
    val channel: UpdateChannel,
    val mirrorchyanHotfixRid: String?,
)

/**
 * 资源管理中心弹窗内的「配置与任务热更新」区域（Activity Compose 弹窗环境）：
 * - 展示当前热更状态（内置版 / 已安装热更版本号、来源、文件数）；
 * - 提供手动「检查热更」「安装热更」「导入本地补丁包」「一键回滚内置」，所有写入串行落入 `runLauncher.whenIdle`；
 * - 提供选填 Mirror酱 热更 RID 与默认关闭的「启动时检查热更」开关。
 */
@Composable
internal fun HotfixUpdateSection(
    busy: Boolean,
    writeEnabled: Boolean,
    writeLock: AtomicBoolean,
    refreshSignal: Int,
    onWorkingChange: (Boolean) -> Unit,
    onRefreshAfterMutation: suspend () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val appSettings: AppSettingsGateway = koinInject()
    val hotfixUpdateService: HotfixUpdateService = koinInject()
    val resourceManager: ResourceFileManager = koinInject()
    val projectRepository: ProjectRepository = koinInject()
    val runLauncher: RunLauncher = koinInject()

    val autoCheckHotfix by appSettings.autoCheckHotfix.collectAsState()
    val storedHotfixRid by appSettings.mirrorchyanHotfixRid.collectAsState()
    val updateChannel by appSettings.updateChannel.collectAsState()
    val mirrorCdk by appSettings.mirrorchyanCdk.collectAsState()
    val projectState by projectRepository.state.collectAsState()

    var installedMeta by remember { mutableStateOf<HotfixInstalledMeta?>(null) }
    var checkedSnapshot by remember { mutableStateOf<CheckedHotfixSnapshot?>(null) }
    var ridInput by remember(storedHotfixRid) { mutableStateOf(storedHotfixRid) }
    var checking by remember { mutableStateOf(false) }
    var downloadProgress by remember { mutableStateOf<Pair<Long, Long>?>(null) }

    val candidate = checkedSnapshot?.candidate
    val sectionBusy = busy || checking
    val actionWriteEnabled = writeEnabled && !checking

    fun tryBeginWrite(): Boolean {
        if (!actionWriteEnabled || !writeLock.compareAndSet(false, true)) return false
        onWorkingChange(true)
        return true
    }

    fun endWrite() {
        onWorkingChange(false)
        writeLock.set(false)
    }

    suspend fun reloadInstalledMeta() {
        installedMeta = withContext(Dispatchers.IO) {
            runCatching { HotfixOverlayManager.readInstalledMeta() }.getOrNull()
        }
    }

    LaunchedEffect(refreshSignal) {
        reloadInstalledMeta()
    }

    LaunchedEffect(updateChannel) {
        checkedSnapshot = null
    }

    val importHotfixLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri == null || !tryBeginWrite()) return@rememberLauncherForActivityResult
        scope.launch {
            try {
                val outcome = runLauncher.whenIdle {
                    withContext(Dispatchers.IO) {
                        runCatching {
                            val baseSha = resourceManager.bundledManifestSha256OrNull()
                            HotfixOverlayManager.installFromUri(
                                context = context,
                                uri = uri,
                                source = HotfixSource.LOCAL_ZIP,
                                baseBundledManifestSha256 = baseSha,
                            )
                        }
                    }.also { res ->
                        if (res.isSuccess) {
                            onRefreshAfterMutation()
                            reloadInstalledMeta()
                        }
                    }
                }
                outcome.fold(
                    onSuccess = { res ->
                        checkedSnapshot = null
                        Toast.makeText(
                            context,
                            context.getString(
                                R.string.hotfix_toast_install_success_fmt,
                                res.meta.hotfixVersion,
                                res.meta.fileCount,
                            ),
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                    onFailure = { err ->
                        Toast.makeText(
                            context,
                            context.getString(R.string.hotfix_toast_install_failed_fmt, err.message.orEmpty()),
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                )
            } finally {
                endWrite()
            }
        }
    }

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Text(
            text = stringResource(R.string.hotfix_section_title),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.onSurface,
        )

        HotfixStatusCard(installedMeta)

        candidate?.let { found ->
            HotfixCandidateBanner(
                candidate = found,
                downloadProgress = downloadProgress,
            )
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaOutlinedButton(
                onClick = {
                    if (sectionBusy) return@MaaOutlinedButton
                    checking = true
                    scope.launch {
                        try {
                            val readyDef = (projectState as? ProjectState.Ready)?.definition
                            val currentVer = installedMeta?.hotfixVersion
                                ?: readyDef?.version
                                ?: BuildConfig.VERSION_NAME
                            val effectiveRid = ridInput.trim().ifEmpty { null }
                            val checkChannel = updateChannel
                            val source = if (effectiveRid != null) {
                                UpdateSource.MIRRORCHYAN
                            } else {
                                UpdateSource.GITHUB
                            }
                            val result = hotfixUpdateService.checkForHotfix(
                                HotfixCheckRequest(
                                    source = source,
                                    currentVersion = currentVer,
                                    channel = checkChannel,
                                    githubRepository = readyDef?.metadata?.githubRepository,
                                    mirrorchyanHotfixRid = effectiveRid,
                                ),
                            )
                            when (result) {
                                is HotfixCheckResult.Available -> {
                                    checkedSnapshot = CheckedHotfixSnapshot(
                                        candidate = result.candidate,
                                        channel = checkChannel,
                                        mirrorchyanHotfixRid = effectiveRid,
                                    )
                                }

                                is HotfixCheckResult.UpToDate -> {
                                    checkedSnapshot = null
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.hotfix_toast_up_to_date_fmt, result.latestVersion),
                                        Toast.LENGTH_SHORT,
                                    ).show()
                                }

                                is HotfixCheckResult.Failed -> {
                                    checkedSnapshot = null
                                    val detailText = result.detail?.resolve(context)
                                    val msg = if (!detailText.isNullOrBlank()) {
                                        context.getString(
                                            R.string.update_fail_with_detail,
                                            result.reason.message.resolve(context),
                                            detailText,
                                        )
                                    } else {
                                        result.reason.message.resolve(context)
                                    }
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.hotfix_toast_check_failed_fmt, msg),
                                        Toast.LENGTH_LONG,
                                    ).show()
                                }
                            }
                        } finally {
                            checking = false
                        }
                    }
                },
                enabled = !sectionBusy,
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(R.string.hotfix_btn_check),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelMedium,
                )
            }

            checkedSnapshot?.let { snapshot ->
                val found = snapshot.candidate
                MaaButton(
                    onClick = {
                        if (found.digestMissing || !tryBeginWrite()) return@MaaButton
                        downloadProgress = 0L to -1L
                        scope.launch {
                            try {
                                val readyDef = (projectState as? ProjectState.Ready)?.definition
                                val currentVer = installedMeta?.hotfixVersion
                                    ?: readyDef?.version
                                    ?: BuildConfig.VERSION_NAME
                                val baseSha = withContext(Dispatchers.IO) {
                                    resourceManager.bundledManifestSha256OrNull()
                                }
                                // 严格使用检查时冻结的来源/渠道/RID 快照，避免检查后修改输入框导致来源漂移
                                val outcome = hotfixUpdateService.downloadAndInstallHotfix(
                                    candidate = found,
                                    currentVersion = currentVer,
                                    channel = snapshot.channel,
                                    mirrorchyanHotfixRid = snapshot.mirrorchyanHotfixRid,
                                    mirrorchyanCdk = mirrorCdk.trim().ifEmpty { null },
                                    baseBundledManifestSha256 = baseSha,
                                    onDownloadProgress = { done, total ->
                                        downloadProgress = done to total
                                    },
                                    runUnderIdleGate = { installBlock ->
                                        runLauncher.whenIdle { installBlock() }
                                    },
                                    onInstalledRefresh = {
                                        onRefreshAfterMutation()
                                        reloadInstalledMeta()
                                    },
                                )
                                when (outcome) {
                                    is HotfixInstallOutcome.Installed -> {
                                        checkedSnapshot = null
                                        Toast.makeText(
                                            context,
                                            context.getString(
                                                R.string.hotfix_toast_install_success_fmt,
                                                outcome.result.meta.hotfixVersion,
                                                outcome.result.meta.fileCount,
                                            ),
                                            Toast.LENGTH_LONG,
                                        ).show()
                                    }

                                    is HotfixInstallOutcome.DownloadFailed -> {
                                        val msg = outcome.detail?.resolve(context)?.takeIf(String::isNotBlank)
                                            ?.let {
                                                context.getString(
                                                    R.string.update_fail_with_detail,
                                                    outcome.failure.message.resolve(context),
                                                    it,
                                                )
                                            }
                                            ?: outcome.failure.message.resolve(context)
                                        Toast.makeText(
                                            context,
                                            context.getString(R.string.hotfix_toast_install_failed_fmt, msg),
                                            Toast.LENGTH_LONG,
                                        ).show()
                                    }

                                    is HotfixInstallOutcome.ValidationFailed -> {
                                        Toast.makeText(
                                            context,
                                            context.getString(
                                                R.string.hotfix_toast_install_failed_fmt,
                                                outcome.detail,
                                            ),
                                            Toast.LENGTH_LONG,
                                        ).show()
                                    }

                                    is HotfixInstallOutcome.Failed -> {
                                        Toast.makeText(
                                            context,
                                            context.getString(
                                                R.string.hotfix_toast_install_failed_fmt,
                                                outcome.message.resolve(context),
                                            ),
                                            Toast.LENGTH_LONG,
                                        ).show()
                                    }
                                }
                            } finally {
                                downloadProgress = null
                                endWrite()
                            }
                        }
                    },
                    enabled = actionWriteEnabled && !found.digestMissing,
                    modifier = Modifier.weight(1f),
                ) {
                    Text(
                        text = stringResource(R.string.hotfix_btn_install),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaOutlinedButton(
                onClick = {
                    importHotfixLauncher.launch(arrayOf("application/zip", "application/octet-stream"))
                },
                enabled = actionWriteEnabled,
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(R.string.hotfix_btn_import_local),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelMedium,
                )
            }

            if (installedMeta != null) {
                MaaOutlinedButton(
                    onClick = {
                        if (!tryBeginWrite()) return@MaaOutlinedButton
                        scope.launch {
                            try {
                                val rolledBack = runLauncher.whenIdle {
                                    val removed = withContext(Dispatchers.IO) {
                                        HotfixOverlayManager.rollbackToBundled()
                                    }
                                    if (removed) {
                                        onRefreshAfterMutation()
                                        reloadInstalledMeta()
                                    }
                                    removed
                                }
                                if (rolledBack) {
                                    checkedSnapshot = null
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.hotfix_toast_rollback_done),
                                        Toast.LENGTH_SHORT,
                                    ).show()
                                }
                            } finally {
                                endWrite()
                            }
                        }
                    },
                    enabled = actionWriteEnabled,
                    modifier = Modifier.weight(1f),
                ) {
                    Text(
                        text = stringResource(R.string.hotfix_btn_rollback),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            OutlinedTextField(
                value = ridInput,
                onValueChange = { next ->
                    if (next != ridInput) {
                        ridInput = next
                        checkedSnapshot = null
                    }
                },
                enabled = !sectionBusy,
                singleLine = true,
                label = { Text(stringResource(R.string.hotfix_mirrorchyan_rid_label)) },
                placeholder = { Text(stringResource(R.string.hotfix_mirrorchyan_rid_hint)) },
                textStyle = MaterialTheme.typography.bodySmall,
                modifier = Modifier.weight(1f),
            )
            MaaOutlinedButton(
                onClick = {
                    scope.launch {
                        appSettings.setMirrorchyanHotfixRid(ridInput)
                        Toast.makeText(
                            context,
                            context.getString(R.string.hotfix_toast_rid_saved),
                            Toast.LENGTH_SHORT,
                        ).show()
                    }
                },
                enabled = !sectionBusy && ridInput.trim() != storedHotfixRid,
            ) {
                Text(stringResource(R.string.hotfix_btn_save_rid))
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(
                modifier = Modifier
                    .weight(1f)
                    .padding(end = MaaDesignTokens.Spacing.sm),
            ) {
                Text(
                    text = stringResource(R.string.hotfix_auto_check_title),
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.Medium,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = stringResource(R.string.hotfix_auto_check_desc),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Switch(
                checked = autoCheckHotfix,
                onCheckedChange = { enabled ->
                    scope.launch { appSettings.setAutoCheckHotfix(enabled) }
                },
                enabled = !sectionBusy,
            )
        }
    }
}

@Composable
private fun HotfixStatusCard(meta: HotfixInstalledMeta?) {
    Surface(
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        shape = MaterialTheme.shapes.small,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Text(
                text = stringResource(R.string.hotfix_status_label),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            val statusText = if (meta == null) {
                stringResource(R.string.hotfix_status_bundled)
            } else {
                val sourceLabel = stringResource(
                    when (meta.parsedSource) {
                        HotfixSource.GITHUB -> R.string.hotfix_source_github
                        HotfixSource.MIRRORCHYAN -> R.string.hotfix_source_mirrorchyan
                        HotfixSource.LOCAL_ZIP -> R.string.hotfix_source_local_zip
                    },
                )
                stringResource(
                    R.string.hotfix_status_installed_fmt,
                    meta.hotfixVersion,
                    sourceLabel,
                    meta.fileCount,
                )
            }
            Text(
                text = statusText,
                style = MaterialTheme.typography.bodySmall,
                fontWeight = if (meta != null) FontWeight.SemiBold else FontWeight.Normal,
                color = MaterialTheme.colorScheme.onSurface,
            )
        }
    }
}

@Composable
private fun HotfixCandidateBanner(
    candidate: HotfixUpdateCandidate,
    downloadProgress: Pair<Long, Long>?,
) {
    Surface(
        color = if (candidate.digestMissing) {
            MaterialTheme.colorScheme.errorContainer
        } else {
            MaterialTheme.colorScheme.tertiaryContainer
        },
        shape = MaterialTheme.shapes.small,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Text(
                text = stringResource(R.string.hotfix_available_fmt, candidate.version, candidate.assetName),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
                color = if (candidate.digestMissing) {
                    MaterialTheme.colorScheme.onErrorContainer
                } else {
                    MaterialTheme.colorScheme.onTertiaryContainer
                },
            )
            if (candidate.digestMissing) {
                Text(
                    text = stringResource(R.string.hotfix_available_digest_missing),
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
                    text = stringResource(R.string.hotfix_downloading_fmt, formatHotfixTransfer(done, total)),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onTertiaryContainer,
                )
            }
        }
    }
}

private fun formatHotfixTransfer(done: Long, total: Long): String {
    fun fmt(bytes: Long): String {
        if (bytes < 1024L) return "${bytes.coerceAtLeast(0L)} B"
        val kb = bytes / 1024.0
        if (kb < 1024.0) return String.format(Locale.US, "%.1f KB", kb)
        return String.format(Locale.US, "%.1f MB", kb / 1024.0)
    }
    return if (total > 0L) "${fmt(done)} / ${fmt(total)}" else fmt(done)
}
