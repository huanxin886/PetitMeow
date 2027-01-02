package com.aliothmoon.maafw.ui.living

import androidx.compose.foundation.BorderStroke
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
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.TrendingUp
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.ArrowDownward
import androidx.compose.material.icons.outlined.ArrowUpward
import androidx.compose.material.icons.outlined.Bookmarks
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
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
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.living.CraftEntry
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton

/**
 * Tab 4：手工制造队列与收益试算。
 * 展示家具单件/总收益排名（`CraftProfitCalculator`）、队列增删改数量（单件 1–99）/排序、
 * FIFO 材料缺口汇总、设备级预设管理，以及标准 `PetitCraftQueue` 启动回调 `onLaunchCraftQueue`。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun LivingCraftQueueTab(
    state: LivingWorkbenchUiState,
    onUpdateAddQuery: (String) -> Unit,
    onUpdateProfitQuery: (String) -> Unit,
    onEnqueueItem: (String) -> Unit,
    onSetItemCount: (String, Int) -> Unit,
    onMoveItem: (String, Int) -> Unit,
    onRemoveItem: (String) -> Unit,
    onClearQueue: () -> Unit,
    onSavePreset: (String) -> Unit,
    onLoadPreset: (name: String, replace: Boolean) -> Unit,
    onDeletePreset: (String) -> Unit,
    onLaunchCraftQueue: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    var showPresetsDialog by remember { mutableStateOf(false) }
    var visibleRankCount by remember { mutableIntStateOf(20) }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(start = 12.dp, end = 12.dp, top = 10.dp, bottom = 28.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        // 1. 顶部操作栏：启动队列自动制作 + 预设管理 + 清空
        item {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                MaaButton(
                    onClick = onLaunchCraftQueue,
                    enabled = state.craftQueueRows.isNotEmpty(),
                    modifier = Modifier.weight(1f),
                ) {
                    Icon(Icons.Outlined.PlayArrow, null, Modifier.size(18.dp))
                    Spacer(Modifier.size(4.dp))
                    Text(
                        text = stringResource(R.string.living_craft_launch_action),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                MaaOutlinedButton(onClick = { showPresetsDialog = true }) {
                    Icon(Icons.Outlined.Bookmarks, null, Modifier.size(16.dp))
                    Spacer(Modifier.size(4.dp))
                    Text(stringResource(R.string.living_craft_presets_btn))
                }
            }
        }

        // 2. 搜索可制作家具并一键加入队列（支持拼音）
        item {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                OutlinedTextField(
                    value = state.craftAddQuery,
                    onValueChange = onUpdateAddQuery,
                    placeholder = {
                        Text(
                            text = stringResource(R.string.living_craft_search_add_hint),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    },
                    leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                    trailingIcon = if (state.craftAddQuery.isNotEmpty()) {
                        {
                            IconButton(onClick = { onUpdateAddQuery("") }) {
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
                if (state.craftAddSuggestions.isNotEmpty()) {
                    Card(
                        shape = RoundedCornerShape(12.dp),
                        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerHigh),
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(6.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            state.craftAddSuggestions.forEach { candidate ->
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 6.dp, vertical = 4.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                ) {
                                    Text(
                                        text = candidate.name,
                                        style = MaterialTheme.typography.bodyMedium,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier.weight(1f),
                                    )
                                    FilledTonalButton(
                                        onClick = {
                                            onEnqueueItem(candidate.id)
                                            onUpdateAddQuery("")
                                        },
                                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                                    ) {
                                        Text(stringResource(R.string.living_add))
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // 3. 队列总收益与材料缺口汇总卡
        if (state.craftQueueRows.isNotEmpty()) {
            item {
                Card(
                    shape = RoundedCornerShape(14.dp),
                    colors = CardDefaults.cardColors(containerColor = scheme.secondaryContainer.copy(alpha = 0.45f)),
                    border = BorderStroke(1.dp, scheme.outlineVariant),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(12.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        val total = state.craftEarnings.total
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Text(
                                text = stringResource(R.string.living_craft_earnings_title),
                                style = MaterialTheme.typography.labelLarge,
                                fontWeight = FontWeight.SemiBold,
                            )
                            if (total != null) {
                                Text(
                                    text = stringResource(
                                        R.string.living_craft_earnings_profit_fmt,
                                        formatSignedProfit(total.profit),
                                    ),
                                    style = MaterialTheme.typography.titleSmall.copy(
                                        fontWeight = FontWeight.Bold,
                                        fontFeatureSettings = "tnum",
                                    ),
                                    color = if (total.profit > 0) scheme.primary else scheme.onSurface,
                                )
                            } else {
                                Text(
                                    text = stringResource(R.string.living_craft_profit_unknown),
                                    style = MaterialTheme.typography.labelMedium,
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                        }
                        if (total != null) {
                            Text(
                                text = stringResource(
                                    R.string.living_craft_earnings_detail_fmt,
                                    total.sell,
                                    total.materials,
                                ),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                            )
                            if (total.starred) {
                                Text(
                                    text = stringResource(R.string.living_craft_earnings_starred_note),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = scheme.onSurfaceVariant,
                                )
                            }
                        }
                        if (state.craftEarnings.unpriced > 0) {
                            Text(
                                text = stringResource(
                                    R.string.living_craft_earnings_unpriced_fmt,
                                    state.craftEarnings.unpriced,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }

                        if (state.craftEstimate.materials.isNotEmpty()) {
                            HorizontalDivider()
                            Text(
                                text = stringResource(R.string.living_craft_materials_deficit_title),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                state.craftEstimate.materials.forEach { need ->
                                    val haveText = need.have?.toString() ?: "?"
                                    LivingSmallPill(
                                        text = stringResource(
                                            R.string.living_craft_material_chip_fmt,
                                            need.name,
                                            haveText,
                                            need.need,
                                        ),
                                        containerColor = if (need.short) {
                                            scheme.errorContainer
                                        } else {
                                            scheme.surfaceContainerHigh
                                        },
                                        contentColor = if (need.short) {
                                            scheme.onErrorContainer
                                        } else {
                                            scheme.onSurface
                                        },
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // 4. 当前制造队列标题与条目列表
        item {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = stringResource(
                        R.string.living_craft_queue_title_fmt,
                        state.craftQueueRows.size,
                        state.maxQueueKinds,
                    ),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Bold,
                )
                if (state.craftQueueRows.isNotEmpty()) {
                    TextButton(onClick = onClearQueue) {
                        Text(stringResource(R.string.living_clear))
                    }
                }
            }
        }

        if (state.craftQueueRows.isEmpty()) {
            item {
                Surface(
                    shape = RoundedCornerShape(14.dp),
                    color = scheme.surfaceContainerLow,
                    border = BorderStroke(1.dp, scheme.outlineVariant),
                ) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(24.dp),
                        contentAlignment = Alignment.Center,
                    ) {
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Build,
                                contentDescription = null,
                                tint = scheme.onSurfaceVariant,
                                modifier = Modifier.size(30.dp),
                            )
                            Text(
                                text = stringResource(R.string.living_craft_queue_empty_title),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = stringResource(R.string.living_craft_queue_empty_desc),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        } else {
            itemsIndexed(
                items = state.craftQueueRows,
                key = { _, row -> "q:${row.entry.id}" },
            ) { index, row ->
                CraftQueueRowCard(
                    index = index,
                    total = state.craftQueueRows.size,
                    row = row,
                    onSetCount = { next -> onSetItemCount(row.entry.id, next) },
                    onMove = { delta -> onMoveItem(row.entry.id, delta) },
                    onRemove = { onRemoveItem(row.entry.id) },
                )
            }
        }

        // 5. 家具制造收益排行榜（CraftProfitCalculator）
        item {
            Spacer(Modifier.size(4.dp))
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(Icons.AutoMirrored.Outlined.TrendingUp, null, tint = scheme.primary, modifier = Modifier.size(18.dp))
                Text(
                    text = stringResource(R.string.living_craft_ranking_title_fmt, state.profitRankingRows.size),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Bold,
                )
            }
        }

        item {
            OutlinedTextField(
                value = state.profitRankQuery,
                onValueChange = {
                    visibleRankCount = 20
                    onUpdateProfitQuery(it)
                },
                placeholder = {
                    Text(
                        text = stringResource(R.string.living_craft_ranking_search_hint),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                trailingIcon = if (state.profitRankQuery.isNotEmpty()) {
                    {
                        IconButton(onClick = { onUpdateProfitQuery("") }) {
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
        }

        val displayedRanks = state.profitRankingRows.take(visibleRankCount)
        itemsIndexed(
            items = displayedRanks,
            key = { _, row -> "rank:${row.item.id}" },
        ) { rankIdx, row ->
            CraftProfitRankRowCard(
                rank = rankIdx + 1,
                row = row,
                onEnqueue = { onEnqueueItem(row.item.id) },
            )
        }

        if (displayedRanks.size < state.profitRankingRows.size) {
            item {
                MaaOutlinedButton(
                    onClick = { visibleRankCount += 30 },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = stringResource(
                            R.string.living_craft_ranking_show_more_fmt,
                            displayedRanks.size,
                            state.profitRankingRows.size,
                        ),
                    )
                }
            }
        }
    }

    if (showPresetsDialog) {
        CraftPresetsDialog(
            presets = state.presets,
            canSaveCurrent = state.craftQueueRows.isNotEmpty(),
            onDismiss = { showPresetsDialog = false },
            onSave = onSavePreset,
            onLoad = { name, replace ->
                onLoadPreset(name, replace)
                showPresetsDialog = false
            },
            onDelete = onDeletePreset,
        )
    }
}

@Composable
private fun CraftQueueRowCard(
    index: Int,
    total: Int,
    row: LivingCraftQueueRowUi,
    onSetCount: (Int) -> Unit,
    onMove: (Int) -> Unit,
    onRemove: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Card(
        shape = RoundedCornerShape(12.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(10.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text(
                    text = "${index + 1}",
                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                )
                LivingFramedIcon(
                    itemName = row.name,
                    quality = row.quality,
                    isClothing = false,
                    sizeDp = 38,
                )
                Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                    Text(
                        text = row.name,
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    if (row.materialsSummary.isNotBlank()) {
                        Text(
                            text = row.materialsSummary,
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
                Column(horizontalAlignment = Alignment.End) {
                    if (row.unitProfit != null && row.subtotalProfit != null) {
                        Text(
                            text = stringResource(
                                R.string.living_craft_profit_sub_fmt,
                                formatSignedProfit(row.subtotalProfit),
                            ),
                            style = MaterialTheme.typography.labelMedium.copy(
                                fontWeight = FontWeight.Bold,
                                fontFeatureSettings = "tnum",
                            ),
                            color = if (row.subtotalProfit > 0) scheme.primary else scheme.onSurfaceVariant,
                        )
                        if (row.entry.count > 1) {
                            Text(
                                text = stringResource(
                                    R.string.living_craft_profit_each_fmt,
                                    formatSignedProfit(row.unitProfit),
                                ),
                                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                color = scheme.onSurfaceVariant,
                            )
                        }
                    } else {
                        Text(
                            text = stringResource(R.string.living_craft_profit_unknown),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
            }

            // 第二行：FIFO 可做态徽章 + 1..99 数量步进 + 上移/下移/删除
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    row.possibleCount?.let { possible ->
                        val enough = possible >= row.entry.count
                        LivingSmallPill(
                            text = when {
                                enough -> stringResource(R.string.living_craft_possible_enough)
                                possible > 0 -> stringResource(R.string.living_craft_possible_partial_fmt, possible)
                                else -> stringResource(R.string.living_craft_possible_none)
                            },
                            containerColor = if (enough) scheme.primaryContainer else scheme.errorContainer,
                            contentColor = if (enough) scheme.onPrimaryContainer else scheme.onErrorContainer,
                        )
                    }
                    row.inBackpackCount?.let { bagCount ->
                        LivingSmallPill(
                            text = stringResource(R.string.living_catalog_in_bag_fmt, bagCount),
                            containerColor = scheme.surfaceContainerHigh,
                            contentColor = scheme.onSurfaceVariant,
                        )
                    }
                }

                Row(verticalAlignment = Alignment.CenterVertically) {
                    IconButton(
                        onClick = { onSetCount((row.entry.count - 1).coerceAtLeast(LIVING_CRAFT_MIN_COUNT)) },
                        enabled = row.entry.count > LIVING_CRAFT_MIN_COUNT,
                        modifier = Modifier.size(30.dp),
                    ) {
                        Icon(Icons.Outlined.Remove, null, Modifier.size(16.dp))
                    }
                    Text(
                        text = row.entry.count.toString(),
                        style = MaterialTheme.typography.labelLarge.copy(
                            fontWeight = FontWeight.Bold,
                            fontFeatureSettings = "tnum",
                        ),
                        modifier = Modifier.padding(horizontal = 4.dp),
                    )
                    IconButton(
                        onClick = { onSetCount((row.entry.count + 1).coerceAtMost(LIVING_CRAFT_MAX_COUNT)) },
                        enabled = row.entry.count < LIVING_CRAFT_MAX_COUNT,
                        modifier = Modifier.size(30.dp),
                    ) {
                        Icon(Icons.Outlined.Add, null, Modifier.size(16.dp))
                    }
                    IconButton(
                        onClick = { onMove(-1) },
                        enabled = index > 0,
                        modifier = Modifier.size(30.dp),
                    ) {
                        Icon(Icons.Outlined.ArrowUpward, stringResource(R.string.living_craft_move_up), Modifier.size(16.dp))
                    }
                    IconButton(
                        onClick = { onMove(+1) },
                        enabled = index < total - 1,
                        modifier = Modifier.size(30.dp),
                    ) {
                        Icon(Icons.Outlined.ArrowDownward, stringResource(R.string.living_craft_move_down), Modifier.size(16.dp))
                    }
                    IconButton(
                        onClick = onRemove,
                        modifier = Modifier.size(30.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.DeleteOutline,
                            contentDescription = stringResource(R.string.living_remove),
                            tint = scheme.error,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun CraftProfitRankRowCard(
    rank: Int,
    row: LivingProfitRankRowUi,
    onEnqueue: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Card(
        shape = RoundedCornerShape(12.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                text = "#$rank",
                style = MaterialTheme.typography.labelMedium.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                color = if (rank <= 3) scheme.primary else scheme.onSurfaceVariant,
            )
            LivingFramedIcon(
                itemName = row.item.name,
                quality = row.item.quality,
                isClothing = false,
                sizeDp = 34,
            )
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = row.item.name,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = stringResource(
                        R.string.living_craft_earnings_detail_fmt,
                        row.profit.sell,
                        row.profit.materials,
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Text(
                text = formatSignedProfit(row.profit.profit),
                style = MaterialTheme.typography.titleSmall.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                color = if (row.profit.profit > 0) scheme.primary else scheme.onSurfaceVariant,
            )
            FilledTonalButton(
                onClick = onEnqueue,
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
            ) {
                Text(
                    text = if (row.inQueueCount > 0) {
                        stringResource(R.string.living_count_fmt, row.inQueueCount)
                    } else {
                        stringResource(R.string.living_add)
                    },
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }
    }
}

@Composable
private fun CraftPresetsDialog(
    presets: Map<String, List<CraftEntry>>,
    canSaveCurrent: Boolean,
    onDismiss: () -> Unit,
    onSave: (String) -> Unit,
    onLoad: (name: String, replace: Boolean) -> Unit,
    onDelete: (String) -> Unit,
) {
    var presetName by remember { mutableStateOf("") }
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.living_craft_presets_dialog_title)) },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(max = 380.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                if (canSaveCurrent) {
                    OutlinedTextField(
                        value = presetName,
                        onValueChange = { presetName = it.take(32) },
                        label = { Text(stringResource(R.string.living_craft_preset_name_hint)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                    FilledTonalButton(
                        onClick = {
                            onSave(presetName)
                            presetName = ""
                        },
                        enabled = presetName.isNotBlank(),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(stringResource(R.string.living_craft_preset_save))
                    }
                    HorizontalDivider()
                }

                if (presets.isEmpty()) {
                    Text(
                        text = stringResource(R.string.living_craft_preset_empty),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                } else {
                    presets.forEach { (name, entries) ->
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = name,
                                    style = MaterialTheme.typography.bodyMedium,
                                    fontWeight = FontWeight.SemiBold,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                Text(
                                    text = stringResource(R.string.living_craft_preset_count_fmt, entries.size),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                            TextButton(onClick = { onLoad(name, false) }) {
                                Text(stringResource(R.string.living_craft_preset_load))
                            }
                            IconButton(onClick = { onDelete(name) }, modifier = Modifier.size(30.dp)) {
                                Icon(
                                    imageVector = Icons.Outlined.DeleteOutline,
                                    contentDescription = stringResource(R.string.living_delete),
                                    tint = MaterialTheme.colorScheme.error,
                                    modifier = Modifier.size(16.dp),
                                )
                            }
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
