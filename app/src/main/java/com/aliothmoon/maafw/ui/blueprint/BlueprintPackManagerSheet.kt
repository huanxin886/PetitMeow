package com.aliothmoon.maafw.ui.blueprint

import android.content.ActivityNotFoundException
import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Architecture
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Difference
import androidx.compose.material.icons.outlined.FileUpload
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Palette
import androidx.compose.material.icons.outlined.Shield
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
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
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.blueprint.BlueprintDiffAndPlanReport
import com.aliothmoon.maafw.blueprint.BlueprintDiffService
import com.aliothmoon.maafw.blueprint.BlueprintPackImportResult
import com.aliothmoon.maafw.blueprint.BlueprintPackMeta
import com.aliothmoon.maafw.blueprint.BlueprintPackSource
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.PetitHelpButton
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject

private data class BlueprintPackRowItem(
    val meta: BlueprintPackMeta,
    val isActive: Boolean,
    val isValid: Boolean,
)

private data class BlueprintBannerNotice(
    val message: String,
    val isError: Boolean,
)

/**
 * 星球蓝图包上传与管理底部弹窗（复用于任务配置页、岛屿地图编辑器与内置 AI 助手）。
 *
 * 功能：
 * - 通过 Android SAF 文件选择器导入 `.json` / `.zip` 蓝图包并强制经 `BlueprintJsonCodec` 严格校验；
 * - 展示蓝图包列表（用户上传 / AI·MCP 徽标、岛型、目标数、格数、`KEEP` 保护格数、激活标记、校验态）；
 * - 支持一键设为当前激活蓝图、展开只读三方差分 8 态预演摘要与删除包。
 */
@Composable
fun BlueprintPackManagerSheet(
    onDismiss: () -> Unit,
    packStore: BlueprintPackStore = koinInject(),
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val diffService = remember(packStore) {
        BlueprintDiffService(
            packStore = packStore,
            piRootProvider = { packStore.blueprintsRootOrNull()?.parentFile?.parentFile },
        )
    }

    var items by remember { mutableStateOf<List<BlueprintPackRowItem>>(emptyList()) }
    var loading by remember { mutableStateOf(true) }
    var importing by remember { mutableStateOf(false) }
    var notice by remember { mutableStateOf<BlueprintBannerNotice?>(null) }
    var expandedDiffPackId by remember { mutableStateOf<String?>(null) }
    var expandedDiffReport by remember { mutableStateOf<BlueprintDiffAndPlanReport?>(null) }
    var diffLoading by remember { mutableStateOf(false) }
    var deleteCandidate by remember { mutableStateOf<BlueprintPackMeta?>(null) }
    var editingPackId by remember { mutableStateOf<String?>(null) }
    var showImageMatcher by remember { mutableStateOf(false) }

    suspend fun reloadPacks() {
        val loaded = withContext(MaaDispatchers.IO) {
            val activeId = packStore.getActivePackId()
            packStore.listPacks().map { meta ->
                val valid = packStore.loadPack(meta.packId)?.validation?.valid == true
                BlueprintPackRowItem(
                    meta = meta,
                    isActive = meta.packId == activeId,
                    isValid = valid,
                )
            }
        }
        items = loaded
        loading = false
    }

    LaunchedEffect(packStore) {
        reloadPacks()
    }

    val importPickerLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        importing = true
        notice = null
        scope.launch {
            val fileName = resolveDocumentDisplayName(context, uri)
            val result = withContext(MaaDispatchers.IO) {
                val stream = runCatching { context.contentResolver.openInputStream(uri) }.getOrNull()
                    ?: return@withContext BlueprintPackImportResult.Failure(
                        code = "stream_open_failed",
                        message = "Unable to open selected document stream.",
                    )
                stream.use { input ->
                    packStore.importStream(
                        input = input,
                        fileName = fileName,
                        source = BlueprintPackSource.USER_UPLOAD,
                        activate = false,
                    )
                }
            }
            importing = false
            when (result) {
                is BlueprintPackImportResult.Success -> {
                    notice = BlueprintBannerNotice(
                        message = context.getString(
                            R.string.blueprint_mgr_import_success,
                            result.meta.name,
                            result.meta.cellCount,
                            result.meta.protectedCellCount,
                        ),
                        isError = false,
                    )
                    reloadPacks()
                }

                is BlueprintPackImportResult.Failure -> {
                    notice = BlueprintBannerNotice(
                        message = context.getString(R.string.blueprint_mgr_import_failed, result.message),
                        isError = true,
                    )
                }
            }
        }
    }

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.blueprint_mgr_title),
                onClose = onDismiss,
                trailing = { PetitHelpButton(workbenchId = "blueprint") },
            )
            Text(
                text = stringResource(R.string.blueprint_mgr_subtitle),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                MaaButton(
                    enabled = !importing,
                    onClick = {
                        try {
                            importPickerLauncher.launch(
                                arrayOf(
                                    "application/json",
                                    "text/json",
                                    "application/zip",
                                    "application/x-zip-compressed",
                                    "application/octet-stream",
                                    "text/csv",
                                    "text/comma-separated-values",
                                    "text/plain",
                                ),
                            )
                        } catch (_: ActivityNotFoundException) {
                            notice = BlueprintBannerNotice(
                                message = context.getString(R.string.blueprint_mgr_picker_unavailable),
                                isError = true,
                            )
                        }
                    },
                    modifier = Modifier.weight(1f),
                ) {
                    if (importing) {
                        CircularProgressIndicator(
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                            strokeWidth = MaaDesignTokens.Border.spinner,
                            color = MaterialTheme.colorScheme.onPrimary,
                        )
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(
                            text = stringResource(R.string.blueprint_mgr_importing),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    } else {
                        Icon(
                            imageVector = Icons.Outlined.FileUpload,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                        )
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                        Text(
                            text = stringResource(R.string.blueprint_mgr_upload_action),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
                MaaOutlinedButton(
                    enabled = !importing,
                    onClick = { showImageMatcher = true },
                    modifier = Modifier.weight(1f),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Image,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                    Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.xs))
                    Text(
                        text = stringResource(R.string.blueprint_mgr_image_action),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            notice?.let { banner ->
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(10.dp),
                    color = if (banner.isError) {
                        MaterialTheme.colorScheme.errorContainer
                    } else {
                        MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.6f)
                    },
                ) {
                    Text(
                        text = banner.message,
                        style = MaterialTheme.typography.bodySmall,
                        color = if (banner.isError) {
                            MaterialTheme.colorScheme.onErrorContainer
                        } else {
                            MaterialTheme.colorScheme.onPrimaryContainer
                        },
                        modifier = Modifier.padding(horizontal = 12.dp, vertical = 8.dp),
                    )
                }
            }

            when {
                loading -> Column(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    verticalArrangement = Arrangement.Center,
                    horizontalAlignment = Alignment.CenterHorizontally,
                ) {
                    CircularProgressIndicator()
                }

                items.isEmpty() -> MaaEmptyState(
                    icon = Icons.Outlined.Architecture,
                    title = stringResource(R.string.blueprint_mgr_empty_title),
                    hint = stringResource(R.string.blueprint_mgr_empty_hint),
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                )

                else -> LazyColumn(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    items(items, key = { it.meta.packId }) { row ->
                        val isDiffExpanded = expandedDiffPackId == row.meta.packId
                        BlueprintPackCard(
                            row = row,
                            diffExpanded = isDiffExpanded,
                            diffLoading = isDiffExpanded && diffLoading,
                            diffReport = if (isDiffExpanded) expandedDiffReport else null,
                            onActivate = {
                                scope.launch {
                                    val res = withContext(MaaDispatchers.IO) {
                                        packStore.setActivePack(row.meta.packId)
                                    }
                                    res.fold(
                                        onSuccess = { activated ->
                                            notice = BlueprintBannerNotice(
                                                message = context.getString(
                                                    R.string.blueprint_mgr_activate_success,
                                                    activated.name,
                                                ),
                                                isError = false,
                                            )
                                            reloadPacks()
                                        },
                                        onFailure = { err ->
                                            notice = BlueprintBannerNotice(
                                                message = context.getString(
                                                    R.string.blueprint_mgr_activate_failed,
                                                    err.message ?: err.javaClass.simpleName,
                                                ),
                                                isError = true,
                                            )
                                        },
                                    )
                                }
                            },
                            onToggleDiff = {
                                if (isDiffExpanded) {
                                    expandedDiffPackId = null
                                    expandedDiffReport = null
                                } else {
                                    expandedDiffPackId = row.meta.packId
                                    expandedDiffReport = null
                                    diffLoading = true
                                    scope.launch {
                                        val evaluated = withContext(MaaDispatchers.IO) {
                                            diffService.evaluate(packId = row.meta.packId)
                                        }
                                        diffLoading = false
                                        evaluated.fold(
                                            onSuccess = { report -> expandedDiffReport = report },
                                            onFailure = { err ->
                                                expandedDiffPackId = null
                                                notice = BlueprintBannerNotice(
                                                    message = context.getString(
                                                        R.string.blueprint_mgr_import_failed,
                                                        err.message ?: err.javaClass.simpleName,
                                                    ),
                                                    isError = true,
                                                )
                                            },
                                        )
                                    }
                                }
                            },
                            onEditMaterials = { editingPackId = row.meta.packId },
                            onRequestDelete = { deleteCandidate = row.meta },
                        )
                    }
                }
            }
        }
    }

    editingPackId?.let { targetPackId ->
        BlueprintMaterialEditorSheet(
            packId = targetPackId,
            packStore = packStore,
            onDismiss = { editingPackId = null },
            onSaved = { savedMeta ->
                notice = BlueprintBannerNotice(
                    message = context.getString(
                        R.string.blueprint_editor_saved,
                        savedMeta.name,
                        savedMeta.cellCount,
                    ),
                    isError = false,
                )
                scope.launch { reloadPacks() }
            },
        )
    }

    if (showImageMatcher) {
        BlueprintImageImportDialog(
            packStore = packStore,
            onDismiss = { showImageMatcher = false },
            onImported = { importedMeta ->
                showImageMatcher = false
                notice = BlueprintBannerNotice(
                    message = context.getString(
                        R.string.blueprint_mgr_import_success,
                        importedMeta.name,
                        importedMeta.cellCount,
                        importedMeta.protectedCellCount,
                    ),
                    isError = false,
                )
                scope.launch { reloadPacks() }
            },
        )
    }

    deleteCandidate?.let { candidate ->
        AlertDialog(
            onDismissRequest = { deleteCandidate = null },
            title = { Text(stringResource(R.string.blueprint_mgr_delete_confirm_title)) },
            text = { Text(stringResource(R.string.blueprint_mgr_delete_confirm_msg, candidate.name)) },
            confirmButton = {
                TextButton(
                    colors = ButtonDefaults.textButtonColors(contentColor = MaterialTheme.colorScheme.error),
                    onClick = {
                        deleteCandidate = null
                        scope.launch {
                            val res = withContext(MaaDispatchers.IO) {
                                packStore.deletePack(candidate.packId)
                            }
                            res.fold(
                                onSuccess = {
                                    if (expandedDiffPackId == candidate.packId) {
                                        expandedDiffPackId = null
                                        expandedDiffReport = null
                                    }
                                    notice = BlueprintBannerNotice(
                                        message = context.getString(
                                            R.string.blueprint_mgr_delete_success,
                                            candidate.name,
                                        ),
                                        isError = false,
                                    )
                                    reloadPacks()
                                },
                                onFailure = { err ->
                                    notice = BlueprintBannerNotice(
                                        message = context.getString(
                                            R.string.blueprint_mgr_delete_failed,
                                            err.message ?: err.javaClass.simpleName,
                                        ),
                                        isError = true,
                                    )
                                },
                            )
                        }
                    },
                ) {
                    Text(stringResource(R.string.blueprint_mgr_action_delete))
                }
            },
            dismissButton = {
                TextButton(onClick = { deleteCandidate = null }) {
                    Text(stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun BlueprintPackCard(
    row: BlueprintPackRowItem,
    diffExpanded: Boolean,
    diffLoading: Boolean,
    diffReport: BlueprintDiffAndPlanReport?,
    onActivate: () -> Unit,
    onToggleDiff: () -> Unit,
    onEditMaterials: () -> Unit,
    onRequestDelete: () -> Unit,
) {
    val palette = MaaTheme.palette
    val scheme = MaterialTheme.colorScheme
    val borderColor = if (row.isActive) scheme.primary else scheme.outline

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = scheme.surface,
        border = BorderStroke(if (row.isActive) 1.5.dp else MaaDesignTokens.Separator.thickness, borderColor),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                Text(
                    text = row.meta.name,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                if (row.isActive) {
                    BlueprintBadge(
                        text = stringResource(R.string.blueprint_mgr_badge_active),
                        fg = palette.success.content,
                        bg = palette.success.container,
                    )
                }
            }

            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                val sourceTone = if (row.meta.source == BlueprintPackSource.USER_UPLOAD) {
                    palette.info
                } else {
                    palette.violet
                }
                BlueprintBadge(
                    text = stringResource(
                        if (row.meta.source == BlueprintPackSource.USER_UPLOAD) {
                            R.string.blueprint_mgr_source_user
                        } else {
                            R.string.blueprint_mgr_source_ai
                        },
                    ),
                    fg = sourceTone.content,
                    bg = sourceTone.container,
                )
                BlueprintBadge(
                    text = stringResource(
                        if (row.isValid) R.string.blueprint_mgr_badge_valid else R.string.blueprint_mgr_badge_invalid,
                    ),
                    fg = if (row.isValid) palette.success.content else scheme.onErrorContainer,
                    bg = if (row.isValid) palette.success.container else scheme.errorContainer,
                )
            }

            Text(
                text = stringResource(
                    R.string.blueprint_mgr_meta_line,
                    row.meta.islandType,
                    row.meta.targetCount,
                    row.meta.cellCount,
                    row.meta.protectedCellCount,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = stringResource(
                    R.string.blueprint_mgr_meta_rev_sha,
                    row.meta.revision,
                    row.meta.sha256.take(12),
                ),
                style = MaterialTheme.typography.labelSmall,
                fontFamily = FontFamily.Monospace,
                color = scheme.onSurfaceVariant,
            )

            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = 4.dp),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (!row.isActive) {
                    MaaButton(
                        enabled = row.isValid,
                        onClick = onActivate,
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.CheckCircle,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                        Spacer(modifier = Modifier.width(4.dp))
                        Text(
                            text = stringResource(R.string.blueprint_mgr_action_activate),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
                MaaOutlinedButton(
                    enabled = row.isValid,
                    onClick = onEditMaterials,
                    modifier = Modifier.weight(1f),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Palette,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(modifier = Modifier.width(4.dp))
                    Text(
                        text = stringResource(R.string.blueprint_mgr_action_edit),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                MaaOutlinedButton(
                    onClick = onToggleDiff,
                    modifier = Modifier.weight(1f),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Difference,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(modifier = Modifier.width(4.dp))
                    Text(
                        text = stringResource(
                            if (diffExpanded) R.string.blueprint_mgr_action_hide_diff
                            else R.string.blueprint_mgr_action_preview_diff,
                        ),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                TextButton(
                    onClick = onRequestDelete,
                    colors = ButtonDefaults.textButtonColors(contentColor = scheme.error),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.DeleteOutline,
                        contentDescription = stringResource(R.string.blueprint_mgr_action_delete),
                        modifier = Modifier.size(18.dp),
                    )
                }
            }

            if (diffExpanded) {
                HorizontalDivider(
                    thickness = MaaDesignTokens.Separator.thickness,
                    color = scheme.outlineVariant,
                )
                if (diffLoading) {
                    Row(
                        modifier = Modifier.padding(vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        CircularProgressIndicator(modifier = Modifier.size(16.dp), strokeWidth = 2.dp)
                        Text(
                            text = stringResource(R.string.blueprint_mgr_diff_title),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                } else if (diffReport != null) {
                    BlueprintDiffPreviewPanel(report = diffReport)
                }
            }
        }
    }
}

@Composable
private fun BlueprintDiffPreviewPanel(report: BlueprintDiffAndPlanReport) {
    val scheme = MaterialTheme.colorScheme
    val p = report.combinedProgress
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(8.dp),
        color = scheme.surfaceContainerLow,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Text(
                text = stringResource(R.string.blueprint_mgr_diff_title),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.SemiBold,
                color = scheme.onSurface,
            )
            Text(
                text = stringResource(
                    R.string.blueprint_mgr_diff_counts_line,
                    p.totalTargets,
                    p.satisfiedCount,
                    p.alreadyPresentCount,
                    p.verifiedCount,
                    p.pendingCount,
                    p.unknownCount,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurface,
            )
            Text(
                text = stringResource(
                    R.string.blueprint_mgr_diff_alerts_line,
                    p.waitingSyncCount,
                    p.blockedCount,
                    p.misplacedCount,
                    p.conflictCount,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = if (p.conflictCount > 0 || p.misplacedCount > 0) scheme.error else scheme.onSurfaceVariant,
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Shield,
                    contentDescription = null,
                    tint = if (report.protectedZonesIntact) scheme.primary else scheme.error,
                    modifier = Modifier.size(14.dp),
                )
                Text(
                    text = if (report.protectedZonesIntact) {
                        stringResource(
                            R.string.blueprint_mgr_diff_protected_ok,
                            report.protectedZoneCount,
                            report.protectedCellCount,
                        )
                    } else {
                        stringResource(R.string.blueprint_mgr_diff_protected_violation)
                    },
                    style = MaterialTheme.typography.bodySmall,
                    color = if (report.protectedZonesIntact) scheme.onSurfaceVariant else scheme.error,
                )
            }
            Text(
                text = stringResource(
                    R.string.blueprint_mgr_diff_batches_line,
                    report.plannedBatches.size,
                    report.batchLimit,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = stringResource(
                    if (report.snapshotStatus == BlueprintDiffService.SNAPSHOT_STATUS_MISSING) {
                        R.string.blueprint_mgr_diff_snapshot_missing
                    } else {
                        R.string.blueprint_mgr_diff_snapshot_live
                    },
                ),
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = stringResource(
                    if (report.calibrationGate.passed) {
                        R.string.blueprint_mgr_diff_gate_passed
                    } else {
                        R.string.blueprint_mgr_diff_gate_blocked
                    },
                ),
                style = MaterialTheme.typography.labelSmall,
                color = if (report.calibrationGate.passed) scheme.primary else scheme.error,
            )
        }
    }
}

@Composable
private fun BlueprintBadge(
    text: String,
    fg: Color,
    bg: Color,
) {
    Surface(
        shape = RoundedCornerShape(6.dp),
        color = bg,
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            fontWeight = FontWeight.Medium,
            color = fg,
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
        )
    }
}

private fun resolveDocumentDisplayName(context: Context, uri: Uri): String? = runCatching {
    context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
        if (cursor.moveToFirst()) {
            val idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
            if (idx >= 0) cursor.getString(idx) else null
        } else {
            null
        }
    }
}.getOrNull() ?: uri.lastPathSegment
