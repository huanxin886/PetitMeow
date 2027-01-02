package com.aliothmoon.maafw.ui.cooking

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Bolt
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.outlined.MonetizationOn
import androidx.compose.material.icons.outlined.QrCodeScanner
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.material.icons.outlined.Shield
import androidx.compose.material.icons.outlined.Stop
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.cooking.DishDisposalConfig
import com.aliothmoon.maafw.cooking.DishDisposalMode
import com.aliothmoon.maafw.cooking.DishDisposalPlanner
import com.aliothmoon.maafw.cooking.DishDisposalScanBridge
import com.aliothmoon.maafw.cooking.DishGroupPlan
import com.aliothmoon.maafw.cooking.DishPreselectSummary
import com.aliothmoon.maafw.cooking.DishPriceTierPlan
import com.aliothmoon.maafw.cooking.DishScanProgress
import com.aliothmoon.maafw.cooking.DishScanSnapshot
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.util.Locale

/**
 * 烹饪工作台「料理处置」面板（Open #1510）：
 * - 展示格连出售页扫价结果，支持「按性价比」与「按保留体力」双模式规划；
 * - 默认保护增益料理与奇迹盛宴，支持展开同种料理按单价档手动微调待售份数；
 * - 通过 [onLaunchDishScan] / [onLaunchDishPreselect] 回调触发 C++ 扫价与预选（绝不自动出售）。
 */
@Composable
fun DishShopPanel(
    onLaunchDishScan: () -> Unit,
    onLaunchDishPreselect: (planJson: String) -> Unit,
    modifier: Modifier = Modifier,
    recipesByName: Map<String, CookingRecipe> = emptyMap(),
    isTaskRunning: Boolean = false,
    onStopTask: (() -> Unit)? = null,
    scanSnapshot: DishScanSnapshot? = null,
    scanProgress: DishScanProgress? = null,
    preselectSummary: DishPreselectSummary? = null,
) {
    val bridgeSnapshot by DishDisposalScanBridge.latestScan.collectAsState()
    val bridgeProgress by DishDisposalScanBridge.scanProgress.collectAsState()
    val bridgePreselect by DishDisposalScanBridge.lastPreselectResult.collectAsState()

    val effectiveScan = scanSnapshot ?: bridgeSnapshot
    val effectiveProgress = scanProgress ?: bridgeProgress
    val effectivePreselect = preselectSummary ?: bridgePreselect

    var mode by remember { mutableStateOf(DishDisposalMode.RATIO) }
    var ratioDraft by remember { mutableStateOf(DishDisposalConfig.DEFAULT_RATIO_THRESHOLD.toString()) }
    var reserveDraft by remember { mutableStateOf(DishDisposalConfig.DEFAULT_RESERVE_STAMINA.toString()) }
    var protectBuff by remember { mutableStateOf(true) }
    var protectMiracle by remember { mutableStateOf(true) }
    var manualOverrides by remember { mutableStateOf<Map<String, Int>>(emptyMap()) }
    var expandedDishName by remember { mutableStateOf<String?>(null) }

    // 每次收到新一轮扫描批次时重置旧手动微调，防止旧批次微调写回新库存
    val currentScanId = effectiveScan?.scanId.orEmpty()
    LaunchedEffect(currentScanId) {
        manualOverrides = emptyMap()
        expandedDishName = null
    }

    val parsedRatio = ratioDraft.trim().toDoubleOrNull()?.takeIf { it.isFinite() && it >= 0.0 }
    val parsedReserve = reserveDraft.trim().toIntOrNull()?.takeIf { it >= 0 }
    val inputValid = when (mode) {
        DishDisposalMode.RATIO -> parsedRatio != null
        DishDisposalMode.RESERVE -> parsedReserve != null
    }

    val config = remember(mode, parsedRatio, parsedReserve, protectBuff, protectMiracle, manualOverrides) {
        DishDisposalConfig(
            mode = mode,
            ratioThreshold = parsedRatio ?: DishDisposalConfig.DEFAULT_RATIO_THRESHOLD,
            reserveStaminaTarget = parsedReserve ?: DishDisposalConfig.DEFAULT_RESERVE_STAMINA,
            protectBuff = protectBuff,
            protectMiracle = protectMiracle,
            manualOverrides = manualOverrides,
        )
    }

    val plan = remember(effectiveScan, config, recipesByName) {
        DishDisposalPlanner.plan(
            dishes = effectiveScan?.dishes.orEmpty(),
            config = config,
            recipesByName = recipesByName,
        )
    }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 10.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        // 1. 绝不自动出售安全提示条
        item(key = "safety_banner") {
            SafetyBannerCard()
        }

        // 2. 扫价运行中实时进度条
        if (isTaskRunning && effectiveProgress != null) {
            item(key = "scan_progress") {
                ScanProgressCard(progress = effectiveProgress)
            }
        }

        // 3. 空态（尚未扫描或扫描未发现料理）
        if (effectiveScan == null || effectiveScan.dishes.isEmpty()) {
            item(key = "empty_state") {
                EmptyDishScanCard(
                    hasScannedBefore = effectiveScan != null,
                    isTaskRunning = isTaskRunning,
                    onLaunchDishScan = onLaunchDishScan,
                    onStopTask = onStopTask,
                )
            }
            return@LazyColumn
        }

        // 4. 规划模式、阈值与保护开关卡片
        item(key = "policy_card") {
            DisposalPolicyCard(
                mode = mode,
                ratioDraft = ratioDraft,
                reserveDraft = reserveDraft,
                inputValid = inputValid,
                protectBuff = protectBuff,
                protectMiracle = protectMiracle,
                skippedCount = effectiveScan.skippedCount,
                truncated = effectiveScan.truncated,
                isTaskRunning = isTaskRunning,
                onModeChange = { mode = it },
                onRatioDraftChange = { ratioDraft = it },
                onReserveDraftChange = { reserveDraft = it },
                onProtectBuffChange = { protectBuff = it },
                onProtectMiracleChange = { protectMiracle = it },
                onLaunchDishScan = onLaunchDishScan,
                onStopTask = onStopTask,
            )
        }

        // 5. 预估收益汇总与预选触发区
        item(key = "summary_card") {
            DisposalSummaryCard(
                keptStamina = plan.keptStamina,
                sellCount = plan.sellCount,
                sellCoins = plan.sellCoins,
                inputValid = inputValid,
                staminaShortage = plan.staminaShortage,
                hasManualOverrides = plan.hasManualOverrides,
                isTaskRunning = isTaskRunning,
                preselectSummary = effectivePreselect,
                onResetOverrides = { manualOverrides = emptyMap() },
                onLaunchPreselect = {
                    val payload = DishDisposalPlanner.serializePreselectPlanJson(
                        plan = plan,
                        config = config,
                        scanId = effectiveScan.scanId,
                    )
                    onLaunchDishPreselect(payload)
                },
            )
        }

        // 6. 可展开同种料理列表（按单价档手动微调）
        items(items = plan.groups, key = { it.name }) { group ->
            val expanded = expandedDishName == group.name
            DishGroupCard(
                group = group,
                expanded = expanded,
                disabled = isTaskRunning,
                onToggleExpand = {
                    expandedDishName = if (expanded) null else group.name
                },
                onAdjustTierSell = { tierKey, nextCount ->
                    manualOverrides = manualOverrides.toMutableMap().apply {
                        put(tierKey, nextCount)
                    }
                },
            )
        }
    }
}

@Composable
private fun SafetyBannerCard() {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = scheme.secondaryContainer.copy(alpha = 0.65f),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 9.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.Shield,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(18.dp),
            )
            Text(
                text = stringResource(R.string.dish_sell_safety_banner),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSecondaryContainer,
            )
        }
    }
}

@Composable
private fun ScanProgressCard(progress: DishScanProgress) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = scheme.surfaceContainerHigh,
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                text = stringResource(
                    R.string.dish_sell_scanning_progress_fmt,
                    progress.page,
                    progress.slotsScanned,
                    progress.dishesFound,
                ),
                style = MaterialTheme.typography.labelLarge.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurface,
            )
            LinearProgressIndicator(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(5.dp)
                    .clip(RoundedCornerShape(3.dp)),
            )
        }
    }
}

@Composable
private fun EmptyDishScanCard(
    hasScannedBefore: Boolean,
    isTaskRunning: Boolean,
    onLaunchDishScan: () -> Unit,
    onStopTask: (() -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 20.dp, vertical = 28.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Icon(
                imageVector = Icons.Outlined.QrCodeScanner,
                contentDescription = null,
                tint = scheme.primary,
                modifier = Modifier.size(40.dp),
            )
            Text(
                text = stringResource(R.string.dish_sell_empty_title),
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            Text(
                text = stringResource(
                    if (hasScannedBefore) R.string.dish_sell_empty_result else R.string.dish_sell_empty_hint,
                ),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
            )
            if (isTaskRunning && onStopTask != null) {
                MaaButton(
                    onClick = onStopTask,
                    colors = ButtonDefaults.buttonColors(
                        containerColor = scheme.error,
                        contentColor = scheme.onError,
                    ),
                ) {
                    Icon(Icons.Outlined.Stop, null, Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.dish_sell_stop))
                }
            } else {
                MaaButton(
                    onClick = onLaunchDishScan,
                    enabled = !isTaskRunning,
                ) {
                    Icon(Icons.Outlined.QrCodeScanner, null, Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.dish_sell_scan))
                }
            }
        }
    }
}

@Composable
private fun DisposalPolicyCard(
    mode: DishDisposalMode,
    ratioDraft: String,
    reserveDraft: String,
    inputValid: Boolean,
    protectBuff: Boolean,
    protectMiracle: Boolean,
    skippedCount: Int,
    truncated: Boolean,
    isTaskRunning: Boolean,
    onModeChange: (DishDisposalMode) -> Unit,
    onRatioDraftChange: (String) -> Unit,
    onReserveDraftChange: (String) -> Unit,
    onProtectBuffChange: (Boolean) -> Unit,
    onProtectMiracleChange: (Boolean) -> Unit,
    onLaunchDishScan: () -> Unit,
    onStopTask: (() -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainerLow),
        border = BorderStroke(1.dp, scheme.outlineVariant),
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
                    text = stringResource(R.string.dish_sell_mode_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                if (isTaskRunning && onStopTask != null) {
                    FilledTonalButton(
                        onClick = onStopTask,
                        colors = ButtonDefaults.filledTonalButtonColors(
                            containerColor = scheme.errorContainer,
                            contentColor = scheme.onErrorContainer,
                        ),
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Icon(Icons.Outlined.Stop, null, Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(stringResource(R.string.dish_sell_stop), style = MaterialTheme.typography.labelMedium)
                    }
                } else {
                    MaaOutlinedButton(
                        onClick = onLaunchDishScan,
                        enabled = !isTaskRunning,
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Icon(Icons.Outlined.Refresh, null, Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(stringResource(R.string.dish_sell_rescan), style = MaterialTheme.typography.labelMedium)
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                FilterChip(
                    selected = mode == DishDisposalMode.RATIO,
                    enabled = !isTaskRunning,
                    onClick = { onModeChange(DishDisposalMode.RATIO) },
                    label = { Text(stringResource(R.string.dish_sell_mode_ratio)) },
                )
                FilterChip(
                    selected = mode == DishDisposalMode.RESERVE,
                    enabled = !isTaskRunning,
                    onClick = { onModeChange(DishDisposalMode.RESERVE) },
                    label = { Text(stringResource(R.string.dish_sell_mode_reserve)) },
                )
            }

            OutlinedTextField(
                value = if (mode == DishDisposalMode.RATIO) ratioDraft else reserveDraft,
                onValueChange = { raw ->
                    if (mode == DishDisposalMode.RATIO) {
                        val cleaned = raw.filter { it.isDigit() || it == '.' }
                        if (cleaned.count { it == '.' } <= 1) onRatioDraftChange(cleaned)
                    } else {
                        onReserveDraftChange(raw.filter { it.isDigit() }.take(6))
                    }
                },
                enabled = !isTaskRunning,
                singleLine = true,
                isError = !inputValid,
                label = {
                    Text(
                        stringResource(
                            if (mode == DishDisposalMode.RATIO) {
                                R.string.dish_sell_ratio_label
                            } else {
                                R.string.dish_sell_reserve_label
                            },
                        ),
                    )
                },
                supportingText = {
                    Text(
                        stringResource(
                            when {
                                !inputValid -> R.string.dish_sell_invalid_number
                                mode == DishDisposalMode.RATIO -> R.string.dish_sell_ratio_hint
                                else -> R.string.dish_sell_reserve_hint
                            },
                        ),
                    )
                },
                keyboardOptions = KeyboardOptions(
                    keyboardType = if (mode == DishDisposalMode.RATIO) {
                        KeyboardType.Decimal
                    } else {
                        KeyboardType.Number
                    },
                ),
                modifier = Modifier.fillMaxWidth(),
            )

            HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.6f))

            ProtectionToggleRow(
                label = stringResource(R.string.dish_sell_protect_buff),
                checked = protectBuff,
                enabled = !isTaskRunning,
                onCheckedChange = onProtectBuffChange,
            )
            ProtectionToggleRow(
                label = stringResource(R.string.dish_sell_protect_miracle),
                checked = protectMiracle,
                enabled = !isTaskRunning,
                onCheckedChange = onProtectMiracleChange,
            )

            if (skippedCount > 0 || truncated) {
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    if (skippedCount > 0) {
                        Text(
                            text = stringResource(R.string.dish_sell_skipped_fmt, skippedCount),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    if (truncated) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Info,
                                contentDescription = null,
                                tint = scheme.tertiary,
                                modifier = Modifier.size(14.dp),
                            )
                            Text(
                                text = stringResource(R.string.dish_sell_truncated_notice),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.tertiary,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun ProtectionToggleRow(
    label: String,
    checked: Boolean,
    enabled: Boolean,
    onCheckedChange: (Boolean) -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.SpaceBetween,
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodyMedium,
            modifier = Modifier.weight(1f),
        )
        Switch(
            checked = checked,
            enabled = enabled,
            onCheckedChange = onCheckedChange,
        )
    }
}

@Composable
private fun DisposalSummaryCard(
    keptStamina: Int,
    sellCount: Int,
    sellCoins: Int,
    inputValid: Boolean,
    staminaShortage: Boolean,
    hasManualOverrides: Boolean,
    isTaskRunning: Boolean,
    preselectSummary: DishPreselectSummary?,
    onResetOverrides: () -> Unit,
    onLaunchPreselect: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(containerColor = scheme.surfaceContainer),
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                SummaryMetricTile(
                    icon = Icons.Outlined.Bolt,
                    iconTint = scheme.primary,
                    label = stringResource(R.string.dish_sell_summary_kept_stamina),
                    value = if (inputValid) keptStamina.toString() else "--",
                    modifier = Modifier.weight(1f),
                )
                SummaryMetricTile(
                    icon = Icons.Outlined.RestaurantMenu,
                    iconTint = scheme.secondary,
                    label = stringResource(R.string.dish_sell_summary_sell_count),
                    value = if (inputValid) sellCount.toString() else "--",
                    modifier = Modifier.weight(1f),
                )
                SummaryMetricTile(
                    icon = Icons.Outlined.MonetizationOn,
                    iconTint = scheme.tertiary,
                    label = stringResource(R.string.dish_sell_summary_sell_coins),
                    value = if (inputValid) sellCoins.toString() else "--",
                    modifier = Modifier.weight(1f),
                )
            }

            if (staminaShortage) {
                Surface(
                    shape = RoundedCornerShape(10.dp),
                    color = scheme.errorContainer.copy(alpha = 0.7f),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.WarningAmber,
                            contentDescription = null,
                            tint = scheme.onErrorContainer,
                            modifier = Modifier.size(16.dp),
                        )
                        Text(
                            text = stringResource(R.string.dish_sell_shortage_warning),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onErrorContainer,
                        )
                    }
                }
            }

            if (preselectSummary != null) {
                Surface(
                    shape = RoundedCornerShape(10.dp),
                    color = scheme.primaryContainer.copy(alpha = 0.55f),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.CheckCircle,
                            contentDescription = null,
                            tint = scheme.primary,
                            modifier = Modifier.size(16.dp),
                        )
                        Text(
                            text = stringResource(
                                R.string.dish_sell_preselect_done_fmt,
                                preselectSummary.selectedSlots,
                                preselectSummary.selectedPortions,
                                preselectSummary.estimatedCoins,
                            ),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onPrimaryContainer,
                        )
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (hasManualOverrides) {
                    TextButton(
                        onClick = onResetOverrides,
                        enabled = !isTaskRunning,
                    ) {
                        Text(stringResource(R.string.dish_sell_reset_overrides))
                    }
                }
                Spacer(Modifier.weight(1f))
                MaaButton(
                    onClick = onLaunchPreselect,
                    enabled = !isTaskRunning && inputValid && sellCount > 0 && !staminaShortage,
                ) {
                    Icon(Icons.Outlined.AutoAwesome, null, Modifier.size(16.dp))
                    Spacer(Modifier.width(6.dp))
                    Text(stringResource(R.string.dish_sell_preselect_btn))
                }
            }
        }
    }
}

@Composable
private fun SummaryMetricTile(
    icon: ImageVector,
    iconTint: Color,
    label: String,
    value: String,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(10.dp),
        color = scheme.surfaceContainerLowest,
        border = BorderStroke(1.dp, scheme.outlineVariant.copy(alpha = 0.6f)),
    ) {
        Column(
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Icon(icon, null, tint = iconTint, modifier = Modifier.size(14.dp))
                Text(
                    text = label,
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Text(
                text = value,
                style = MaterialTheme.typography.titleMedium.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                color = scheme.onSurface,
                maxLines = 1,
            )
        }
    }
}

@Composable
private fun DishGroupCard(
    group: DishGroupPlan,
    expanded: Boolean,
    disabled: Boolean,
    onToggleExpand: () -> Unit,
    onAdjustTierSell: (tierKey: String, nextCount: Int) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val ratioFraction = if (group.totalOwned > 0) {
        (group.totalSell.toFloat() / group.totalOwned.toFloat()).coerceIn(0f, 1f)
    } else {
        0f
    }

    Card(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        colors = CardDefaults.cardColors(
            containerColor = if (expanded) scheme.surfaceContainerHigh else scheme.surfaceContainerLow,
        ),
        border = BorderStroke(
            width = 1.dp,
            color = if (expanded) scheme.primary.copy(alpha = 0.6f) else scheme.outlineVariant,
        ),
    ) {
        Column(modifier = Modifier.fillMaxWidth()) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .clickable(onClick = onToggleExpand)
                    .padding(horizontal = 12.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                HandbookItemIcon(
                    itemName = group.name,
                    size = 38.dp,
                    fallback = {
                        Box(
                            modifier = Modifier
                                .size(38.dp)
                                .clip(RoundedCornerShape(8.dp))
                                .background(scheme.surfaceContainerHighest),
                            contentAlignment = Alignment.Center,
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.RestaurantMenu,
                                contentDescription = null,
                                tint = scheme.onSurfaceVariant,
                                modifier = Modifier.size(20.dp),
                            )
                        }
                    },
                )

                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Text(
                            text = group.name,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f, fill = false),
                        )
                        if (group.isMiracle) {
                            StatusPill(
                                text = stringResource(R.string.dish_sell_badge_miracle),
                                containerColor = scheme.tertiaryContainer,
                                contentColor = scheme.onTertiaryContainer,
                            )
                        }
                        if (group.isBuff) {
                            StatusPill(
                                text = stringResource(R.string.dish_sell_badge_buff),
                                containerColor = scheme.primaryContainer,
                                contentColor = scheme.onPrimaryContainer,
                            )
                        }
                        if (group.isProtected) {
                            StatusPill(
                                text = stringResource(R.string.dish_sell_badge_protected),
                                containerColor = scheme.secondaryContainer,
                                contentColor = scheme.onSecondaryContainer,
                            )
                        }
                    }

                    Row(
                        horizontalArrangement = Arrangement.spacedBy(10.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = stringResource(R.string.dish_sell_stamina_fmt, group.stamina),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                        Text(
                            text = if (group.minUnitPrice == group.maxUnitPrice) {
                                stringResource(R.string.dish_sell_price_single_fmt, group.minUnitPrice)
                            } else {
                                stringResource(R.string.dish_sell_price_range_fmt, group.minUnitPrice, group.maxUnitPrice)
                            },
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                        Text(
                            text = formatRatioLabel(group.minCoinsPerStamina, group.maxCoinsPerStamina),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                    }

                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        LinearProgressIndicator(
                            progress = { ratioFraction },
                            modifier = Modifier
                                .weight(1f)
                                .height(5.dp)
                                .clip(RoundedCornerShape(3.dp)),
                        )
                        Text(
                            text = stringResource(R.string.dish_sell_owned_sell_fmt, group.totalSell, group.totalOwned),
                            style = MaterialTheme.typography.labelSmall.copy(
                                fontWeight = FontWeight.SemiBold,
                                fontFeatureSettings = "tnum",
                            ),
                            color = if (group.totalSell > 0) scheme.primary else scheme.onSurfaceVariant,
                        )
                    }
                }

                Icon(
                    imageVector = if (expanded) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore,
                    contentDescription = stringResource(
                        if (expanded) R.string.dish_sell_collapse_cd else R.string.dish_sell_expand_cd,
                    ),
                    tint = scheme.onSurfaceVariant,
                )
            }

            AnimatedVisibility(visible = expanded) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .background(scheme.surfaceContainerLowest.copy(alpha = 0.65f))
                        .padding(horizontal = 12.dp, vertical = 8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))
                    group.tiers.forEach { tier ->
                        DishPriceTierRow(
                            tier = tier,
                            disabled = disabled || tier.isProtected,
                            onAdjust = { next -> onAdjustTierSell(tier.tierKey, next) },
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun DishPriceTierRow(
    tier: DishPriceTierPlan,
    disabled: Boolean,
    onAdjust: (Int) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Column(
            modifier = Modifier.weight(1f),
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Text(
                    text = stringResource(R.string.dish_sell_tier_price_fmt, tier.unitPrice, tier.ownedCount),
                    style = MaterialTheme.typography.bodySmall.copy(
                        fontWeight = FontWeight.Medium,
                        fontFeatureSettings = "tnum",
                    ),
                )
                if (tier.isManualOverride) {
                    StatusPill(
                        text = stringResource(R.string.dish_sell_badge_edited),
                        containerColor = scheme.secondaryContainer,
                        contentColor = scheme.onSecondaryContainer,
                    )
                }
            }
            Text(
                text = stringResource(R.string.dish_sell_tier_coins_fmt, tier.sellCoins),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = scheme.onSurfaceVariant,
            )
        }

        Row(
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            IconButton(
                onClick = { onAdjust((tier.sellCount - 1).coerceAtLeast(0)) },
                enabled = !disabled && tier.sellCount > 0,
                modifier = Modifier.size(32.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Remove,
                    contentDescription = stringResource(R.string.dish_sell_decrease_cd),
                    modifier = Modifier.size(16.dp),
                )
            }
            Text(
                text = tier.sellCount.toString(),
                style = MaterialTheme.typography.titleSmall.copy(
                    fontWeight = FontWeight.Bold,
                    fontFeatureSettings = "tnum",
                ),
                textAlign = TextAlign.Center,
                modifier = Modifier.width(30.dp),
            )
            IconButton(
                onClick = { onAdjust((tier.sellCount + 1).coerceAtMost(tier.ownedCount)) },
                enabled = !disabled && tier.sellCount < tier.ownedCount,
                modifier = Modifier.size(32.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Add,
                    contentDescription = stringResource(R.string.dish_sell_increase_cd),
                    modifier = Modifier.size(16.dp),
                )
            }
        }
    }
}

@Composable
private fun StatusPill(
    text: String,
    containerColor: Color,
    contentColor: Color,
) {
    Surface(
        shape = RoundedCornerShape(999.dp),
        color = containerColor,
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = contentColor,
            modifier = Modifier.padding(horizontal = 7.dp, vertical = 2.dp),
        )
    }
}

@Composable
private fun formatRatioLabel(minRatio: Double, maxRatio: Double): String {
    val lo = formatRatioValue(minRatio)
    val hi = formatRatioValue(maxRatio)
    return if (lo == hi) {
        stringResource(R.string.dish_sell_ratio_single_fmt, lo)
    } else {
        stringResource(R.string.dish_sell_ratio_range_fmt, lo, hi)
    }
}

private fun formatRatioValue(v: Double): String =
    if (!v.isFinite()) "∞" else String.format(Locale.US, "%.2f", v)
