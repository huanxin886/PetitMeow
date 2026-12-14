package com.aliothmoon.maafw.ui.options

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.Close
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
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaChoiceChip

/**
 * 商店批量采购专属多商品列表编辑器（渲染于 `OptionEditor` 的 `ShopBuy_ItemsList` 分派分支）。
 *
 * 1. 已选清单区：展示「商品名 + 页签标签 + 删除按钮」及「恢复默认 / 清空」快捷操作；
 * 2. 4 页签预设区：严格按格连商店真实 4 个页签（备忘所需 / 杂货小物 / 缤纷园艺 / 服饰家居）分组点选；
 * 3. 自定义添加区：输入任意商品名称并选择目标页签（默认全部页签自动查找），支持连续添加多个自定义商品。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun ShopBuyListEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
    modifier: Modifier = Modifier,
) {
    val field = option.inputs.firstOrNull()
    val fieldName = field?.name ?: SHOP_BUY_ITEMS_FIELD_NAME
    val rawValue = field?.value ?: ShopBuyCatalog.defaultSerialized()
    val selectedItems = remember(rawValue) { ShopBuyCatalog.parse(rawValue) }

    var activeShopTab by rememberSaveable { mutableStateOf(ShopTabCategory.GROCERIES) }
    var customInput by rememberSaveable { mutableStateOf("") }
    var customTargetTab by rememberSaveable { mutableStateOf(ShopTabCategory.ALL) }
    var inputErrorRes by remember { mutableStateOf<Int?>(null) }

    fun commit(updated: List<ShopSelectedItem>) {
        val serialized = ShopBuyCatalog.serialize(updated)
        val mergedInputs = if (option.inputs.isEmpty()) {
            mapOf(fieldName to serialized)
        } else {
            option.inputs.associate { f ->
                f.name to (if (f.name == fieldName) serialized else f.value)
            }
        }
        onSetOption(option.name, OptionValue.Inputs(mergedInputs))
    }

    fun submitCustomItem() {
        val sanitized = ShopBuyCatalog.sanitizeItemName(customInput)
        if (sanitized == null) {
            inputErrorRes = R.string.shop_buy_custom_error_invalid
            return
        }
        val alreadyExists = ShopBuyCatalog.containsName(selectedItems, sanitized)
        if (!alreadyExists && selectedItems.size >= MAX_SHOP_ITEMS_COUNT) {
            inputErrorRes = R.string.shop_buy_custom_error_limit_fmt
            return
        }
        val updated = ShopBuyCatalog.addCustomItem(selectedItems, sanitized, customTargetTab)
        commit(updated)
        customInput = ""
        inputErrorRes = null
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // ---- 1. 已选商品清单与快捷操作 ----
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(R.string.shop_buy_selected_header_fmt, selectedItems.size),
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSurface,
            )
            Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                TextButton(
                    onClick = {
                        inputErrorRes = null
                        commit(ShopBuyCatalog.defaultItems())
                    },
                    enabled = !locked,
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.shop_buy_action_reset_defaults),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
                TextButton(
                    onClick = {
                        inputErrorRes = null
                        commit(emptyList())
                    },
                    enabled = !locked && selectedItems.isNotEmpty(),
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.shop_buy_action_clear_all),
                        style = MaterialTheme.typography.labelMedium,
                        color = if (!locked && selectedItems.isNotEmpty()) {
                            MaterialTheme.colorScheme.error
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                    )
                }
            }
        }

        if (selectedItems.isEmpty()) {
            Surface(
                shape = RoundedCornerShape(10.dp),
                color = MaterialTheme.colorScheme.surfaceContainerLow,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = stringResource(R.string.shop_buy_selected_empty_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
                )
            }
        } else {
            FlowRow(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                selectedItems.forEach { item ->
                    SelectedShopItemChip(
                        item = item,
                        enabled = !locked,
                        onRemove = { commit(ShopBuyCatalog.removeItem(selectedItems, item)) },
                    )
                }
            }
        }

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f))

        // ---- 2. 格连商店 4 页签预设目录 ----
        Text(
            text = stringResource(R.string.shop_buy_catalog_section_title),
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ShopTabCategory.SHOP_TABS.forEach { tab ->
                MaaChoiceChip(
                    label = stringResource(tab.labelRes),
                    selected = activeShopTab == tab,
                    enabled = !locked,
                    role = Role.RadioButton,
                    onClick = { activeShopTab = tab },
                )
            }
        }

        val tabPresets = remember(activeShopTab) { ShopBuyCatalog.itemsForTab(activeShopTab) }
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            tabPresets.forEach { preset ->
                val isSelected = ShopBuyCatalog.containsName(selectedItems, preset.ocrName)
                MaaChoiceChip(
                    label = stringResource(preset.labelRes),
                    selected = isSelected,
                    enabled = !locked && (isSelected || selectedItems.size < MAX_SHOP_ITEMS_COUNT),
                    role = Role.Checkbox,
                    leading = if (isSelected) {
                        {
                            Icon(
                                imageVector = Icons.Outlined.Check,
                                contentDescription = null,
                                modifier = Modifier.size(14.dp),
                                tint = MaterialTheme.colorScheme.onPrimaryContainer,
                            )
                        }
                    } else {
                        null
                    },
                    onClick = {
                        inputErrorRes = null
                        commit(ShopBuyCatalog.togglePreset(selectedItems, preset))
                    },
                )
            }
        }

        HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f))

        // ---- 3. 自由添加任意自定义商品 ----
        Text(
            text = stringResource(R.string.shop_buy_custom_add_title),
            style = MaterialTheme.typography.labelLarge,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            Text(
                text = stringResource(R.string.shop_buy_custom_tab_hint),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            ShopTabCategory.CUSTOM_TARGET_TABS.forEach { tab ->
                MaaChoiceChip(
                    label = stringResource(tab.labelRes),
                    selected = customTargetTab == tab,
                    enabled = !locked,
                    role = Role.RadioButton,
                    onClick = { customTargetTab = tab },
                )
            }
        }

        val errorText = when (inputErrorRes) {
            R.string.shop_buy_custom_error_limit_fmt ->
                stringResource(R.string.shop_buy_custom_error_limit_fmt, MAX_SHOP_ITEMS_COUNT)
            R.string.shop_buy_custom_error_invalid ->
                stringResource(R.string.shop_buy_custom_error_invalid)
            else -> null
        }
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.Top,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            OutlinedTextField(
                value = customInput,
                onValueChange = {
                    customInput = it
                    if (inputErrorRes != null) inputErrorRes = null
                },
                label = { Text(stringResource(R.string.shop_buy_custom_input_label)) },
                placeholder = { Text(stringResource(R.string.shop_buy_custom_input_placeholder)) },
                supportingText = errorText?.let { msg -> { Text(msg) } },
                isError = errorText != null,
                enabled = !locked,
                singleLine = true,
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Done),
                keyboardActions = KeyboardActions(onDone = { submitCustomItem() }),
                modifier = Modifier.weight(1f),
            )
            FilledTonalButton(
                onClick = { submitCustomItem() },
                enabled = !locked && customInput.isNotBlank(),
                modifier = Modifier.padding(top = 6.dp),
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 12.dp),
            ) {
                Icon(
                    imageVector = Icons.Rounded.Add,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    text = stringResource(R.string.shop_buy_custom_add_button),
                    modifier = Modifier.padding(start = 4.dp),
                )
            }
        }
    }
}

@Composable
private fun SelectedShopItemChip(
    item: ShopSelectedItem,
    enabled: Boolean,
    onRemove: () -> Unit,
) {
    val preset = ShopBuyCatalog.presetForName(item.name)
    val displayName = if (preset != null) stringResource(preset.labelRes) else item.name
    val tabLabel = stringResource(item.tab.labelRes)
    val scheme = MaterialTheme.colorScheme

    Surface(
        shape = RoundedCornerShape(10.dp),
        color = scheme.surfaceContainerHigh,
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Row(
            modifier = Modifier.padding(start = 10.dp, end = 2.dp, top = 4.dp, bottom = 4.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                text = displayName,
                style = MaterialTheme.typography.bodySmall.copy(fontWeight = FontWeight.Medium),
                color = scheme.onSurface,
            )
            Surface(
                shape = RoundedCornerShape(6.dp),
                color = scheme.secondaryContainer,
            ) {
                Text(
                    text = tabLabel,
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSecondaryContainer,
                    modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                )
            }
            IconButton(
                onClick = onRemove,
                enabled = enabled,
                modifier = Modifier.size(28.dp),
            ) {
                Icon(
                    imageVector = Icons.Rounded.Close,
                    contentDescription = stringResource(R.string.shop_buy_action_remove_item_desc, displayName),
                    tint = scheme.onSurfaceVariant,
                    modifier = Modifier.size(16.dp),
                )
            }
        }
    }
}
