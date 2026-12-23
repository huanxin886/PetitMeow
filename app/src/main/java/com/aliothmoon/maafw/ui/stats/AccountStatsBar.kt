package com.aliothmoon.maafw.ui.stats

import android.widget.Toast
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.MutableTransitionState
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.rememberTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Edit
import androidx.compose.material.icons.outlined.PersonOutline
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.TransformOrigin
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Popup
import androidx.compose.ui.window.PopupProperties
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.stats.AccountProfileEntry
import com.aliothmoon.maafw.stats.AccountScopedStats
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.FishingHourlySnapshot
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon

private data class AccountPickerItem(
    val accountKey: String,
    val displayName: String,
    val entry: AccountProfileEntry?,
    val removableTarget: AccountProfileEntry?,
)

@Composable
private fun AccountLinearActionButton(
    icon: ImageVector,
    contentDescription: String,
    tint: Color,
    enabled: Boolean,
    onClick: () -> Unit,
) {
    val effectiveTint = if (enabled) tint else MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.32f)
    Surface(
        modifier = Modifier
            .size(34.dp)
            .clip(RoundedCornerShape(10.dp))
            .clickable(enabled = enabled, onClick = onClick),
        shape = RoundedCornerShape(10.dp),
        color = Color.Transparent,
        border = BorderStroke(
            width = 1.dp,
            color = if (enabled) {
                MaterialTheme.colorScheme.outline.copy(alpha = 0.55f)
            } else {
                MaterialTheme.colorScheme.outline.copy(alpha = 0.25f)
            },
        ),
    ) {
        Box(contentAlignment = Alignment.Center) {
            Icon(
                imageVector = icon,
                contentDescription = contentDescription,
                tint = effectiveTint,
                modifier = Modifier.size(17.dp),
            )
        }
    }
}

/**
 * 统计页顶部的现代多账号切换栏：
 * - 多账号关闭时自动隐藏；
 * - 紧凑触发条展示当前账号 + 展开箭头，右侧保留线性重命名/删除快捷图标；
 * - 点击展开底部账号选择器，支持一键切换、线性图标重命名与二次确认删除。
 */
@Composable
internal fun AccountSwitcherBar(
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val registry by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val liveMetrics by LiveRunMetricsBus.state.collectAsStateWithLifecycle()
    val isRunActive = liveMetrics.runId != null
    val switchLockedMessage = stringResource(R.string.account_switch_locked_running)
    if (!registry.multiAccountEnabled) return

    var pickerExpanded by remember { mutableStateOf(false) }
    var renamingTarget by remember { mutableStateOf<AccountProfileEntry?>(null) }
    var renameInput by remember { mutableStateOf("") }
    var removeStepOneTarget by remember { mutableStateOf<AccountProfileEntry?>(null) }
    var removeStepTwoTarget by remember { mutableStateOf<AccountProfileEntry?>(null) }

    val defaultLabel = stringResource(R.string.account_default_label)
    val unrecognizedLabel = stringResource(R.string.account_unrecognized_label)

    val pickerItems = buildList {
        add(
            AccountPickerItem(
                accountKey = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
                displayName = defaultLabel,
                entry = null,
                removableTarget = null,
            ),
        )
        registry.accounts.forEach { entry ->
            val label = entry.alias.ifBlank {
                stringResource(R.string.account_slot_label_fmt, entry.slotNumber)
            }
            add(
                AccountPickerItem(
                    accountKey = entry.accountKey,
                    displayName = label,
                    entry = entry,
                    removableTarget = entry,
                ),
            )
        }
        if (registry.hasUnrecognizedData ||
            registry.activeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY
        ) {
            val unrecEntry = AccountProfileEntry(
                accountKey = AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY,
                slotNumber = 0,
                alias = unrecognizedLabel,
            )
            add(
                AccountPickerItem(
                    accountKey = AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY,
                    displayName = unrecognizedLabel,
                    entry = null,
                    removableTarget = unrecEntry,
                ),
            )
        }
    }

    val activeItem = pickerItems.firstOrNull { it.accountKey == registry.activeAccountKey } ?: pickerItems.first()
    val onSelectAccount: (String) -> Unit = { targetKey ->
        val switched = AccountScopedStatsBus.selectAccount(targetKey)
        if (!switched && isRunActive && targetKey != registry.activeAccountKey) {
            Toast.makeText(context, switchLockedMessage, Toast.LENGTH_SHORT).show()
        } else {
            pickerExpanded = false
        }
    }

    val density = LocalDensity.current
    var triggerSize by remember { mutableStateOf(IntSize.Zero) }
    val popupGapPx = with(density) { 6.dp.roundToPx() }

    Box(modifier = modifier.fillMaxWidth()) {
        Surface(
            modifier = Modifier
                .fillMaxWidth()
                .onGloballyPositioned { triggerSize = it.size },
            shape = RoundedCornerShape(14.dp),
            color = MaterialTheme.colorScheme.surfaceContainerLow,
            border = BorderStroke(
                MaaDesignTokens.Separator.thickness,
                MaterialTheme.colorScheme.outline.copy(alpha = 0.55f),
            ),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .clickable { pickerExpanded = !pickerExpanded }
                    .padding(horizontal = 12.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                Box(
                    modifier = Modifier
                        .size(34.dp)
                        .clip(CircleShape)
                        .background(MaterialTheme.colorScheme.primaryContainer),
                    contentAlignment = Alignment.Center,
                ) {
                    Icon(
                        imageVector = Icons.Outlined.PersonOutline,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onPrimaryContainer,
                        modifier = Modifier.size(18.dp),
                    )
                }

                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(1.dp),
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(
                            text = activeItem.displayName,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        MaaExpandChevron(expanded = pickerExpanded)
                    }
                    Text(
                        text = stringResource(R.string.account_switcher_tap_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }

                Row(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    activeItem.entry?.let { editable ->
                        AccountLinearActionButton(
                            icon = Icons.Outlined.Edit,
                            contentDescription = stringResource(R.string.account_rename_action),
                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            enabled = true,
                            onClick = {
                                renameInput = editable.alias
                                renamingTarget = editable
                            },
                        )
                    }
                    activeItem.removableTarget?.let { removable ->
                        AccountLinearActionButton(
                            icon = Icons.Outlined.DeleteOutline,
                            contentDescription = stringResource(R.string.account_remove_action),
                            tint = MaterialTheme.colorScheme.error,
                            enabled = !isRunActive,
                            onClick = { removeStepOneTarget = removable },
                        )
                    }
                }
            }
        }

        // 悬浮小卡片下拉切换（Popup 独立浮层 + GPU graphicsLayer 展开/收起动画，不触发下方图表重排，丝滑不卡顿）
        val popupTransitionState = remember { MutableTransitionState(false) }
        popupTransitionState.targetState = pickerExpanded
        val showPopup = (popupTransitionState.currentState || popupTransitionState.targetState) &&
            triggerSize.width > 0
        if (showPopup) {
            Popup(
                alignment = Alignment.TopStart,
                offset = IntOffset(0, triggerSize.height + popupGapPx),
                onDismissRequest = { pickerExpanded = false },
                properties = PopupProperties(focusable = true),
            ) {
                val transition = rememberTransition(popupTransitionState, label = "account_picker_popup")
                val popupAlpha by transition.animateFloat(
                    transitionSpec = {
                        if (targetState) {
                            tween(durationMillis = 190, easing = FastOutSlowInEasing)
                        } else {
                            tween(durationMillis = 140, easing = FastOutSlowInEasing)
                        }
                    },
                    label = "account_picker_alpha",
                ) { visible -> if (visible) 1f else 0f }
                val popupScaleY by transition.animateFloat(
                    transitionSpec = {
                        if (targetState) {
                            tween(durationMillis = 220, easing = FastOutSlowInEasing)
                        } else {
                            tween(durationMillis = 150, easing = FastOutSlowInEasing)
                        }
                    },
                    label = "account_picker_scale_y",
                ) { visible -> if (visible) 1f else 0.84f }
                val popupScaleX by transition.animateFloat(
                    transitionSpec = {
                        if (targetState) {
                            tween(durationMillis = 220, easing = FastOutSlowInEasing)
                        } else {
                            tween(durationMillis = 150, easing = FastOutSlowInEasing)
                        }
                    },
                    label = "account_picker_scale_x",
                ) { visible -> if (visible) 1f else 0.96f }
                val popupTranslationY by transition.animateFloat(
                    transitionSpec = {
                        if (targetState) {
                            tween(durationMillis = 220, easing = FastOutSlowInEasing)
                        } else {
                            tween(durationMillis = 150, easing = FastOutSlowInEasing)
                        }
                    },
                    label = "account_picker_translation_y",
                ) { visible -> if (visible) 0f else with(density) { -8.dp.toPx() } }

                Box(
                    modifier = Modifier
                        .padding(bottom = 10.dp)
                        .graphicsLayer {
                            alpha = popupAlpha
                            scaleY = popupScaleY
                            scaleX = popupScaleX
                            translationY = popupTranslationY
                            transformOrigin = TransformOrigin(0.5f, 0f)
                        },
                ) {
                    Surface(
                        modifier = Modifier.width(with(density) { triggerSize.width.toDp() }),
                        shape = RoundedCornerShape(14.dp),
                        color = MaterialTheme.colorScheme.surfaceContainerHigh,
                        border = BorderStroke(
                            width = 1.dp,
                            color = MaterialTheme.colorScheme.outline.copy(alpha = 0.55f),
                        ),
                        shadowElevation = 8.dp,
                        tonalElevation = 4.dp,
                    ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 240.dp)
                            .verticalScroll(rememberScrollState())
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        pickerItems.forEach { item ->
                            val isSelected = item.accountKey == registry.activeAccountKey
                            Surface(
                                modifier = Modifier.fillMaxWidth(),
                                shape = RoundedCornerShape(10.dp),
                                color = if (isSelected) {
                                    MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.5f)
                                } else {
                                    MaterialTheme.colorScheme.surface
                                },
                                border = BorderStroke(
                                    width = if (isSelected) 1.25.dp else MaaDesignTokens.Separator.thickness,
                                    color = if (isSelected) {
                                        MaterialTheme.colorScheme.primary.copy(alpha = 0.75f)
                                    } else {
                                        MaterialTheme.colorScheme.outline.copy(alpha = 0.4f)
                                    },
                                ),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .clickable { onSelectAccount(item.accountKey) }
                                        .padding(horizontal = 10.dp, vertical = 8.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    Box(
                                        modifier = Modifier
                                            .size(26.dp)
                                            .clip(CircleShape)
                                            .background(
                                                if (isSelected) {
                                                    MaterialTheme.colorScheme.primary
                                                } else {
                                                    MaterialTheme.colorScheme.surfaceVariant
                                                },
                                            ),
                                        contentAlignment = Alignment.Center,
                                    ) {
                                        Icon(
                                            imageVector = if (isSelected) {
                                                Icons.Outlined.Check
                                            } else {
                                                Icons.Outlined.PersonOutline
                                            },
                                            contentDescription = null,
                                            tint = if (isSelected) {
                                                MaterialTheme.colorScheme.onPrimary
                                            } else {
                                                MaterialTheme.colorScheme.onSurfaceVariant
                                            },
                                            modifier = Modifier.size(14.dp),
                                        )
                                    }

                                    Row(
                                        modifier = Modifier.weight(1f),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                                    ) {
                                        Text(
                                            text = item.displayName,
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = if (isSelected) FontWeight.SemiBold else FontWeight.Medium,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                        if (isSelected) {
                                            MaaToneBadge(
                                                text = stringResource(R.string.account_switcher_active_badge),
                                                tone = MaaTheme.palette.info,
                                            )
                                        }
                                    }

                                    Row(
                                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        item.entry?.let { editable ->
                                            AccountLinearActionButton(
                                                icon = Icons.Outlined.Edit,
                                                contentDescription = stringResource(R.string.account_rename_action),
                                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                                enabled = true,
                                                onClick = {
                                                    pickerExpanded = false
                                                    renameInput = editable.alias
                                                    renamingTarget = editable
                                                },
                                            )
                                        }
                                        item.removableTarget?.let { removable ->
                                            AccountLinearActionButton(
                                                icon = Icons.Outlined.DeleteOutline,
                                                contentDescription = stringResource(R.string.account_remove_action),
                                                tint = MaterialTheme.colorScheme.error,
                                                enabled = !isRunActive,
                                                onClick = {
                                                    pickerExpanded = false
                                                    removeStepOneTarget = removable
                                                },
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
        }
    }

    // 重命名弹窗
    renamingTarget?.let { target ->
        AlertDialog(
            onDismissRequest = { renamingTarget = null },
            title = { Text(text = stringResource(R.string.account_rename_dialog_title)) },
            text = {
                OutlinedTextField(
                    value = renameInput,
                    onValueChange = { if (it.length <= 24) renameInput = it },
                    singleLine = true,
                    label = { Text(text = stringResource(R.string.account_rename_placeholder)) },
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        AccountScopedStatsBus.renameAccount(target.accountKey, renameInput)
                        renamingTarget = null
                    },
                ) {
                    Text(text = stringResource(R.string.common_save))
                }
            },
            dismissButton = {
                TextButton(onClick = { renamingTarget = null }) {
                    Text(text = stringResource(R.string.dialog_cancel))
                }
            },
        )
    }

    // 移除账号第一步确认
    removeStepOneTarget?.let { target ->
        val displayName = target.alias.ifBlank {
            stringResource(R.string.account_slot_label_fmt, target.slotNumber)
        }
        MaaPromptDialog(
            title = stringResource(R.string.account_remove_step1_title),
            message = stringResource(R.string.account_remove_step1_msg, displayName),
            icon = MaaIcons.Delete,
            confirmText = stringResource(R.string.account_remove_continue),
            dismissText = stringResource(R.string.dialog_cancel),
            onConfirm = {
                removeStepOneTarget = null
                removeStepTwoTarget = target
            },
            onDismissRequest = { removeStepOneTarget = null },
        )
    }

    // 移除账号第二步不可逆确认（清理全部钓鱼/采集/图鉴数据）
    removeStepTwoTarget?.let { target ->
        val displayName = target.alias.ifBlank {
            stringResource(R.string.account_slot_label_fmt, target.slotNumber)
        }
        MaaPromptDialog(
            title = stringResource(R.string.account_remove_step2_title),
            message = stringResource(R.string.account_remove_step2_msg, displayName),
            icon = MaaIcons.Delete,
            iconTint = MaterialTheme.colorScheme.error,
            titleColor = MaterialTheme.colorScheme.error,
            confirmText = stringResource(R.string.account_remove_confirm_final),
            dismissText = stringResource(R.string.dialog_cancel),
            onConfirm = {
                removeStepTwoTarget = null
                if (AccountScopedStatsBus.removeAccount(target.accountKey)) {
                    Toast.makeText(context, R.string.account_removed_toast, Toast.LENGTH_SHORT).show()
                }
            },
            onDismissRequest = { removeStepTwoTarget = null },
        )
    }
}

/** 24 小时时段出鱼柱状图 + 最佳时段提示 + 最近钓获展示卡片。 */
@Composable
internal fun FishingHourlyAndLastCatchCard(
    modifier: Modifier = Modifier,
    onInspectSpecies: ((String) -> Unit)? = null,
) {
    val hourly: FishingHourlySnapshot by AccountScopedStatsBus.hourlyState.collectAsStateWithLifecycle()
    val maxCount = remember(hourly.hourlyCounts) { hourly.hourlyCounts.maxOrNull()?.coerceAtLeast(1) ?: 1 }
    val totalHourly = remember(hourly.hourlyCounts) { hourly.hourlyCounts.sum() }

    if (totalHourly == 0 && hourly.lastCatch == null) return

    MaaCard(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.account_hourly_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                hourly.bestHour?.let { best ->
                    Text(
                        text = stringResource(R.string.account_hourly_best_fmt, best, hourly.bestHourCount),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.primary,
                    )
                }
            }

            // 24 根时段柱状条（00..23 时）
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(68.dp),
                horizontalArrangement = Arrangement.spacedBy(2.dp),
                verticalAlignment = Alignment.Bottom,
            ) {
                for (hour in 0 until 24) {
                    val count = hourly.hourlyCounts.getOrNull(hour) ?: 0
                    val ratio = (count.toFloat() / maxCount.toFloat()).coerceIn(0f, 1f)
                    val isBest = hourly.bestHour == hour && count > 0
                    Column(
                        modifier = Modifier.weight(1f),
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.Bottom,
                    ) {
                        Box(
                            modifier = Modifier
                                .fillMaxWidth()
                                .height((ratio * 50f).coerceAtLeast(if (count > 0) 4f else 2f).dp)
                                .clip(RoundedCornerShape(topStart = 2.dp, topEnd = 2.dp))
                                .background(
                                    when {
                                        isBest -> MaterialTheme.colorScheme.primary
                                        count > 0 -> MaterialTheme.colorScheme.secondary.copy(alpha = 0.72f)
                                        else -> MaterialTheme.colorScheme.surfaceVariant
                                    },
                                ),
                        )
                        Spacer(modifier = Modifier.height(2.dp))
                        Text(
                            text = if (hour % 6 == 0) hour.toString().padStart(2, '0') else "",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            maxLines = 1,
                        )
                    }
                }
            }

            // 最近一条渔获（接入图标并支持点击弹出鱼类详情）
            hourly.lastCatch?.let { last ->
                val lastShape = RoundedCornerShape(8.dp)
                val clickableModifier = if (onInspectSpecies != null) {
                    Modifier.maaClickable(
                        shape = lastShape,
                        onClick = { onInspectSpecies(last.fishName) },
                    )
                } else {
                    Modifier
                }
                Surface(
                    shape = lastShape,
                    color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.45f),
                    modifier = Modifier
                        .fillMaxWidth()
                        .then(clickableModifier),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.account_last_catch_label),
                            style = MaterialTheme.typography.labelMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        Spacer(modifier = Modifier.width(MaaDesignTokens.Spacing.sm))
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            HandbookItemIcon(
                                itemName = last.fishName,
                                size = 26.dp,
                                contentDescription = last.fishName,
                                fallback = {},
                            )
                            Text(
                                text = buildString {
                                    append(last.fishName)
                                    if (last.isRadiant) append(" ✨")
                                    if (last.isNew) append(" NEW")
                                },
                                style = MaterialTheme.typography.bodyMedium,
                                fontWeight = FontWeight.Medium,
                                color = if (onInspectSpecies != null) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    MaterialTheme.colorScheme.onSurface
                                },
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                }
            }
        }
    }
}
