package com.aliothmoon.maafw.ui.settings

import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material3.FilterChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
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
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.update.resolveEffectiveModelHotfixVersionAndSource
import com.aliothmoon.maafw.project.ModelHotfixGroup
import com.aliothmoon.maafw.project.ModelHotfixInstalledMeta
import com.aliothmoon.maafw.project.ModelHotfixManager
import com.aliothmoon.maafw.project.ModelHotfixRejectionCode
import com.aliothmoon.maafw.project.ModelHotfixValidationException
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.RunLauncher
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.update.MirrorChyanModelBundleCandidate
import com.aliothmoon.maafw.update.ModelBatchPhase
import com.aliothmoon.maafw.update.ModelBatchProgress
import com.aliothmoon.maafw.update.ModelBundleInstallOutcome
import com.aliothmoon.maafw.update.ModelHotfixUpdateService
import com.aliothmoon.maafw.update.ModelUpdateCheckReport
import com.aliothmoon.maafw.update.ModelUpdateCheckResult
import com.aliothmoon.maafw.update.ModelUpdateStatus
import com.aliothmoon.maafw.update.RemoteModelUpdateItem
import com.aliothmoon.maafw.update.SingleModelUpdateOutcome
import com.aliothmoon.maafw.update.UpdateChannel
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

private data class CheckedMirrorModelSnapshot(
    val bundle: MirrorChyanModelBundleCandidate,
    val channel: UpdateChannel,
    val checkedVersion: String,
)

/**
 * 资源管理中心弹窗内的「AI 模型热更新」区域：
 * - 展示已热更模型数与占用体积；
 * - 支持手动检查模型更新、按组筛选/全选、勾选多模型分批更新（含 done/total 进度条与失败重试）、
 *   单模型更新/单模型回滚、本地 `.onnx`/`.zip` 导入与全部回滚内置；
 * - 所有写入均串行落入 `runLauncher.whenIdle` 并刷新 PI 与 OCR 引擎。
 */
@Composable
internal fun ModelHotfixSection(
    busy: Boolean,
    writeEnabled: Boolean,
    writeLock: AtomicBoolean,
    refreshSignal: Int,
    onWorkingChange: (Boolean) -> Unit,
    onRefreshAfterMutation: suspend () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val modelUpdateService: ModelHotfixUpdateService = koinInject()
    val appSettings: AppSettingsGateway = koinInject()
    val projectRepository: ProjectRepository = koinInject()
    val runLauncher: RunLauncher = koinInject()

    val updateChannel by appSettings.updateChannel.collectAsState()
    val storedModelRid by appSettings.mirrorchyanModelRid.collectAsState()
    val mirrorCdk by appSettings.mirrorchyanCdk.collectAsState()
    val projectState by projectRepository.state.collectAsState()

    var installedMeta by remember { mutableStateOf<ModelHotfixInstalledMeta?>(null) }
    var checkReport by remember { mutableStateOf<ModelUpdateCheckReport?>(null) }
    var mirrorSnapshot by remember { mutableStateOf<CheckedMirrorModelSnapshot?>(null) }
    var ridInput by remember(storedModelRid) { mutableStateOf(storedModelRid) }
    var selectedGroup by remember { mutableStateOf<ModelHotfixGroup?>(null) }
    var selectedIds by remember { mutableStateOf<Set<String>>(emptySet()) }
    var failedRetryItems by remember { mutableStateOf<List<RemoteModelUpdateItem>>(emptyList()) }
    var batchSecurityError by remember { mutableStateOf<String?>(null) }
    var checking by remember { mutableStateOf(false) }
    var batchProgress by remember { mutableStateOf<ModelBatchProgress?>(null) }
    var mirrorDownloadProgress by remember { mutableStateOf<Pair<Long, Long>?>(null) }

    val sectionBusy = busy || checking
    val actionWriteEnabled = writeEnabled && !checking

    fun tryBeginWrite(): Boolean = tryAcquireWriteLock(actionWriteEnabled, writeLock, onWorkingChange)

    fun endWrite() = releaseWriteLock(writeLock, onWorkingChange)

    // 写锁释放后再异步刷新远端状态，避免弱网下长期占住 working 锁死弹窗关闭按钮
    fun refreshRemoteStatusAsync() {
        val readyDef = (projectState as? ProjectState.Ready)?.definition
        val repo = readyDef?.metadata?.githubRepository
        if (checkReport == null || repo.isNullOrBlank()) return
        scope.launch {
            val refreshed = modelUpdateService.checkModelUpdates(repo, updateChannel)
            if (refreshed is ModelUpdateCheckResult.Ready && refreshed.report.mirrorBundle == null) {
                checkReport = refreshed.report
            }
        }
    }

    suspend fun reloadInstalledMeta() {
        installedMeta = withContext(Dispatchers.IO) {
            runCatching { ModelHotfixManager.readInstalledMeta() }.getOrNull()
        }
    }

    LaunchedEffect(refreshSignal) { reloadInstalledMeta() }
    LaunchedEffect(updateChannel) { mirrorSnapshot = null }

    val installedMap = installedMeta?.installedModels.orEmpty()
    val allRows = remember(installedMap, checkReport) { buildModelRows(installedMap, checkReport) }
    val visibleRows = remember(allRows, selectedGroup) {
        if (selectedGroup == null) allRows else allRows.filter { it.group == selectedGroup }
    }
    val selectableVisibleIds = remember(visibleRows) {
        visibleRows.mapNotNull { row -> row.remote?.takeIf { it.isDownloadable }?.id }.toSet()
    }

    fun launchBatchUpdate(targets: List<RemoteModelUpdateItem>) {
        if (targets.isEmpty() || !tryBeginWrite()) return
        batchSecurityError = null
        batchProgress = ModelBatchProgress(0, targets.size, targets.first().id, ModelBatchPhase.DOWNLOADING)
        scope.launch {
            var shouldRefreshRemote = false
            try {
                val report = modelUpdateService.updateModelsBatch(
                    items = targets,
                    onItemProgress = { progress -> batchProgress = progress },
                    runUnderIdleGate = { block -> runLauncher.whenIdle { block() } },
                    onInstalledRefresh = {
                        onRefreshAfterMutation()
                        reloadInstalledMeta()
                    },
                )
                val sigFailure = report.failed.firstOrNull {
                    it.code == ModelHotfixRejectionCode.SIGNATURE_MISSING || it.code == ModelHotfixRejectionCode.SIGNATURE_INVALID
                }
                val retryableFailedIds = report.failed
                    .filterNot {
                        it.code == ModelHotfixRejectionCode.SIGNATURE_MISSING || it.code == ModelHotfixRejectionCode.SIGNATURE_INVALID
                    }
                    .map { it.modelId.lowercase(Locale.US) }
                    .toSet()
                failedRetryItems = targets.filter { it.id.lowercase(Locale.US) in retryableFailedIds }
                selectedIds = selectedIds - report.succeeded.map { it.id }.toSet()
                shouldRefreshRemote = report.succeeded.isNotEmpty()
                if (sigFailure != null) {
                    val sigMsg = formatModelHotfixRejection(context, sigFailure.code, sigFailure.message)
                    batchSecurityError = sigMsg
                    Toast.makeText(
                        context,
                        context.getString(R.string.model_hotfix_toast_single_failed_fmt, sigMsg),
                        Toast.LENGTH_LONG,
                    ).show()
                } else {
                    Toast.makeText(
                        context,
                        context.getString(R.string.model_hotfix_toast_batch_done_fmt, report.succeeded.size, report.failed.size),
                        Toast.LENGTH_LONG,
                    ).show()
                }
            } finally {
                batchProgress = null
                endWrite()
            }
            if (shouldRefreshRemote) refreshRemoteStatusAsync()
        }
    }

    val importLocalModelLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri == null || !tryBeginWrite()) return@rememberLauncherForActivityResult
        scope.launch {
            try {
                val displayName = queryUriDisplayName(context, uri)
                val result = runLauncher.whenIdle {
                    withContext(Dispatchers.IO) {
                        runCatching {
                            val lower = displayName.lowercase(Locale.US)
                            if (lower.endsWith(".onnx") || lower.endsWith(".txt")) {
                                ModelHotfixManager.installSingleModelUri(context, uri, displayName)
                                1 to 0
                            } else {
                                val batch = ModelHotfixManager.installModelPackUri(context, uri)
                                batch.succeeded.size to batch.failed.size
                            }
                        }
                    }.also { res ->
                        if (res.isSuccess && res.getOrDefault(0 to 0).first > 0) {
                            onRefreshAfterMutation()
                            reloadInstalledMeta()
                        }
                    }
                }
                result.fold(
                    onSuccess = { (okCount, failCount) ->
                        Toast.makeText(
                            context,
                            context.getString(R.string.model_hotfix_toast_import_done_fmt, okCount, failCount),
                            Toast.LENGTH_LONG,
                        ).show()
                    },
                    onFailure = { err ->
                        val msg = if (err is ModelHotfixValidationException) {
                            formatModelHotfixRejection(context, err.code, err.message.orEmpty())
                        } else {
                            err.message.orEmpty()
                        }
                        Toast.makeText(
                            context,
                            context.getString(R.string.model_hotfix_toast_single_failed_fmt, msg),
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
            text = stringResource(R.string.model_hotfix_section_title),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.onSurface,
        )

        ModelHotfixSummaryCard(installedMap)

        mirrorSnapshot?.let { snapshot ->
            val bundle = snapshot.bundle
            HotfixArchiveCandidateBanner(
                titleText = stringResource(R.string.model_hotfix_mirror_available_fmt, bundle.version, bundle.assetName),
                digestMissing = bundle.digestMissing,
                digestMissingRes = R.string.model_hotfix_mirror_digest_missing,
                downloadingFmtRes = R.string.model_hotfix_mirror_downloading_fmt,
                downloadProgress = mirrorDownloadProgress,
            )
            MaaButton(
                onClick = {
                    if (bundle.digestMissing || !tryBeginWrite()) return@MaaButton
                    mirrorDownloadProgress = 0L to -1L
                    scope.launch {
                        try {
                            val outcome = modelUpdateService.downloadAndInstallMirrorModelBundle(
                                candidate = bundle,
                                currentVersion = snapshot.checkedVersion,
                                channel = snapshot.channel,
                                mirrorchyanCdk = mirrorCdk.trim().ifEmpty { null },
                                onDownloadProgress = { done, total -> mirrorDownloadProgress = done to total },
                                runUnderIdleGate = { block -> runLauncher.whenIdle { block() } },
                                onInstalledRefresh = {
                                    onRefreshAfterMutation()
                                    reloadInstalledMeta()
                                },
                            )
                            when (outcome) {
                                is ModelBundleInstallOutcome.Installed -> {
                                    mirrorSnapshot = null
                                    Toast.makeText(
                                        context,
                                        context.getString(
                                            R.string.model_hotfix_toast_batch_done_fmt,
                                            outcome.report.succeeded.size,
                                            outcome.report.failed.size,
                                        ),
                                        Toast.LENGTH_LONG,
                                    ).show()
                                }

                                is ModelBundleInstallOutcome.DownloadFailed -> {
                                    val msg = formatHotfixCheckFailure(context, outcome.failure.message, outcome.detail)
                                    Toast.makeText(context, context.getString(R.string.model_hotfix_toast_single_failed_fmt, msg), Toast.LENGTH_LONG).show()
                                }

                                is ModelBundleInstallOutcome.ValidationFailed -> {
                                    val msg = formatModelHotfixRejection(context, outcome.code, outcome.detail)
                                    Toast.makeText(context, context.getString(R.string.model_hotfix_toast_single_failed_fmt, msg), Toast.LENGTH_LONG).show()
                                }

                                is ModelBundleInstallOutcome.Failed -> {
                                    Toast.makeText(context, context.getString(R.string.model_hotfix_toast_single_failed_fmt, outcome.message.resolve(context)), Toast.LENGTH_LONG).show()
                                }
                            }
                        } finally {
                            mirrorDownloadProgress = null
                            endWrite()
                        }
                    }
                },
                enabled = actionWriteEnabled && !bundle.digestMissing,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(stringResource(R.string.model_hotfix_btn_install_mirror_bundle), maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }

        batchProgress?.let { prog ->
            ModelBatchProgressCard(prog)
        }

        batchSecurityError?.takeIf { batchProgress == null }?.let { sigErr ->
            Surface(
                color = MaterialTheme.colorScheme.errorContainer,
                shape = MaterialTheme.shapes.small,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = sigErr,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                )
            }
        }

        if (failedRetryItems.isNotEmpty() && batchProgress == null) {
            Surface(
                color = MaterialTheme.colorScheme.errorContainer,
                shape = MaterialTheme.shapes.small,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
                ) {
                    Text(
                        text = stringResource(
                            R.string.model_hotfix_batch_partial_fail_fmt,
                            installedMap.size,
                            failedRetryItems.size,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onErrorContainer,
                    )
                    MaaOutlinedButton(
                        onClick = { launchBatchUpdate(failedRetryItems) },
                        enabled = actionWriteEnabled,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(stringResource(R.string.model_hotfix_btn_retry_failed_fmt, failedRetryItems.size))
                    }
                }
            }
        }

        // 顶部按钮行 1：检查模型更新 / 分批更新已选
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
                            val target = resolveEffectiveModelHotfixVersionAndSource(
                                appSettings = appSettings,
                                projectVersion = readyDef?.version,
                                installedMeta = installedMeta,
                                overrideRid = ridInput,
                            )
                            val checkChannel = updateChannel
                            val res = modelUpdateService.checkModelUpdates(
                                githubRepository = readyDef?.metadata?.githubRepository,
                                channel = checkChannel,
                                source = target.source,
                                mirrorchyanModelRid = target.mirrorchyanRid,
                                currentVersion = target.effectiveVersion,
                            )
                            when (res) {
                                is ModelUpdateCheckResult.Ready -> {
                                    failedRetryItems = emptyList()
                                    batchSecurityError = null
                                    val bundle = res.report.mirrorBundle
                                    if (bundle != null) {
                                        checkReport = null
                                        selectedIds = emptySet()
                                        if (bundle.isUpdateAvailable) {
                                            mirrorSnapshot = CheckedMirrorModelSnapshot(bundle, checkChannel, target.effectiveVersion)
                                        } else {
                                            mirrorSnapshot = null
                                            Toast.makeText(
                                                context,
                                                context.getString(R.string.model_hotfix_toast_mirror_up_to_date_fmt, bundle.version),
                                                Toast.LENGTH_SHORT,
                                            ).show()
                                        }
                                    } else {
                                        mirrorSnapshot = null
                                        checkReport = res.report
                                        val updatableCount = res.report.items.count { it.status == ModelUpdateStatus.UPDATE_AVAILABLE }
                                        Toast.makeText(
                                            context,
                                            context.getString(
                                                R.string.model_hotfix_toast_check_done_fmt,
                                                res.report.items.size,
                                                updatableCount,
                                            ),
                                            Toast.LENGTH_SHORT,
                                        ).show()
                                    }
                                }

                                is ModelUpdateCheckResult.Failed -> {
                                    mirrorSnapshot = null
                                    checkReport = null
                                    selectedIds = emptySet()
                                    batchSecurityError = null
                                    val msg = formatHotfixCheckFailure(context, res.reason, res.detail)
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.model_hotfix_toast_check_failed_fmt, msg),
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
                    text = stringResource(R.string.model_hotfix_btn_check),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelMedium,
                )
            }

            val selectedTargets = remember(allRows, selectedIds) {
                allRows.mapNotNull { it.remote?.takeIf { r -> r.id in selectedIds && r.isDownloadable } }
            }
            MaaButton(
                onClick = { launchBatchUpdate(selectedTargets) },
                enabled = actionWriteEnabled && selectedTargets.isNotEmpty(),
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = if (selectedTargets.isNotEmpty()) {
                        stringResource(R.string.model_hotfix_btn_batch_update_fmt, selectedTargets.size)
                    } else {
                        stringResource(R.string.model_hotfix_btn_batch_update)
                    },
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }

        // 顶部按钮行 2：导入本地模型 / 全部回滚内置
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaOutlinedButton(
                onClick = {
                    importLocalModelLauncher.launch(arrayOf("application/zip", "application/octet-stream", "*/*"))
                },
                enabled = actionWriteEnabled,
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(R.string.model_hotfix_btn_import_local),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelMedium,
                )
            }

            if (installedMap.isNotEmpty()) {
                MaaOutlinedButton(
                    onClick = {
                        if (!tryBeginWrite()) return@MaaOutlinedButton
                        scope.launch {
                            try {
                                val removed = runLauncher.whenIdle {
                                    val ok = withContext(Dispatchers.IO) { ModelHotfixManager.rollbackAllModels() }
                                    if (ok) {
                                        onRefreshAfterMutation()
                                        reloadInstalledMeta()
                                    }
                                    ok
                                }
                                if (removed) {
                                    mirrorSnapshot = null
                                    checkReport = null
                                    selectedIds = emptySet()
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.model_hotfix_toast_rollback_all_done),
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
                        text = stringResource(R.string.model_hotfix_btn_rollback_all),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }
        }

        MirrorChyanRidInputRow(
            ridInput = ridInput,
            storedRid = storedModelRid,
            enabled = !sectionBusy,
            labelRes = R.string.model_hotfix_mirrorchyan_rid_label,
            hintRes = R.string.model_hotfix_mirrorchyan_rid_hint,
            onValueChange = { next ->
                if (next != ridInput) {
                    ridInput = next
                    mirrorSnapshot = null
                }
            },
            onSave = {
                scope.launch {
                    appSettings.setMirrorchyanModelRid(ridInput)
                    Toast.makeText(
                        context,
                        context.getString(R.string.model_hotfix_toast_rid_saved),
                        Toast.LENGTH_SHORT,
                    ).show()
                }
            },
        )

        // 分组快捷筛选与本组全选栏
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            FilterChip(
                selected = selectedGroup == null,
                onClick = { selectedGroup = null },
                label = { Text(stringResource(R.string.model_hotfix_group_all)) },
            )
            for (group in ModelHotfixGroup.entries) {
                FilterChip(
                    selected = selectedGroup == group,
                    onClick = { selectedGroup = group },
                    label = { Text(stringResource(groupLabelRes(group))) },
                )
            }
        }

        if (selectableVisibleIds.isNotEmpty()) {
            val allGroupSelected = selectableVisibleIds.all { it in selectedIds }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.End,
            ) {
                TextButton(
                    onClick = {
                        selectedIds = if (allGroupSelected) {
                            selectedIds - selectableVisibleIds
                        } else {
                            selectedIds + selectableVisibleIds
                        }
                    },
                    enabled = actionWriteEnabled,
                ) {
                    Text(
                        text = stringResource(
                            if (allGroupSelected) {
                                R.string.model_hotfix_btn_clear_selection
                            } else {
                                R.string.model_hotfix_btn_select_group_updates
                            },
                        ),
                        style = MaterialTheme.typography.labelSmall,
                    )
                }
            }
        }

        // 逐模型列表行
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            for (row in visibleRows) {
                ModelHotfixItemRow(
                    row = row,
                    checked = row.id in selectedIds,
                    writeEnabled = actionWriteEnabled,
                    onCheckedChange = { isChecked ->
                        selectedIds = if (isChecked) selectedIds + row.id else selectedIds - row.id
                    },
                    onUpdateSingle = { remoteItem ->
                        if (!tryBeginWrite()) return@ModelHotfixItemRow
                        scope.launch {
                            var installed = false
                            try {
                                val outcome = modelUpdateService.updateSingleModel(
                                    item = remoteItem,
                                    runUnderIdleGate = { block -> runLauncher.whenIdle { block() } },
                                    onInstalledRefresh = {
                                        onRefreshAfterMutation()
                                        reloadInstalledMeta()
                                    },
                                )
                                when (outcome) {
                                    is SingleModelUpdateOutcome.Installed -> {
                                        installed = true
                                        selectedIds = selectedIds - remoteItem.id
                                        Toast.makeText(
                                            context,
                                            context.getString(R.string.model_hotfix_toast_single_updated_fmt, remoteItem.id),
                                            Toast.LENGTH_SHORT,
                                        ).show()
                                    }

                                    is SingleModelUpdateOutcome.ValidationFailed,
                                    is SingleModelUpdateOutcome.DownloadFailed,
                                    is SingleModelUpdateOutcome.Failed,
                                    -> {
                                        val errDetail = when (outcome) {
                                            is SingleModelUpdateOutcome.ValidationFailed -> formatModelHotfixRejection(context, outcome.code, outcome.detail)
                                            is SingleModelUpdateOutcome.DownloadFailed -> outcome.failure.message.resolve(context)
                                            is SingleModelUpdateOutcome.Failed -> outcome.message.resolve(context)
                                            is SingleModelUpdateOutcome.Installed -> ""
                                        }
                                        Toast.makeText(
                                            context,
                                            context.getString(R.string.model_hotfix_toast_single_failed_fmt, errDetail),
                                            Toast.LENGTH_LONG,
                                        ).show()
                                    }
                                }
                            } finally {
                                endWrite()
                            }
                            if (installed) refreshRemoteStatusAsync()
                        }
                    },
                    onRollbackSingle = { modelId ->
                        if (!tryBeginWrite()) return@ModelHotfixItemRow
                        scope.launch {
                            try {
                                val rolledBack = runLauncher.whenIdle {
                                    val ok = withContext(Dispatchers.IO) { ModelHotfixManager.rollbackSingleModel(modelId) }
                                    if (ok) {
                                        onRefreshAfterMutation()
                                        reloadInstalledMeta()
                                    }
                                    ok
                                }
                                if (rolledBack) {
                                    mirrorSnapshot = null
                                    checkReport = null
                                    selectedIds = selectedIds - modelId
                                    Toast.makeText(
                                        context,
                                        context.getString(R.string.model_hotfix_toast_rollback_single_fmt, modelId),
                                        Toast.LENGTH_SHORT,
                                    ).show()
                                }
                            } finally {
                                endWrite()
                            }
                        }
                    },
                )
            }
        }
    }
}
