package com.aliothmoon.maafw.ui.crop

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
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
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
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.crop.CropCatalog
import com.aliothmoon.maafw.crop.CropDef
import com.aliothmoon.maafw.crop.PlantingLevelDef
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSelectableCard
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon

/**
 * Tab 1：17 种农作物图鉴目录（支持 `PinyinSearch.matches`、已种/未种筛选与网格/列表双布局）。
 */
@Composable
internal fun CropHandbookTab(
    state: CropWorkbenchUiState,
    languageTag: String,
    onQueryChange: (String) -> Unit,
    onSelectFilter: (CropProgressFilter) -> Unit,
    onSelectLayout: (CropCatalogLayout) -> Unit,
    onResetFilters: () -> Unit,
    onTogglePlanted: (CropDef) -> Unit,
    onOpenDetail: (Int) -> Unit,
) {
    val pagePad = MaaTheme.style.layout.pageHorizontalPadding
    val gridColumns = if (LocalConfiguration.current.screenWidthDp >= 700) 3 else 2
    val totalCrops = CropCatalog.ALL_CROPS.size
    val missingCount = (totalCrops - state.plantedCount).coerceAtLeast(0)

    Column(
        modifier = Modifier.fillMaxSize(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = pagePad, vertical = MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            OutlinedTextField(
                value = state.query,
                onValueChange = onQueryChange,
                placeholder = {
                    Text(
                        text = stringResource(R.string.crop_hb_search_placeholder),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null, modifier = Modifier.size(18.dp)) },
                trailingIcon = if (state.query.isNotEmpty()) {
                    {
                        IconButton(onClick = { onQueryChange("") }) {
                            Icon(
                                imageVector = Icons.Outlined.Close,
                                contentDescription = stringResource(R.string.crop_hb_clear_search),
                                modifier = Modifier.size(18.dp),
                            )
                        }
                    }
                } else {
                    null
                },
                singleLine = true,
                shape = RoundedCornerShape(12.dp),
                modifier = Modifier.fillMaxWidth(),
            )

            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.crop_hb_filter_all_fmt, totalCrops),
                    selected = state.progressFilter == CropProgressFilter.ALL,
                    onClick = { onSelectFilter(CropProgressFilter.ALL) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.crop_hb_filter_missing_fmt, missingCount),
                    selected = state.progressFilter == CropProgressFilter.MISSING,
                    onClick = { onSelectFilter(CropProgressFilter.MISSING) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.crop_hb_filter_owned_fmt, state.plantedCount),
                    selected = state.progressFilter == CropProgressFilter.OWNED,
                    onClick = { onSelectFilter(CropProgressFilter.OWNED) },
                )
                Spacer(Modifier.size(4.dp))
                MaaChoiceChip(
                    label = stringResource(R.string.crop_hb_layout_grid),
                    selected = state.layout == CropCatalogLayout.GRID,
                    onClick = { onSelectLayout(CropCatalogLayout.GRID) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.crop_hb_layout_list),
                    selected = state.layout == CropCatalogLayout.LIST,
                    onClick = { onSelectLayout(CropCatalogLayout.LIST) },
                )
            }

            Text(
                text = stringResource(R.string.crop_hb_tap_icon_hint),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }

        if (state.visibleRows.isEmpty()) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(pagePad),
                contentAlignment = Alignment.Center,
            ) {
                MaaEmptyState(
                    icon = Icons.Outlined.Eco,
                    title = stringResource(R.string.crop_hb_empty_title),
                    hint = stringResource(R.string.crop_hb_empty_hint),
                    action = {
                        MaaOutlinedButton(onClick = onResetFilters) {
                            Text(text = stringResource(R.string.crop_hb_reset_filters))
                        }
                    },
                )
            }
        } else if (state.layout == CropCatalogLayout.GRID) {
            LazyVerticalGrid(
                columns = GridCells.Fixed(gridColumns),
                modifier = Modifier.fillMaxSize(),
                contentPadding = PaddingValues(
                    start = pagePad,
                    end = pagePad,
                    top = MaaDesignTokens.Spacing.xs,
                    bottom = 24.dp,
                ),
                horizontalArrangement = Arrangement.spacedBy(10.dp),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                items(items = state.visibleRows, key = { it.crop.seedId }) { row ->
                    CropGridItemCard(
                        row = row,
                        languageTag = languageTag,
                        onTogglePlanted = { onTogglePlanted(row.crop) },
                        onClick = { onOpenDetail(row.crop.seedId) },
                    )
                }
            }
        } else {
            LazyColumn(
                modifier = Modifier.fillMaxSize(),
                contentPadding = PaddingValues(
                    start = pagePad,
                    end = pagePad,
                    top = MaaDesignTokens.Spacing.xs,
                    bottom = 24.dp,
                ),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                items(items = state.visibleRows, key = { it.crop.seedId }) { row ->
                    CropListItemRow(
                        row = row,
                        languageTag = languageTag,
                        onTogglePlanted = { onTogglePlanted(row.crop) },
                        onClick = { onOpenDetail(row.crop.seedId) },
                    )
                }
            }
        }
    }
}

@Composable
private fun CropPlantedIconBadge(
    crop: CropDef,
    planted: Boolean,
    sizeDp: Int,
    onTogglePlanted: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    Box(
        modifier = Modifier
            .size(sizeDp.dp)
            .clip(RoundedCornerShape(12.dp))
            .background(
                if (planted) palette.success.container.copy(alpha = 0.45f)
                else scheme.surfaceVariant.copy(alpha = 0.55f),
            )
            .border(
                width = 1.dp,
                color = if (planted) palette.success.content.copy(alpha = 0.55f) else scheme.outlineVariant,
                shape = RoundedCornerShape(12.dp),
            )
            .clickable(onClick = onTogglePlanted),
        contentAlignment = Alignment.Center,
    ) {
        HandbookItemIcon(
            itemName = crop.name,
            size = (sizeDp - 10).dp,
            locked = !planted,
            fallback = {
                Icon(
                    imageVector = Icons.Outlined.Eco,
                    contentDescription = null,
                    tint = if (planted) palette.success.content else scheme.onSurfaceVariant,
                    modifier = Modifier.size(24.dp),
                )
            },
        )
        if (planted) {
            Box(
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(3.dp)
                    .size(16.dp)
                    .clip(CircleShape)
                    .background(palette.success.content),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    tint = scheme.surface,
                    modifier = Modifier.size(11.dp),
                )
            }
        }
    }
}

@Composable
private fun CropGridItemCard(
    row: CropCatalogRowUi,
    languageTag: String,
    onTogglePlanted: () -> Unit,
    onClick: () -> Unit,
) {
    val crop = row.crop
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette

    MaaSelectableCard(
        selected = false,
        onClick = onClick,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                verticalAlignment = Alignment.Top,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                CropPlantedIconBadge(
                    crop = crop,
                    planted = row.planted,
                    sizeDp = 52,
                    onTogglePlanted = onTogglePlanted,
                )
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Text(
                        text = crop.localizedName(languageTag),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.Bold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                        MaaToneBadge(
                            text = stringResource(
                                if (crop.singleDay) R.string.crop_hb_tag_single_day
                                else R.string.crop_hb_tag_multi_day,
                            ),
                            tone = if (crop.singleDay) palette.info else palette.neutral,
                        )
                        MaaToneBadge(
                            text = "${row.ownedFormsCount}/${row.totalFormsCount}",
                            tone = if (row.ownedFormsCount == row.totalFormsCount) palette.success else palette.neutral,
                        )
                    }
                }
            }

            Text(
                text = if (crop.singleDay) {
                    stringResource(R.string.crop_hb_cycle_single_day)
                } else {
                    stringResource(R.string.crop_hb_cycle_multi_day_fmt, crop.rounds)
                },
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.crop_hb_price_base_fmt, crop.basePrice),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurface,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = stringResource(R.string.crop_hb_price_king_fmt, crop.kingPrice),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.primary,
                    fontWeight = FontWeight.SemiBold,
                )
            }
        }
    }
}

@Composable
private fun CropListItemRow(
    row: CropCatalogRowUi,
    languageTag: String,
    onTogglePlanted: () -> Unit,
    onClick: () -> Unit,
) {
    val crop = row.crop
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette

    MaaSelectableCard(
        selected = false,
        onClick = onClick,
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            CropPlantedIconBadge(
                crop = crop,
                planted = row.planted,
                sizeDp = 48,
                onTogglePlanted = onTogglePlanted,
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(3.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = crop.localizedName(languageTag),
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.Bold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    MaaToneBadge(
                        text = stringResource(
                            if (crop.singleDay) R.string.crop_hb_tag_single_day
                            else R.string.crop_hb_tag_multi_day,
                        ),
                        tone = if (crop.singleDay) palette.info else palette.neutral,
                    )
                    MaaToneBadge(
                        text = "${row.ownedFormsCount}/${row.totalFormsCount}",
                        tone = if (row.ownedFormsCount == row.totalFormsCount) palette.success else palette.neutral,
                    )
                }
                Text(
                    text = if (crop.singleDay) {
                        stringResource(R.string.crop_hb_cycle_single_day)
                    } else {
                        stringResource(R.string.crop_hb_cycle_multi_day_fmt, crop.rounds)
                    },
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            Column(
                horizontalAlignment = Alignment.End,
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = stringResource(R.string.crop_hb_price_base_fmt, crop.basePrice),
                    style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = stringResource(R.string.crop_hb_price_king_fmt, crop.kingPrice),
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.primary,
                )
            }
        }
    }
}

/**
 * Tab 3：果实收集进度（153 形态明细 + 全选/清空/撤销）与 Lv.1–12 种植成长路线表。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun CropProgressTab(
    state: CropWorkbenchUiState,
    languageTag: String,
    onSelectSubTab: (CropProgressSubTab) -> Unit,
    onToggleFruit: (Int) -> Unit,
    onSetCropAllOwned: (seedId: Int, owned: Boolean) -> Unit,
    onClearAll: () -> Unit,
    onUndo: () -> Unit,
    onSetLevel: (Int) -> Unit,
) {
    val pagePad = MaaTheme.style.layout.pageHorizontalPadding
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    var confirmClear by remember { mutableStateOf(false) }

    val ownedTotal = state.progress.ownedCount
    val totalFruits = CropCatalog.TOTAL_FRUIT_COUNT
    val ownedPct = ((ownedTotal * 100) / totalFruits.coerceAtLeast(1)).coerceIn(0, 100)
    val ownedRadiant = state.progress.ownedRadiantCount()
    val currentLevelDef = CropCatalog.plantingLevel(state.progress.plantingLevel)

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = pagePad,
            end = pagePad,
            top = MaaDesignTokens.Spacing.sm,
            bottom = 28.dp,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "progress_overview") {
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
                                R.string.crop_hb_codex_progress_fmt,
                                ownedTotal,
                                totalFruits,
                                ownedPct,
                            ),
                            style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                        )
                        Text(
                            text = stringResource(
                                R.string.crop_hb_codex_radiant_fmt,
                                ownedRadiant,
                                CropCatalog.TOTAL_RADIANT_COUNT,
                                state.progress.plantingLevel,
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                        if (state.undoOwnedFruitIds != null) {
                            TextButton(onClick = onUndo) {
                                Text(text = stringResource(R.string.crop_hb_undo))
                            }
                        }
                        if (ownedTotal > 0) {
                            TextButton(onClick = { confirmClear = true }) {
                                Icon(
                                    imageVector = Icons.Outlined.DeleteOutline,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                                Spacer(Modifier.size(4.dp))
                                Text(text = stringResource(R.string.crop_hb_clear_all))
                            }
                        }
                    }
                }

                LinearProgressIndicator(
                    progress = { (ownedTotal.toFloat() / totalFruits.coerceAtLeast(1).toFloat()).coerceIn(0f, 1f) },
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(7.dp)
                        .clip(RoundedCornerShape(4.dp)),
                )

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.crop_hb_sub_forms),
                        selected = state.progressSubTab == CropProgressSubTab.FORMS,
                        onClick = { onSelectSubTab(CropProgressSubTab.FORMS) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.crop_hb_sub_levels),
                        selected = state.progressSubTab == CropProgressSubTab.LEVELS,
                        onClick = { onSelectSubTab(CropProgressSubTab.LEVELS) },
                    )
                }
            }
        }

        if (state.progressSubTab == CropProgressSubTab.FORMS) {
            items(items = CropCatalog.ALL_CROPS, key = { "forms_${it.seedId}" }) { crop ->
                val cropOwned = crop.fruits.count { it.id in state.progress.ownedFruitIds }
                val allOwned = cropOwned == crop.fruits.size
                MaaCard(
                    title = crop.localizedName(languageTag),
                    leading = {
                        HandbookItemIcon(
                            itemName = crop.name,
                            size = 24.dp,
                            fallback = {
                                Icon(
                                    imageVector = Icons.Outlined.Eco,
                                    contentDescription = null,
                                    tint = scheme.primary,
                                    modifier = Modifier.size(20.dp),
                                )
                            },
                        )
                    },
                    trailing = {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            MaaToneBadge(
                                text = "$cropOwned/${crop.fruits.size}",
                                tone = if (allOwned) palette.success else palette.neutral,
                            )
                            TextButton(
                                onClick = { onSetCropAllOwned(crop.seedId, !allOwned) },
                            ) {
                                Text(
                                    text = stringResource(
                                        if (allOwned) R.string.crop_hb_unselect_crop
                                        else R.string.crop_hb_select_all_crop,
                                    ),
                                )
                            }
                        }
                    },
                ) {
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        crop.fruits.forEach { fruit ->
                            val checked = fruit.id in state.progress.ownedFruitIds
                            Surface(
                                shape = RoundedCornerShape(10.dp),
                                color = when {
                                    checked -> palette.success.container.copy(alpha = 0.72f)
                                    fruit.isRadiant -> scheme.primaryContainer.copy(alpha = 0.35f)
                                    else -> scheme.surfaceVariant.copy(alpha = 0.45f)
                                },
                                border = BorderStroke(
                                    width = 1.dp,
                                    color = when {
                                        checked -> palette.success.content.copy(alpha = 0.6f)
                                        fruit.isRadiant -> scheme.primary.copy(alpha = 0.4f)
                                        else -> scheme.outlineVariant
                                    },
                                ),
                                modifier = Modifier
                                    .clip(RoundedCornerShape(10.dp))
                                    .clickable { onToggleFruit(fruit.id) },
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                                ) {
                                    if (checked) {
                                        Icon(
                                            imageVector = Icons.Outlined.Check,
                                            contentDescription = null,
                                            tint = palette.success.content,
                                            modifier = Modifier.size(13.dp),
                                        )
                                    }
                                    HandbookItemIcon(
                                        itemName = fruit.name,
                                        size = 20.dp,
                                        fallback = {
                                            Box(
                                                modifier = Modifier
                                                    .size(8.dp)
                                                    .clip(CircleShape)
                                                    .background(
                                                        if (fruit.isRadiant) scheme.primary else scheme.outline,
                                                    ),
                                            )
                                        },
                                    )
                                    Text(
                                        text = fruit.localizedName(languageTag),
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = if (checked) FontWeight.SemiBold else FontWeight.Normal,
                                    )
                                }
                            }
                        }
                    }
                }
            }
        } else {
            item(key = "levels_hint") {
                Text(
                    text = stringResource(
                        R.string.crop_hb_levels_hint_fmt,
                        currentLevelDef.level,
                        currentLevelDef.maxFertilizerBags,
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = scheme.onSurfaceVariant,
                )
            }
            items(items = CropCatalog.PLANTING_LEVELS, key = { "lv_${it.level}" }) { levelDef ->
                PlantingLevelRoadmapCard(
                    levelDef = levelDef,
                    languageTag = languageTag,
                    currentLevel = state.progress.plantingLevel,
                    onSelect = { onSetLevel(levelDef.level) },
                )
            }
        }
    }

    if (confirmClear) {
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { confirmClear = false },
                title = { Text(text = stringResource(R.string.crop_hb_clear_confirm_title)) },
                text = {
                    Text(
                        text = stringResource(R.string.crop_hb_clear_confirm_body_fmt, ownedTotal),
                    )
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            confirmClear = false
                            onClearAll()
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.crop_hb_clear_all),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { confirmClear = false }) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

@Composable
private fun PlantingLevelRoadmapCard(
    levelDef: PlantingLevelDef,
    languageTag: String,
    currentLevel: Int,
    onSelect: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val isCurrent = currentLevel == levelDef.level
    val isReached = currentLevel >= levelDef.level
    val reqs = remember(levelDef.level, languageTag) { levelDef.localizedRequirements(languageTag) }
    val unlocks = remember(levelDef.level, languageTag) { levelDef.localizedUnlocks(languageTag) }

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(MaaTheme.style.radii.card))
            .clickable(onClick = onSelect),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = when {
            isCurrent -> scheme.primaryContainer.copy(alpha = 0.72f)
            isReached -> palette.success.container.copy(alpha = 0.35f)
            else -> scheme.surface
        },
        border = BorderStroke(
            width = if (isCurrent) 1.5.dp else 1.dp,
            color = when {
                isCurrent -> scheme.primary
                isReached -> palette.success.content.copy(alpha = 0.45f)
                else -> scheme.outlineVariant
            },
        ),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = "Lv.${levelDef.level}",
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = if (isCurrent) scheme.onPrimaryContainer else scheme.onSurface,
                    )
                    if (isReached) {
                        Icon(
                            imageVector = Icons.Outlined.Check,
                            contentDescription = null,
                            tint = if (isCurrent) scheme.primary else palette.success.content,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
                MaaToneBadge(
                    text = stringResource(R.string.crop_hb_level_max_bags_fmt, levelDef.maxFertilizerBags),
                    tone = if (isCurrent) palette.info else palette.neutral,
                )
            }
            Text(
                text = "${stringResource(R.string.crop_hb_level_req_prefix)}: ${reqs.joinToString(" · ")}",
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.Medium,
                color = scheme.onSurface,
            )
            Text(
                text = "${stringResource(R.string.crop_hb_level_unlock_prefix)}: ${unlocks.joinToString(" · ")}",
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
        }
    }
}
