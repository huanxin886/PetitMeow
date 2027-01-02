package com.aliothmoon.maafw.ui.living

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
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
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Favorite
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Checkroom
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.FavoriteBorder
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.Inventory2
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material.icons.outlined.Weekend
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SegmentedButton
import androidx.compose.material3.SegmentedButtonDefaults
import androidx.compose.material3.SingleChoiceSegmentedButtonRow
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.creature.MultiNeighborCombinator
import com.aliothmoon.maafw.creature.MultiNeighborGiftFilter
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChip
import com.aliothmoon.maafw.ui.handbook.HandbookActiveFilterChipsBar
import com.aliothmoon.maafw.ui.handbook.HandbookFilterOption
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import com.aliothmoon.maafw.ui.handbook.HandbookMultiFilterSelector
import com.aliothmoon.maafw.ui.handbook.HandbookMultiSelection

/**
 * Tab 1：家具（1055 件）与服饰（776 件）生活图鉴。
 * 支持全局拼音检索、分类/套组/获取途径分组（含凉草/裁荷 3 档创想礼盒细分）筛选、收集状态对照与一键加入愿望单。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun LivingCatalogTab(
    state: LivingWorkbenchUiState,
    onSelectCatalog: (LivingCatalogId) -> Unit,
    onUpdateFilter: ((LivingCatalogFilter) -> LivingCatalogFilter) -> Unit,
    onResetFilters: () -> Unit,
    onUndoClearFilters: () -> Unit = {},
    onRemoveFilterChip: (HandbookActiveFilterChip) -> Unit = {},
    onToggleNeighborReaction: (String, GiftReaction, Boolean) -> Unit = { _, _, _ -> },
    onNeighborCombinatorChange: (MultiNeighborCombinator) -> Unit = {},
    onClearNeighborFilter: () -> Unit = {},
    onToggleCollected: (String) -> Unit = {},
    onToggleWish: (String) -> Unit,
    onEnqueueCraft: (String) -> Unit,
    onOpenDetail: (String?) -> Unit,
    modifier: Modifier = Modifier,
) {
    val gridColumns = if (LocalConfiguration.current.screenWidthDp >= 700) 3 else 2
    val filter = state.catalogFilter
    var moreFiltersOpen by remember { mutableStateOf(false) }
    var neighborSheetOpen by remember { mutableStateOf(false) }

    val qualityOptions = state.qualityOptions.mapNotNull { opt ->
        val q = opt.key.toIntOrNull() ?: return@mapNotNull null
        HandbookFilterOption(
            value = q,
            label = stringResource(livingQualityLabelRes(q)),
            count = opt.count,
        )
    }
    val wayGroupOptions = state.wayOptions.map { opt ->
        HandbookFilterOption(
            value = opt.group,
            label = resolveWayGroupLabel(opt.group),
            count = opt.count,
        )
    }
    val selectedWayGroups = filter.effectiveWayGroups
    val subWayOptions = state.wayOptions
        .filter { !selectedWayGroups.isEmpty && selectedWayGroups.matches(it.group) && it.hasSubWays }
        .flatMap { it.ways }
        .distinctBy { it.way }
        .map { sub ->
            HandbookFilterOption(
                value = sub.way,
                label = resolveWayGroupLabel(sub.way),
                count = sub.count,
            )
        }
    val kindOptions = state.kindOptions.map { opt ->
        HandbookFilterOption(value = opt.key, label = opt.label, count = opt.count)
    }
    val setOptions = state.setOptions.map { opt ->
        HandbookFilterOption(value = opt.key, label = opt.label, count = opt.count)
    }
    val styleOptions = state.styleOptions.map { opt ->
        HandbookFilterOption(value = opt.key, label = opt.label, count = opt.count)
    }
    val colorOptions = state.colorOptions.map { opt ->
        HandbookFilterOption(value = opt.key, label = opt.label, count = opt.count)
    }
    val materialOptions = state.materialOptions.map { opt ->
        HandbookFilterOption(value = opt.key, label = opt.label, count = opt.count)
    }

    val moreFilterCount = filter.styleSelection.activeCount +
        filter.colorSelection.activeCount +
        filter.materialSelection.activeCount +
        filter.neighborGiftFilter.activeCriteria.size
    val activeChips = buildLivingActiveFilterChips(state)

    Column(modifier = modifier.fillMaxSize()) {
        // 顶部家具/服饰双图鉴切换 + 拼音搜索 + PR #1897 统一多选/反选筛选条
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            SingleChoiceSegmentedButtonRow(modifier = Modifier.fillMaxWidth()) {
                SegmentedButton(
                    selected = state.activeCatalogId == LivingCatalogId.FURNITURE,
                    onClick = { onSelectCatalog(LivingCatalogId.FURNITURE) },
                    shape = SegmentedButtonDefaults.itemShape(index = 0, count = 2),
                    icon = { Icon(Icons.Outlined.Weekend, null, Modifier.size(16.dp)) },
                ) {
                    Text(
                        text = stringResource(R.string.living_catalog_furniture_fmt, state.furnitureTotal),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                SegmentedButton(
                    selected = state.activeCatalogId == LivingCatalogId.CLOTHING,
                    onClick = { onSelectCatalog(LivingCatalogId.CLOTHING) },
                    shape = SegmentedButtonDefaults.itemShape(index = 1, count = 2),
                    icon = { Icon(Icons.Outlined.Checkroom, null, Modifier.size(16.dp)) },
                ) {
                    Text(
                        text = stringResource(R.string.living_catalog_clothing_fmt, state.clothingTotal),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            OutlinedTextField(
                value = filter.query,
                onValueChange = { q -> onUpdateFilter { it.copy(query = q) } },
                placeholder = {
                    Text(
                        text = stringResource(R.string.living_catalog_search_hint),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                trailingIcon = if (filter.query.isNotEmpty()) {
                    {
                        IconButton(onClick = { onUpdateFilter { it.copy(query = "") } }) {
                            Icon(Icons.Outlined.Close, stringResource(R.string.living_search_clear), Modifier.size(18.dp))
                        }
                    }
                } else {
                    null
                },
                singleLine = true,
                shape = RoundedCornerShape(12.dp),
                modifier = Modifier.fillMaxWidth(),
            )

            // 收集状态单独一行 + 仅可制作（对齐上游 #1897）
            LivingFilterStrip(label = stringResource(R.string.living_catalog_filter_collection)) {
                FilterChip(
                    selected = filter.collection == LivingCollectionFilter.ALL,
                    onClick = { onUpdateFilter { it.copy(collection = LivingCollectionFilter.ALL) } },
                    label = { Text(stringResource(R.string.living_filter_all)) },
                )
                FilterChip(
                    selected = filter.collection == LivingCollectionFilter.COLLECTED,
                    onClick = { onUpdateFilter { it.copy(collection = LivingCollectionFilter.COLLECTED) } },
                    label = { Text(stringResource(R.string.living_catalog_collected)) },
                )
                FilterChip(
                    selected = filter.collection == LivingCollectionFilter.UNCOLLECTED,
                    onClick = { onUpdateFilter { it.copy(collection = LivingCollectionFilter.UNCOLLECTED) } },
                    label = { Text(stringResource(R.string.living_catalog_uncollected)) },
                )
                if (state.activeCatalogId == LivingCatalogId.FURNITURE) {
                    FilterChip(
                        selected = filter.craftableOnly,
                        onClick = { onUpdateFilter { it.copy(craftableOnly = !it.craftableOnly) } },
                        leadingIcon = { Icon(Icons.Outlined.Build, null, Modifier.size(15.dp)) },
                        label = { Text(stringResource(R.string.living_catalog_craftable_only)) },
                    )
                }
            }

            // PR #1897 统一多选/反选下拉行：品质首位 + 来源 + 联动细分来源 + 分类 + 套组 + 更多筛选
            FlowRow(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                if (qualityOptions.isNotEmpty()) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.hb_exp_filter_quality),
                        options = qualityOptions,
                        selection = filter.qualities,
                        onSelectionChange = { sel -> onUpdateFilter { it.copy(qualities = sel) } },
                    )
                }
                if (wayGroupOptions.isNotEmpty()) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.hb_exp_filter_way),
                        options = wayGroupOptions,
                        selection = filter.effectiveWayGroups,
                        onSelectionChange = { sel ->
                            onUpdateFilter { it.copy(wayGroup = null, wayGroupSelection = sel) }
                        },
                    )
                }
                if (subWayOptions.isNotEmpty()) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.hb_exp_filter_subway),
                        options = subWayOptions,
                        selection = filter.effectiveSubWays,
                        onSelectionChange = { sel ->
                            onUpdateFilter { it.copy(subWay = null, subWaySelection = sel) }
                        },
                    )
                }
                if (kindOptions.isNotEmpty()) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.hb_exp_filter_kind),
                        options = kindOptions,
                        selection = filter.effectiveKinds,
                        onSelectionChange = { sel ->
                            onUpdateFilter { it.copy(kind = null, kindSelection = sel) }
                        },
                    )
                }
                if (setOptions.isNotEmpty()) {
                    HandbookMultiFilterSelector(
                        title = stringResource(R.string.hb_exp_filter_set),
                        options = setOptions,
                        selection = filter.effectiveSets,
                        onSelectionChange = { sel ->
                            onUpdateFilter { it.copy(set = null, setSelection = sel) }
                        },
                    )
                }
                MaaChoiceChip(
                    label = if (moreFilterCount > 0) {
                        stringResource(R.string.hb_exp_more_filters_count_fmt, moreFilterCount)
                    } else {
                        stringResource(R.string.hb_exp_more_filters)
                    },
                    selected = moreFiltersOpen || moreFilterCount > 0,
                    leading = { Icon(Icons.Outlined.Tune, contentDescription = null, modifier = Modifier.size(15.dp)) },
                    onClick = { moreFiltersOpen = !moreFiltersOpen },
                )
            }

            if (moreFiltersOpen) {
                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    if (styleOptions.isNotEmpty()) {
                        HandbookMultiFilterSelector(
                            title = stringResource(R.string.hb_exp_filter_style),
                            options = styleOptions,
                            selection = filter.styleSelection,
                            onSelectionChange = { sel -> onUpdateFilter { it.copy(styleSelection = sel) } },
                        )
                    }
                    if (colorOptions.isNotEmpty()) {
                        HandbookMultiFilterSelector(
                            title = stringResource(R.string.hb_exp_filter_color),
                            options = colorOptions,
                            selection = filter.colorSelection,
                            onSelectionChange = { sel -> onUpdateFilter { it.copy(colorSelection = sel) } },
                        )
                    }
                    if (materialOptions.isNotEmpty()) {
                        HandbookMultiFilterSelector(
                            title = stringResource(R.string.hb_exp_filter_material),
                            options = materialOptions,
                            selection = filter.materialSelection,
                            onSelectionChange = { sel -> onUpdateFilter { it.copy(materialSelection = sel) } },
                        )
                    }
                    if (state.neighborOptions.isNotEmpty()) {
                        MaaChoiceChip(
                            label = if (filter.neighborGiftFilter.isActive) {
                                stringResource(
                                    R.string.hb_exp_filter_neighbor_gifts_count_fmt,
                                    filter.neighborGiftFilter.activeCriteria.size,
                                )
                            } else {
                                stringResource(R.string.hb_exp_filter_neighbor_gifts)
                            },
                            selected = filter.neighborGiftFilter.isActive,
                            leading = { Icon(Icons.Outlined.Groups, contentDescription = null, modifier = Modifier.size(15.dp)) },
                            onClick = { neighborSheetOpen = true },
                        )
                    }
                }
            }

            // 已生效条件芯片条（逐项 × 移除 + 清空原位撤销）
            HandbookActiveFilterChipsBar(
                chips = activeChips,
                canUndoClear = state.canUndoClearCatalogFilters,
                onRemoveChip = onRemoveFilterChip,
                onClearAll = onResetFilters,
                onUndoClear = onUndoClearFilters,
            )

            if (state.filteredCatalogRows.isNotEmpty()) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(R.string.hb_exp_living_tap_icon_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    Text(
                        text = stringResource(
                            R.string.living_workbench_count_fmt,
                            state.filteredCatalogRows.size,
                            state.activeCatalogTotal,
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
            }
        }

        if (state.filteredCatalogRows.isEmpty()) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(24.dp),
                contentAlignment = Alignment.Center,
            ) {
                Column(
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Inventory2,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(36.dp),
                    )
                    Text(
                        text = stringResource(R.string.living_catalog_empty_title),
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = stringResource(R.string.living_catalog_empty_desc),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    if (filter.hasActiveFilters) {
                        MaaOutlinedButton(onClick = onResetFilters) {
                            Text(stringResource(R.string.living_filter_reset))
                        }
                    }
                }
            }
        } else {
            LazyVerticalGrid(
                columns = GridCells.Fixed(gridColumns),
                modifier = Modifier.fillMaxSize(),
                contentPadding = PaddingValues(start = 12.dp, end = 12.dp, top = 4.dp, bottom = 24.dp),
                horizontalArrangement = Arrangement.spacedBy(10.dp),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                items(
                    items = state.filteredCatalogRows,
                    key = { "${it.item.catalogId.wireId}:${it.item.itemId}" },
                ) { row ->
                    LivingCatalogCard(
                        row = row,
                        onOpenDetail = { onOpenDetail(row.item.itemId) },
                        onToggleCollected = { onToggleCollected(row.item.itemId) },
                        onToggleWish = { onToggleWish(row.item.itemId) },
                        onEnqueueCraft = { onEnqueueCraft(row.item.itemId) },
                    )
                }
            }
        }
    }

    if (neighborSheetOpen) {
        LivingNeighborGiftFilterSheet(
            neighbors = state.neighborOptions,
            filter = filter.neighborGiftFilter,
            onCombinatorChange = onNeighborCombinatorChange,
            onToggleReaction = onToggleNeighborReaction,
            onClear = onClearNeighborFilter,
            onDismiss = { neighborSheetOpen = false },
        )
    }

    state.selectedDetailRow?.let { detailRow ->
        LivingItemDetailDialog(
            row = detailRow,
            onDismiss = { onOpenDetail(null) },
            onToggleWish = { onToggleWish(detailRow.item.itemId) },
            onEnqueueCraft = { onEnqueueCraft(detailRow.item.itemId) },
        )
    }
}

@Composable
private fun buildLivingActiveFilterChips(state: LivingWorkbenchUiState): List<HandbookActiveFilterChip> {
    val filter = state.catalogFilter
    val kindLabelMap = remember(state.kindOptions) { state.kindOptions.associate { it.key to it.label } }
    val neighborLabelMap = remember(state.neighborOptions) { state.neighborOptions.toMap() }
    val chips = ArrayList<HandbookActiveFilterChip>()
    if (filter.query.isNotBlank()) {
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_QUERY,
            filter.query,
            stringResource(R.string.hb_exp_chip_query_fmt, filter.query.trim()),
        )
    }
    if (filter.collection != LivingCollectionFilter.ALL) {
        val label = stringResource(
            if (filter.collection == LivingCollectionFilter.COLLECTED) {
                R.string.living_catalog_collected
            } else {
                R.string.living_catalog_uncollected
            },
        )
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_COLLECTION, filter.collection.name, label)
    }
    if (filter.craftableOnly) {
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_CRAFTABLE,
            "craftable",
            stringResource(R.string.living_catalog_craftable_only),
        )
    }
    filter.qualities.included.forEach { q ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_QUALITY,
            q.toString(),
            stringResource(livingQualityLabelRes(q)),
        )
    }
    filter.qualities.excluded.forEach { q ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_QUALITY,
            q.toString(),
            stringResource(R.string.hb_exp_chip_exclude_fmt, stringResource(livingQualityLabelRes(q))),
            excluded = true,
        )
    }
    filter.effectiveWayGroups.included.forEach { g ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_WAY_GROUP, g, resolveWayGroupLabel(g))
    }
    filter.effectiveWayGroups.excluded.forEach { g ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_WAY_GROUP,
            g,
            stringResource(R.string.hb_exp_chip_exclude_fmt, resolveWayGroupLabel(g)),
            excluded = true,
        )
    }
    filter.effectiveSubWays.included.forEach { s ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_SUB_WAY, s, resolveWayGroupLabel(s))
    }
    filter.effectiveSubWays.excluded.forEach { s ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_SUB_WAY,
            s,
            stringResource(R.string.hb_exp_chip_exclude_fmt, resolveWayGroupLabel(s)),
            excluded = true,
        )
    }
    filter.effectiveKinds.included.forEach { k ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_KIND, k, kindLabelMap[k] ?: k)
    }
    filter.effectiveKinds.excluded.forEach { k ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_KIND,
            k,
            stringResource(R.string.hb_exp_chip_exclude_fmt, kindLabelMap[k] ?: k),
            excluded = true,
        )
    }
    filter.effectiveSets.included.forEach { s ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_SET, s, s)
    }
    filter.effectiveSets.excluded.forEach { s ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_SET,
            s,
            stringResource(R.string.hb_exp_chip_exclude_fmt, s),
            excluded = true,
        )
    }
    filter.styleSelection.included.forEach { s ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_STYLE, s, s)
    }
    filter.styleSelection.excluded.forEach { s ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_STYLE,
            s,
            stringResource(R.string.hb_exp_chip_exclude_fmt, s),
            excluded = true,
        )
    }
    filter.colorSelection.included.forEach { c ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_COLOR, c, c)
    }
    filter.colorSelection.excluded.forEach { c ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_COLOR,
            c,
            stringResource(R.string.hb_exp_chip_exclude_fmt, c),
            excluded = true,
        )
    }
    filter.materialSelection.included.forEach { m ->
        chips += HandbookActiveFilterChip(LivingWorkbenchViewModel.CHIP_MATERIAL, m, m)
    }
    filter.materialSelection.excluded.forEach { m ->
        chips += HandbookActiveFilterChip(
            LivingWorkbenchViewModel.CHIP_MATERIAL,
            m,
            stringResource(R.string.hb_exp_chip_exclude_fmt, m),
            excluded = true,
        )
    }
    filter.neighborGiftFilter.activeCriteria.forEach { criterion ->
        val name = neighborLabelMap[criterion.neighborId] ?: criterion.neighborId
        val reactionParts = buildList {
            criterion.includeReactions.forEach { add(livingReactionLabel(it)) }
            criterion.excludeReactions.forEach {
                add(stringResource(R.string.hb_exp_chip_exclude_fmt, livingReactionLabel(it)))
            }
        }
        chips += HandbookActiveFilterChip(
            groupKey = LivingWorkbenchViewModel.CHIP_NEIGHBOR,
            itemKey = criterion.neighborId,
            label = stringResource(R.string.hb_exp_chip_neighbor_fmt, name, reactionParts.joinToString("/")),
            excluded = criterion.includeReactions.isEmpty() && criterion.excludeReactions.isNotEmpty(),
        )
    }
    return chips
}

@Composable
private fun livingReactionLabel(reaction: GiftReaction): String = when (reaction) {
    GiftReaction.LOVE -> stringResource(R.string.hb_exp_reaction_love)
    GiftReaction.LIKE -> stringResource(R.string.hb_exp_reaction_like)
    GiftReaction.DISLIKE -> stringResource(R.string.hb_exp_reaction_dislike)
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun LivingNeighborGiftFilterSheet(
    neighbors: List<Pair<String, String>>,
    filter: MultiNeighborGiftFilter,
    onCombinatorChange: (MultiNeighborCombinator) -> Unit,
    onToggleReaction: (String, GiftReaction, Boolean) -> Unit,
    onClear: () -> Unit,
    onDismiss: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    MaaModalSheet(onDismiss = onDismiss) { contentModifier ->
        Column(
            modifier = contentModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.hb_exp_neighbor_sheet_title),
                onClose = onDismiss,
            )
            Text(
                text = stringResource(R.string.hb_exp_neighbor_sheet_hint),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.hb_exp_neighbor_combinator_any),
                    selected = filter.combinator == MultiNeighborCombinator.ANY,
                    onClick = { onCombinatorChange(MultiNeighborCombinator.ANY) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.hb_exp_neighbor_combinator_all),
                    selected = filter.combinator == MultiNeighborCombinator.ALL,
                    onClick = { onCombinatorChange(MultiNeighborCombinator.ALL) },
                )
                Spacer(Modifier.weight(1f))
                TextButton(onClick = onClear, enabled = filter.isActive) {
                    Text(stringResource(R.string.hb_exp_neighbor_clear))
                }
            }
            HorizontalDivider()
            Column(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                neighbors.forEach { (nbId, nbName) ->
                    val criterion = filter.criterionOf(nbId)
                    Surface(
                        shape = RoundedCornerShape(10.dp),
                        color = scheme.surfaceContainerLowest,
                        border = BorderStroke(MaaDesignTokens.Separator.thickness, scheme.outlineVariant),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 8.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Text(
                                text = nbName,
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                GiftReaction.entries.forEach { reaction ->
                                    val inc = criterion != null && reaction in criterion.includeReactions
                                    val exc = criterion != null && reaction in criterion.excludeReactions
                                    val rLabel = livingReactionLabel(reaction)
                                    MaaChoiceChip(
                                        label = rLabel,
                                        selected = inc,
                                        onClick = { onToggleReaction(nbId, reaction, false) },
                                    )
                                    MaaChoiceChip(
                                        label = stringResource(R.string.hb_exp_chip_exclude_fmt, rLabel),
                                        selected = exc,
                                        leading = if (exc) {
                                            { Icon(Icons.Outlined.Block, null, Modifier.size(13.dp)) }
                                        } else {
                                            null
                                        },
                                        onClick = { onToggleReaction(nbId, reaction, true) },
                                    )
                                }
                            }
                        }
                    }
                }
            }
            MaaButton(
                onClick = onDismiss,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(stringResource(R.string.creature_wb_done))
            }
        }
    }
}

@Composable
internal fun resolveWayGroupLabel(wayOrGroup: String): String {
    val resId = livingWayGroupLabelRes(wayOrGroup)
    return if (resId != null) stringResource(resId) else wayOrGroup
}

@Composable
internal fun LivingFilterStrip(
    label: String,
    content: @Composable () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState()),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            fontWeight = FontWeight.Medium,
            modifier = Modifier.padding(end = 2.dp),
        )
        content()
    }
}

@Composable
private fun LivingCatalogCard(
    row: LivingCatalogRowUi,
    onOpenDetail: () -> Unit,
    onToggleCollected: () -> Unit,
    onToggleWish: () -> Unit,
    onEnqueueCraft: () -> Unit,
) {
    val item = row.item
    val scheme = MaterialTheme.colorScheme
    val qualityAccent = livingQualityAccentColor(item.quality)
    val cardBorder = if (item.quality <= 1) scheme.outlineVariant else qualityAccent.copy(alpha = 0.55f)

    Card(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(14.dp))
            .clickable(onClick = onOpenDetail),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, cardBorder),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.Top,
            ) {
                Box(
                    modifier = Modifier
                        .clip(RoundedCornerShape(10.dp))
                        .clickable(
                            onClickLabel = stringResource(R.string.hb_exp_living_toggle_collected_cd),
                            onClick = onToggleCollected,
                        ),
                ) {
                    LivingFramedIcon(
                        itemName = item.name,
                        quality = item.quality,
                        isClothing = item.catalogId == LivingCatalogId.CLOTHING,
                        sizeDp = 44,
                        modifier = if (row.collected) Modifier else Modifier.alpha(0.72f),
                    )
                    if (row.collected) {
                        Box(
                            modifier = Modifier
                                .align(Alignment.BottomEnd)
                                .size(16.dp)
                                .clip(CircleShape)
                                .background(scheme.primary)
                                .border(1.5.dp, scheme.surface, CircleShape),
                            contentAlignment = Alignment.Center,
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Check,
                                contentDescription = null,
                                tint = scheme.onPrimary,
                                modifier = Modifier.size(10.dp),
                            )
                        }
                    }
                }
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(2.dp),
                ) {
                    Text(
                        text = item.name,
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = buildString {
                            append(row.kindName)
                            item.set?.takeIf { it.isNotBlank() }?.let {
                                append(" · ")
                                append(it)
                            }
                        },
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                IconButton(
                    onClick = onToggleWish,
                    modifier = Modifier.size(30.dp),
                ) {
                    Icon(
                        imageVector = if (row.wishCount > 0) Icons.Filled.Favorite else Icons.Outlined.FavoriteBorder,
                        contentDescription = stringResource(
                            if (row.wishCount > 0) R.string.living_catalog_wish_remove else R.string.living_catalog_wish_add,
                        ),
                        tint = if (row.wishCount > 0) scheme.error else scheme.onSurfaceVariant,
                        modifier = Modifier.size(18.dp),
                    )
                }
            }

            // 状态徽章：已收集 / 背包件数 / 创想礼盒 / 制作收益
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(4.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (row.collected) {
                    LivingSmallPill(
                        text = stringResource(R.string.living_catalog_collected),
                        containerColor = scheme.primaryContainer,
                        contentColor = scheme.onPrimaryContainer,
                    )
                }
                row.inBackpackCount?.let { bagQty ->
                    LivingSmallPill(
                        text = stringResource(R.string.living_catalog_in_bag_fmt, bagQty),
                        containerColor = scheme.secondaryContainer,
                        contentColor = scheme.onSecondaryContainer,
                    )
                }
                if (row.isGiftBoxItem) {
                    LivingSmallPill(
                        text = stringResource(R.string.living_catalog_gift_box_badge),
                        containerColor = scheme.tertiaryContainer,
                        contentColor = scheme.onTertiaryContainer,
                    )
                }
                if (row.wishCount > 0) {
                    LivingSmallPill(
                        text = stringResource(R.string.living_catalog_wish_added_fmt, row.wishCount),
                        containerColor = scheme.errorContainer.copy(alpha = 0.75f),
                        contentColor = scheme.onErrorContainer,
                    )
                }
            }

            // 价格/收益摘要 + 快速加入制造队列
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                val priceText = when {
                    row.unitProfit != null -> stringResource(
                        R.string.living_catalog_unit_profit_fmt,
                        formatSignedProfit(row.unitProfit),
                    )
                    item.glenn != null -> stringResource(R.string.living_catalog_glenn_fmt, item.glenn)
                    item.price != null && !item.currency.isNullOrBlank() -> stringResource(
                        R.string.living_price_currency_fmt,
                        item.price,
                        item.currency,
                    )
                    item.sell != null -> stringResource(R.string.living_catalog_sell_fmt, item.sell)
                    else -> stringResource(livingQualityLabelRes(item.quality))
                }
                Text(
                    text = priceText,
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontWeight = FontWeight.Medium,
                        fontFeatureSettings = "tnum",
                    ),
                    color = if ((row.unitProfit ?: 0) > 0) scheme.primary else scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                if (item.canCraft) {
                    IconButton(
                        onClick = onEnqueueCraft,
                        modifier = Modifier.size(28.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Build,
                            contentDescription = stringResource(R.string.living_catalog_enqueue_craft),
                            tint = scheme.primary,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun LivingItemDetailDialog(
    row: LivingCatalogRowUi,
    onDismiss: () -> Unit,
    onToggleWish: () -> Unit,
    onEnqueueCraft: () -> Unit,
) {
    val item = row.item
    val scheme = MaterialTheme.colorScheme
    AlertDialog(
        onDismissRequest = onDismiss,
        title = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                LivingFramedIcon(
                    itemName = item.name,
                    quality = item.quality,
                    isClothing = item.catalogId == LivingCatalogId.CLOTHING,
                    sizeDp = 48,
                )
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = item.name,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.Bold,
                    )
                    Text(
                        text = buildString {
                            append(row.kindName)
                            item.sub?.takeIf { it.isNotBlank() }?.let { append(" · $it") }
                            item.set?.takeIf { it.isNotBlank() }?.let { append(" · $it") }
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
        },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(max = 420.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                // 元数据胶囊
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    LivingSmallPill(
                        text = stringResource(livingQualityLabelRes(item.quality)),
                        containerColor = livingQualityAccentColor(item.quality).copy(alpha = 0.16f),
                        contentColor = livingQualityAccentColor(item.quality),
                    )
                    if (row.collected) {
                        LivingSmallPill(
                            text = stringResource(R.string.living_catalog_collected),
                            containerColor = scheme.primaryContainer,
                            contentColor = scheme.onPrimaryContainer,
                        )
                    }
                    if (item.dye) {
                        LivingSmallPill(
                            text = stringResource(R.string.living_catalog_dyeable),
                            containerColor = scheme.secondaryContainer,
                            contentColor = scheme.onSecondaryContainer,
                        )
                    }
                    item.size?.takeIf { it.size >= 2 }?.let { sz ->
                        LivingSmallPill(
                            text = stringResource(
                                R.string.living_catalog_size_fmt,
                                formatFootprintAxis(sz[0]),
                                formatFootprintAxis(sz[1]),
                            ),
                            containerColor = scheme.surfaceContainerHigh,
                            contentColor = scheme.onSurfaceVariant,
                        )
                    }
                    item.sell?.let { sell ->
                        LivingSmallPill(
                            text = stringResource(R.string.living_catalog_sell_fmt, sell),
                            containerColor = scheme.surfaceContainerHigh,
                            contentColor = scheme.onSurfaceVariant,
                        )
                    }
                    item.glenn?.let { glenn ->
                        LivingSmallPill(
                            text = stringResource(R.string.living_catalog_glenn_fmt, glenn),
                            containerColor = scheme.surfaceContainerHigh,
                            contentColor = scheme.onSurfaceVariant,
                        )
                    }
                    if (item.neighbor && item.neighborPrice != null) {
                        LivingSmallPill(
                            text = stringResource(R.string.living_catalog_neighbor_price_fmt, item.neighborPrice),
                            containerColor = scheme.surfaceContainerHigh,
                            contentColor = scheme.onSurfaceVariant,
                        )
                    }
                }

                // 制作配方与收益
                if (item.canCraft) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.living_catalog_detail_craft_title),
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = row.craftSummary,
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                    row.unitProfit?.let { profit ->
                        Text(
                            text = stringResource(
                                R.string.living_catalog_unit_profit_fmt,
                                formatSignedProfit(profit),
                            ),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = if (profit > 0) scheme.primary else scheme.onSurfaceVariant,
                        )
                    }
                }

                // 获取途径（高亮创想礼盒来源）
                HorizontalDivider()
                Text(
                    text = stringResource(R.string.living_catalog_detail_sources_title),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                )
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    item.ways.forEach { way ->
                        val isBox = LivingCatalog.isGiftBoxWay(way)
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Icon(
                                imageVector = if (isBox) Icons.Outlined.CardGiftcard else Icons.Outlined.CheckCircle,
                                contentDescription = null,
                                tint = if (isBox) scheme.tertiary else scheme.primary,
                                modifier = Modifier.size(14.dp),
                            )
                            Text(
                                text = resolveWayGroupLabel(way),
                                style = MaterialTheme.typography.bodySmall,
                                color = if (isBox) scheme.tertiary else scheme.onSurface,
                            )
                        }
                    }
                }

                // 风格 / 颜色 / 材质属性标签
                val tags = (item.styles + item.colors + item.materials).distinct()
                if (tags.isNotEmpty()) {
                    HorizontalDivider()
                    Text(
                        text = stringResource(R.string.living_catalog_detail_tags_title),
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        tags.forEach { tag ->
                            LivingSmallPill(
                                text = tag,
                                containerColor = scheme.surfaceContainerHigh,
                                contentColor = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }

                Spacer(Modifier.height(2.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaOutlinedButton(
                        onClick = onToggleWish,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(
                            text = stringResource(
                                if (row.wishCount > 0) R.string.living_catalog_wish_remove else R.string.living_catalog_wish_add,
                            ),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    if (item.canCraft) {
                        FilledTonalButton(
                            onClick = onEnqueueCraft,
                            modifier = Modifier.weight(1f),
                        ) {
                            Text(
                                text = stringResource(R.string.living_catalog_enqueue_craft),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.living_close))
            }
        },
    )
}

@Composable
internal fun LivingFramedIcon(
    itemName: String,
    quality: Int,
    isClothing: Boolean,
    sizeDp: Int,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val accent = livingQualityAccentColor(quality)
    val shape = RoundedCornerShape(if (sizeDp >= 44) 10.dp else 8.dp)
    Box(
        modifier = modifier
            .size((sizeDp + 4).dp)
            .clip(shape)
            .background(if (quality <= 1) scheme.surfaceContainerHighest else accent.copy(alpha = 0.12f))
            .border(if (quality <= 1) 1.dp else 1.5.dp, accent.copy(alpha = 0.65f), shape),
        contentAlignment = Alignment.Center,
    ) {
        HandbookItemIcon(itemName = itemName, size = sizeDp.dp, contentDescription = itemName) {
            Icon(
                imageVector = if (isClothing) Icons.Outlined.Checkroom else Icons.Outlined.Weekend,
                contentDescription = null,
                tint = scheme.onSurfaceVariant,
                modifier = Modifier.size((sizeDp / 2).coerceAtLeast(16).dp),
            )
        }
    }
}

@Composable
internal fun LivingSmallPill(
    text: String,
    containerColor: Color,
    contentColor: Color,
    modifier: Modifier = Modifier,
) {
    Surface(modifier = modifier, shape = RoundedCornerShape(6.dp), color = containerColor) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = contentColor,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
        )
    }
}
