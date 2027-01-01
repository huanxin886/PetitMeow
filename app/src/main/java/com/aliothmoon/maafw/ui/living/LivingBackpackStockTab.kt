package com.aliothmoon.maafw.ui.living

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DocumentScanner
import androidx.compose.material.icons.outlined.Edit
import androidx.compose.material.icons.outlined.Inventory2
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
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
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.BagSectionState
import com.aliothmoon.maafw.crafting.MaterialCategory
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon

private data class StockEditTarget(
    val id: String,
    val name: String,
    val initialCount: Int,
    val bagSection: BagSectionId?,
)

private val CRAFT_MATERIAL_FILTER_CATEGORIES: List<MaterialCategory> = listOf(
    MaterialCategory.MATERIAL,
    MaterialCategory.FORAGE,
    MaterialCategory.CROP,
    MaterialCategory.FLOWER,
    MaterialCategory.TERRESTRIAL,
    MaterialCategory.AQUATIC,
)

/**
 * Tab 3：6 页签背包库存（`BackpackInventoryStore`）与 104 种手工材料库存（`CraftMaterialCatalog`）。
 * 支持触发实时背包扫描 `onLaunchBackpackScan`、拼音搜索、缺失材料高亮及手动微调数量。
 */
@Composable
internal fun LivingBackpackStockTab(
    state: LivingWorkbenchUiState,
    onLaunchBackpackScan: () -> Unit,
    onSelectSubMode: (LivingStockSubMode) -> Unit,
    onUpdateQuery: (String) -> Unit,
    onSelectCategory: (MaterialCategory?) -> Unit,
    onToggleMissingOnly: () -> Unit,
    onToggleStockedOnly: () -> Unit,
    onSelectBagSection: (BagSectionId) -> Unit,
    onEditMaterialCount: (materialId: String, nextCount: Int) -> Unit,
    onEditBagItemCount: (section: BagSectionId, itemId: String, nextCount: Int) -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    var editTarget by remember { mutableStateOf<StockEditTarget?>(null) }

    Column(modifier = modifier.fillMaxSize()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            // 启动背包扫描横幅
            Surface(
                shape = RoundedCornerShape(14.dp),
                color = scheme.secondaryContainer.copy(alpha = 0.5f),
                border = BorderStroke(1.dp, scheme.outlineVariant),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 12.dp, vertical = 10.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.DocumentScanner,
                        contentDescription = null,
                        tint = scheme.primary,
                        modifier = Modifier.size(22.dp),
                    )
                    Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Text(
                            text = stringResource(R.string.living_stock_scan_title),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(R.string.living_stock_scan_desc),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    FilledTonalButton(
                        onClick = onLaunchBackpackScan,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.living_stock_scan_action),
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                        )
                    }
                }
            }

            // 双视图切换：104 种手工材料库存 vs 6 页签背包库存
            SingleChoiceSegmentedButtonRow(modifier = Modifier.fillMaxWidth()) {
                SegmentedButton(
                    selected = state.stockSubMode == LivingStockSubMode.CRAFT_MATERIALS,
                    onClick = { onSelectSubMode(LivingStockSubMode.CRAFT_MATERIALS) },
                    shape = SegmentedButtonDefaults.itemShape(index = 0, count = 2),
                ) {
                    Text(
                        text = stringResource(R.string.living_stock_mode_materials_fmt, state.totalCraftMaterials),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                SegmentedButton(
                    selected = state.stockSubMode == LivingStockSubMode.BACKPACK_TABS,
                    onClick = { onSelectSubMode(LivingStockSubMode.BACKPACK_TABS) },
                    shape = SegmentedButtonDefaults.itemShape(index = 1, count = 2),
                ) {
                    Text(
                        text = stringResource(R.string.living_stock_mode_bag_tabs),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }

            // 拼音搜索框
            OutlinedTextField(
                value = state.stockQuery,
                onValueChange = onUpdateQuery,
                placeholder = {
                    Text(
                        text = stringResource(R.string.living_stock_search_hint),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                trailingIcon = if (state.stockQuery.isNotEmpty()) {
                    {
                        IconButton(onClick = { onUpdateQuery("") }) {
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

            if (state.stockSubMode == LivingStockSubMode.CRAFT_MATERIALS) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(
                            R.string.living_stock_held_summary_fmt,
                            state.heldCraftMaterials,
                            state.totalCraftMaterials,
                            state.shortCraftMaterials,
                        ),
                        style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                        color = if (state.shortCraftMaterials > 0) scheme.error else scheme.onSurfaceVariant,
                    )
                }

                // 分类 + 仅看缺料 / 仅看有库存
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    FilterChip(
                        selected = state.stockMissingOnly,
                        onClick = onToggleMissingOnly,
                        leadingIcon = {
                            Icon(Icons.Outlined.WarningAmber, null, Modifier.size(15.dp))
                        },
                        label = { Text(stringResource(R.string.living_stock_missing_only)) },
                    )
                    FilterChip(
                        selected = state.stockStockedOnly,
                        onClick = onToggleStockedOnly,
                        label = { Text(stringResource(R.string.living_stock_stocked_only)) },
                    )
                    FilterChip(
                        selected = state.stockCategory == null,
                        onClick = { onSelectCategory(null) },
                        label = { Text(stringResource(R.string.living_filter_all)) },
                    )
                    CRAFT_MATERIAL_FILTER_CATEGORIES.forEach { cat ->
                        FilterChip(
                            selected = state.stockCategory == cat,
                            onClick = { onSelectCategory(cat) },
                            label = { Text(stringResource(livingMaterialCategoryLabelRes(cat))) },
                        )
                    }
                }
            } else {
                // 6 页签背包切换栏
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    BagSectionId.entries.forEach { sec ->
                        val secState = state.bagSectionStates[sec]
                        val countSuffix = secState?.items?.size?.let { " ($it)" }.orEmpty()
                        FilterChip(
                            selected = state.selectedBagSection == sec,
                            onClick = { onSelectBagSection(sec) },
                            label = {
                                Text(
                                    text = stringResource(livingBagSectionLabelRes(sec)) + countSuffix,
                                    maxLines = 1,
                                )
                            },
                        )
                    }
                }
                BagSectionStatusHeader(
                    sectionState = state.bagSectionStates[state.selectedBagSection],
                )
            }
        }

        // 主体列表
        if (state.stockSubMode == LivingStockSubMode.CRAFT_MATERIALS) {
            LazyColumn(
                modifier = Modifier.fillMaxSize(),
                contentPadding = PaddingValues(start = 12.dp, end = 12.dp, top = 4.dp, bottom = 24.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                items(items = state.materialStockRows, key = { it.material.id }) { row ->
                    CraftMaterialStockRowCard(
                        row = row,
                        onStepDelta = { delta ->
                            val base = row.held.certainCount ?: row.held.known
                            onEditMaterialCount(row.material.id, (base + delta).coerceAtLeast(0))
                        },
                        onRequestDirectEdit = {
                            editTarget = StockEditTarget(
                                id = row.material.id,
                                name = row.material.name,
                                initialCount = row.held.certainCount ?: row.held.known,
                                bagSection = null,
                            )
                        },
                    )
                }
            }
        } else {
            if (state.bagSectionRows.isEmpty()) {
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
                            tint = scheme.onSurfaceVariant,
                            modifier = Modifier.size(36.dp),
                        )
                        Text(
                            text = stringResource(R.string.living_stock_bag_empty_title),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(R.string.living_stock_bag_empty_desc),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
            } else {
                LazyColumn(
                    modifier = Modifier.fillMaxSize(),
                    contentPadding = PaddingValues(start = 12.dp, end = 12.dp, top = 4.dp, bottom = 24.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    items(items = state.bagSectionRows, key = { "${state.selectedBagSection.key}:${it.itemId}" }) { row ->
                        BackpackItemRowCard(
                            row = row,
                            onStepDelta = { delta ->
                                val base = row.count ?: 0
                                onEditBagItemCount(state.selectedBagSection, row.itemId, (base + delta).coerceAtLeast(0))
                            },
                            onRequestDirectEdit = {
                                editTarget = StockEditTarget(
                                    id = row.itemId,
                                    name = row.displayName,
                                    initialCount = row.count ?: 0,
                                    bagSection = state.selectedBagSection,
                                )
                            },
                        )
                    }
                }
            }
        }
    }

    editTarget?.let { target ->
        DirectStockCountEditDialog(
            target = target,
            onDismiss = { editTarget = null },
            onConfirm = { newCount ->
                if (target.bagSection != null) {
                    onEditBagItemCount(target.bagSection, target.id, newCount)
                } else {
                    onEditMaterialCount(target.id, newCount)
                }
                editTarget = null
            },
        )
    }
}

@Composable
private fun BagSectionStatusHeader(sectionState: BagSectionState?) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        when {
            sectionState == null -> LivingSmallPill(
                text = stringResource(R.string.living_stock_status_not_scanned),
                containerColor = scheme.surfaceContainerHigh,
                contentColor = scheme.onSurfaceVariant,
            )

            sectionState.isManual -> LivingSmallPill(
                text = stringResource(R.string.living_stock_status_manual),
                containerColor = scheme.secondaryContainer,
                contentColor = scheme.onSecondaryContainer,
            )

            sectionState.isCleanScan -> LivingSmallPill(
                text = stringResource(R.string.living_stock_status_clean_scan),
                containerColor = scheme.primaryContainer,
                contentColor = scheme.onPrimaryContainer,
            )

            else -> LivingSmallPill(
                text = stringResource(R.string.living_stock_status_partial_fmt, sectionState.unknown),
                containerColor = scheme.errorContainer,
                contentColor = scheme.onErrorContainer,
            )
        }
        if (sectionState != null) {
            Text(
                text = stringResource(
                    R.string.living_stock_bag_item_count_fmt,
                    sectionState.items.size,
                    sectionState.carried.size,
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun CraftMaterialStockRowCard(
    row: LivingMaterialStockRowUi,
    onStepDelta: (Int) -> Unit,
    onRequestDirectEdit: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val borderColor = if (row.isShort) scheme.error else scheme.outlineVariant
    val containerColor = if (row.isShort) {
        scheme.errorContainer.copy(alpha = 0.25f)
    } else {
        scheme.surfaceContainerLow
    }

    Card(
        shape = RoundedCornerShape(12.dp),
        colors = CardDefaults.cardColors(containerColor = containerColor),
        border = BorderStroke(if (row.isShort) 1.5.dp else 1.dp, borderColor),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            HandbookItemIcon(itemName = row.material.name, size = 34.dp, contentDescription = row.material.name) {
                Icon(Icons.Outlined.Inventory2, null, tint = scheme.onSurfaceVariant, modifier = Modifier.size(20.dp))
            }

            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(3.dp)) {
                Text(
                    text = row.material.name,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    LivingSmallPill(
                        text = stringResource(livingMaterialCategoryLabelRes(row.material.category)),
                        containerColor = scheme.surfaceContainerHigh,
                        contentColor = scheme.onSurfaceVariant,
                    )
                    LivingSmallPill(
                        text = stringResource(livingMaterialShelfLabelRes(row.shelf)),
                        containerColor = scheme.surfaceContainerHigh,
                        contentColor = scheme.onSurfaceVariant,
                    )
                }
                if (row.queueNeed > 0) {
                    val shortAmt = row.shortBy ?: 0
                    Text(
                        text = if (row.isShort) {
                            stringResource(R.string.living_stock_need_short_fmt, row.queueNeed, shortAmt)
                        } else {
                            stringResource(R.string.living_stock_need_ok_fmt, row.queueNeed)
                        },
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontWeight = if (row.isShort) FontWeight.Bold else FontWeight.Normal,
                            fontFeatureSettings = "tnum",
                        ),
                        color = if (row.isShort) scheme.error else scheme.primary,
                    )
                }
            }

            // 库存读数 + 微调按钮
            val countDisplay = when {
                row.held.certainCount != null -> row.held.certainCount.toString()
                row.held.known > 0 -> stringResource(R.string.living_stock_status_at_least_fmt, row.held.known)
                else -> stringResource(R.string.living_stock_status_unknown)
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                IconButton(onClick = { onStepDelta(-1) }, modifier = Modifier.size(30.dp)) {
                    Icon(Icons.Outlined.Remove, null, Modifier.size(16.dp))
                }
                TextButton(
                    onClick = onRequestDirectEdit,
                    contentPadding = PaddingValues(horizontal = 6.dp, vertical = 2.dp),
                ) {
                    Text(
                        text = countDisplay,
                        style = MaterialTheme.typography.labelLarge.copy(
                            fontWeight = FontWeight.Bold,
                            fontFeatureSettings = "tnum",
                        ),
                        color = if (row.isShort) scheme.error else scheme.onSurface,
                    )
                }
                IconButton(onClick = { onStepDelta(+1) }, modifier = Modifier.size(30.dp)) {
                    Icon(Icons.Outlined.Add, null, Modifier.size(16.dp))
                }
            }
        }
    }
}

@Composable
private fun BackpackItemRowCard(
    row: LivingBagItemRowUi,
    onStepDelta: (Int) -> Unit,
    onRequestDirectEdit: () -> Unit,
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
            HandbookItemIcon(itemName = row.displayName, size = 34.dp, contentDescription = row.displayName) {
                Icon(Icons.Outlined.Inventory2, null, tint = scheme.onSurfaceVariant, modifier = Modifier.size(20.dp))
            }
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = row.displayName,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    if (row.carried) {
                        LivingSmallPill(
                            text = stringResource(R.string.living_stock_status_carried),
                            containerColor = scheme.tertiaryContainer,
                            contentColor = scheme.onTertiaryContainer,
                        )
                    }
                    if (row.edited) {
                        LivingSmallPill(
                            text = stringResource(R.string.living_stock_status_manual),
                            containerColor = scheme.secondaryContainer,
                            contentColor = scheme.onSecondaryContainer,
                        )
                    }
                }
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                IconButton(onClick = { onStepDelta(-1) }, modifier = Modifier.size(30.dp)) {
                    Icon(Icons.Outlined.Remove, null, Modifier.size(16.dp))
                }
                Text(
                    text = row.count?.toString() ?: stringResource(R.string.living_stock_status_unknown),
                    style = MaterialTheme.typography.labelLarge.copy(fontFeatureSettings = "tnum"),
                    modifier = Modifier.padding(horizontal = 4.dp),
                )
                IconButton(onClick = { onStepDelta(+1) }, modifier = Modifier.size(30.dp)) {
                    Icon(Icons.Outlined.Add, null, Modifier.size(16.dp))
                }
                IconButton(onClick = onRequestDirectEdit, modifier = Modifier.size(30.dp)) {
                    Icon(Icons.Outlined.Edit, null, Modifier.size(15.dp))
                }
            }
        }
    }
}

@Composable
private fun DirectStockCountEditDialog(
    target: StockEditTarget,
    onDismiss: () -> Unit,
    onConfirm: (Int) -> Unit,
) {
    var rawText by remember(target) { mutableStateOf(target.initialCount.toString()) }
    val parsed = rawText.trim().toIntOrNull()

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.living_stock_edit_dialog_title_fmt, target.name)) },
        text = {
            OutlinedTextField(
                value = rawText,
                onValueChange = { input -> rawText = input.filter(Char::isDigit).take(6) },
                label = { Text(stringResource(R.string.living_stock_edit_input_label)) },
                singleLine = true,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                modifier = Modifier.fillMaxWidth(),
            )
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.living_cancel))
            }
        },
        confirmButton = {
            FilledTonalButton(
                onClick = { onConfirm((parsed ?: 0).coerceAtLeast(0)) },
                enabled = parsed != null,
            ) {
                Text(stringResource(R.string.living_confirm))
            }
        },
    )
}
