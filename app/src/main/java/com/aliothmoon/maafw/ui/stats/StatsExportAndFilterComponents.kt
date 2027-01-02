package com.aliothmoon.maafw.ui.stats

import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.stats.AccountClearMode
import com.aliothmoon.maafw.stats.AccountClearResult
import com.aliothmoon.maafw.stats.AccountRegistrySnapshot
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.ClearableAccountTarget
import com.aliothmoon.maafw.stats.FishHabitatFilterEngine
import com.aliothmoon.maafw.stats.FishHandbookJumpTarget
import com.aliothmoon.maafw.stats.FishLocationFilterState
import com.aliothmoon.maafw.stats.FishRegionFilter
import com.aliothmoon.maafw.stats.FishWaterHabitatFilter
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.HarvestCatalog
import com.aliothmoon.maafw.stats.HarvestLedgerSnapshot
import com.aliothmoon.maafw.stats.HarvestStatsBus
import com.aliothmoon.maafw.stats.SpeciesStatItem
import com.aliothmoon.maafw.stats.StatsExportScope
import com.aliothmoon.maafw.stats.StatsReportExporter
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * 统计页一键脱敏 JSON 报告导出与单账号清理操作栏（可独立嵌入 `FishingStatsScreen`，零侵入）。
 *
 * - 支持按范围（综合 / 钓鱼 / 赶海 / 捕虫）生成脱敏 JSON 文件，通过 SAF `CreateDocument` 落盘或 `FileProvider` 分享；
 * - 附带单账号清理触发入口，清理确认弹窗仅展示脱敏别名与掩码哈希键，绝不曝光明文 UID。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun StatsJsonExportActionRow(
    fishingSnapshot: FishingLedgerSnapshot,
    harvestSnapshot: HarvestLedgerSnapshot,
    registry: AccountRegistrySnapshot,
    onRequestClearAccount: () -> Unit,
    modifier: Modifier = Modifier,
    catalog: HarvestCatalog? = null,
    initialScope: StatsExportScope = StatsExportScope.UNIFIED,
    isRunActive: Boolean = false,
) {
    val resolvedCatalog = catalog ?: rememberHarvestCatalog()
    val context = LocalContext.current
    val scopeCoroutine = rememberCoroutineScope()
    var exportScopeName by rememberSaveable { mutableStateOf(initialScope.name) }
    val exportScope = remember(exportScopeName) {
        runCatching { StatsExportScope.valueOf(exportScopeName) }.getOrDefault(StatsExportScope.UNIFIED)
    }
    var pendingJsonPayload by remember { mutableStateOf<String?>(null) }
    var busy by remember { mutableStateOf(false) }

    val activeAccount = remember(registry) {
        registry.accounts.firstOrNull { it.accountKey == registry.activeAccountKey }
    }
    val hasAnyData = fishingSnapshot.totalSessions > 0 || harvestSnapshot.sessions.isNotEmpty()
    val shareTitle = stringResource(R.string.stats_exp_share_chooser_title)
    val exportOkMsg = stringResource(R.string.stats_exp_toast_export_success)
    val exportFailMsg = stringResource(R.string.stats_exp_toast_export_failed)
    val shareFailMsg = stringResource(R.string.stats_exp_toast_share_failed)

    val createDocLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument("application/json"),
    ) { uri ->
        val jsonText = pendingJsonPayload
        pendingJsonPayload = null
        if (uri == null || jsonText == null) return@rememberLauncherForActivityResult
        busy = true
        scopeCoroutine.launch {
            val res = withContext(MaaDispatchers.IO) {
                StatsReportExporter.writeReportToUri(context, uri, jsonText)
            }
            busy = false
            Toast.makeText(
                context,
                if (res.isSuccess) exportOkMsg else exportFailMsg,
                Toast.LENGTH_SHORT,
            ).show()
        }
    }

    fun buildCurrentJsonAndName(): Pair<String, String> {
        val nowMs = System.currentTimeMillis()
        val report = StatsReportExporter.buildSanitizedReport(
            fishingSnapshot = fishingSnapshot,
            harvestSnapshot = harvestSnapshot,
            accountKey = registry.activeAccountKey,
            accountAlias = activeAccount?.alias.orEmpty(),
            slotNumber = activeAccount?.slotNumber,
            scope = exportScope,
            catalog = resolvedCatalog,
            nowMs = nowMs,
        )
        val json = StatsReportExporter.encodeReportJson(report)
        val fileName = StatsReportExporter.buildExportFileName(
            scope = exportScope,
            accountKey = registry.activeAccountKey,
            dayKey = serverGameDayKey(nowMs),
        )
        return json to fileName
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        // 报告范围选择条
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            StatsExportScope.entries.forEach { candidate ->
                MaaChoiceChip(
                    label = stringResource(exportScopeLabelRes(candidate)),
                    selected = exportScope == candidate,
                    onClick = { exportScopeName = candidate.name },
                )
            }
        }

        // 操作按钮行：SAF 导出 JSON / 系统分享 / 单账号安全清理
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            MaaOutlinedButton(
                enabled = hasAnyData && !busy,
                onClick = {
                    val (json, fileName) = buildCurrentJsonAndName()
                    pendingJsonPayload = json
                    createDocLauncher.launch(fileName)
                },
            ) {
                Icon(
                    imageVector = MaaIcons.Export,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(modifier = Modifier.width(6.dp))
                Text(text = stringResource(R.string.stats_exp_btn_export_json))
            }

            MaaOutlinedButton(
                enabled = hasAnyData && !busy,
                onClick = {
                    busy = true
                    val (json, fileName) = buildCurrentJsonAndName()
                    scopeCoroutine.launch {
                        val fileRes = withContext(MaaDispatchers.IO) {
                            StatsReportExporter.writeReportToShareCacheFile(context, fileName, json)
                        }
                        busy = false
                        val shared = fileRes.fold(
                            onSuccess = { file ->
                                StatsReportExporter.shareReportFile(context, file, shareTitle).isSuccess
                            },
                            onFailure = { false },
                        )
                        if (!shared) {
                            Toast.makeText(context, shareFailMsg, Toast.LENGTH_SHORT).show()
                        }
                    }
                },
            ) {
                Icon(
                    imageVector = MaaIcons.Share,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(modifier = Modifier.width(6.dp))
                Text(text = stringResource(R.string.stats_exp_btn_share_json))
            }

            MaaOutlinedButton(
                enabled = !isRunActive && !busy,
                colors = ButtonDefaults.outlinedButtonColors(
                    contentColor = MaterialTheme.colorScheme.error,
                ),
                onClick = onRequestClearAccount,
            ) {
                Icon(
                    imageVector = MaaIcons.Delete,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Spacer(modifier = Modifier.width(6.dp))
                Text(text = stringResource(R.string.stats_exp_btn_clear_account))
            }
        }
    }
}

/**
 * 按哈希账号键（或本地临时校验 9 位 UID 立即哈希匹配）清理单账号统计数据的二次确认弹窗。
 * 明文 UID 仅在用户点击确认的瞬时内存参与本地加盐哈希查找并立刻清空，绝不落盘、绝不写日志。
 */
@Composable
fun SingleAccountClearConfirmDialog(
    registry: AccountRegistrySnapshot,
    isRunActive: Boolean,
    onDismiss: () -> Unit,
    onCleared: (AccountClearResult) -> Unit = {},
) {
    val context = LocalContext.current
    var selectedAccountKey by remember(registry.activeAccountKey) {
        mutableStateOf(registry.activeAccountKey)
    }
    var clearMode by remember { mutableStateOf(AccountClearMode.CLEAR_STATS_ONLY) }
    var uidLookupInput by remember { mutableStateOf("") }
    var uidLookupError by remember { mutableStateOf(false) }
    var confirmedStepOne by remember { mutableStateOf(false) }

    val availableTargets = remember(registry) {
        buildList {
            StatsReportExporter.resolveClearableTarget(registry, AccountScopedStats.DEFAULT_ACCOUNT_KEY)
                ?.let(::add)
            registry.accounts.forEach { acc ->
                StatsReportExporter.resolveClearableTarget(registry, acc.accountKey)?.let(::add)
            }
            if (registry.hasUnrecognizedData) {
                StatsReportExporter.resolveClearableTarget(
                    registry,
                    AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY,
                )?.let(::add)
            }
        }
    }
    val currentTarget: ClearableAccountTarget? = remember(availableTargets, selectedAccountKey) {
        availableTargets.firstOrNull { it.accountKey == selectedAccountKey } ?: availableTargets.firstOrNull()
    }
    val effectiveMode = if (currentTarget?.canRemoveCompletely == true) {
        clearMode
    } else {
        AccountClearMode.CLEAR_STATS_ONLY
    }

    val clearedOkMsg = stringResource(R.string.stats_exp_toast_account_cleared)
    val clearedFailMsg = stringResource(R.string.stats_exp_toast_account_clear_failed)
    val runningLockedMsg = stringResource(R.string.stats_exp_clear_locked_running)

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = {
                uidLookupInput = ""
                onDismiss()
            },
            title = {
                Text(
                    text = stringResource(
                        if (confirmedStepOne) {
                            R.string.stats_exp_clear_step2_title
                        } else {
                            R.string.stats_exp_clear_dialog_title
                        },
                    ),
                    color = if (confirmedStepOne) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurface,
                )
            },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    if (isRunActive) {
                        Text(
                            text = runningLockedMsg,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    }

                    if (!confirmedStepOne) {
                        Text(
                            text = stringResource(R.string.stats_exp_clear_select_account_hint),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .horizontalScroll(rememberScrollState()),
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            availableTargets.forEach { item ->
                                val label = if (item.isDefault) {
                                    stringResource(R.string.account_default_label)
                                } else {
                                    "${item.displayLabel} (${item.maskedKeyTag})"
                                }
                                MaaChoiceChip(
                                    label = label,
                                    selected = currentTarget?.accountKey == item.accountKey,
                                    onClick = {
                                        selectedAccountKey = item.accountKey
                                        uidLookupError = false
                                    },
                                )
                            }
                        }

                        // 可选：通过本地加盐哈希按 9 位 UID 定位目标账号（明文仅内存瞬时匹配，绝不保存/打印）
                        if (registry.accounts.isNotEmpty()) {
                            OutlinedTextField(
                                value = uidLookupInput,
                                onValueChange = { raw ->
                                    uidLookupInput = raw.filter(Char::isDigit).take(9)
                                    uidLookupError = false
                                },
                                label = { Text(text = stringResource(R.string.stats_exp_clear_uid_lookup_label)) },
                                supportingText = {
                                    Text(
                                        text = stringResource(
                                            if (uidLookupError) {
                                                R.string.stats_exp_clear_uid_lookup_not_found
                                            } else {
                                                R.string.stats_exp_clear_uid_lookup_hint
                                            },
                                        ),
                                        color = if (uidLookupError) {
                                            MaterialTheme.colorScheme.error
                                        } else {
                                            MaterialTheme.colorScheme.onSurfaceVariant
                                        },
                                    )
                                },
                                isError = uidLookupError,
                                singleLine = true,
                                modifier = Modifier.fillMaxWidth(),
                            )
                        }

                        HorizontalDivider()

                        Text(
                            text = stringResource(R.string.stats_exp_clear_mode_label),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            MaaChoiceChip(
                                label = stringResource(R.string.stats_exp_clear_mode_stats_only),
                                selected = effectiveMode == AccountClearMode.CLEAR_STATS_ONLY,
                                onClick = { clearMode = AccountClearMode.CLEAR_STATS_ONLY },
                            )
                            if (currentTarget?.canRemoveCompletely == true) {
                                MaaChoiceChip(
                                    label = stringResource(R.string.stats_exp_clear_mode_remove_account),
                                    selected = effectiveMode == AccountClearMode.REMOVE_ACCOUNT_COMPLETELY,
                                    onClick = { clearMode = AccountClearMode.REMOVE_ACCOUNT_COMPLETELY },
                                )
                            }
                        }
                    } else {
                        val targetLabel = currentTarget?.let {
                            if (it.isDefault) {
                                stringResource(R.string.account_default_label)
                            } else {
                                "${it.displayLabel} (${it.maskedKeyTag})"
                            }
                        }.orEmpty()
                        Text(
                            text = stringResource(
                                if (effectiveMode == AccountClearMode.REMOVE_ACCOUNT_COMPLETELY) {
                                    R.string.stats_exp_clear_step2_remove_body_fmt
                                } else {
                                    R.string.stats_exp_clear_step2_stats_body_fmt
                                },
                                targetLabel,
                            ),
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                    }
                }
            },
            confirmButton = {
                if (!confirmedStepOne) {
                    TextButton(
                        enabled = !isRunActive && currentTarget != null,
                        onClick = {
                            val manager = AccountScopedStatsBus.currentManager()
                            if (uidLookupInput.isNotEmpty()) {
                                val resolved = manager?.let {
                                    StatsReportExporter.resolveRegisteredHashedKeyByRawUid(it, uidLookupInput)
                                }
                                // 立即清零内存中的原始 UID 输入
                                uidLookupInput = ""
                                if (resolved == null) {
                                    uidLookupError = true
                                    return@TextButton
                                }
                                selectedAccountKey = resolved
                            }
                            confirmedStepOne = true
                        },
                    ) {
                        Text(text = stringResource(R.string.stats_exp_clear_next_step))
                    }
                } else {
                    MaaButton(
                        enabled = !isRunActive && currentTarget != null,
                        colors = ButtonDefaults.buttonColors(
                            containerColor = MaterialTheme.colorScheme.error,
                            contentColor = MaterialTheme.colorScheme.onError,
                        ),
                        onClick = {
                            uidLookupInput = ""
                            val target = currentTarget ?: return@MaaButton
                            val manager = AccountScopedStatsBus.currentManager()
                            val result = if (manager != null) {
                                StatsReportExporter.clearAccountByHashedKey(
                                    manager = manager,
                                    accountKey = target.accountKey,
                                    mode = effectiveMode,
                                    isRunActive = { LiveRunMetricsBus.state.value.runId != null },
                                ).also {
                                    if (it.ok) {
                                        AccountScopedStatsBus.reload()
                                        FishingStatsBus.reload()
                                        HarvestStatsBus.reload()
                                    }
                                }
                            } else {
                                AccountClearResult(
                                    ok = false,
                                    accountKey = target.accountKey,
                                    mode = effectiveMode,
                                    error = "Account manager not initialized",
                                )
                            }
                            Toast.makeText(
                                context,
                                if (result.ok) clearedOkMsg else clearedFailMsg,
                                Toast.LENGTH_SHORT,
                            ).show()
                            onCleared(result)
                            onDismiss()
                        },
                    ) {
                        Text(text = stringResource(R.string.stats_exp_clear_confirm_execute))
                    }
                }
            },
            dismissButton = {
                TextButton(
                    onClick = {
                        uidLookupInput = ""
                        if (confirmedStepOne) {
                            confirmedStepOne = false
                        } else {
                            onDismiss()
                        }
                    },
                ) {
                    Text(text = stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}

/**
 * 鱼种水域栖息地与区域筛选条（对齐 PC `FishingLocationFilterBar` 与 `harvest_catalog.json`）：
 * - 按海域 / 河流 / 高山湖 / 低地湖 / 瀑布筛选鱼种，仅在存在未归类鱼种时露出「未分类」胶囊；
 * - 可选展示本岛 / 河夏 / 塔法 / 星海区域筛选，并即时汇总筛选后条数、出金/出紫与焕彩统计。
 */
@Composable
fun FishWaterHabitatFilterBar(
    filter: FishLocationFilterState,
    onFilterChange: (FishLocationFilterState) -> Unit,
    speciesItems: List<SpeciesStatItem>,
    modifier: Modifier = Modifier,
    catalog: HarvestCatalog? = null,
    showRegionRow: Boolean = true,
) {
    val resolvedCatalog = catalog ?: rememberHarvestCatalog()
    val unclassifiedCount = remember(speciesItems, resolvedCatalog) {
        FishHabitatFilterEngine.countUnclassified(speciesItems, resolvedCatalog)
    }
    val filteredItems = remember(speciesItems, filter, resolvedCatalog) {
        FishHabitatFilterEngine.filterSpecies(speciesItems, filter, resolvedCatalog)
    }
    val summary = remember(filteredItems) {
        FishHabitatFilterEngine.summarizeFilteredRarity(filteredItems)
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = stringResource(R.string.stats_exp_habitat_filter_title),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            if (filter.isFiltered) {
                TextButton(
                    onClick = { onFilterChange(FishLocationFilterState.DEFAULT) },
                ) {
                    Text(
                        text = stringResource(R.string.stats_exp_habitat_reset),
                        style = MaterialTheme.typography.labelSmall,
                    )
                }
            }
        }

        // 水域栖息地筛选胶囊条
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            val habitatOptions = buildList {
                add(FishWaterHabitatFilter.ALL)
                add(FishWaterHabitatFilter.SEA)
                add(FishWaterHabitatFilter.RIVER)
                add(FishWaterHabitatFilter.HIGH_LAKE)
                add(FishWaterHabitatFilter.LOW_LAKE)
                add(FishWaterHabitatFilter.WATERFALL)
                if (unclassifiedCount > 0 || filter.habitat == FishWaterHabitatFilter.UNCLASSIFIED) {
                    add(FishWaterHabitatFilter.UNCLASSIFIED)
                }
            }
            habitatOptions.forEach { option ->
                MaaChoiceChip(
                    label = stringResource(habitatLabelRes(option)),
                    selected = filter.habitat == option,
                    onClick = { onFilterChange(filter.copy(habitat = option)) },
                )
            }
        }

        // 地图区域筛选条
        if (showRegionRow) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                FishRegionFilter.entries.forEach { region ->
                    MaaChoiceChip(
                        label = stringResource(regionLabelRes(region)),
                        selected = filter.region == region,
                        onClick = { onFilterChange(filter.copy(region = region)) },
                    )
                }
            }
        }

        if (filter.isFiltered) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaToneBadge(
                    text = stringResource(
                        R.string.stats_exp_habitat_matched_fmt,
                        summary.speciesCount,
                        summary.totalCatches,
                    ),
                    tone = MaaTheme.palette.info,
                )
                if (summary.goldCatches > 0) {
                    MaaToneBadge(
                        text = stringResource(R.string.stats_exp_habitat_gold_fmt, summary.goldCatches),
                        tone = MaaTheme.palette.warning,
                    )
                }
                if (summary.purpleCatches > 0) {
                    MaaToneBadge(
                        text = stringResource(R.string.stats_exp_habitat_purple_fmt, summary.purpleCatches),
                        tone = MaaTheme.palette.violet,
                    )
                }
                if (summary.radiantCatches > 0) {
                    MaaToneBadge(
                        text = stringResource(R.string.stats_exp_habitat_radiant_fmt, summary.radiantCatches),
                        tone = radiantTone(),
                    )
                }
            }
        }
    }
}

/**
 * 带水域标签与「点鱼直跳生物图鉴」回调的单鱼种统计行组件。
 */
@Composable
fun FishSpeciesHandbookJumpRow(
    item: SpeciesStatItem,
    onJumpToHandbook: (FishHandbookJumpTarget) -> Unit,
    modifier: Modifier = Modifier,
    catalog: HarvestCatalog? = null,
) {
    val resolvedCatalog = catalog ?: rememberHarvestCatalog()
    val target = remember(item.name, resolvedCatalog) {
        FishHabitatFilterEngine.resolveHandbookTarget(item.name, resolvedCatalog)
    }
    val shape = RoundedCornerShape(10.dp)
    val tone = rarityTone(item.rarity)
    val habitatTag = remember(target) {
        if (target == null || target.habitat.isBlank()) {
            ""
        } else {
            val whereLabel = SpeciesMetadataFormatter.formatWhere(target.where)
            val habLabel = SpeciesMetadataFormatter.formatHabitat(target.habitat)
            "$whereLabel · $habLabel"
        }
    }

    Surface(
        modifier = modifier
            .fillMaxWidth()
            .then(
                if (target != null) {
                    Modifier.maaClickable(shape = shape, onClick = { onJumpToHandbook(target) })
                } else {
                    Modifier
                },
            ),
        shape = shape,
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f),
        ),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            HandbookItemIcon(
                itemName = item.name,
                size = 30.dp,
                contentDescription = item.name,
                fallback = { RarityMiniPill(rarity = item.rarity, tone = tone) },
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = item.name,
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    RarityMiniPill(rarity = item.rarity, tone = tone)
                }
                if (habitatTag.isNotEmpty()) {
                    Text(
                        text = habitatTag,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
            Column(
                horizontalAlignment = Alignment.End,
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = "x${item.count}",
                    style = MaterialTheme.typography.labelLarge.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                if (item.radiantCount > 0) {
                    Text(
                        text = stringResource(R.string.stats_exp_habitat_radiant_fmt, item.radiantCount),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = radiantTone().content,
                    )
                }
            }
            if (target != null) {
                Icon(
                    imageVector = MaaIcons.ChevronRight,
                    contentDescription = stringResource(R.string.stats_exp_jump_handbook_cd),
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(18.dp),
                )
            }
        }
    }
}

/**
 * 一步挂接复合卡片：将「JSON 导出 / 单账号清理确认弹窗 / 水域栖息地筛选条 / 点鱼直跳生物图鉴」封装为统一卡片，
 * 集成者无需改动内部细节即可在 `FishingStatsScreen` 中一步接入。
 */
@Composable
fun StatsExportAndHabitatToolbarCard(
    locationFilter: FishLocationFilterState,
    onLocationFilterChange: (FishLocationFilterState) -> Unit,
    speciesItems: List<SpeciesStatItem>,
    onJumpToHandbook: ((FishHandbookJumpTarget) -> Unit)? = null,
    modifier: Modifier = Modifier,
    fishingSnapshot: FishingLedgerSnapshot? = null,
    harvestSnapshot: HarvestLedgerSnapshot? = null,
    registry: AccountRegistrySnapshot? = null,
    showFilteredPreviewList: Boolean = false,
    onAccountCleared: (AccountClearResult) -> Unit = {},
) {
    val busFishing by FishingStatsBus.state.collectAsStateWithLifecycle()
    val busHarvest by HarvestStatsBus.state.collectAsStateWithLifecycle()
    val busRegistry by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val liveMetrics by LiveRunMetricsBus.state.collectAsStateWithLifecycle()
    val catalog = rememberHarvestCatalog()

    val effFishing = fishingSnapshot ?: busFishing
    val effHarvest = harvestSnapshot ?: busHarvest
    val effRegistry = registry ?: busRegistry
    val isRunActive = liveMetrics.runId != null

    var showClearDialog by remember { mutableStateOf(false) }

    val filteredSpecies = remember(speciesItems, locationFilter, catalog) {
        FishHabitatFilterEngine.filterSpecies(speciesItems, locationFilter, catalog)
    }

    MaaCard(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            StatsJsonExportActionRow(
                fishingSnapshot = effFishing,
                harvestSnapshot = effHarvest,
                registry = effRegistry,
                onRequestClearAccount = { showClearDialog = true },
                catalog = catalog,
                isRunActive = isRunActive,
            )

            HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f))

            FishWaterHabitatFilterBar(
                filter = locationFilter,
                onFilterChange = onLocationFilterChange,
                speciesItems = speciesItems,
                catalog = catalog,
            )

            if (showFilteredPreviewList && onJumpToHandbook != null && filteredSpecies.isNotEmpty()) {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    filteredSpecies.take(MAX_INLINE_SPECIES_PREVIEW).forEach { item ->
                        FishSpeciesHandbookJumpRow(
                            item = item,
                            onJumpToHandbook = onJumpToHandbook,
                            catalog = catalog,
                        )
                    }
                }
            }
        }
    }

    if (showClearDialog) {
        SingleAccountClearConfirmDialog(
            registry = effRegistry,
            isRunActive = isRunActive,
            onDismiss = { showClearDialog = false },
            onCleared = onAccountCleared,
        )
    }
}

private const val MAX_INLINE_SPECIES_PREVIEW = 8

@StringRes
private fun exportScopeLabelRes(scope: StatsExportScope): Int = when (scope) {
    StatsExportScope.UNIFIED -> R.string.stats_exp_scope_unified
    StatsExportScope.FISH -> R.string.stats_exp_scope_fish
    StatsExportScope.SHORE -> R.string.stats_exp_scope_shore
    StatsExportScope.INSECT -> R.string.stats_exp_scope_insect
}

@StringRes
private fun habitatLabelRes(filter: FishWaterHabitatFilter): Int = when (filter) {
    FishWaterHabitatFilter.ALL -> R.string.stats_exp_habitat_all
    FishWaterHabitatFilter.SEA -> R.string.stats_exp_habitat_sea
    FishWaterHabitatFilter.RIVER -> R.string.stats_exp_habitat_river
    FishWaterHabitatFilter.HIGH_LAKE -> R.string.stats_exp_habitat_high_lake
    FishWaterHabitatFilter.LOW_LAKE -> R.string.stats_exp_habitat_low_lake
    FishWaterHabitatFilter.WATERFALL -> R.string.stats_exp_habitat_waterfall
    FishWaterHabitatFilter.UNCLASSIFIED -> R.string.stats_exp_habitat_unclassified
}

@StringRes
private fun regionLabelRes(filter: FishRegionFilter): Int = when (filter) {
    FishRegionFilter.ALL -> R.string.stats_exp_region_all
    FishRegionFilter.HOME -> R.string.stats_exp_region_home
    FishRegionFilter.HEXIA -> R.string.stats_exp_region_hexia
    FishRegionFilter.TAFA -> R.string.stats_exp_region_tafa
    FishRegionFilter.STARSEA -> R.string.stats_exp_region_starsea
}
