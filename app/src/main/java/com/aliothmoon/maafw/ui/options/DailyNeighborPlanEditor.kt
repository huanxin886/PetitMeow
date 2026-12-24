package com.aliothmoon.maafw.ui.options

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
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
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaPiIcon
import com.aliothmoon.maafw.ui.components.MaaSwitch

/**
 * 「每日友邻」可视化互动计划编辑器（渲染于 `OptionEditor` 的 `DailyNeighbor_Plan` 分派分支）。
 *
 * 1. 上方提供 12 位星湾友邻点选列表（支持全选、清空与自定义新友邻）；
 * 2. 下方为每位已选友邻生成专属小卡片：左侧友邻头像与名称，右侧独立「送礼」与「聊天」双开关；
 * 3. 未勾选任何友邻时自动回退「默认与岛上全部亲密度友邻闲聊 + 送礼」。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun DailyNeighborPlanEditor(
    option: OptionEditorState,
    locked: Boolean,
    onSetOption: (String, OptionValue) -> Unit,
    modifier: Modifier = Modifier,
) {
    val field = option.inputs.firstOrNull()
    val fieldName = field?.name ?: DAILY_NEIGHBOR_PLAN_FIELD_NAME
    val rawValue = field?.value.orEmpty()
    val entries = remember(rawValue) { DailyNeighborPlanCatalog.parse(rawValue) }
    val selectedNames = remember(entries) { entries.map { it.name }.toSet() }

    var customInput by rememberSaveable { mutableStateOf("") }
    var customErrorRes by remember { mutableStateOf<Int?>(null) }

    fun commit(updated: List<DailyNeighborPlanEntry>) {
        val serialized = DailyNeighborPlanCatalog.serialize(updated)
        val mergedInputs = if (option.inputs.isEmpty()) {
            mapOf(fieldName to serialized)
        } else {
            option.inputs.associate { f ->
                f.name to (if (f.name == fieldName) serialized else f.value)
            }
        }
        onSetOption(option.name, OptionValue.Inputs(mergedInputs))
    }

    fun submitCustomNeighbor() {
        val clean = DailyNeighborPlanCatalog.sanitizeCustomName(customInput)
        if (clean == null) {
            customErrorRes = R.string.daily_neighbor_custom_error_invalid
            return
        }
        if (clean !in selectedNames && entries.size >= MAX_DAILY_NEIGHBOR_ENTRIES) {
            customErrorRes = R.string.daily_neighbor_custom_error_limit
            return
        }
        customErrorRes = null
        if (clean !in selectedNames) {
            commit(entries + DailyNeighborPlanEntry(name = clean, chat = true, gift = true))
        }
        customInput = ""
    }

    Column(
        modifier = modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // ---- 1. 友邻多选芯片区与快捷操作 ----
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = if (entries.isEmpty()) {
                    stringResource(R.string.daily_neighbor_mode_all_badge)
                } else {
                    stringResource(R.string.daily_neighbor_selected_count_fmt, entries.size)
                },
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSurface,
            )
            Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
                TextButton(
                    onClick = {
                        customErrorRes = null
                        commit(DailyNeighborPlanCatalog.selectAllPresets())
                    },
                    enabled = !locked,
                ) {
                    Text(stringResource(R.string.daily_neighbor_select_all))
                }
                if (entries.isNotEmpty()) {
                    TextButton(
                        onClick = {
                            customErrorRes = null
                            commit(emptyList())
                        },
                        enabled = !locked,
                    ) {
                        Text(stringResource(R.string.daily_neighbor_clear_all))
                    }
                }
            }
        }

        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            DailyNeighborPlanCatalog.presets.forEach { preset ->
                val selected = preset.name in selectedNames
                MaaChoiceChip(
                    label = preset.name,
                    selected = selected,
                    enabled = !locked,
                    leading = {
                        NeighborAvatarThumb(
                            name = preset.name,
                            avatarPiPath = preset.avatarPiPath,
                            size = 20.dp,
                        )
                    },
                    onClick = {
                        customErrorRes = null
                        commit(DailyNeighborPlanCatalog.toggleNeighbor(entries, preset.name))
                    },
                )
            }
        }

        // ---- 2. 已选友邻小卡片列表（左头像 + 右送礼/聊天双开关） ----
        if (entries.isEmpty()) {
            Surface(
                shape = RoundedCornerShape(12.dp),
                color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = stringResource(R.string.daily_neighbor_empty_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(
                        horizontal = MaaDesignTokens.Spacing.md,
                        vertical = MaaDesignTokens.Spacing.sm,
                    ),
                )
            }
        } else {
            HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.5f))
            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                entries.forEach { entry ->
                    NeighborInteractionCard(
                        entry = entry,
                        locked = locked,
                        onToggleGift = { checked ->
                            commit(DailyNeighborPlanCatalog.updateFlags(entries, entry.name, gift = checked))
                        },
                        onToggleChat = { checked ->
                            commit(DailyNeighborPlanCatalog.updateFlags(entries, entry.name, chat = checked))
                        },
                        onRemove = {
                            commit(DailyNeighborPlanCatalog.toggleNeighbor(entries, entry.name))
                        },
                    )
                }
            }
        }

        // ---- 3. 自定义友邻补充入口（适配后续版本新友邻） ----
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            OutlinedTextField(
                value = customInput,
                onValueChange = {
                    customInput = it
                    customErrorRes = null
                },
                label = { Text(stringResource(R.string.daily_neighbor_custom_hint)) },
                singleLine = true,
                enabled = !locked,
                isError = customErrorRes != null,
                supportingText = customErrorRes?.let { errRes ->
                    { Text(stringResource(errRes)) }
                },
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Done),
                keyboardActions = KeyboardActions(onDone = { submitCustomNeighbor() }),
                modifier = Modifier.weight(1f),
            )
            FilledTonalButton(
                onClick = { submitCustomNeighbor() },
                enabled = !locked && customInput.isNotBlank(),
            ) {
                Icon(
                    imageVector = Icons.Rounded.Add,
                    contentDescription = stringResource(R.string.daily_neighbor_custom_add),
                    modifier = Modifier.size(18.dp),
                )
            }
        }
    }
}

@Composable
private fun NeighborInteractionCard(
    entry: DailyNeighborPlanEntry,
    locked: Boolean,
    onToggleGift: (Boolean) -> Unit,
    onToggleChat: (Boolean) -> Unit,
    onRemove: () -> Unit,
) {
    val avatarPath = DailyNeighborPlanCatalog.avatarPiPathFor(entry.name)
    Surface(
        shape = RoundedCornerShape(14.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            width = 1.dp,
            color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.65f),
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            // 左侧：友邻圆形头像 + 名称
            NeighborAvatarThumb(
                name = entry.name,
                avatarPiPath = avatarPath,
                size = 42.dp,
            )
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = entry.name,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                if (!entry.chat && !entry.gift) {
                    Text(
                        text = stringResource(R.string.daily_neighbor_card_both_off_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }

            // 右侧：送礼 + 聊天两个独立开关 + 移除按钮
            Column(
                horizontalAlignment = Alignment.End,
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.daily_neighbor_switch_gift),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    MaaSwitch(
                        checked = entry.gift,
                        onCheckedChange = onToggleGift,
                        enabled = !locked,
                    )
                }
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    Text(
                        text = stringResource(R.string.daily_neighbor_switch_chat),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    MaaSwitch(
                        checked = entry.chat,
                        onCheckedChange = onToggleChat,
                        enabled = !locked,
                    )
                }
            }

            IconButton(
                onClick = onRemove,
                enabled = !locked,
                modifier = Modifier.size(32.dp),
            ) {
                Icon(
                    imageVector = Icons.Rounded.Close,
                    contentDescription = stringResource(R.string.daily_neighbor_remove_card_cd, entry.name),
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(18.dp),
                )
            }
        }
    }
}

@Composable
internal fun NeighborAvatarThumb(
    name: String,
    avatarPiPath: String?,
    size: Dp,
) {
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier
            .size(size)
            .clip(CircleShape)
            .background(MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.65f)),
    ) {
        if (!avatarPiPath.isNullOrBlank()) {
            MaaPiIcon(
                path = avatarPiPath,
                size = size,
                contentDescription = name,
            )
        } else {
            Text(
                text = name.take(1),
                style = MaterialTheme.typography.labelLarge,
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
            )
        }
    }
}
