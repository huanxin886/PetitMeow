package com.aliothmoon.maafw.ui.living

import androidx.compose.foundation.BorderStroke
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
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.FavoriteBorder
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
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
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.living.CraftImportDraft
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.WishPreferredWay
import com.aliothmoon.maafw.living.WishRow
import com.aliothmoon.maafw.living.WishSection
import com.aliothmoon.maafw.living.WishSourceGroup
import com.aliothmoon.maafw.living.WishlistStore
import com.aliothmoon.maafw.stats.AccountScopedStats

/**
 * Tab 2：按账号隔离的家具与服饰愿望单。
 * 支持按来源与币种（碎钱/星钻等）分组合计、双渠道首选切换，以及一键批量导入手工制造队列（`CraftQueueStore`）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun LivingWishlistTab(
    state: LivingWorkbenchUiState,
    onSelectAccount: (String) -> Unit,
    onSetWishCount: (itemId: String, count: Int, way: WishPreferredWay?) -> Unit,
    onClearWishlist: () -> Unit,
    onOpenImportPreview: () -> Unit,
    onDismissImportPreview: () -> Unit,
    onUpdateImportDraft: ((CraftImportDraft) -> CraftImportDraft) -> Unit,
    onConfirmImport: (replace: Boolean) -> Unit,
    resolveFurnitureName: (String) -> String,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(start = 12.dp, end = 12.dp, top = 10.dp, bottom = 24.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        // 1. 账号切换栏
        item {
            Card(
                shape = RoundedCornerShape(14.dp),
                colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
                border = BorderStroke(1.dp, scheme.outlineVariant),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        text = stringResource(R.string.living_wish_account_label),
                        style = MaterialTheme.typography.labelLarge,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        val defaultKey = AccountScopedStats.DEFAULT_ACCOUNT_KEY
                        val hasExplicitDefault = state.accounts.any { it.accountKey == defaultKey }
                        if (!hasExplicitDefault) {
                            FilterChip(
                                selected = state.wishlistAccountId == defaultKey,
                                onClick = { onSelectAccount(defaultKey) },
                                label = { Text(stringResource(R.string.living_account_default)) },
                            )
                        }
                        state.accounts.forEach { acct ->
                            val label = acct.alias.ifBlank {
                                if (acct.accountKey == defaultKey) {
                                    stringResource(R.string.living_account_default)
                                } else {
                                    stringResource(R.string.living_account_slot_fmt, acct.slotNumber)
                                }
                            }
                            FilterChip(
                                selected = state.wishlistAccountId == acct.accountKey,
                                onClick = { onSelectAccount(acct.accountKey) },
                                label = { Text(label, maxLines = 1) },
                            )
                        }
                    }
                }
            }
        }

        // 2. 愿望单币种合计与一键导入制造队列操作卡
        if (state.wishTotalDistinct > 0) {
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
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Text(
                                text = stringResource(R.string.living_wish_summary_title_fmt, state.wishTotalDistinct),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.Bold,
                            )
                            TextButton(onClick = onClearWishlist) {
                                Text(stringResource(R.string.living_wish_clear_all))
                            }
                        }

                        Text(
                            text = stringResource(R.string.living_wish_currency_totals_label),
                            style = MaterialTheme.typography.labelMedium,
                            color = scheme.onSurfaceVariant,
                        )
                        if (state.wishCurrencyTotals.isEmpty()) {
                            Text(
                                text = stringResource(R.string.living_wish_no_currency_cost),
                                style = MaterialTheme.typography.bodySmall,
                                color = scheme.onSurfaceVariant,
                            )
                        } else {
                            FlowRow(
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                state.wishCurrencyTotals.forEach { price ->
                                    LivingSmallPill(
                                        text = stringResource(
                                            R.string.living_price_currency_fmt,
                                            price.amount,
                                            price.currency,
                                        ),
                                        containerColor = scheme.primaryContainer,
                                        contentColor = scheme.onPrimaryContainer,
                                    )
                                }
                            }
                        }

                        if (state.craftableWishCount > 0) {
                            FilledTonalButton(
                                onClick = onOpenImportPreview,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Icon(Icons.Outlined.Build, null, Modifier.size(16.dp))
                                Spacer(Modifier.size(6.dp))
                                Text(
                                    text = stringResource(
                                        R.string.living_wish_import_to_queue_fmt,
                                        state.craftableWishCount,
                                    ),
                                )
                            }
                        }
                    }
                }
            }
        }

        // 3. 制作类心愿材料需求汇总
        if (state.wishCraftMaterials.isNotEmpty()) {
            item {
                Card(
                    shape = RoundedCornerShape(14.dp),
                    colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
                    border = BorderStroke(1.dp, scheme.outlineVariant),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(12.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.living_wish_materials_title),
                            style = MaterialTheme.typography.labelLarge,
                            fontWeight = FontWeight.SemiBold,
                        )
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            state.wishCraftMaterials.forEach { need ->
                                LivingSmallPill(
                                    text = "${need.name} ×${need.count}",
                                    containerColor = scheme.surfaceContainerHigh,
                                    contentColor = scheme.onSurface,
                                )
                            }
                        }
                    }
                }
            }
        }

        // 4. 空状态或按来源分段的愿望单列表
        if (state.wishGroups.isEmpty()) {
            item {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(vertical = 48.dp, horizontal = 24.dp),
                    contentAlignment = Alignment.Center,
                ) {
                    Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.FavoriteBorder,
                            contentDescription = null,
                            tint = scheme.onSurfaceVariant,
                            modifier = Modifier.size(40.dp),
                        )
                        Text(
                            text = stringResource(R.string.living_wish_empty_title),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(R.string.living_wish_empty_desc),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }
            }
        } else {
            items(
                items = state.wishGroups,
                key = { "${it.section.wireId}:${it.source}" },
            ) { group ->
                WishSourceGroupCard(
                    group = group,
                    state = state,
                    onSetWishCount = onSetWishCount,
                )
            }
        }
    }

    state.wishImportDraft?.let { draft ->
        WishImportPreviewDialog(
            draft = draft,
            resolveFurnitureName = resolveFurnitureName,
            onDismiss = onDismissImportPreview,
            onUpdateDraft = onUpdateImportDraft,
            onConfirm = onConfirmImport,
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun WishSourceGroupCard(
    group: WishSourceGroup,
    state: LivingWorkbenchUiState,
    onSetWishCount: (itemId: String, count: Int, way: WishPreferredWay?) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Card(
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = "${resolveWayGroupLabel(group.source)} (${group.rows.size})",
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.Bold,
                )
                if (group.subtotals.isNotEmpty()) {
                    FlowRow(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                        group.subtotals.forEach { price ->
                            LivingSmallPill(
                                text = stringResource(
                                    R.string.living_price_currency_fmt,
                                    price.amount,
                                    price.currency,
                                ),
                                containerColor = scheme.secondaryContainer,
                                contentColor = scheme.onSecondaryContainer,
                            )
                        }
                    }
                }
            }

            HorizontalDivider()

            group.rows.forEachIndexed { idx, row ->
                WishItemRowView(
                    section = group.section,
                    row = row,
                    shortfall = WishlistStore.livingShortfall(state.finishedInventory, row),
                    onSetWishCount = onSetWishCount,
                )
                if (idx < group.rows.lastIndex) {
                    HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.45f))
                }
            }
        }
    }
}

@Composable
private fun WishItemRowView(
    section: WishSection,
    row: WishRow,
    shortfall: Int?,
    onSetWishCount: (itemId: String, count: Int, way: WishPreferredWay?) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val price = WishlistStore.wishPrice(section, row)
    val twoWays = WishlistStore.hasTwoWays(row.item)

    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            LivingFramedIcon(
                itemName = row.item.name,
                quality = row.item.quality,
                isClothing = row.item.catalogId == LivingCatalogId.CLOTHING,
                sizeDp = 38,
            )
            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = row.item.name,
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    price?.let { p ->
                        Text(
                            text = stringResource(R.string.living_price_currency_fmt, p.amount, p.currency),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.primary,
                        )
                    }
                    if (shortfall != null) {
                        LivingSmallPill(
                            text = if (shortfall == 0) {
                                stringResource(R.string.living_wish_stock_enough)
                            } else {
                                stringResource(R.string.living_wish_shortfall_fmt, shortfall)
                            },
                            containerColor = if (shortfall == 0) {
                                scheme.primaryContainer
                            } else {
                                scheme.tertiaryContainer
                            },
                            contentColor = if (shortfall == 0) {
                                scheme.onPrimaryContainer
                            } else {
                                scheme.onTertiaryContainer
                            },
                        )
                    }
                }
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                IconButton(
                    onClick = { onSetWishCount(row.id, row.count - 1, row.preferredWay) },
                    modifier = Modifier.size(30.dp),
                ) {
                    Icon(Icons.Outlined.Remove, null, Modifier.size(16.dp))
                }
                Text(
                    text = row.count.toString(),
                    style = MaterialTheme.typography.labelLarge.copy(fontFeatureSettings = "tnum"),
                    modifier = Modifier.padding(horizontal = 4.dp),
                )
                IconButton(
                    onClick = { onSetWishCount(row.id, row.count + 1, row.preferredWay) },
                    modifier = Modifier.size(30.dp),
                ) {
                    Icon(Icons.Outlined.Add, null, Modifier.size(16.dp))
                }
                IconButton(
                    onClick = { onSetWishCount(row.id, 0, row.preferredWay) },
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

        if (twoWays) {
            Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                FilterChip(
                    selected = section == WishSection.CRAFT,
                    onClick = { onSetWishCount(row.id, row.count, WishPreferredWay.CRAFT) },
                    label = { Text(stringResource(R.string.living_wish_prefer_craft)) },
                )
                FilterChip(
                    selected = section == WishSection.GLENN,
                    onClick = { onSetWishCount(row.id, row.count, WishPreferredWay.GLENN) },
                    label = { Text(stringResource(R.string.living_wish_prefer_glenn)) },
                )
            }
        }
    }
}

@Composable
private fun WishImportPreviewDialog(
    draft: CraftImportDraft,
    resolveFurnitureName: (String) -> String,
    onDismiss: () -> Unit,
    onUpdateDraft: ((CraftImportDraft) -> CraftImportDraft) -> Unit,
    onConfirm: (replace: Boolean) -> Unit,
) {
    var replaceMode by remember { mutableStateOf(false) }
    val selectedCount = draft.selectedEntries.size

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.living_wish_import_dialog_title)) },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(max = 420.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                if (draft.canDeduct) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = stringResource(R.string.living_wish_import_deduct_stock),
                            style = MaterialTheme.typography.bodySmall,
                            modifier = Modifier.weight(1f),
                        )
                        Switch(
                            checked = draft.deductStock,
                            onCheckedChange = { onUpdateDraft { d -> d.toggleDeduct() } },
                        )
                    }
                }

                // 合并 / 替换模式选择
                Row(verticalAlignment = Alignment.CenterVertically) {
                    RadioButton(selected = !replaceMode, onClick = { replaceMode = false })
                    Text(
                        text = stringResource(R.string.living_wish_import_mode_merge),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                Row(verticalAlignment = Alignment.CenterVertically) {
                    RadioButton(selected = replaceMode, onClick = { replaceMode = true })
                    Text(
                        text = stringResource(R.string.living_wish_import_mode_replace),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }

                HorizontalDivider()

                draft.activeRows.forEach { entry ->
                    val checked = entry.id !in draft.omittedIds
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Checkbox(
                            checked = checked,
                            onCheckedChange = { onUpdateDraft { d -> d.toggleSelected(entry.id) } },
                        )
                        Text(
                            text = resolveFurnitureName(entry.id),
                            style = MaterialTheme.typography.bodySmall,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        IconButton(
                            onClick = {
                                onUpdateDraft { d ->
                                    d.setCount(entry.id, (entry.count - 1).coerceAtLeast(LIVING_CRAFT_MIN_COUNT))
                                }
                            },
                            modifier = Modifier.size(28.dp),
                        ) {
                            Icon(Icons.Outlined.Remove, null, Modifier.size(15.dp))
                        }
                        Text(
                            text = entry.count.coerceIn(LIVING_CRAFT_MIN_COUNT, LIVING_CRAFT_MAX_COUNT).toString(),
                            style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                        )
                        IconButton(
                            onClick = {
                                onUpdateDraft { d ->
                                    d.setCount(entry.id, (entry.count + 1).coerceAtMost(LIVING_CRAFT_MAX_COUNT))
                                }
                            },
                            modifier = Modifier.size(28.dp),
                        ) {
                            Icon(Icons.Outlined.Add, null, Modifier.size(15.dp))
                        }
                    }
                }
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.living_cancel))
            }
        },
        confirmButton = {
            FilledTonalButton(
                onClick = { onConfirm(replaceMode) },
                enabled = selectedCount > 0,
            ) {
                Text(stringResource(R.string.living_wish_import_confirm_fmt, selectedCount))
            }
        },
    )
}
