package com.aliothmoon.maafw.ui.cooking

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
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
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.Search
import androidx.compose.material.icons.outlined.Shield
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.InputChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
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
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.ALL_FISH_RESERVE_KEY
import com.aliothmoon.maafw.cooking.COOKING_KEEP_ALL
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingIngredientPolicy
import com.aliothmoon.maafw.cooking.CookingItemSpec
import com.aliothmoon.maafw.cooking.IngredientGroup
import com.aliothmoon.maafw.cooking.IngredientGroupItem
import com.aliothmoon.maafw.cooking.IngredientReserveRule
import com.aliothmoon.maafw.cooking.NO_STAR_LEVEL
import com.aliothmoon.maafw.ui.components.MaaCheckbox
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.util.Locale

/**
 * 菜谱工作台「背包与策略」页签：
 * 联动账号维度背包库存、螃蟹防误烧护栏（#1601）、所有鱼类逐星保留策略（#1494）与自定义食材组（#1446）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun RecipeInventoryPolicyTab(
    backpackState: CookingBackpackState,
    detailsCatalog: CookingDetailsCatalog,
    onToggleCrabGuard: (Boolean) -> Unit,
    onUpdateExcludedItems: (List<String>) -> Unit,
    onUpdateAllFishReserve: (IngredientReserveRule) -> Unit,
    onUpsertGroup: (IngredientGroup) -> Unit,
    onDeleteGroup: (String) -> Unit,
    onSetIngredientCount: (materialId: String, starLevel: Int, count: Int, starred: Boolean) -> Unit,
    modifier: Modifier = Modifier,
) {
    val configuration = LocalConfiguration.current
    val languageTag = remember(configuration) {
        configuration.locales[0]?.toLanguageTag().orEmpty().ifBlank { "zh-CN" }
    }
    var groupNameInput by remember { mutableStateOf("") }
    var pantryQuery by remember { mutableStateOf("") }
    var showExcludedPicker by remember { mutableStateOf(false) }

    val allFishRule = backpackState.reserves[ALL_FISH_RESERVE_KEY] ?: IngredientReserveRule()
    val filteredItems = remember(detailsCatalog, pantryQuery, backpackState.ingredients) {
        val q = pantryQuery.trim().lowercase(Locale.ROOT)
        detailsCatalog.itemsById.values
            .filter { item ->
                if (q.isEmpty()) {
                    item.id in backpackState.ingredients || item.isFish || item.isCrab
                } else {
                    item.name.lowercase(Locale.ROOT).contains(q) ||
                        item.enName.lowercase(Locale.ROOT).contains(q) ||
                        item.id.contains(q)
                }
            }
            .sortedWith(
                compareByDescending<CookingItemSpec> { it.id in backpackState.ingredients }
                    .thenBy { it.quality }
                    .thenBy { it.name },
            )
            .take(36)
    }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 10.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        // 1. 螃蟹防误烧护栏 (#1601)
        item {
            PolicyCard(
                title = stringResource(R.string.recipe_workbench_crab_guard_title),
                leadingIcon = {
                    Icon(
                        imageVector = Icons.Outlined.Shield,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(18.dp),
                    )
                },
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    Text(
                        text = stringResource(R.string.recipe_workbench_crab_guard_desc),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.weight(1f),
                    )
                    Switch(
                        checked = backpackState.crabGuardEnabled,
                        onCheckedChange = onToggleCrabGuard,
                    )
                }
            }
        }

        // 1.5 不使用的物品（严格限定 CookingDetailsCatalog 395 种烹饪食材）
        item {
            PolicyCard(
                title = stringResource(R.string.recipe_workbench_excluded_items_title),
                leadingIcon = {
                    Icon(
                        imageVector = Icons.Outlined.Block,
                        contentDescription = null,
                        tint = if (backpackState.excludedItems.isNotEmpty()) {
                            MaterialTheme.colorScheme.error
                        } else {
                            MaterialTheme.colorScheme.primary
                        },
                        modifier = Modifier.size(18.dp),
                    )
                },
            ) {
                Text(
                    text = stringResource(R.string.recipe_workbench_excluded_items_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaOutlinedButton(
                        onClick = { showExcludedPicker = true },
                        enabled = detailsCatalog.itemsById.isNotEmpty(),
                    ) {
                        Text(stringResource(R.string.recipe_workbench_excluded_items_pick))
                    }
                    if (backpackState.excludedItems.isNotEmpty()) {
                        RecipeTinyPill(
                            text = stringResource(
                                R.string.recipe_workbench_excluded_items_count_fmt,
                                backpackState.excludedItems.size,
                            ),
                            containerColor = MaterialTheme.colorScheme.errorContainer,
                            contentColor = MaterialTheme.colorScheme.onErrorContainer,
                        )
                        Spacer(modifier = Modifier.weight(1f))
                        TextButton(onClick = { onUpdateExcludedItems(emptyList()) }) {
                            Text(stringResource(R.string.recipe_workbench_excluded_items_clear))
                        }
                    }
                }
                if (backpackState.excludedItems.isEmpty()) {
                    Text(
                        text = stringResource(R.string.recipe_workbench_excluded_items_empty),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                } else {
                    FlowRow(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        backpackState.excludedItems.forEach { itemId ->
                            val item = detailsCatalog.itemById(itemId) ?: detailsCatalog.findItem(itemId)
                            val label = item?.let { resolveItemDisplayName(it, languageTag) } ?: itemId
                            val iconName = item?.name ?: itemId
                            InputChip(
                                selected = true,
                                onClick = {
                                    onUpdateExcludedItems(backpackState.excludedItems.filterNot { it == itemId })
                                },
                                label = {
                                    Text(
                                        text = label,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                },
                                leadingIcon = {
                                    HandbookItemIcon(
                                        itemName = iconName,
                                        size = 18.dp,
                                        contentDescription = label,
                                    ) {
                                        Icon(
                                            imageVector = Icons.Outlined.RestaurantMenu,
                                            contentDescription = null,
                                            modifier = Modifier.size(14.dp),
                                        )
                                    }
                                },
                                trailingIcon = {
                                    Icon(
                                        imageVector = Icons.Outlined.Close,
                                        contentDescription = stringResource(
                                            R.string.recipe_workbench_excluded_items_remove_desc,
                                            label,
                                        ),
                                        modifier = Modifier.size(16.dp),
                                    )
                                },
                            )
                        }
                    }
                }
            }
        }

        // 2. 所有鱼类逐星保留策略 (#1494)
        item {
            PolicyCard(title = stringResource(R.string.recipe_workbench_fish_reserve_title)) {
                Text(
                    text = stringResource(R.string.recipe_workbench_fish_reserve_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                (1..3).forEach { star ->
                    val keepVal = allFishRule.keepAt(star)
                    val isKeepAll = keepVal == COOKING_KEEP_ALL
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = stringResource(R.string.recipe_workbench_detail_sale_star_fmt, star),
                            style = MaterialTheme.typography.bodyMedium,
                            fontWeight = FontWeight.Medium,
                        )
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            FilterChip(
                                selected = isKeepAll,
                                onClick = {
                                    val nextKeep = allFishRule.keep.toMutableMap()
                                    if (isKeepAll) nextKeep.remove(star) else nextKeep[star] = COOKING_KEEP_ALL
                                    onUpdateAllFishReserve(allFishRule.copy(keep = nextKeep))
                                },
                                label = { Text(stringResource(R.string.recipe_workbench_keep_all_label)) },
                            )
                            if (!isKeepAll) {
                                CompactIntStepper(
                                    value = keepVal,
                                    labelText = stringResource(R.string.recipe_workbench_keep_count_fmt, keepVal),
                                    onChange = { next ->
                                        val nextKeep = allFishRule.keep.toMutableMap()
                                        if (next <= 0) nextKeep.remove(star) else nextKeep[star] = next
                                        onUpdateAllFishReserve(allFishRule.copy(keep = nextKeep))
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }

        // 3. 自定义食材组 (#1446)
        item {
            PolicyCard(title = stringResource(R.string.recipe_workbench_groups_title)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedTextField(
                        value = groupNameInput,
                        onValueChange = { groupNameInput = it },
                        label = { Text(stringResource(R.string.recipe_workbench_group_name_label)) },
                        singleLine = true,
                        modifier = Modifier.weight(1f),
                    )
                    MaaOutlinedButton(
                        onClick = {
                            val cleanName = CookingIngredientPolicy.sanitizeGroupName(groupNameInput) ?: return@MaaOutlinedButton
                            val taken = backpackState.ingredientGroups.mapTo(HashSet()) { it.id }
                            var seq = backpackState.ingredientGroups.size + 1
                            var newId = "u-grp$seq"
                            while (newId in taken) {
                                seq++
                                newId = "u-grp$seq"
                            }
                            val seedItems = backpackState.ingredients.keys
                                .take(4)
                                .map { IngredientGroupItem(id = it) }
                            onUpsertGroup(IngredientGroup(id = newId, name = cleanName, items = seedItems))
                            groupNameInput = ""
                        },
                        enabled = groupNameInput.isNotBlank(),
                    ) {
                        Text(stringResource(R.string.recipe_workbench_group_add))
                    }
                }

                if (backpackState.ingredientGroups.isEmpty()) {
                    Text(
                        text = stringResource(R.string.recipe_workbench_groups_empty),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                } else {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        backpackState.ingredientGroups.forEach { group ->
                            Surface(
                                shape = RoundedCornerShape(10.dp),
                                color = MaterialTheme.colorScheme.surfaceContainerHigh,
                                modifier = Modifier.fillMaxWidth(),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 10.dp, vertical = 6.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                ) {
                                    Column(modifier = Modifier.weight(1f)) {
                                        Text(
                                            text = group.name,
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = FontWeight.SemiBold,
                                        )
                                        Text(
                                            text = stringResource(R.string.recipe_workbench_group_members_fmt, group.items.size),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        )
                                    }
                                    IconButton(onClick = { onDeleteGroup(group.id) }) {
                                        Icon(
                                            imageVector = Icons.Outlined.DeleteOutline,
                                            contentDescription = stringResource(R.string.recipe_workbench_group_delete_desc, group.name),
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // 4. 账号背包食材库存 (#1507/#1492)
        item {
            PolicyCard(title = stringResource(R.string.recipe_workbench_pantry_title)) {
                OutlinedTextField(
                    value = pantryQuery,
                    onValueChange = { pantryQuery = it },
                    placeholder = { Text(stringResource(R.string.recipe_workbench_pantry_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, null, Modifier.size(18.dp)) },
                    singleLine = true,
                    shape = RoundedCornerShape(10.dp),
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        }

        items(items = filteredItems, key = { it.id }) { item ->
            val rawCounts = backpackState.ingredients[item.id]
            val unread = backpackState.unreadLevels[item.id]?.toSet().orEmpty()
            val starred = item.hasDistinctStarPrices || (rawCounts?.size ?: 0) >= 3
            val budget = if (rawCounts != null) {
                CookingIngredientPolicy.evaluateStarredUsableStock(
                    materialId = item.id,
                    rawCounts = rawCounts,
                    unreadLevels = unread,
                    isFish = item.isFish,
                    reserves = backpackState.reserves,
                )
            } else {
                null
            }
            Card(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(12.dp),
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
            ) {
                Column(
                    modifier = Modifier.fillMaxWidth().padding(10.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = resolveItemDisplayName(item, languageTag),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.Medium,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                            if (budget != null && budget.hasUnreadAllowedStar) {
                                RecipeTinyPill(
                                    text = stringResource(R.string.recipe_workbench_pantry_unread_badge),
                                    containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
                                    contentColor = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                            RecipeTinyPill(
                                text = stringResource(R.string.recipe_workbench_pantry_usable_fmt, budget?.totalUsable ?: 0),
                                containerColor = MaterialTheme.colorScheme.primaryContainer,
                                contentColor = MaterialTheme.colorScheme.onPrimaryContainer,
                            )
                        }
                    }
                    HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.5f))
                    if (starred) {
                        FlowRow(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            (1..3).forEach { star ->
                                val curVal = rawCounts?.getOrElse(star - 1) { 0 } ?: 0
                                CompactIntStepper(
                                    value = curVal,
                                    labelText = "${stringResource(R.string.recipe_workbench_detail_sale_star_fmt, star)}: $curVal",
                                    onChange = { next -> onSetIngredientCount(item.id, star, next, true) },
                                )
                            }
                        }
                    } else {
                        val curVal = rawCounts?.firstOrNull() ?: 0
                        CompactIntStepper(
                            value = curVal,
                            labelText = curVal.toString(),
                            onChange = { next -> onSetIngredientCount(item.id, NO_STAR_LEVEL, next, false) },
                        )
                    }
                }
            }
        }
    }

    if (showExcludedPicker) {
        ExcludedItemsPickerDialog(
            detailsCatalog = detailsCatalog,
            initialSelectedIds = backpackState.excludedItems,
            languageTag = languageTag,
            onConfirm = { picked ->
                onUpdateExcludedItems(picked)
                showExcludedPicker = false
            },
            onDismiss = { showExcludedPicker = false },
        )
    }
}

/**
 * 禁用烹饪食材检索多选弹窗（复用 SlotCandidatePickerDialog 视觉范式，严格限定 CookingDetailsCatalog 395 种食材）。
 */
@Composable
private fun ExcludedItemsPickerDialog(
    detailsCatalog: CookingDetailsCatalog,
    initialSelectedIds: List<String>,
    languageTag: String,
    onConfirm: (List<String>) -> Unit,
    onDismiss: () -> Unit,
) {
    var search by remember { mutableStateOf("") }
    // 首次打开时固化初始选中态用于固定排序与暂存编辑，避免弹窗打开期间外部 store 刷新冲掉用户未确认勾选。
    val initialSelectedSet = remember { initialSelectedIds.toSet() }
    var selectedOrder by remember { mutableStateOf(initialSelectedIds) }
    val selectedSet = remember(selectedOrder) { selectedOrder.toSet() }

    val allCookingItems = remember(detailsCatalog, initialSelectedSet) {
        detailsCatalog.itemsById.values.sortedWith(
            compareByDescending<CookingItemSpec> { it.id in initialSelectedSet }
                .thenBy { it.quality }
                .thenBy { it.name },
        )
    }
    val filteredItems = remember(allCookingItems, search) {
        val q = search.trim().lowercase(Locale.ROOT)
        if (q.isEmpty()) {
            allCookingItems
        } else {
            allCookingItems.filter { item ->
                item.name.lowercase(Locale.ROOT).contains(q) ||
                    item.enName.lowercase(Locale.ROOT).contains(q) ||
                    item.id.lowercase(Locale.ROOT).contains(q)
            }
        }
    }

    Dialog(onDismissRequest = onDismiss) {
        Surface(
            modifier = Modifier
                .fillMaxWidth()
                .heightIn(max = 560.dp),
            shape = RoundedCornerShape(18.dp),
            color = MaterialTheme.colorScheme.surface,
            tonalElevation = 6.dp,
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(14.dp),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(R.string.recipe_workbench_excluded_items_dialog_title),
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                        modifier = Modifier.weight(1f),
                    )
                    RecipeTinyPill(
                        text = stringResource(
                            R.string.recipe_workbench_excluded_items_count_fmt,
                            selectedOrder.size,
                        ),
                        containerColor = if (selectedOrder.isNotEmpty()) {
                            MaterialTheme.colorScheme.errorContainer
                        } else {
                            MaterialTheme.colorScheme.surfaceContainerHigh
                        },
                        contentColor = if (selectedOrder.isNotEmpty()) {
                            MaterialTheme.colorScheme.onErrorContainer
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                    )
                }

                OutlinedTextField(
                    value = search,
                    onValueChange = { search = it },
                    placeholder = { Text(stringResource(R.string.recipe_workbench_excluded_items_search_hint)) },
                    leadingIcon = { Icon(Icons.Outlined.Search, contentDescription = null, modifier = Modifier.size(18.dp)) },
                    singleLine = true,
                    shape = RoundedCornerShape(10.dp),
                    modifier = Modifier.fillMaxWidth(),
                )

                if (filteredItems.isEmpty()) {
                    Text(
                        text = stringResource(R.string.recipe_workbench_excluded_items_no_match),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(vertical = 16.dp),
                    )
                } else {
                    LazyColumn(
                        modifier = Modifier
                            .weight(1f, fill = false)
                            .fillMaxWidth(),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        items(items = filteredItems, key = { it.id }) { item ->
                            val isSelected = item.id in selectedSet
                            ExcludedItemPickerRow(
                                item = item,
                                selected = isSelected,
                                languageTag = languageTag,
                                onToggle = { checked ->
                                    selectedOrder = if (checked) {
                                        if (item.id in selectedSet) selectedOrder else selectedOrder + item.id
                                    } else {
                                        selectedOrder.filterNot { it == item.id }
                                    }
                                },
                            )
                        }
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    if (selectedOrder.isNotEmpty()) {
                        TextButton(onClick = { selectedOrder = emptyList() }) {
                            Text(stringResource(R.string.recipe_workbench_excluded_items_clear))
                        }
                    }
                    Spacer(modifier = Modifier.weight(1f))
                    TextButton(onClick = onDismiss) {
                        Text(stringResource(R.string.recipe_workbench_excluded_items_cancel))
                    }
                    FilledTonalButton(onClick = { onConfirm(selectedOrder) }) {
                        Text(
                            stringResource(
                                R.string.recipe_workbench_excluded_items_confirm_fmt,
                                selectedOrder.size,
                            ),
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun ExcludedItemPickerRow(
    item: CookingItemSpec,
    selected: Boolean,
    languageTag: String,
    onToggle: (Boolean) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val subtitle = remember(item.id, item.enName, languageTag) {
        if (item.enName.isNotBlank() && !languageTag.startsWith("en", ignoreCase = true)) {
            "#${item.id} - ${item.enName}"
        } else {
            "#${item.id}"
        }
    }
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(10.dp))
            .background(if (selected) scheme.errorContainer.copy(alpha = 0.45f) else Color.Transparent)
            .toggleable(
                value = selected,
                role = Role.Checkbox,
                onValueChange = onToggle,
            )
            .padding(horizontal = 8.dp, vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        MaaCheckbox(checked = selected, onCheckedChange = null)
        HandbookItemIcon(
            itemName = item.name,
            size = 28.dp,
            contentDescription = item.name,
        ) {
            Icon(
                imageVector = Icons.Outlined.RestaurantMenu,
                contentDescription = null,
                tint = scheme.onSurfaceVariant,
                modifier = Modifier.size(16.dp),
            )
        }
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = resolveItemDisplayName(item, languageTag),
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = subtitle,
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

@Composable
private fun PolicyCard(
    title: String,
    leadingIcon: (@Composable () -> Unit)? = null,
    content: @Composable () -> Unit,
) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.fillMaxWidth().padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                leadingIcon?.invoke()
                Text(
                    text = title,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
            }
            content()
        }
    }
}

@Composable
private fun CompactIntStepper(
    value: Int,
    labelText: String,
    onChange: (Int) -> Unit,
) {
    Surface(
        shape = RoundedCornerShape(8.dp),
        color = MaterialTheme.colorScheme.surfaceContainerHigh,
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.padding(horizontal = 4.dp, vertical = 2.dp),
        ) {
            IconButton(
                onClick = { if (value > 0) onChange(value - 1) },
                enabled = value > 0,
                modifier = Modifier.size(28.dp),
            ) {
                Icon(Icons.Outlined.Remove, contentDescription = null, modifier = Modifier.size(14.dp))
            }
            Spacer(Modifier.width(2.dp))
            Text(
                text = labelText,
                style = MaterialTheme.typography.labelMedium.copy(fontFeatureSettings = "tnum"),
                maxLines = 1,
            )
            Spacer(Modifier.width(2.dp))
            IconButton(
                onClick = { onChange((value + 1).coerceAtMost(999)) },
                modifier = Modifier.size(28.dp),
            ) {
                Icon(Icons.Outlined.Add, contentDescription = null, modifier = Modifier.size(14.dp))
            }
        }
    }
}
