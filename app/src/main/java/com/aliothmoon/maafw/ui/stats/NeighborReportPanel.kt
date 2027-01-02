package com.aliothmoon.maafw.ui.stats

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowLeft
import androidx.compose.material.icons.automirrored.filled.KeyboardArrowRight
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.stats.ManualCorrectionResult
import com.aliothmoon.maafw.stats.NeighborDayRowRecord
import com.aliothmoon.maafw.stats.NeighborFeedbackKind
import com.aliothmoon.maafw.stats.NeighborObservedFeedbackRecord
import com.aliothmoon.maafw.stats.NeighborReportBus
import com.aliothmoon.maafw.stats.NeighborReportSnapshot
import com.aliothmoon.maafw.stats.NeighborTaskCellRecord
import com.aliothmoon.maafw.stats.NeighborTaskKind
import com.aliothmoon.maafw.stats.NeighborTaskStatus
import com.aliothmoon.maafw.stats.REBELLA_MAX_DAILY_STONES
import com.aliothmoon.maafw.stats.isLuckyStoneNeighbor
import com.aliothmoon.maafw.stats.neighborSupportsSpecialAbility
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.neighbor.NeighborDirectoryRuntime
import java.time.YearMonth
import java.util.Locale
import kotlinx.coroutines.withContext

private data class PendingCellEdit(
    val dayKey: String,
    val neighborId: String,
    val neighborLabel: String,
    val kind: NeighborTaskKind,
    val currentCell: NeighborTaskCellRecord,
    val revision: Long,
)

/** 供 [FishingStatsScreen] 在 LazyColumn 中直接挂载的友邻日报分区入口。 */
internal fun LazyListScope.neighborReportSection(
    snapshot: NeighborReportSnapshot,
    todayKey: String,
    onSyncToday: (() -> Unit)? = null,
    onScanPreferences: (() -> Unit)? = null,
) {
    item(key = "neighbor_report_panel") {
        NeighborReportPanel(
            snapshot = snapshot,
            todayKey = todayKey,
            modifier = Modifier.fillMaxWidth(),
            onSyncToday = onSyncToday,
            onScanPreferences = onScanPreferences,
        )
    }
}

/**
 * 友邻日报独立面板组件（#1519 下半场）：
 * - 按月历热力格选择任意游戏日查看每位友邻的委托 / 闲聊 / 送礼 / 能力 / 同行执行结果；
 * - 支持点击任意单元格执行手工修正（含热贝尔开石次数 0..3 与 revision 并发冲突提示）；
 * - 支持查看、新增与删除当日实测反馈记录，以及展示最近一次友邻喜好扫描同步摘要。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun NeighborReportPanel(
    snapshot: NeighborReportSnapshot,
    todayKey: String,
    modifier: Modifier = Modifier,
    onSyncToday: (() -> Unit)? = null,
    onScanPreferences: (() -> Unit)? = null,
    onApplyManualCorrection: (
        dayKey: String,
        neighborId: String,
        kind: NeighborTaskKind,
        status: NeighborTaskStatus,
        stoneCount: Int?,
        expectedRevision: Long,
        neighborName: String,
    ) -> ManualCorrectionResult = { dayKey, neighborId, kind, status, stoneCount, expectedRev, name ->
        NeighborReportBus.applyManualCorrection(
            dayKey = dayKey,
            neighborId = neighborId,
            kind = kind,
            newStatus = status,
            stoneCount = stoneCount,
            expectedRevision = expectedRev,
            neighborName = name,
        )
    },
    onAddObservedFeedback: (
        dayKey: String,
        neighborId: String,
        kind: NeighborFeedbackKind,
        itemName: String,
        note: String,
        neighborName: String,
    ) -> Boolean = { dayKey, neighborId, kind, itemName, note, name ->
        NeighborReportBus.addObservedFeedback(
            dayKey = dayKey,
            neighborId = neighborId,
            kind = kind,
            itemName = itemName,
            note = note,
            neighborName = name,
        )
    },
    onRemoveObservedFeedback: (String) -> Unit = { id -> NeighborReportBus.removeObservedFeedback(id) },
) {
    val context = LocalContext.current
    val languageTag = LocalConfiguration.current.locales.get(0)?.toLanguageTag() ?: Locale.getDefault().toLanguageTag()
    val catalog by produceState<NeighborGiftCatalog?>(
        initialValue = NeighborDirectoryRuntime.cachedCatalogOrNull(),
        key1 = context,
    ) {
        if (value == null) {
            value = withContext(MaaDispatchers.IO) {
                runCatching { NeighborDirectoryRuntime.loadCatalogFromAssets(context) }.getOrNull()
            }
        }
    }

    val currentYm = remember(todayKey) { parseReportYearMonth(todayKey.take(7)) }
    var selectedDayKey by rememberSaveable(todayKey) { mutableStateOf(todayKey) }
    var selectedMonthStr by rememberSaveable(todayKey) { mutableStateOf(currentYm.toString()) }
    var editingCell by remember { mutableStateOf<PendingCellEdit?>(null) }
    var showConflictAlert by remember { mutableStateOf(false) }
    var showAddFeedbackDialog by remember { mutableStateOf(false) }

    val selectedYm = remember(selectedMonthStr) { parseReportYearMonth(selectedMonthStr) }
    val rows = remember(snapshot, selectedDayKey) { snapshot.rowsForDay(selectedDayKey) }
    val statusCounts = remember(snapshot, selectedDayKey) { snapshot.statusCountsForDay(selectedDayKey) }
    val dayFeedback = remember(snapshot, selectedDayKey) { snapshot.feedbackForDay(selectedDayKey) }

    val neighborNamesById = remember(catalog, languageTag) {
        catalog?.neighbors?.associate { it.id to it.names.resolve(languageTag) }.orEmpty()
    }
    val resolveNeighborLabel: (String, String) -> String = { id, fallbackName ->
        neighborNamesById[id]?.takeIf { it.isNotBlank() }
            ?: fallbackName.takeIf { it.isNotBlank() }
            ?: id
    }

    Column(
        modifier = modifier,
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // 1. 日历选日与同步操作卡
        NeighborReportCalendarCard(
            yearMonth = selectedYm,
            todayKey = todayKey,
            selectedDayKey = selectedDayKey,
            snapshot = snapshot,
            onPrevMonth = { selectedMonthStr = selectedYm.minusMonths(1).toString() },
            onNextMonth = {
                val next = selectedYm.plusMonths(1)
                if (!next.isAfter(currentYm)) {
                    selectedMonthStr = next.toString()
                }
            },
            canNextMonth = selectedYm.isBefore(currentYm),
            onJumpToday = {
                selectedDayKey = todayKey
                selectedMonthStr = currentYm.toString()
                showConflictAlert = false
            },
            onSelectDay = { day ->
                selectedDayKey = day
                selectedMonthStr = day.take(7)
                showConflictAlert = false
            },
            onSyncToday = onSyncToday,
            onScanPreferences = onScanPreferences,
        )

        // 2. 最近喜好扫描同步摘要（若有）
        snapshot.lastPrefScan?.let { scan ->
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.neighbor_rpt_pref_scan_title),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(
                                R.string.neighbor_rpt_pref_scan_summary_fmt,
                                scan.neighborsScanned,
                                scan.entriesApplied,
                                scan.neighborsUnclear,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }
        }

        // 3. 乐观锁冲突横幅
        if (showConflictAlert) {
            Surface(
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.errorContainer,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = stringResource(R.string.neighbor_rpt_conflict),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                )
            }
        }

        // 4. 当日状态汇总 KPI 卡
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Text(
                    text = stringResource(R.string.neighbor_rpt_day_title_fmt, selectedDayKey),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                val summaryOrder = listOf(
                    NeighborTaskStatus.DONE,
                    NeighborTaskStatus.ACCEPTED,
                    NeighborTaskStatus.FAILED,
                    NeighborTaskStatus.NEEDS_VERIFY,
                    NeighborTaskStatus.LIMIT_REACHED,
                    NeighborTaskStatus.SKIPPED,
                    NeighborTaskStatus.NOT_REFRESHED,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    summaryOrder.forEach { st ->
                        val count = statusCounts[st] ?: 0
                        Surface(
                            shape = RoundedCornerShape(8.dp),
                            color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.55f),
                        ) {
                            Row(
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Text(
                                    text = stringResource(statusLabelRes(st)),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                                Text(
                                    text = count.toString(),
                                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = statusTintColor(st),
                                )
                            }
                        }
                    }
                }
            }
        }

        // 5. 当日友邻明细卡片（点击任意分项标签可手工修正）
        if (rows.isEmpty()) {
            MaaEmptyState(
                icon = MaaIcons.Telemetry,
                title = stringResource(R.string.neighbor_rpt_empty_title),
                hint = stringResource(R.string.neighbor_rpt_empty_hint),
            )
        } else {
            rows.forEach { row ->
                val label = resolveNeighborLabel(row.neighborId, row.neighborName)
                NeighborReportDayRowCard(
                    row = row,
                    neighborLabel = label,
                    onClickCell = { kind, cell ->
                        showConflictAlert = false
                        editingCell = PendingCellEdit(
                            dayKey = selectedDayKey,
                            neighborId = row.neighborId,
                            neighborLabel = label,
                            kind = kind,
                            currentCell = cell,
                            revision = snapshot.revision,
                        )
                    },
                )
            }
        }

        // 6. 实测反馈记录卡片（支持新增与删除）
        NeighborObservedFeedbackCard(
            feedback = dayFeedback,
            resolveNeighborLabel = resolveNeighborLabel,
            onRequestAdd = { showAddFeedbackDialog = true },
            onDelete = onRemoveObservedFeedback,
        )
    }

    // 手工修正弹窗
    editingCell?.let { target ->
        NeighborCellCorrectionDialog(
            edit = target,
            currentRevision = snapshot.revision,
            onDismiss = { editingCell = null },
            onConfirm = { newStatus, stoneCount ->
                val result = onApplyManualCorrection(
                    target.dayKey,
                    target.neighborId,
                    target.kind,
                    newStatus,
                    stoneCount,
                    target.revision,
                    target.neighborLabel,
                )
                if (result == ManualCorrectionResult.CONFLICT) {
                    showConflictAlert = true
                }
                editingCell = null
            },
        )
    }

    // 新增实测反馈弹窗
    if (showAddFeedbackDialog) {
        val candidateNeighbors = remember(catalog, rows, languageTag) {
            val map = LinkedHashMap<String, String>()
            catalog?.neighbors?.forEach { n ->
                map[n.id] = n.names.resolve(languageTag)
            }
            rows.forEach { r ->
                if (r.neighborId !in map) {
                    map[r.neighborId] = resolveNeighborLabel(r.neighborId, r.neighborName)
                }
            }
            map.entries.map { it.key to it.value }
        }
        AddNeighborFeedbackDialog(
            candidates = candidateNeighbors,
            onDismiss = { showAddFeedbackDialog = false },
            onSubmit = { neighborId, neighborName, kind, itemName, note ->
                val ok = onAddObservedFeedback(selectedDayKey, neighborId, kind, itemName, note, neighborName)
                if (ok) {
                    showAddFeedbackDialog = false
                }
            },
        )
    }
}

@Composable
private fun NeighborReportCalendarCard(
    yearMonth: YearMonth,
    todayKey: String,
    selectedDayKey: String,
    snapshot: NeighborReportSnapshot,
    onPrevMonth: () -> Unit,
    onNextMonth: () -> Unit,
    canNextMonth: Boolean,
    onJumpToday: () -> Unit,
    onSelectDay: (String) -> Unit,
    onSyncToday: (() -> Unit)?,
    onScanPreferences: (() -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    val daysInMonth = yearMonth.lengthOfMonth()
    val leadingBlanks = yearMonth.atDay(1).dayOfWeek.value - 1
    val totalCells = ((leadingBlanks + daysInMonth + 6) / 7) * 7
    val weekdayLabels = listOf(
        R.string.fishing_stats_calendar_weekday_mon,
        R.string.fishing_stats_calendar_weekday_tue,
        R.string.fishing_stats_calendar_weekday_wed,
        R.string.fishing_stats_calendar_weekday_thu,
        R.string.fishing_stats_calendar_weekday_fri,
        R.string.fishing_stats_calendar_weekday_sat,
        R.string.fishing_stats_calendar_weekday_sun,
    )

    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    IconButton(onClick = onPrevMonth, modifier = Modifier.size(32.dp)) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowLeft,
                            contentDescription = stringResource(R.string.neighbor_rpt_prev_month),
                        )
                    }
                    Text(
                        text = yearMonth.toString(),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.SemiBold,
                    )
                    IconButton(
                        onClick = onNextMonth,
                        enabled = canNextMonth,
                        modifier = Modifier.size(32.dp),
                    ) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.KeyboardArrowRight,
                            contentDescription = stringResource(R.string.neighbor_rpt_next_month),
                        )
                    }
                }
                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                    MaaOutlinedButton(onClick = onJumpToday) {
                        Text(stringResource(R.string.neighbor_rpt_today))
                    }
                    if (onSyncToday != null) {
                        MaaOutlinedButton(onClick = onSyncToday) {
                            Text(stringResource(R.string.neighbor_rpt_sync_today))
                        }
                    }
                    if (onScanPreferences != null) {
                        MaaOutlinedButton(onClick = onScanPreferences) {
                            Text(stringResource(R.string.neighbor_rpt_scan_pref))
                        }
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                weekdayLabels.forEach { resId ->
                    Text(
                        text = stringResource(resId),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                        textAlign = TextAlign.Center,
                        modifier = Modifier.weight(1f),
                    )
                }
            }

            val rowsCount = totalCells / 7
            for (r in 0..<rowsCount) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    for (c in 0..<7) {
                        val idx = r * 7 + c
                        val dayNum = idx - leadingBlanks + 1
                        if (dayNum < 1 || dayNum > daysInMonth) {
                            Spacer(modifier = Modifier.weight(1f).aspectRatio(1.25f))
                        } else {
                            val key = String.format(Locale.US, "%s-%02d", yearMonth.toString(), dayNum)
                            val count = snapshot.neighborCountForDay(key)
                            val selected = key == selectedDayKey
                            val isToday = key == todayKey
                            val tileShape = RoundedCornerShape(6.dp)
                            val bgAlpha = when {
                                count <= 0 -> 0f
                                count <= 2 -> 0.16f
                                count <= 5 -> 0.34f
                                else -> 0.56f
                            }
                            Surface(
                                shape = tileShape,
                                color = if (bgAlpha > 0f) {
                                    scheme.primary.copy(alpha = bgAlpha)
                                } else {
                                    scheme.surfaceVariant.copy(alpha = 0.35f)
                                },
                                border = when {
                                    selected -> BorderStroke(1.5.dp, scheme.primary)
                                    isToday -> BorderStroke(1.dp, scheme.tertiary)
                                    else -> null
                                },
                                modifier = Modifier
                                    .weight(1f)
                                    .aspectRatio(1.25f)
                                    .clip(tileShape)
                                    .maaClickable(shape = tileShape, onClick = { onSelectDay(key) }),
                            ) {
                                Box(contentAlignment = Alignment.Center) {
                                    Text(
                                        text = dayNum.toString(),
                                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                        fontWeight = if (selected || isToday) FontWeight.Bold else FontWeight.Normal,
                                        color = scheme.onSurface,
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborReportDayRowCard(
    row: NeighborDayRowRecord,
    neighborLabel: String,
    onClickCell: (NeighborTaskKind, NeighborTaskCellRecord) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Text(
                text = neighborLabel,
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )

            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                NeighborTaskKind.entries.forEach { kind ->
                    val hasAbility = kind != NeighborTaskKind.SPECIAL || neighborSupportsSpecialAbility(row.neighborId)
                    val cell = row.cell(kind)
                    val effStatus = NeighborReportSnapshot.normalizeDisplayStatus(kind, cell.taskStatus)
                    val pillText = formatCellBadge(
                        kind = kind,
                        neighborId = row.neighborId,
                        cell = cell,
                        effectiveStatus = effStatus,
                        hasAbility = hasAbility,
                    )
                    val shape = RoundedCornerShape(8.dp)
                    val borderColor = if (effStatus.isIssue) {
                        scheme.error
                    } else if (effStatus.isPositiveComplete) {
                        scheme.primary.copy(alpha = 0.65f)
                    } else {
                        scheme.outlineVariant
                    }
                    Surface(
                        shape = shape,
                        color = if (effStatus.isIssue) {
                            scheme.errorContainer.copy(alpha = 0.45f)
                        } else if (effStatus.isPositiveComplete) {
                            scheme.primaryContainer.copy(alpha = 0.40f)
                        } else {
                            scheme.surfaceVariant.copy(alpha = 0.40f)
                        },
                        border = BorderStroke(1.dp, borderColor),
                        modifier = Modifier
                            .clip(shape)
                            .then(
                                if (hasAbility) {
                                    Modifier.maaClickable(shape = shape, onClick = { onClickCell(kind, cell) })
                                } else {
                                    Modifier
                                },
                            ),
                    ) {
                        Text(
                            text = pillText,
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = if (effStatus.isIssue || effStatus.isPositiveComplete) {
                                FontWeight.SemiBold
                            } else {
                                FontWeight.Normal
                            },
                            color = if (hasAbility) statusTintColor(effStatus) else scheme.onSurfaceVariant,
                            modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                        )
                    }
                }
            }

            // 展示任何异常单元格（失败/待核实）或已送物品备注
            val notes = NeighborTaskKind.entries.mapNotNull { kind ->
                val cell = row.cell(kind)
                val eff = NeighborReportSnapshot.normalizeDisplayStatus(kind, cell.taskStatus)
                when {
                    eff.isIssue && cell.detail.isNotBlank() ->
                        "${stringResource(taskKindLabelRes(kind))}: ${cell.detail}"
                    eff.isIssue && cell.reasonCode.isNotBlank() ->
                        "${stringResource(taskKindLabelRes(kind))}: ${cell.reasonCode}"
                    cell.itemName.isNotBlank() ->
                        "${stringResource(taskKindLabelRes(kind))}: ${cell.itemName}"
                    else -> null
                }
            }
            if (notes.isNotEmpty()) {
                Text(
                    text = notes.joinToString(" · "),
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

@Composable
private fun NeighborObservedFeedbackCard(
    feedback: List<NeighborObservedFeedbackRecord>,
    resolveNeighborLabel: (String, String) -> String,
    onRequestAdd: () -> Unit,
    onDelete: (String) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.neighbor_rpt_feedback_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                MaaOutlinedButton(onClick = onRequestAdd) {
                    Icon(
                        imageVector = Icons.Outlined.Add,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Text(
                        text = stringResource(R.string.neighbor_rpt_feedback_add),
                        modifier = Modifier.padding(start = 4.dp),
                    )
                }
            }

            if (feedback.isEmpty()) {
                Text(
                    text = stringResource(R.string.neighbor_rpt_feedback_empty),
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                )
            } else {
                feedback.forEachIndexed { idx, item ->
                    if (idx > 0) {
                        HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.4f))
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(vertical = 4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                    ) {
                        Column(
                            modifier = Modifier.weight(1f),
                            verticalArrangement = Arrangement.spacedBy(2.dp),
                        ) {
                            val header = buildString {
                                append(resolveNeighborLabel(item.neighborId, item.neighborName))
                                append(" · ")
                                append(stringResource(feedbackKindLabelRes(item.feedbackKind)))
                                if (item.itemName.isNotBlank()) {
                                    append(" · ")
                                    append(item.itemName)
                                }
                            }
                            Text(
                                text = header,
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            if (item.note.isNotBlank()) {
                                Text(
                                    text = item.note,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = scheme.onSurfaceVariant,
                                    maxLines = 3,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }
                        }
                        IconButton(
                            onClick = { onDelete(item.id) },
                            modifier = Modifier.size(32.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.DeleteOutline,
                                contentDescription = stringResource(R.string.neighbor_rpt_feedback_delete),
                                tint = scheme.onSurfaceVariant,
                                modifier = Modifier.size(18.dp),
                            )
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NeighborCellCorrectionDialog(
    edit: PendingCellEdit,
    currentRevision: Long,
    onDismiss: () -> Unit,
    onConfirm: (NeighborTaskStatus, Int?) -> Unit,
) {
    val isLuckyStone = edit.kind == NeighborTaskKind.SPECIAL && isLuckyStoneNeighbor(edit.neighborId)
    val revisionChanged = edit.revision != currentRevision
    val effStatus = NeighborReportSnapshot.normalizeDisplayStatus(edit.kind, edit.currentCell.taskStatus)

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Text(
                    text = stringResource(
                        R.string.neighbor_rpt_edit_title_fmt,
                        edit.neighborLabel,
                        stringResource(taskKindLabelRes(edit.kind)),
                    ),
                )
            },
            text = {
                Column(
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    if (revisionChanged) {
                        Text(
                            text = stringResource(R.string.neighbor_rpt_conflict),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.error,
                        )
                    } else if (isLuckyStone) {
                        Text(
                            text = stringResource(R.string.neighbor_rpt_edit_reset_warn),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            for (n in 0..REBELLA_MAX_DAILY_STONES) {
                                val nextSt = when {
                                    n == 0 -> NeighborTaskStatus.PENDING
                                    n >= REBELLA_MAX_DAILY_STONES -> NeighborTaskStatus.LIMIT_REACHED
                                    else -> NeighborTaskStatus.DONE
                                }
                                MaaChoiceChip(
                                    selected = edit.currentCell.stoneCount == n,
                                    onClick = { onConfirm(nextSt, n) },
                                    label = stringResource(R.string.neighbor_rpt_stones_fmt, n),
                                )
                            }
                        }
                    } else {
                        Text(
                            text = stringResource(R.string.neighbor_rpt_edit_reset_warn),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        val choices = if (edit.kind == NeighborTaskKind.REQUEST) {
                            listOf(
                                NeighborTaskStatus.ACCEPTED,
                                NeighborTaskStatus.NOT_REFRESHED,
                                NeighborTaskStatus.PENDING,
                            )
                        } else {
                            listOf(
                                NeighborTaskStatus.DONE,
                                NeighborTaskStatus.LIMIT_REACHED,
                                NeighborTaskStatus.SKIPPED,
                                NeighborTaskStatus.PENDING,
                            )
                        }
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            choices.forEach { st ->
                                MaaChoiceChip(
                                    selected = effStatus == st,
                                    onClick = { onConfirm(st, null) },
                                    label = stringResource(statusLabelRes(st)),
                                )
                            }
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = onDismiss) {
                    Text(stringResource(R.string.neighbor_rpt_cancel))
                }
            },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun AddNeighborFeedbackDialog(
    candidates: List<Pair<String, String>>,
    onDismiss: () -> Unit,
    onSubmit: (
        neighborId: String,
        neighborName: String,
        kind: NeighborFeedbackKind,
        itemName: String,
        note: String,
    ) -> Unit,
) {
    var selectedId by remember(candidates) {
        mutableStateOf(candidates.firstOrNull()?.first ?: "yunguo")
    }
    var selectedKind by remember { mutableStateOf(NeighborFeedbackKind.GIFT_LIKED) }
    var itemName by remember { mutableStateOf("") }
    var note by remember { mutableStateOf("") }
    val selectedName = candidates.firstOrNull { it.first == selectedId }?.second ?: selectedId

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = { Text(stringResource(R.string.neighbor_rpt_feedback_dialog_title)) },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    if (candidates.isNotEmpty()) {
                        Text(
                            text = stringResource(R.string.neighbor_rpt_feedback_pick_neighbor),
                            style = MaterialTheme.typography.labelMedium,
                        )
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            candidates.forEach { (id, label) ->
                                MaaChoiceChip(
                                    selected = id == selectedId,
                                    onClick = { selectedId = id },
                                    label = label,
                                )
                            }
                        }
                    }
                    Text(
                        text = stringResource(R.string.neighbor_rpt_feedback_pick_kind),
                        style = MaterialTheme.typography.labelMedium,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        NeighborFeedbackKind.entries.forEach { k ->
                            MaaChoiceChip(
                                selected = k == selectedKind,
                                onClick = { selectedKind = k },
                                label = stringResource(feedbackKindLabelRes(k)),
                            )
                        }
                    }
                    OutlinedTextField(
                        value = itemName,
                        onValueChange = { itemName = it },
                        label = { Text(stringResource(R.string.neighbor_rpt_feedback_item_label)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    OutlinedTextField(
                        value = note,
                        onValueChange = { note = it },
                        label = { Text(stringResource(R.string.neighbor_rpt_feedback_note_label)) },
                        minLines = 2,
                        maxLines = 4,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                MaaButton(
                    onClick = { onSubmit(selectedId, selectedName, selectedKind, itemName, note) },
                    enabled = itemName.isNotBlank() || note.isNotBlank(),
                ) {
                    Text(stringResource(R.string.neighbor_rpt_feedback_save))
                }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) {
                    Text(stringResource(R.string.neighbor_rpt_cancel))
                }
            },
        )
    }
}

@Composable
private fun formatCellBadge(
    kind: NeighborTaskKind,
    neighborId: String,
    cell: NeighborTaskCellRecord,
    effectiveStatus: NeighborTaskStatus,
    hasAbility: Boolean,
): String {
    val kindLabel = stringResource(taskKindLabelRes(kind))
    if (!hasAbility || effectiveStatus == NeighborTaskStatus.UNAVAILABLE) {
        return "$kindLabel: -"
    }
    if (kind == NeighborTaskKind.SPECIAL && isLuckyStoneNeighbor(neighborId)) {
        val count = cell.stoneCount ?: when (effectiveStatus) {
            NeighborTaskStatus.PENDING -> 0
            NeighborTaskStatus.LIMIT_REACHED -> REBELLA_MAX_DAILY_STONES
            else -> null
        }
        val stoneText = if (count != null) {
            stringResource(R.string.neighbor_rpt_stones_fmt, count)
        } else {
            stringResource(R.string.neighbor_rpt_stones_unknown)
        }
        return if (effectiveStatus.isIssue) {
            "$kindLabel: $stoneText · ${stringResource(statusLabelRes(effectiveStatus))}"
        } else {
            "$kindLabel: $stoneText"
        }
    }
    return "$kindLabel: ${stringResource(statusLabelRes(effectiveStatus))}"
}

@Composable
private fun statusTintColor(status: NeighborTaskStatus) = when {
    status.isIssue -> MaterialTheme.colorScheme.error
    status.isPositiveComplete -> MaterialTheme.colorScheme.primary
    status == NeighborTaskStatus.LIMIT_REACHED -> MaterialTheme.colorScheme.tertiary
    else -> MaterialTheme.colorScheme.onSurfaceVariant
}

@StringRes
private fun taskKindLabelRes(kind: NeighborTaskKind): Int = when (kind) {
    NeighborTaskKind.REQUEST -> R.string.neighbor_rpt_col_request
    NeighborTaskKind.CHAT -> R.string.neighbor_rpt_col_chat
    NeighborTaskKind.GIFT -> R.string.neighbor_rpt_col_gift
    NeighborTaskKind.SPECIAL -> R.string.neighbor_rpt_col_special
    NeighborTaskKind.COMPANION -> R.string.neighbor_rpt_col_companion
}

@StringRes
private fun statusLabelRes(status: NeighborTaskStatus): Int = when (status) {
    NeighborTaskStatus.PENDING -> R.string.neighbor_rpt_st_pending
    NeighborTaskStatus.DONE -> R.string.neighbor_rpt_st_done
    NeighborTaskStatus.FAILED -> R.string.neighbor_rpt_st_failed
    NeighborTaskStatus.NEEDS_VERIFY -> R.string.neighbor_rpt_st_verify
    NeighborTaskStatus.LIMIT_REACHED -> R.string.neighbor_rpt_st_limit
    NeighborTaskStatus.SKIPPED -> R.string.neighbor_rpt_st_skipped
    NeighborTaskStatus.ACCEPTED -> R.string.neighbor_rpt_st_accepted
    NeighborTaskStatus.NOT_REFRESHED -> R.string.neighbor_rpt_st_no_refresh
    NeighborTaskStatus.UNAVAILABLE -> R.string.neighbor_rpt_st_unavailable
}

@StringRes
private fun feedbackKindLabelRes(kind: NeighborFeedbackKind): Int = when (kind) {
    NeighborFeedbackKind.GIFT_LOVED -> R.string.neighbor_rpt_fb_loved
    NeighborFeedbackKind.GIFT_LIKED -> R.string.neighbor_rpt_fb_liked
    NeighborFeedbackKind.GIFT_DISLIKED -> R.string.neighbor_rpt_fb_disliked
    NeighborFeedbackKind.GIFT_NEUTRAL -> R.string.neighbor_rpt_fb_neutral
    NeighborFeedbackKind.OVERLAP_HIT -> R.string.neighbor_rpt_fb_overlap_hit
    NeighborFeedbackKind.OVERLAP_MISS -> R.string.neighbor_rpt_fb_overlap_miss
    NeighborFeedbackKind.ABILITY_NOTE -> R.string.neighbor_rpt_fb_ability
    NeighborFeedbackKind.REQUEST_NOTE -> R.string.neighbor_rpt_fb_request
    NeighborFeedbackKind.OTHER -> R.string.neighbor_rpt_fb_other
}

private fun parseReportYearMonth(raw: String): YearMonth =
    runCatching { YearMonth.parse(raw) }.getOrElse { YearMonth.now() }
