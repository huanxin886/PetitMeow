package com.aliothmoon.maafw.ui.footprints

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.automirrored.outlined.ViewList
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.Category
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Checkroom
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.EmojiEvents
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.FavoriteBorder
import androidx.compose.material.icons.outlined.GridView
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.Home
import androidx.compose.material.icons.outlined.Pets
import androidx.compose.material.icons.outlined.Public
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.ShoppingBag
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material.icons.outlined.Weekend
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.footprints.FootprintCardRewardKind
import com.aliothmoon.maafw.footprints.FootprintCatalogOrder
import com.aliothmoon.maafw.footprints.FootprintGroupJournal
import com.aliothmoon.maafw.footprints.FootprintRow
import com.aliothmoon.maafw.footprints.FootprintRowStatus
import com.aliothmoon.maafw.footprints.FootprintSortOrder
import com.aliothmoon.maafw.footprints.FootprintVisibility
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChipsBar
import com.aliothmoon.maafw.ui.handbook.HandbookFilterOption
import com.aliothmoon.maafw.ui.handbook.HandbookMultiFilterSelector
import com.aliothmoon.maafw.ui.handbook.HandbookProgressPill

/** 常驻足迹图鉴路由常量。 */
object FootprintsRoutes {
    const val FOOTPRINTS_HANDBOOK: String = "footprints_handbook"
}

/**
 * 常驻足迹图鉴与下一档推荐页面（Material 3 / Jetpack Compose，对齐上游 PR #1947）：
 * - 完整加载 16 组 78 项 254 档真源数据；
 * - 支持多选/反选路线、联动分组、状态、可见性（含隐藏成就折叠/展开）与档数筛选，带已选条件芯片与清空原位撤销；
 * - 支持「进行中下一档推荐」模式按 `ratio | gap | luca` 排序并汇总各达下一档总足迹/总露卡；
 * - 详情弹窗提供全档位奖励合计表与移动端离线手动记录进度能力。
 */
@OptIn(ExperimentalMaterial3Api::class, ExperimentalLayoutApi::class)
@Composable
fun FootprintsHandbookScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    viewModel: FootprintsHandbookViewModel? = null,
    snackbarHostState: SnackbarHostState = remember { SnackbarHostState() },
) {
    val context = LocalContext.current
    val resolvedVm: FootprintsHandbookViewModel = viewModel ?: viewModel(
        factory = remember(context) { FootprintsHandbookViewModel.defaultFactory(context) },
    )
    val state by resolvedVm.uiState.collectAsStateWithLifecycle()
    var progressSheetOpen by remember { mutableStateOf(false) }

    LaunchedEffect(state.notice?.token) {
        val notice = state.notice ?: return@LaunchedEffect
        val message = notice.message.resolve(context)
        if (message.isNotBlank()) {
            snackbarHostState.currentSnackbarData?.dismiss()
            snackbarHostState.showSnackbar(message)
        }
        resolvedVm.clearNotice()
    }

    val headerCollected: Int? = when {
        state.isLoading -> null
        state.journal.visibleDoneStages != null -> state.journal.visibleDoneStages
        state.hasAnyRecord -> state.totalClearedStages
        else -> null
    }
    val headerTotal: Int = state.journal.visibleTotalStages ?: state.catalog.totalStages

    Scaffold(
        modifier = modifier.fillMaxSize(),
        snackbarHost = { SnackbarHost(snackbarHostState) },
        topBar = {
            TopAppBar(
                title = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.fp_title),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        if (!state.isLoading) {
                            HandbookProgressPill(
                                label = stringResource(R.string.fp_progress_pill_label),
                                collected = headerCollected,
                                total = headerTotal,
                                onClick = { progressSheetOpen = true },
                            )
                        }
                    }
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.fp_back),
                        )
                    }
                },
                actions = {
                    if (!state.isLoading && state.filter.hasActiveFilters) {
                        IconButton(onClick = resolvedVm::clearAllFilters) {
                            Icon(
                                imageVector = Icons.Outlined.RestartAlt,
                                contentDescription = stringResource(R.string.creature_wb_filter_clear_all),
                            )
                        }
                    }
                },
            )
        },
    ) { innerPadding ->
        if (state.isLoading) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(innerPadding),
                contentAlignment = Alignment.Center,
            ) {
                CircularProgressIndicator()
            }
        } else {
            FootprintsHandbookBody(
                state = state,
                vm = resolvedVm,
                onOpenProgressSheet = { progressSheetOpen = true },
                modifier = Modifier
                    .fillMaxSize()
                    .padding(innerPadding),
            )
        }
    }

    if (progressSheetOpen && !state.isLoading) {
        FootprintsProgressOverviewSheet(
            state = state,
            onDismiss = { progressSheetOpen = false },
        )
    }

    state.inspectedRow?.let { row ->
        FootprintDetailDialog(
            row = row,
            onDismiss = { resolvedVm.inspectAchievement(null) },
            onSaveProgress = { stage, current -> resolvedVm.saveManualProgress(row.item.key, stage, current) },
            onMarkReady = { stage -> resolvedVm.markManualReady(row.item.key, stage) },
            onMarkStamped = { resolvedVm.markManualStamped(row.item.key) },
            onClearRecord = { resolvedVm.clearManualCard(row.item.key) },
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun FootprintsHandbookBody(
    state: FootprintsHandbookUiState,
    vm: FootprintsHandbookViewModel,
    onOpenProgressSheet: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val browse = state.browseResult
    val filter = state.filter

    val roadOptions = state.catalog.roads.map { road ->
        HandbookFilterOption(
            value = road,
            label = road,
            count = browse.roadCounts[road] ?: 0,
        )
    }
    val visibleGroupCatalog = remember(state.catalog, filter.roads) {
        state.catalog.groups.filter { filter.roads.matches(it.road) }
    }
    val groupOptions = visibleGroupCatalog.map { grp ->
        HandbookFilterOption(
            value = grp.groupNo,
            label = grp.group,
            count = browse.groupCounts[grp.groupNo] ?: 0,
        )
    }
    val statusOptions = browse.availableStatuses.map { st ->
        HandbookFilterOption(
            value = st,
            label = stringResource(statusLabelRes(st)),
            count = browse.statusCounts[st] ?: 0,
        )
    }
    val visibilityOptions = FootprintVisibility.entries.map { vis ->
        HandbookFilterOption(
            value = vis,
            label = stringResource(visibilityLabelRes(vis)),
        )
    }
    val stepValues = remember(state.catalog) {
        state.catalog.achievements.map { it.stageCount }.distinct().sorted()
    }
    val stepOptions = stepValues.map { count ->
        HandbookFilterOption(
            value = count,
            label = stringResource(R.string.fp_steps_option_fmt, count),
        )
    }

    val activeChips = buildFootprintsActiveChips(state)

    LazyColumn(
        modifier = modifier,
        contentPadding = PaddingValues(
            horizontal = MaaDesignTokens.Spacing.md,
            vertical = MaaDesignTokens.Spacing.sm,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        if (state.storageBlocked) {
            item(key = "fp_storage_blocked") {
                Surface(
                    shape = RoundedCornerShape(12.dp),
                    color = scheme.errorContainer,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.WarningAmber,
                            contentDescription = null,
                            tint = scheme.onErrorContainer,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            text = stringResource(R.string.fp_storage_blocked_banner),
                            style = MaterialTheme.typography.labelMedium,
                            color = scheme.onErrorContainer,
                            modifier = Modifier.weight(1f),
                        )
                        TextButton(onClick = vm::resetAndUnblockStorage) {
                            Text(
                                text = stringResource(R.string.fp_storage_reset_btn),
                                color = scheme.onErrorContainer,
                            )
                        }
                    }
                }
            }
        }

        // 1. 总览与模式切换卡
        item(key = "fp_summary_card") {
            MaaCard {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Text(
                            text = stringResource(
                                R.string.fp_progress_catalog_fmt,
                                state.catalog.totalAchievements,
                                state.catalog.totalStages,
                            ),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = if (state.hasAnyRecord) {
                                stringResource(
                                    R.string.fp_progress_summary_fmt,
                                    state.stampedCount,
                                    state.activeProgressCount,
                                    state.readyCount,
                                )
                            } else {
                                stringResource(R.string.fp_first_hint)
                            },
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    MaaOutlinedButton(
                        onClick = onOpenProgressSheet,
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.fp_progress_pill_label),
                            style = MaterialTheme.typography.labelMedium,
                        )
                    }
                }

                if (state.reviewCount > 0) {
                    Text(
                        text = stringResource(R.string.fp_partial_hint_fmt, state.reviewCount),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaaTheme.palette.warning.content,
                    )
                }

                // 模式切换：全图鉴 vs 进行中推荐
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.fp_mode_all),
                        selected = !browse.isRecommendationMode,
                        onClick = { vm.toggleRecommendationMode(false) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.fp_mode_recommend, state.globalRecommendationCount),
                        selected = browse.isRecommendationMode,
                        onClick = { vm.toggleRecommendationMode(true) },
                    )
                }

                // 进行中推荐模式：展示下一档总足迹/总露卡与 ratio | gap | luca 排序器
                if (browse.isRecommendationMode) {
                    val rewards = browse.nextStageRewards ?: state.globalNextStageRewards
                    Surface(
                        shape = RoundedCornerShape(10.dp),
                        color = scheme.primaryContainer.copy(alpha = 0.55f),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = stringResource(R.string.fp_next_sum_fmt, rewards.footprints, rewards.luca),
                            style = MaterialTheme.typography.labelMedium.copy(
                                fontWeight = FontWeight.SemiBold,
                                fontFeatureSettings = "tnum",
                            ),
                            color = scheme.onPrimaryContainer,
                            modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                        )
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        FootprintSortOrder.entries.forEach { order ->
                            MaaChoiceChip(
                                label = stringResource(sortOrderLabelRes(order)),
                                selected = filter.recommendationOrder == order,
                                onClick = { vm.selectRecommendationOrder(order) },
                            )
                        }
                    }
                } else {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        FootprintCatalogOrder.entries.forEach { order ->
                            MaaChoiceChip(
                                label = stringResource(catalogOrderLabelRes(order)),
                                selected = filter.catalogOrder == order,
                                onClick = { vm.selectCatalogOrder(order) },
                            )
                        }
                    }
                }
            }
        }

        // 2. 搜索 + 多选/反选筛选 + 视图切换卡
        item(key = "fp_filter_card") {
            MaaCard {
                OutlinedTextField(
                    value = filter.query,
                    onValueChange = vm::updateSearchQuery,
                    singleLine = true,
                    placeholder = { Text(stringResource(R.string.fp_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null) },
                    trailingIcon = if (filter.query.isNotEmpty()) {
                        {
                            IconButton(onClick = { vm.updateSearchQuery("") }) {
                                Icon(
                                    imageVector = Icons.Outlined.Clear,
                                    contentDescription = stringResource(R.string.fp_search_clear),
                                )
                            }
                        }
                    } else {
                        null
                    },
                    modifier = Modifier.fillMaxWidth(),
                )

                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.fp_filter_road),
                        options = roadOptions,
                        selection = filter.roads,
                        onSelectionChange = vm::updateRoadSelection,
                    )
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.fp_filter_group),
                        options = groupOptions,
                        selection = filter.groups,
                        onSelectionChange = vm::updateGroupSelection,
                    )
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.fp_filter_status),
                        options = statusOptions,
                        selection = filter.statuses,
                        onSelectionChange = vm::updateStatusSelection,
                    )
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.fp_filter_visibility),
                        options = visibilityOptions,
                        selection = filter.visibilities,
                        onSelectionChange = vm::updateVisibilitySelection,
                    )
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.fp_filter_steps),
                        options = stepOptions,
                        selection = filter.stepCounts,
                        onSelectionChange = vm::updateStepCountSelection,
                    )
                }

                HandbookActiveFilterChipsBar(
                    chips = activeChips,
                    canUndoClear = state.canUndoClearFilters,
                    onRemoveChip = vm::removeActiveFilterChip,
                    onClearAll = vm::clearAllFilters,
                    onUndoClear = vm::undoClearFilters,
                )

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(R.string.fp_found_fmt, browse.items.size),
                        style = MaterialTheme.typography.labelMedium,
                        color = scheme.onSurfaceVariant,
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                        FootprintsViewMode.entries.forEach { mode ->
                            MaaChoiceChip(
                                label = stringResource(viewModeLabelRes(mode)),
                                selected = state.viewMode == mode,
                                leading = {
                                    Icon(
                                        imageVector = when (mode) {
                                            FootprintsViewMode.CARDS -> Icons.Outlined.GridView
                                            FootprintsViewMode.LIST -> Icons.AutoMirrored.Outlined.ViewList
                                            FootprintsViewMode.GROUPS -> Icons.Outlined.Category
                                        },
                                        contentDescription = null,
                                        modifier = Modifier.size(14.dp),
                                    )
                                },
                                onClick = { vm.selectViewMode(mode) },
                            )
                        }
                    }
                }

                if (browse.canRevealHidden) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = if (browse.foldedHiddenCount > 0) {
                                stringResource(R.string.fp_folded_fmt, browse.foldedHiddenCount)
                            } else {
                                stringResource(R.string.fp_vis_secret)
                            },
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                        TextButton(onClick = vm::toggleRevealHidden) {
                            Icon(
                                imageVector = if (filter.revealHidden) Icons.Outlined.VisibilityOff else Icons.Outlined.Visibility,
                                contentDescription = null,
                                modifier = Modifier.size(15.dp),
                            )
                            Spacer(Modifier.size(4.dp))
                            Text(
                                text = stringResource(
                                    if (filter.revealHidden) R.string.fp_hide_hidden else R.string.fp_reveal_hidden,
                                ),
                            )
                        }
                    }
                }
            }
        }

        // 3. 列表主体
        if (browse.items.isEmpty()) {
            item(key = "fp_empty") {
                MaaCard {
                    MaaEmptyState(
                        icon = Icons.Outlined.EmojiEvents,
                        title = stringResource(R.string.fp_empty_title),
                        hint = stringResource(R.string.fp_empty_desc),
                        modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                    )
                }
            }
        } else if (state.viewMode == FootprintsViewMode.GROUPS && !browse.isRecommendationMode) {
            val grouped = browse.items.groupBy { it.item.groupNo }
            val orderedGroups = state.journal.groups.filter { it.groupNo in grouped }
            orderedGroups.forEach { grp ->
                item(key = "fp_grp_hdr_${grp.groupNo}") {
                    FootprintGroupHeaderRow(group = grp)
                }
                items(
                    items = grouped[grp.groupNo].orEmpty(),
                    key = { "fp_grp_row_${it.item.key}" },
                ) { row ->
                    FootprintEntryCard(
                        row = row,
                        compact = true,
                        onClick = { vm.inspectAchievement(row.item.key) },
                    )
                }
            }
        } else {
            items(
                items = browse.items,
                key = { "fp_row_${it.item.key}" },
            ) { row ->
                FootprintEntryCard(
                    row = row,
                    compact = state.viewMode == FootprintsViewMode.LIST,
                    onClick = { vm.inspectAchievement(row.item.key) },
                )
            }
        }
    }
}

@Composable
private fun FootprintGroupHeaderRow(group: FootprintGroupJournal) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = 6.dp, bottom = 2.dp, start = 4.dp, end = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Icon(
            imageVector = footprintGroupIcon(group.groupNo),
            contentDescription = null,
            tint = scheme.primary,
            modifier = Modifier.size(18.dp),
        )
        Text(
            text = "${group.name} · ${group.road}",
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.weight(1f),
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        val stageText = if (group.visibleDone != null && group.visibleTotal != null) {
            stringResource(R.string.fp_progress_group_done_fmt, group.visibleDone, group.visibleTotal)
        } else {
            stringResource(R.string.fp_progress_group_unknown_fmt, group.catalogStages)
        }
        Text(
            text = stageText,
            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
            color = scheme.onSurfaceVariant,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun FootprintEntryCard(
    row: FootprintRow,
    compact: Boolean,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val item = row.item
    val card = row.card
    val cleared = card?.cleared ?: 0
    val totalStages = item.stageCount
    val reward = row.cardReward

    val statusTone = when (row.status) {
        FootprintRowStatus.STAMPED -> palette.success
        FootprintRowStatus.READY -> palette.info
        FootprintRowStatus.REVIEW, FootprintRowStatus.OLD -> palette.warning
        else -> palette.neutral
    }

    MaaCard(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick),
        contentPadding = PaddingValues(horizontal = 12.dp, vertical = if (compact) 8.dp else 12.dp),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(10.dp),
            verticalAlignment = Alignment.Top,
        ) {
            Surface(
                shape = RoundedCornerShape(10.dp),
                color = if (row.status == FootprintRowStatus.STAMPED) {
                    palette.success.container
                } else {
                    scheme.primaryContainer.copy(alpha = 0.65f)
                },
                modifier = Modifier.size(if (compact) 38.dp else 48.dp),
            ) {
                Box(contentAlignment = Alignment.Center) {
                    Icon(
                        imageVector = footprintGroupIcon(item.groupNo),
                        contentDescription = null,
                        tint = if (row.status == FootprintRowStatus.STAMPED) {
                            palette.success.content
                        } else {
                            scheme.onPrimaryContainer
                        },
                        modifier = Modifier.size(if (compact) 20.dp else 24.dp),
                    )
                }
            }

            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = item.title,
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    Spacer(Modifier.size(6.dp))
                    MaaToneBadge(
                        text = stringResource(statusLabelRes(row.status)),
                        tone = statusTone,
                    )
                }

                Text(
                    text = "${item.metric} · ${item.group}",
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = if (compact) 1 else 2,
                    overflow = TextOverflow.Ellipsis,
                )

                // 分段档位进度条
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Row(
                        modifier = Modifier.weight(1f),
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        item.tiers.forEach { tier ->
                            val isCleared = card != null && tier.tier <= cleared
                            val barColor = when {
                                !isCleared -> scheme.outlineVariant
                                row.status == FootprintRowStatus.STAMPED -> palette.success.content
                                else -> scheme.primary
                            }
                            Box(
                                modifier = Modifier
                                    .weight(1f)
                                    .height(5.dp)
                                    .clip(RoundedCornerShape(999.dp))
                                    .background(barColor),
                            )
                        }
                    }
                    Text(
                        text = if (card != null) "$cleared/$totalStages" else "?/$totalStages",
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.onSurfaceVariant,
                    )
                }

                // 缺口/数值与下档奖励摘要
                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    val progressSummary = when {
                        row.gap != null && row.nextTier != null && card?.current != null ->
                            "${card.current}/${row.nextTier.target} · ${stringResource(R.string.fp_left_fmt, row.gap)}"
                        row.status == FootprintRowStatus.STAMPED && !card?.stamp.isNullOrBlank() ->
                            card?.stamp.orEmpty()
                        row.status == FootprintRowStatus.READY && row.nextTier == null ->
                            stringResource(R.string.fp_unresolved_stage)
                        item.isSecret ->
                            stringResource(R.string.fp_vis_secret)
                        item.isGated ->
                            stringResource(R.string.fp_vis_gated)
                        else -> item.road
                    }
                    Text(
                        text = progressSummary,
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontWeight = if (row.gap != null) FontWeight.SemiBold else FontWeight.Normal,
                            fontFeatureSettings = "tnum",
                        ),
                        color = if (row.gap != null) scheme.primary else scheme.onSurfaceVariant,
                    )

                    val rewardText = when (reward?.kind) {
                        FootprintCardRewardKind.NEXT_STAGE -> stringResource(
                            R.string.fp_reward_next_fmt,
                            reward.tier.footprints,
                            reward.tier.luca,
                        )
                        FootprintCardRewardKind.READY -> stringResource(
                            R.string.fp_reward_ready_fmt,
                            reward.tier.footprints,
                            reward.tier.luca,
                        )
                        FootprintCardRewardKind.FIRST_STAGE -> stringResource(
                            R.string.fp_reward_first_fmt,
                            reward.tier.footprints,
                            reward.tier.luca,
                        )
                        null -> if (row.status == FootprintRowStatus.STAMPED) {
                            stringResource(R.string.fp_reward_no_next)
                        } else {
                            stringResource(R.string.fp_reward_pair_fmt, row.totalReward.footprints, row.totalReward.luca)
                        }
                    }
                    Text(
                        text = rewardText,
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontWeight = FontWeight.Medium,
                            fontFeatureSettings = "tnum",
                        ),
                        color = if (reward != null) scheme.onSurface else scheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

@Composable
private fun FootprintsProgressOverviewSheet(
    state: FootprintsHandbookUiState,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette

    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.fp_progress_sheet_title),
                onClose = onDismiss,
            )

            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(12.dp),
                color = scheme.surfaceContainerLowest,
                border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(MaaDesignTokens.Spacing.md),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Text(
                        text = stringResource(
                            R.string.fp_progress_catalog_fmt,
                            state.catalog.totalAchievements,
                            state.catalog.totalStages,
                        ),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = stringResource(
                            R.string.fp_progress_catalog_rewards_fmt,
                            state.catalog.totalFootprints,
                            state.catalog.totalLuca,
                        ),
                        style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        color = scheme.primary,
                    )
                    if (state.journal.visibleDoneStages != null && state.journal.visibleTotalStages != null) {
                        Text(
                            text = stringResource(
                                R.string.fp_progress_visible_fmt,
                                state.journal.visibleDoneStages,
                                state.journal.visibleTotalStages,
                            ),
                            style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                        )
                    }
                    Text(
                        text = stringResource(
                            R.string.fp_progress_summary_fmt,
                            state.stampedCount,
                            state.activeProgressCount,
                            state.readyCount,
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                    if (state.hiddenCount > 0) {
                        Text(
                            text = stringResource(R.string.fp_progress_hidden_count_fmt, state.hiddenCount),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    Text(
                        text = state.book.scan?.lastFull?.let {
                            stringResource(R.string.fp_progress_last_full_fmt, it)
                        } ?: stringResource(R.string.fp_progress_never_full),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                    Text(
                        text = stringResource(R.string.fp_progress_hidden_tip),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
            }

            LazyColumn(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(8.dp),
                contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.lg),
            ) {
                items(
                    items = state.journal.groups,
                    key = { "fp_sheet_grp_${it.groupNo}" },
                ) { grp ->
                    val recordedDone = grp.visibleDone ?: grp.rows.sumOf { it.card?.cleared ?: 0 }
                    val denominator = grp.visibleTotal ?: grp.catalogStages
                    val hasGroupData = grp.visibleDone != null || grp.rows.any { it.card != null }
                    val complete = hasGroupData && denominator > 0 && recordedDone >= denominator
                    val ratio = if (hasGroupData && denominator > 0) {
                        (recordedDone.toFloat() / denominator.toFloat()).coerceIn(0f, 1f)
                    } else {
                        0f
                    }
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(10.dp),
                        color = if (complete) palette.success.container.copy(alpha = 0.3f) else scheme.surfaceContainerLowest,
                        border = BorderStroke(
                            MaaDesignTokens.Separator.thickness,
                            if (complete) palette.success.content.copy(alpha = 0.45f) else scheme.outlineVariant,
                        ),
                    ) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 10.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(10.dp),
                        ) {
                            Icon(
                                imageVector = footprintGroupIcon(grp.groupNo),
                                contentDescription = null,
                                tint = if (complete) palette.success.content else scheme.primary,
                                modifier = Modifier.size(20.dp),
                            )
                            Column(
                                modifier = Modifier.weight(1f),
                                verticalArrangement = Arrangement.spacedBy(4.dp),
                            ) {
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Text(
                                        text = "${grp.name} · ${grp.road}",
                                        style = MaterialTheme.typography.bodyMedium,
                                        fontWeight = FontWeight.Medium,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier.weight(1f),
                                    )
                                    Text(
                                        text = if (hasGroupData) "$recordedDone/$denominator" else "?/$denominator",
                                        style = MaterialTheme.typography.labelMedium.copy(
                                            fontWeight = FontWeight.SemiBold,
                                            fontFeatureSettings = "tnum",
                                        ),
                                        color = if (complete) palette.success.content else scheme.primary,
                                    )
                                }
                                LinearProgressIndicator(
                                    progress = { ratio },
                                    modifier = Modifier.fillMaxWidth(),
                                    color = if (complete) palette.success.content else scheme.primary,
                                )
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
private fun FootprintDetailDialog(
    row: FootprintRow,
    onDismiss: () -> Unit,
    onSaveProgress: (stage: Int, current: Long) -> Unit,
    onMarkReady: (stage: Int) -> Unit,
    onMarkStamped: () -> Unit,
    onClearRecord: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val item = row.item
    val card = row.card
    var selectedStage by remember(item.key, card?.stage, card?.cleared) {
        mutableIntStateOf((card?.stage ?: ((card?.cleared ?: 0) + 1)).coerceIn(1, item.stageCount))
    }
    var currentDraft by remember(item.key, card?.current) {
        mutableStateOf(card?.current?.toString().orEmpty())
    }
    val activeTier = item.tier(selectedStage) ?: item.tiers.first()

    AlertDialog(
        onDismissRequest = onDismiss,
        title = {
            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = item.title,
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.Bold,
                )
                Text(
                    text = "${item.road} · ${item.group} · ${item.metric}",
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaToneBadge(
                        text = stringResource(statusLabelRes(row.status)),
                        tone = when (row.status) {
                            FootprintRowStatus.STAMPED -> palette.success
                            FootprintRowStatus.READY -> palette.info
                            FootprintRowStatus.REVIEW, FootprintRowStatus.OLD -> palette.warning
                            else -> palette.neutral
                        },
                    )
                    if (card != null) {
                        MaaToneBadge(
                            text = stringResource(R.string.fp_cleared_fmt, card.cleared),
                            tone = palette.neutral,
                        )
                    }
                    card?.current?.let { cur ->
                        MaaToneBadge(
                            text = stringResource(R.string.fp_current_fmt, cur),
                            tone = palette.info,
                        )
                    }
                    card?.stamp?.takeIf { it.isNotBlank() }?.let { stamp ->
                        MaaToneBadge(
                            text = stringResource(R.string.fp_detail_stamp_fmt, stamp),
                            tone = palette.success,
                        )
                    }
                }

                // 各档目标与奖励表 + 合计行
                Surface(
                    shape = RoundedCornerShape(10.dp),
                    color = scheme.surfaceContainerLowest,
                    border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(modifier = Modifier.fillMaxWidth()) {
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 10.dp, vertical = 6.dp),
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Text(
                                text = stringResource(R.string.fp_detail_col_stage),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                modifier = Modifier.weight(0.9f),
                            )
                            Text(
                                text = stringResource(R.string.fp_detail_col_target),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                modifier = Modifier.weight(1f),
                            )
                            Text(
                                text = stringResource(R.string.fp_detail_col_reward),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                modifier = Modifier.weight(1.5f),
                            )
                        }
                        item.tiers.forEach { tier ->
                            val isCleared = card != null && tier.tier <= card.cleared
                            val isActiveStage = card?.stage == tier.tier
                            HorizontalDivider()
                            Row(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .background(
                                        if (isActiveStage) scheme.primaryContainer.copy(alpha = 0.35f) else scheme.surfaceContainerLowest,
                                    )
                                    .padding(horizontal = 10.dp, vertical = 7.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Row(
                                    modifier = Modifier.weight(0.9f),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    Text(
                                        text = stringResource(R.string.fp_stage_fmt, tier.tier),
                                        style = MaterialTheme.typography.labelMedium,
                                        fontWeight = if (isActiveStage) FontWeight.Bold else FontWeight.Normal,
                                    )
                                    if (isCleared) {
                                        Icon(
                                            imageVector = Icons.Outlined.CheckCircle,
                                            contentDescription = null,
                                            tint = palette.success.content,
                                            modifier = Modifier.size(14.dp),
                                        )
                                    }
                                }
                                Text(
                                    text = tier.target.toString(),
                                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                                    modifier = Modifier.weight(1f),
                                )
                                Text(
                                    text = stringResource(R.string.fp_reward_pair_fmt, tier.footprints, tier.luca),
                                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                                    modifier = Modifier.weight(1.5f),
                                )
                            }
                        }
                        HorizontalDivider()
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 10.dp, vertical = 8.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                text = stringResource(R.string.fp_detail_total),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.Bold,
                                modifier = Modifier.weight(1.9f),
                            )
                            Text(
                                text = stringResource(
                                    R.string.fp_reward_pair_fmt,
                                    row.totalReward.footprints,
                                    row.totalReward.luca,
                                ),
                                style = MaterialTheme.typography.labelMedium.copy(
                                    fontWeight = FontWeight.Bold,
                                    fontFeatureSettings = "tnum",
                                ),
                                color = scheme.primary,
                                modifier = Modifier.weight(1.5f),
                            )
                        }
                    }
                }

                if (card != null && card.at.isNotBlank()) {
                    Text(
                        text = stringResource(R.string.fp_detail_read_at_fmt, card.at),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
                if (row.status == FootprintRowStatus.READY) {
                    Text(
                        text = stringResource(R.string.fp_detail_claim_hint),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.primary,
                    )
                }
                if (row.status == FootprintRowStatus.OLD || row.status == FootprintRowStatus.REVIEW) {
                    Text(
                        text = stringResource(R.string.fp_detail_historical_hint),
                        style = MaterialTheme.typography.bodySmall,
                        color = palette.warning.content,
                    )
                }

                // 移动端手动记录进度区
                HorizontalDivider()
                Text(
                    text = stringResource(R.string.fp_manual_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    item.tiers.forEach { tier ->
                        MaaChoiceChip(
                            label = stringResource(R.string.fp_stage_fmt, tier.tier),
                            selected = selectedStage == tier.tier,
                            onClick = { selectedStage = tier.tier },
                        )
                    }
                }
                OutlinedTextField(
                    value = currentDraft,
                    onValueChange = { raw -> currentDraft = raw.filter { it.isDigit() }.take(9) },
                    label = { Text(stringResource(R.string.fp_manual_current_label, activeTier.target)) },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.fillMaxWidth(),
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    val parsed = currentDraft.toLongOrNull()
                    MaaButton(
                        onClick = {
                            if (parsed != null) {
                                onSaveProgress(selectedStage, parsed)
                            }
                        },
                        enabled = parsed != null && parsed >= 0L && parsed < activeTier.target,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(stringResource(R.string.fp_manual_save_progress))
                    }
                    MaaOutlinedButton(
                        onClick = { onMarkReady(selectedStage) },
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(stringResource(R.string.fp_manual_mark_ready))
                    }
                    MaaOutlinedButton(
                        onClick = onMarkStamped,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(stringResource(R.string.fp_manual_mark_stamped))
                    }
                    if (card != null) {
                        TextButton(onClick = onClearRecord) {
                            Text(
                                text = stringResource(R.string.fp_manual_clear_record),
                                color = scheme.error,
                            )
                        }
                    }
                }
            }
        },
        confirmButton = {
            MaaButton(onClick = onDismiss) {
                Text(stringResource(R.string.fp_detail_close))
            }
        },
    )
}

@Composable
private fun buildFootprintsActiveChips(state: FootprintsHandbookUiState): List<HandbookActiveFilterChip> {
    val filter = state.filter
    val chips = ArrayList<HandbookActiveFilterChip>()
    if (filter.query.isNotBlank()) {
        chips += HandbookActiveFilterChip(
            groupKey = FootprintsHandbookViewModel.CHIP_QUERY,
            itemKey = filter.query,
            label = stringResource(R.string.hb_exp_chip_query_fmt, filter.query.trim()),
        )
    }
    filter.roads.included.forEach { road ->
        chips += HandbookActiveFilterChip(FootprintsHandbookViewModel.CHIP_ROAD, road, road, excluded = false)
    }
    filter.roads.excluded.forEach { road ->
        chips += HandbookActiveFilterChip(
            FootprintsHandbookViewModel.CHIP_ROAD,
            road,
            stringResource(R.string.hb_exp_chip_exclude_fmt, road),
            excluded = true,
        )
    }
    filter.groups.included.forEach { grpNo ->
        val name = state.catalog.groupByNo[grpNo]?.group ?: grpNo.toString()
        chips += HandbookActiveFilterChip(FootprintsHandbookViewModel.CHIP_GROUP, grpNo.toString(), name, excluded = false)
    }
    filter.groups.excluded.forEach { grpNo ->
        val name = state.catalog.groupByNo[grpNo]?.group ?: grpNo.toString()
        chips += HandbookActiveFilterChip(
            FootprintsHandbookViewModel.CHIP_GROUP,
            grpNo.toString(),
            stringResource(R.string.hb_exp_chip_exclude_fmt, name),
            excluded = true,
        )
    }
    filter.statuses.included.forEach { st ->
        val label = stringResource(statusLabelRes(st))
        chips += HandbookActiveFilterChip(FootprintsHandbookViewModel.CHIP_STATUS, st.wire, label, excluded = false)
    }
    filter.statuses.excluded.forEach { st ->
        val label = stringResource(statusLabelRes(st))
        chips += HandbookActiveFilterChip(
            FootprintsHandbookViewModel.CHIP_STATUS,
            st.wire,
            stringResource(R.string.hb_exp_chip_exclude_fmt, label),
            excluded = true,
        )
    }
    filter.visibilities.included.forEach { vis ->
        val label = stringResource(visibilityLabelRes(vis))
        chips += HandbookActiveFilterChip(FootprintsHandbookViewModel.CHIP_VISIBILITY, vis.name, label, excluded = false)
    }
    filter.visibilities.excluded.forEach { vis ->
        val label = stringResource(visibilityLabelRes(vis))
        chips += HandbookActiveFilterChip(
            FootprintsHandbookViewModel.CHIP_VISIBILITY,
            vis.name,
            stringResource(R.string.hb_exp_chip_exclude_fmt, label),
            excluded = true,
        )
    }
    filter.stepCounts.included.forEach { cnt ->
        val label = stringResource(R.string.fp_steps_option_fmt, cnt)
        chips += HandbookActiveFilterChip(FootprintsHandbookViewModel.CHIP_STEPS, cnt.toString(), label, excluded = false)
    }
    filter.stepCounts.excluded.forEach { cnt ->
        val label = stringResource(R.string.fp_steps_option_fmt, cnt)
        chips += HandbookActiveFilterChip(
            FootprintsHandbookViewModel.CHIP_STEPS,
            cnt.toString(),
            stringResource(R.string.hb_exp_chip_exclude_fmt, label),
            excluded = true,
        )
    }
    if (filter.catalogOrder != FootprintCatalogOrder.DEFAULT) {
        chips += HandbookActiveFilterChip(
            FootprintsHandbookViewModel.CHIP_ORDER,
            filter.catalogOrder.name,
            stringResource(catalogOrderLabelRes(filter.catalogOrder)),
        )
    }
    return chips
}

private fun footprintGroupIcon(groupNo: Int): ImageVector = when (groupNo) {
    1, 2, 3 -> Icons.Outlined.Pets
    4 -> Icons.Outlined.Build
    5 -> Icons.Outlined.Public
    6 -> Icons.Outlined.ShoppingBag
    7 -> Icons.Outlined.Checkroom
    8 -> Icons.Outlined.Eco
    9 -> Icons.Outlined.RestaurantMenu
    10 -> Icons.Outlined.FavoriteBorder
    11 -> Icons.Outlined.Explore
    12 -> Icons.Outlined.Groups
    13 -> Icons.Outlined.CardGiftcard
    14 -> Icons.Outlined.EmojiEvents
    15 -> Icons.Outlined.Home
    16 -> Icons.Outlined.Weekend
    else -> Icons.Outlined.EmojiEvents
}

@StringRes
private fun statusLabelRes(status: FootprintRowStatus): Int = when (status) {
    FootprintRowStatus.PROGRESS -> R.string.fp_status_progress
    FootprintRowStatus.READY -> R.string.fp_status_ready
    FootprintRowStatus.STAMPED -> R.string.fp_status_stamped
    FootprintRowStatus.HIDDEN -> R.string.fp_status_hidden
    FootprintRowStatus.GATED -> R.string.fp_status_gated
    FootprintRowStatus.REVIEW -> R.string.fp_status_review
    FootprintRowStatus.OLD -> R.string.fp_status_old
    FootprintRowStatus.UNKNOWN -> R.string.fp_status_unknown
}

@StringRes
private fun visibilityLabelRes(vis: FootprintVisibility): Int = when (vis) {
    FootprintVisibility.NORMAL -> R.string.fp_vis_normal
    FootprintVisibility.GATED -> R.string.fp_vis_gated
    FootprintVisibility.SECRET -> R.string.fp_vis_secret
}

@StringRes
private fun sortOrderLabelRes(order: FootprintSortOrder): Int = when (order) {
    FootprintSortOrder.RATIO -> R.string.fp_order_ratio
    FootprintSortOrder.GAP -> R.string.fp_order_gap
    FootprintSortOrder.LUCA -> R.string.fp_order_luca
}

@StringRes
private fun catalogOrderLabelRes(order: FootprintCatalogOrder): Int = when (order) {
    FootprintCatalogOrder.DEFAULT -> R.string.fp_catalog_order_default
    FootprintCatalogOrder.POINTS -> R.string.fp_catalog_order_points
    FootprintCatalogOrder.LUCA -> R.string.fp_catalog_order_luca
}

@StringRes
private fun viewModeLabelRes(mode: FootprintsViewMode): Int = when (mode) {
    FootprintsViewMode.CARDS -> R.string.fp_view_cards
    FootprintsViewMode.LIST -> R.string.fp_view_list
    FootprintsViewMode.GROUPS -> R.string.fp_view_groups
}
